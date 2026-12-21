// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// D5 — alerts (custom.watch / custom.alerts) tests.
//
// Coverage:
//   * AlertsStore: open + insert + list + delete + drain + purge.
//   * WatchRegisterHandler: validation, per-session cap, happy path.
//   * AlertsEvaluator::tick_once with a stubbed McpServerManager replacement
//     — verifies price_breaks fires and volatility_spike fires/doesn't fire,
//     plus the anti-spam re-fire gap.
//   * AlertsDrainHandler: drain marks delivered, second drain returns empty.
#include <catch2/catch_test_macros.hpp>

#include "y_agent_receptacle/alerts.h"
#include "y_agent_receptacle/envelope.h"
#include "y_agent_receptacle/mcp_handler.h"

#include <nlohmann/json.hpp>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include "test_support.h"

namespace recept = y_agent_receptacle;
using json = nlohmann::json;

namespace
{

    recept::Envelope make_envelope(const std::string &cap, const json &body,
                                   const std::string &reply_to = {})
    {
        recept::Envelope e;
        e.protocol = std::string(recept::kProtocol);
        e.message_id = "m1";
        e.reply_to = reply_to;
        e.capability = cap;
        e.content_type = std::string(recept::kContentTypeJson);
        const std::string s = body.dump();
        e.payload.assign(s.begin(), s.end());
        return e;
    }

    // Build a watch envelope that carries the confirm_token in both the
    // envelope.reply_to AND the payload.confirm_token slot, as the schema
    // requires.
    recept::Envelope make_watch_envelope(const std::string &symbol,
                                         const json &condition,
                                         const std::string &token = "tok-test",
                                         int expires_in_hours = 24)
    {
        json body = {
            {"symbol", symbol},
            {"condition", condition},
            {"expires_in_hours", expires_in_hours},
            {"confirm_token", token},
        };
        return make_envelope("custom.watch", body, /*reply_to=*/token);
    }

    recept::CallContext make_ctx(const std::string &session = "sess-A")
    {
        recept::CallContext c;
        c.session_id = session;
        c.peer_device_hash = "deadbeef";
        c.received_at_ms = 0;
        c.expires_at_ms = 0;
        return c;
    }

    std::string payload_str(const recept::CapabilityResult &r)
    {
        return std::string(r.payload.begin(), r.payload.end());
    }

    recept::AlertsConfig default_alerts_cfg()
    {
        recept::AlertsConfig cfg;
        cfg.enabled = true;
        cfg.evaluator_server = "watch_eval";
        cfg.eval_interval = std::chrono::seconds(1);
        cfg.max_active_per_session = 4;
        return cfg;
    }

} // namespace

TEST_CASE("WatchRegisterHandler uses 30-day default expiry and honors explicit duration",
          "[alerts][watch_expiry]")
{
    auto store = std::make_shared<recept::AlertsStore>();
    REQUIRE(store->open(":memory:"));
    auto cfg = default_alerts_cfg();
    recept::WatchRegisterHandler h(store, cfg);

    auto unix_now = []
    {
        return std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::system_clock::now().time_since_epoch())
            .count();
    };

    {
        const auto before = unix_now();
        json body = {
            {"symbol", "ETH"},
            {"condition", {{"kind", "price_delta"}, {"magnitude", 1.0}}},
            {"confirm_token", "tok-default"},
        };
        auto env = make_envelope("custom.watch", body, "tok-default");
        auto r = h.handle(env, make_ctx("sess-default"));
        const auto after = unix_now();

        REQUIRE_FALSE(r.is_error);
        auto rows = store->list_watches_for_session("sess-default");
        REQUIRE(rows.size() == 1);
        REQUIRE(rows[0].expires_at_unix >= before + 720 * 3600);
        REQUIRE(rows[0].expires_at_unix <= after + 720 * 3600);
    }

    {
        const auto before = unix_now();
        auto env = make_watch_envelope("BTC",
                                       {{"kind", "price_breaks"}, {"threshold", 70000.0}, {"direction", "above"}},
                                       "tok-explicit", 48);
        auto r = h.handle(env, make_ctx("sess-explicit"));
        const auto after = unix_now();

        REQUIRE_FALSE(r.is_error);
        auto rows = store->list_watches_for_session("sess-explicit");
        REQUIRE(rows.size() == 1);
        REQUIRE(rows[0].expires_at_unix >= before + 48 * 3600);
        REQUIRE(rows[0].expires_at_unix <= after + 48 * 3600);
    }
}

TEST_CASE("AlertsStore opens, inserts, lists, deletes", "[alerts]")
{
    recept::AlertsStore store;
    REQUIRE(store.open(":memory:"));

    const std::int64_t now_u =
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    recept::Watch w;
    w.session_id = "sess";
    w.peer_device_hash = "phash";
    w.symbol = "BTC";
    w.kind = "price_breaks";
    w.params_json = R"({"kind":"price_breaks","threshold":70000,"direction":"above"})";
    w.created_at_unix = now_u;
    w.expires_at_unix = now_u + 24 * 3600;

    auto id = store.insert_watch(w);
    REQUIRE(id.has_value());
    REQUIRE(id->size() == 26);

    auto list = store.list_watches_for_session("sess");
    REQUIRE(list.size() == 1);
    REQUIRE(list[0].symbol == "BTC");
    REQUIRE(list[0].watch_id == *id);

    REQUIRE(store.count_active_for_session("sess") == 1);

    // Delete with wrong session does nothing.
    REQUIRE_FALSE(store.delete_watch(*id, "other-sess"));
    REQUIRE(store.count_active_for_session("sess") == 1);

    REQUIRE(store.delete_watch(*id, "sess"));
    REQUIRE(store.count_active_for_session("sess") == 0);
}

TEST_CASE("AlertsStore drain marks delivered", "[alerts]")
{
    recept::AlertsStore store;
    REQUIRE(store.open(":memory:"));

    auto a1 = store.insert_alert("w1", "sess", 100, R"({"x":1})");
    auto a2 = store.insert_alert("w2", "sess", 110, R"({"x":2})");
    auto a3 = store.insert_alert("w3", "other", 120, R"({"x":3})");
    REQUIRE(a1.has_value());
    REQUIRE(a2.has_value());
    REQUIRE(a3.has_value());

    auto drained = store.drain_undelivered("sess", 200);
    REQUIRE(drained.size() == 2);
    REQUIRE(drained[0].watch_id == "w1");
    REQUIRE(drained[1].watch_id == "w2");

    // Second drain returns nothing.
    auto again = store.drain_undelivered("sess", 300);
    REQUIRE(again.empty());

    // Other session still has its alert.
    auto other = store.drain_undelivered("other", 400);
    REQUIRE(other.size() == 1);
}

TEST_CASE("AlertsStore purges expired watches + their alerts", "[alerts]")
{
    recept::AlertsStore store;
    REQUIRE(store.open(":memory:"));

    recept::Watch w;
    w.session_id = "sess";
    w.peer_device_hash = "h";
    w.symbol = "BTC";
    w.kind = "price_breaks";
    w.params_json = R"({"kind":"price_breaks","threshold":1,"direction":"above"})";
    w.created_at_unix = 1;
    w.expires_at_unix = 100;
    auto id = store.insert_watch(w);
    REQUIRE(id.has_value());
    REQUIRE(store.insert_alert(*id, "sess", 50, "{}").has_value());

    auto purged = store.purge_expired(200);
    REQUIRE(purged == 1);
    REQUIRE(store.list_watches_for_session("sess").empty());
    REQUIRE(store.drain_undelivered("sess", 300).empty());
}

TEST_CASE("WatchRegisterHandler validates, applies cap", "[alerts]")
{
    auto store = std::make_shared<recept::AlertsStore>();
    REQUIRE(store->open(":memory:"));
    auto cfg = default_alerts_cfg();
    cfg.max_active_per_session = 2;

    recept::WatchRegisterHandler h(store, cfg);

    // Missing symbol → bad_request.
    {
        json body = {{"condition", {{"kind", "price_breaks"}, {"threshold", 1}, {"direction", "above"}}},
                     {"confirm_token", "tok"}};
        auto env = make_envelope("custom.watch", body, /*reply_to=*/"tok");
        auto r = h.handle(env, make_ctx());
        REQUIRE(r.is_error);
    }
    // Universal contract: empty `kind` → bad_request. (The binary used to
    // reject e.g. `direction:"sideways"` here too; that's now the
    // evaluator MCP's responsibility — the binary is kind-agnostic.)
    {
        auto env = make_watch_envelope("BTC",
                                       {{"kind", ""}, {"threshold", 1}, {"direction", "above"}});
        auto r = h.handle(env, make_ctx());
        REQUIRE(r.is_error);
    }
    // Missing confirm_token → approval_required.
    {
        json body = {{"symbol", "BTC"},
                     {"condition", {{"kind", "price_breaks"}, {"threshold", 1}, {"direction", "above"}}}};
        auto env = make_envelope("custom.watch", body, /*reply_to=*/"tok");
        auto r = h.handle(env, make_ctx());
        REQUIRE(r.is_error);
        auto j = json::parse(payload_str(r));
        REQUIRE(j.value("code", std::string{}) == "approval_required");
    }
    // Mismatched token → approval_required.
    {
        json body = {{"symbol", "BTC"},
                     {"condition", {{"kind", "price_breaks"}, {"threshold", 1}, {"direction", "above"}}},
                     {"confirm_token", "wrong"}};
        auto env = make_envelope("custom.watch", body, /*reply_to=*/"tok");
        auto r = h.handle(env, make_ctx());
        REQUIRE(r.is_error);
    }
    // Two valid → fill cap.
    REQUIRE_FALSE(h.handle(make_watch_envelope("BTC",
                                               {{"kind", "price_breaks"}, {"threshold", 70000.0}, {"direction", "above"}}),
                           make_ctx())
                      .is_error);
    REQUIRE_FALSE(h.handle(make_watch_envelope("BTC",
                                               {{"kind", "volatility_spike"}, {"sigma", 3.0}}),
                           make_ctx())
                      .is_error);
    REQUIRE(store->count_active_for_session("sess-A") == 2);

    // Third → cap.
    auto r = h.handle(make_watch_envelope("BTC",
                                          {{"kind", "news_event"}, {"keyword", "ETF"}}),
                      make_ctx());
    REQUIRE(r.is_error);
    auto j = json::parse(payload_str(r));
    REQUIRE(j.value("code", std::string{}) == "limit_exceeded");
}

TEST_CASE("WatchRegisterHandler accepts price_delta, rejects bad magnitude",
          "[alerts][price_delta]")
{
    auto store = std::make_shared<recept::AlertsStore>();
    REQUIRE(store->open(":memory:"));
    auto cfg = default_alerts_cfg();
    recept::WatchRegisterHandler h(store, cfg);

    // Happy path: $1 delta on ETH.
    {
        auto env = make_watch_envelope("ETH",
                                       {{"kind", "price_delta"}, {"magnitude", 1.0}});
        auto r = h.handle(env, make_ctx());
        REQUIRE_FALSE(r.is_error);
        auto j = json::parse(payload_str(r));
        REQUIRE(j["symbol"] == "ETH");
        REQUIRE(j["kind"] == "price_delta");
        auto rows = store->list_watches_for_session("sess-A");
        REQUIRE(rows.size() == 1);
        REQUIRE(rows[0].notify_session_id == "sess-A");
    }
    // Audit C3: the default policy is now STRICT
    // (trust_all_forwarders=false). The Analyst↔Vault topology
    // that previously relied on the permissive default must now opt in by
    // setting trust_all_forwarders=true (or adding the bridge's device
    // hash to trusted_forwarder_device_hashes). Construct a permissive
    // handler explicitly to exercise the redirect path.
    {
        auto cfg_permissive = default_alerts_cfg();
        cfg_permissive.trust_all_forwarders = true;
        recept::WatchRegisterHandler h_permissive(store, cfg_permissive);
        json body = {
            {"symbol", "ETH"},
            {"condition", {{"kind", "price_delta"}, {"magnitude", 2.0}}},
            {"expires_in_hours", 24},
            {"confirm_token", "tok-route"},
            {"notify_session_id", "phone-session"},
        };
        auto env = make_envelope("custom.watch", body, "tok-route");
        auto r = h_permissive.handle(env, make_ctx("vault-session"));
        REQUIRE_FALSE(r.is_error);
        auto rows = store->list_watches_for_session("vault-session");
        REQUIRE(rows.size() == 1);
        REQUIRE(rows[0].notify_session_id == "phone-session");
    }
    // Strict mode (trust_all_forwarders=false, empty allowlist): the
    // peer-supplied notify_session_id is dropped and pinned to the
    // caller's session.
    {
        auto cfg_strict = default_alerts_cfg();
        cfg_strict.trust_all_forwarders = false;
        recept::WatchRegisterHandler h_strict(store, cfg_strict);
        json body = {
            {"symbol", "ETH"},
            {"condition", {{"kind", "price_delta"}, {"magnitude", 2.5}}},
            {"expires_in_hours", 24},
            {"confirm_token", "tok-strict"},
            {"notify_session_id", "phone-session"},
        };
        auto env = make_envelope("custom.watch", body, "tok-strict");
        auto r = h_strict.handle(env, make_ctx("vault-session-strict"));
        REQUIRE_FALSE(r.is_error);
        auto rows = store->list_watches_for_session("vault-session-strict");
        REQUIRE(rows.size() == 1);
        REQUIRE(rows[0].notify_session_id == "vault-session-strict");
    }
    // Strict mode + allowlist hit: when the operator has flipped to
    // strict and whitelisted the caller's peer device hash,
    // notify_session_id is honored.
    {
        auto cfg_trusted = default_alerts_cfg();
        cfg_trusted.trust_all_forwarders = false;
        cfg_trusted.trusted_forwarder_device_hashes = {"deadbeef"};
        recept::WatchRegisterHandler h_trusted(store, cfg_trusted);
        json body = {
            {"symbol", "ETH"},
            {"condition", {{"kind", "price_delta"}, {"magnitude", 3.0}}},
            {"expires_in_hours", 24},
            {"confirm_token", "tok-trusted"},
            {"notify_session_id", "phone-session"},
        };
        auto env = make_envelope("custom.watch", body, "tok-trusted");
        auto r = h_trusted.handle(env, make_ctx("vault-session-2"));
        REQUIRE_FALSE(r.is_error);
        auto rows = store->list_watches_for_session("vault-session-2");
        REQUIRE(rows.size() == 1);
        REQUIRE(rows[0].notify_session_id == "phone-session");
    }
    // Kind-specific param validation has moved to the evaluator MCP
    // server. The binary now stores any non-empty `kind` with opaque
    // params. The evaluator surfaces "missing magnitude", "negative
    // magnitude", "unknown kind", etc. as per-watch errors at first
    // evaluation tick. Below: smoke that the binary accepts shapes
    // the OLD validate_condition() rejected.
    for (const auto &cond : std::vector<json>{
             {{"kind", "price_delta"}},                      // no magnitude
             {{"kind", "price_delta"}, {"magnitude", 0.0}},  // zero
             {{"kind", "price_delta"}, {"magnitude", -5.0}}, // negative
             {{"kind", "percent_move"}, {"threshold", 1.0}}, // unknown kind
         })
    {
        auto env = make_watch_envelope("ETH", cond,
                                       "tok-opaque-" + cond.value("kind", std::string{}));
        auto r = h.handle(env, make_ctx("sess-opaque-" +
                                        cond.value("kind", std::string{})));
        REQUIRE_FALSE(r.is_error);
    }
}

TEST_CASE("AlertsStore preserves last_value_json across tick records",
          "[alerts][price_delta]")
{
    // The evaluator threads the anchor through last_value_json. A direct
    // record_check / list round-trip catches schema-level regressions in
    // the column wiring without needing a live MCP server.
    recept::AlertsStore store;
    REQUIRE(store.open(":memory:"));

    const std::int64_t now_u =
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    recept::Watch w;
    w.session_id = "sess";
    w.peer_device_hash = "phash";
    w.symbol = "ETH";
    w.kind = "price_delta";
    w.params_json = R"({"kind":"price_delta","magnitude":1.0})";
    w.created_at_unix = now_u;
    w.expires_at_unix = now_u + 24 * 3600;
    auto id = store.insert_watch(w);
    REQUIRE(id.has_value());

    // First tick: anchor seeded at 2700.
    {
        const std::string lv = R"({"close":2700.0,"bar_count":1,"anchor":2700.0})";
        REQUIRE(store.record_check(*id, now_u + 30, &lv));
    }
    auto rows = store.list_watches_for_session("sess");
    REQUIRE(rows.size() == 1);
    auto parsed = json::parse(rows[0].last_value_json);
    REQUIRE(parsed["anchor"].get<double>() == 2700.0);
    REQUIRE(parsed["close"].get<double>() == 2700.0);

    // Second tick: price moved $1.20, anchor pinned to fire price.
    {
        const std::string lv = R"({"close":2701.2,"bar_count":1,"anchor":2701.2})";
        REQUIRE(store.record_check(*id, now_u + 60, &lv));
    }
    rows = store.list_watches_for_session("sess");
    parsed = json::parse(rows[0].last_value_json);
    REQUIRE(parsed["anchor"].get<double>() == 2701.2);
}

TEST_CASE("news_event watch registers and threads dedup state via last_value_json",
          "[alerts][news_event]")
{
    // After the H1 refactor the binary doesn't know that "news_event"
    // requires a `keyword` — that's the evaluator MCP's concern. What
    // the binary IS still responsible for:
    //   1. Accepting any well-formed registration regardless of kind.
    //   2. Round-tripping last_value_json (the dedup pin shape the
    //      evaluator persists) through the column wiring.
    auto store = std::make_shared<recept::AlertsStore>();
    REQUIRE(store->open(":memory:"));
    auto cfg = default_alerts_cfg();
    recept::WatchRegisterHandler h(store, cfg);

    // Happy path.
    {
        auto env = make_watch_envelope("BTC",
                                       {{"kind", "news_event"}, {"keyword", "ETF"}});
        auto r = h.handle(env, make_ctx("sess-news"));
        REQUIRE_FALSE(r.is_error);
        auto j = json::parse(payload_str(r));
        REQUIRE(j["symbol"] == "BTC");
        REQUIRE(j["kind"] == "news_event");
    }

    // last_value_json round-trip — the dedup pin shape the evaluator emits.
    const std::int64_t now_u =
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    recept::Watch w;
    w.session_id = "sess-news-dedup";
    w.peer_device_hash = "phash";
    w.symbol = "BTC";
    w.kind = "news_event";
    w.params_json = R"({"kind":"news_event","keyword":"ETF"})";
    w.created_at_unix = now_u;
    w.expires_at_unix = now_u + 24 * 3600;
    auto id = store->insert_watch(w);
    REQUIRE(id.has_value());

    const std::string pin = R"({"keyword":"ETF","items_seen":3,)"
                            R"("last_news_ts":1717400000,)"
                            R"("last_news_url":"https://example.com/a"})";
    REQUIRE(store->record_check(*id, now_u + 30, &pin));

    auto rows = store->list_watches_for_session("sess-news-dedup");
    REQUIRE(rows.size() == 1);
    auto parsed = json::parse(rows[0].last_value_json);
    REQUIRE(parsed["last_news_ts"].get<std::int64_t>() == 1717400000);
    REQUIRE(parsed["last_news_url"].get<std::string>() ==
            "https://example.com/a");
}

TEST_CASE("WatchListHandler / AlertsDrainHandler round-trip", "[alerts]")
{
    auto store = std::make_shared<recept::AlertsStore>();
    REQUIRE(store->open(":memory:"));
    auto cfg = default_alerts_cfg();
    recept::WatchRegisterHandler reg(store, cfg);
    recept::WatchListHandler ls(store);
    recept::AlertsDrainHandler drain(store);

    auto env = make_watch_envelope("ETH",
                                   {{"kind", "price_breaks"}, {"threshold", 2500}, {"direction", "below"}});
    auto r = reg.handle(env, make_ctx());
    REQUIRE_FALSE(r.is_error);
    auto reg_j = json::parse(payload_str(r));
    const std::string wid = reg_j.at("watch_id").get<std::string>();

    // List shows the watch.
    auto lr = ls.handle(make_envelope("custom.watches", json::object()), make_ctx());
    auto lj = json::parse(payload_str(lr));
    REQUIRE(lj["watches"].size() == 1);
    REQUIRE(lj["watches"][0]["watch_id"] == wid);

    // Inject a fired alert and drain.
    REQUIRE(store->insert_alert(wid, "sess-A", 1234,
                                R"({"hello":"world"})")
                .has_value());
    auto dr = drain.handle(make_envelope("custom.alerts", json::object()), make_ctx());
    auto dj = json::parse(payload_str(dr));
    REQUIRE(dj["count"] == 1);
    REQUIRE(dj["alerts"][0]["watch_id"] == wid);

    // Second drain empty.
    auto dr2 = drain.handle(make_envelope("custom.alerts", json::object()), make_ctx());
    auto dj2 = json::parse(payload_str(dr2));
    REQUIRE(dj2["count"] == 0);
}

TEST_CASE("AlertsDrainHandler long-poll wakes on insert", "[alerts][long-poll]")
{
    auto store = std::make_shared<recept::AlertsStore>();
    REQUIRE(store->open(":memory:"));
    recept::AlertsDrainHandler drain(store);

    // Start the drain with wait_seconds=3 on a thread.
    std::atomic<bool> done{false};
    json drain_result;
    std::thread poller([&]()
                       {
        auto r = drain.handle(
            make_envelope("custom.alerts", {{"wait_seconds", 3}}),
            make_ctx());
        drain_result = json::parse(payload_str(r));
        done.store(true); });

    // After ~50ms, insert an alert — drain should wake within the next
    // cv tick and return promptly.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    REQUIRE(store->insert_alert("w-poll", "sess-A", 1234,
                                R"({"poll":true})")
                .has_value());

    // Wait up to 2s for the poller to finish (well under the 3s deadline).
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!done.load() && std::chrono::steady_clock::now() < deadline)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    poller.join();
    REQUIRE(done.load());
    REQUIRE(drain_result["count"] == 1);
    REQUIRE(drain_result["waited_seconds"] == 3);
}

TEST_CASE("wait_for_undelivered wakes promptly on insert",
          "[alerts][long-poll][regression]")
{
    // Smoke test for the lost-wakeup fix in wait_for_undelivered.
    //
    // The race we're guarding against: the original code checked
    // has_undelivered() BEFORE acquiring cv_mu_, so a producer running
    // in the window between the check and wait_until() would lose its
    // notify_all() and the consumer would sleep for up to the 1-second
    // internal polling tick. The fix acquires cv_mu_ before the check
    // (standard CV pattern), forcing the producer's brief cv_mu_ lock
    // to either complete before our check (we observe the row) or block
    // until our wait_until() releases cv_mu_ (notify is delivered).
    //
    // This test cannot deterministically reproduce the original bug —
    // the (A)→(B) race window is sub-microsecond and not reachable by
    // sleep timing — but it verifies the post-fix wake latency is fast
    // and bounded. It also exercises the lock-order assertion (cv_mu_
    // before mu_) under repeated parallel insert+wait, so any future
    // refactor that re-introduces nested mu_/cv_mu_ holders would
    // deadlock and trip the deadline.
    auto store = std::make_shared<recept::AlertsStore>();
    REQUIRE(store->open(":memory:"));

    constexpr int kIters = 50;
    std::chrono::milliseconds worst{0};
    for (int i = 0; i < kIters; ++i)
    {
        const std::string sess = "race-" + std::to_string(i);
        const std::string wid = "w-race-" + std::to_string(i);
        std::atomic<bool> done{false};
        std::chrono::steady_clock::time_point wake_at;

        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(3);
        std::thread waiter([&]()
                           {
            (void)store->wait_for_undelivered(sess, deadline, nullptr);
            wake_at = std::chrono::steady_clock::now();
            done.store(true); });

        // Give the waiter a tiny head start so its first has_undelivered
        // returns false; THEN insert. The race we care about is producer
        // racing with the consumer's transition from check → wait_until.
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        const auto insert_at = std::chrono::steady_clock::now();
        REQUIRE(store->insert_alert(wid, sess, 1, R"({})").has_value());

        // Wait for the consumer to return; cap at the deadline.
        waiter.join();
        REQUIRE(done.load());
        const auto latency =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                wake_at - insert_at);
        if (latency > worst)
            worst = latency;
    }
    // With the fix, notify_all → wake is sub-ms in practice; allow 200 ms
    // for loaded CI hardware. Without the fix, the worst case across 50
    // iterations is reliably ≥ 800 ms (the 1-second polling fallback).
    INFO("worst wakeup latency across " << kIters << " iters: "
                                        << worst.count() << " ms");
    REQUIRE(worst < std::chrono::milliseconds(500));
}

TEST_CASE("AlertsDrainHandler long-poll times out cleanly", "[alerts][long-poll]")
{
    auto store = std::make_shared<recept::AlertsStore>();
    REQUIRE(store->open(":memory:"));
    recept::AlertsDrainHandler drain(store);

    const auto t0 = std::chrono::steady_clock::now();
    auto r = drain.handle(
        make_envelope("custom.alerts", {{"wait_seconds", 1}}),
        make_ctx());
    const auto elapsed = std::chrono::steady_clock::now() - t0;

    auto j = json::parse(payload_str(r));
    REQUIRE(j["count"] == 0);
    REQUIRE(j["waited_seconds"] == 1);
    // Should have waited approximately 1s (not >2s).
    REQUIRE(elapsed >= std::chrono::milliseconds(900));
    REQUIRE(elapsed < std::chrono::milliseconds(2000));
}

TEST_CASE("config loader parses alerts block", "[alerts][config]")
{
    auto path = std::filesystem::temp_directory_path() /
                ("alerts_cfg_" + std::to_string(test_support::process_id()) + ".json");
    {
        FILE *f = std::fopen(path.string().c_str(), "w");
        REQUIRE(f != nullptr);
        const char *body = R"({
          "id": "y-agent-receptacle",
          "token": "t",
          "capabilities": {
            "alerts": {
              "enabled": true,
              "db_path": "/tmp/y-alerts.db",
              "evaluator_server": "watch_eval",
              "evaluator_tool":   "evaluate_watches",
              "eval_interval_seconds": 45,
              "max_active_per_session": 12,
              "eval_lookback_hours": 48,
              "eval_interval_bars": "5m"
            }
          }
        })";
        std::fwrite(body, 1, std::strlen(body), f);
        std::fclose(f);
    }
    std::string err;
    auto cfg = recept::load_config(path.string(), &err);
    REQUIRE(cfg.has_value());
    REQUIRE(cfg->alerts.enabled);
    REQUIRE(cfg->alerts.db_path == "/tmp/y-alerts.db");
    REQUIRE(cfg->alerts.evaluator_server == "watch_eval");
    REQUIRE(cfg->alerts.evaluator_tool == "evaluate_watches");
    REQUIRE(cfg->alerts.eval_interval == std::chrono::seconds(45));
    REQUIRE(cfg->alerts.max_active_per_session == 12);
    REQUIRE(cfg->alerts.eval_lookback_hours == 48);
    REQUIRE(cfg->alerts.eval_interval_bars == "5m");
    std::filesystem::remove(path);
}
