// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// alerts — Vault-side watches. See include/y_agent_receptacle/alerts.h.
#include "y_agent_receptacle/alerts.h"

#include "y_agent_receptacle/envelope.h"
#include "y_agent_receptacle/mcp_client.h"

#include "agent/plugin_util.h"

#include <nlohmann/json.hpp>
#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <random>
#include <sstream>
#include <unordered_map>
#include <utility>

namespace y_agent_receptacle
{
    using json = nlohmann::json;

    namespace
    {
        std::int64_t now_unix()
        {
            return std::chrono::duration_cast<std::chrono::seconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                .count();
        }

        std::string iso_utc_from_unix(std::int64_t sec)
        {
            std::time_t t = static_cast<std::time_t>(sec);
            std::tm tm{};
            (void)agent::plugin::util::utc_time(t, tm);
            char buf[32];
            std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
            return buf;
        }

        // 26-char ULID-ish: 10 hex chars of ms-since-epoch + 16 hex chars of random.
        std::string make_watch_id()
        {
            auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
            std::random_device rd;
            std::mt19937_64 rng(rd());
            std::uniform_int_distribution<std::uint64_t> dist;
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%010llx%016llx",
                          static_cast<unsigned long long>(ms & 0xFFFFFFFFFFULL),
                          static_cast<unsigned long long>(dist(rng)));
            return std::string(buf, 26);
        }

        std::string default_db_path()
        {
#if defined(_WIN32)
            // Beside the default config: %LOCALAPPDATA%\Y-agent\y-agent-receptacle.
            const std::string dir = agent::plugin::util::user_data_dir(
                {"y-agent-receptacle", "com.ycomm.y-agent-receptacle", "y-agent-receptacle"});
            if (!dir.empty())
                return dir + "\\alerts.db";
#endif
            if (const char *env = std::getenv("HOME"); env && *env)
            {
#if defined(__APPLE__)
                return std::string(env) +
                       "/Library/Application Support/com.ycomm.y-agent-receptacle/alerts.db";
#else
                if (const char *xdg = std::getenv("XDG_DATA_HOME"); xdg && *xdg)
                {
                    return std::string(xdg) + "/y-agent-receptacle/alerts.db";
                }
                return std::string(env) + "/.local/share/y-agent-receptacle/alerts.db";
#endif
            }
            return "alerts.db";
        }

        CapabilityResult json_result(const json &body)
        {
            CapabilityResult r;
            r.content_type = std::string(kContentTypeJson);
            const std::string s = body.dump();
            r.payload.assign(s.begin(), s.end());
            return r;
        }

        CapabilityResult error_result(std::string_view msg,
                                      std::string_view code = "alerts_error")
        {
            return make_error_result(msg, code);
        }

        std::string payload_to_string(const std::vector<std::uint8_t> &b)
        {
            return std::string(b.begin(), b.end());
        }
    } // namespace

    // ===========================================================================
    // AlertsStore
    // ===========================================================================

    AlertsStore::AlertsStore() = default;
    AlertsStore::~AlertsStore() { close(); }

    bool AlertsStore::exec(const char *sql, std::string *err)
    {
        char *msg = nullptr;
        int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &msg);
        if (rc != SQLITE_OK)
        {
            if (err)
                *err = std::string("sqlite exec: ") + (msg ? msg : "?");
            if (msg)
                sqlite3_free(msg);
            return false;
        }
        return true;
    }

    bool AlertsStore::prepare(const char *sql, sqlite3_stmt **stmt,
                              std::string *err)
    {
        int rc = sqlite3_prepare_v2(db_, sql, -1, stmt, nullptr);
        if (rc != SQLITE_OK)
        {
            if (err)
                *err = std::string("sqlite prepare: ") + sqlite3_errmsg(db_);
            return false;
        }
        return true;
    }

    bool AlertsStore::open(const std::string &db_path, std::string *err)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (db_)
        {
            if (err)
                *err = "store already open";
            return false;
        }

        const std::string path = db_path.empty() ? ":memory:" : db_path;
        if (path != ":memory:")
        {
            std::error_code ec;
            std::filesystem::create_directories(
                std::filesystem::path(path).parent_path(), ec);
        }
        int rc = sqlite3_open_v2(
            path.c_str(), &db_,
            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
            nullptr);
        if (rc != SQLITE_OK)
        {
            if (err)
                *err = std::string("sqlite_open: ") +
                       (db_ ? sqlite3_errmsg(db_) : "no db");
            if (db_)
            {
                sqlite3_close(db_);
                db_ = nullptr;
            }
            return false;
        }
        // Reasonable durability defaults; WAL gives concurrent reader benefits
        // even though we only have one writer.
        (void)exec("PRAGMA journal_mode=WAL;", nullptr);
        (void)exec("PRAGMA synchronous=NORMAL;", nullptr);
        (void)exec("PRAGMA foreign_keys=ON;", nullptr);

        const char *schema =
            "CREATE TABLE IF NOT EXISTS watches ("
            "  watch_id         TEXT PRIMARY KEY,"
            "  session_id       TEXT NOT NULL,"
            "  notify_session_id TEXT NOT NULL DEFAULT '',"
            "  peer_device_hash TEXT NOT NULL,"
            "  symbol           TEXT NOT NULL,"
            "  kind             TEXT NOT NULL,"
            "  params_json      TEXT NOT NULL,"
            "  created_at_unix  INTEGER NOT NULL,"
            "  expires_at_unix  INTEGER NOT NULL,"
            "  last_check_unix  INTEGER NOT NULL DEFAULT 0,"
            "  last_fire_unix   INTEGER NOT NULL DEFAULT 0,"
            "  last_value_json  TEXT NOT NULL DEFAULT ''"
            ");"
            "CREATE INDEX IF NOT EXISTS idx_watches_session ON watches(session_id);"
            "CREATE INDEX IF NOT EXISTS idx_watches_expires ON watches(expires_at_unix);"
            "CREATE TABLE IF NOT EXISTS alerts ("
            "  alert_id         INTEGER PRIMARY KEY AUTOINCREMENT,"
            "  watch_id         TEXT NOT NULL,"
            "  session_id       TEXT NOT NULL,"
            "  fired_at_unix    INTEGER NOT NULL,"
            "  payload_json     TEXT NOT NULL,"
            "  delivered_at_unix INTEGER NOT NULL DEFAULT 0"
            ");"
            "CREATE INDEX IF NOT EXISTS idx_alerts_undelivered"
            "  ON alerts(session_id, delivered_at_unix);";
        if (!exec(schema, err))
            return false;
        // Migration for stores created before alert forwarding carried the
        // visible user-session route. Ignore duplicate-column failures.
        (void)exec("ALTER TABLE watches ADD COLUMN notify_session_id TEXT NOT NULL DEFAULT '';",
                   nullptr);
        return true;
    }

    void AlertsStore::close()
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (db_)
        {
            sqlite3_close(db_);
            db_ = nullptr;
        }
    }

    std::optional<std::string>
    AlertsStore::insert_watch(const Watch &w, std::string *err)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!db_)
        {
            if (err)
                *err = "store not open";
            return std::nullopt;
        }
        const std::string id = w.watch_id.empty() ? make_watch_id() : w.watch_id;
        sqlite3_stmt *st = nullptr;
        if (!prepare(
                "INSERT INTO watches "
                "(watch_id, session_id, notify_session_id, peer_device_hash, symbol, kind, "
                " params_json, created_at_unix, expires_at_unix, last_value_json)"
                " VALUES (?,?,?,?,?,?,?,?,?,?)",
                &st, err))
        {
            return std::nullopt;
        }
        sqlite3_bind_text(st, 1, id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, w.session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 3, w.notify_session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 4, w.peer_device_hash.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 5, w.symbol.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 6, w.kind.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 7, w.params_json.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 8, w.created_at_unix);
        sqlite3_bind_int64(st, 9, w.expires_at_unix);
        sqlite3_bind_text(st, 10, w.last_value_json.c_str(), -1, SQLITE_TRANSIENT);
        int rc = sqlite3_step(st);
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE)
        {
            if (err)
                *err = std::string("sqlite step: ") + sqlite3_errmsg(db_);
            return std::nullopt;
        }
        return id;
    }

    bool AlertsStore::delete_watch(const std::string &watch_id,
                                   const std::string &session_id,
                                   std::string *err)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!db_)
        {
            if (err)
                *err = "store not open";
            return false;
        }
        sqlite3_stmt *st = nullptr;
        if (!prepare("DELETE FROM watches WHERE watch_id=? AND session_id=?",
                     &st, err))
        {
            return false;
        }
        sqlite3_bind_text(st, 1, watch_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(st, 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
        int rc = sqlite3_step(st);
        int changes = sqlite3_changes(db_);
        sqlite3_finalize(st);
        if (rc != SQLITE_DONE)
        {
            if (err)
                *err = std::string("sqlite step: ") + sqlite3_errmsg(db_);
            return false;
        }
        return changes > 0;
    }

    namespace
    {
        // Audit H17: sqlite3_column_text() may return nullptr for any column —
        // even one declared NOT NULL — on corruption / partial rows. Constructing
        // std::string from (const char*)nullptr is UB, so funnel every text read
        // through this helper. Empty-string on NULL is the correct fallback for
        // every Watch field: watch_id/session_id/symbol/kind/peer_device_hash are
        // required keys (an empty value will simply round-trip as "not matched"
        // upstream); notify_session_id and last_value_json are already optional.
        const char *col_text(sqlite3_stmt *st, int idx)
        {
            const auto *p = sqlite3_column_text(st, idx);
            return p ? reinterpret_cast<const char *>(p) : "";
        }

        Watch read_watch_row(sqlite3_stmt *st)
        {
            Watch w;
            w.watch_id = col_text(st, 0);
            w.session_id = col_text(st, 1);
            w.notify_session_id = col_text(st, 2);
            w.peer_device_hash = col_text(st, 3);
            w.symbol = col_text(st, 4);
            w.kind = col_text(st, 5);
            w.params_json = col_text(st, 6);
            w.created_at_unix = sqlite3_column_int64(st, 7);
            w.expires_at_unix = sqlite3_column_int64(st, 8);
            w.last_check_unix = sqlite3_column_int64(st, 9);
            w.last_fire_unix = sqlite3_column_int64(st, 10);
            w.last_value_json = col_text(st, 11);
            return w;
        }
        constexpr const char *kWatchSelectCols =
            "watch_id, session_id, notify_session_id, peer_device_hash, symbol, kind, params_json,"
            " created_at_unix, expires_at_unix, last_check_unix, last_fire_unix,"
            " last_value_json";
    } // namespace

    std::vector<Watch>
    AlertsStore::list_watches_for_session(const std::string &session_id) const
    {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<Watch> out;
        if (!db_)
            return out;
        sqlite3_stmt *st = nullptr;
        std::string sql = std::string("SELECT ") + kWatchSelectCols +
                          " FROM watches WHERE session_id=? "
                          "ORDER BY created_at_unix DESC";
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
        {
            return out;
        }
        sqlite3_bind_text(st, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(st) == SQLITE_ROW)
            out.push_back(read_watch_row(st));
        sqlite3_finalize(st);
        return out;
    }

    std::vector<Watch> AlertsStore::list_all_active() const
    {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<Watch> out;
        if (!db_)
            return out;
        sqlite3_stmt *st = nullptr;
        std::string sql = std::string("SELECT ") + kWatchSelectCols +
                          " FROM watches WHERE expires_at_unix > ? ORDER BY watch_id";
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
        {
            return out;
        }
        sqlite3_bind_int64(st, 1, now_unix());
        while (sqlite3_step(st) == SQLITE_ROW)
            out.push_back(read_watch_row(st));
        sqlite3_finalize(st);
        return out;
    }

    std::size_t
    AlertsStore::count_active_for_session(const std::string &session_id) const
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!db_)
            return 0;
        sqlite3_stmt *st = nullptr;
        const char *sql = "SELECT COUNT(*) FROM watches "
                          "WHERE session_id=? AND expires_at_unix > ?";
        if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK)
            return 0;
        sqlite3_bind_text(st, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(st, 2, now_unix());
        std::size_t n = 0;
        if (sqlite3_step(st) == SQLITE_ROW)
        {
            n = static_cast<std::size_t>(sqlite3_column_int64(st, 0));
        }
        sqlite3_finalize(st);
        return n;
    }

    bool AlertsStore::record_check(const std::string &watch_id,
                                   std::int64_t now_u,
                                   const std::string *last_value_json)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!db_)
            return false;
        sqlite3_stmt *st = nullptr;
        const char *sql = last_value_json
                              ? "UPDATE watches SET last_check_unix=?, last_value_json=? WHERE watch_id=?"
                              : "UPDATE watches SET last_check_unix=? WHERE watch_id=?";
        if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK)
            return false;
        sqlite3_bind_int64(st, 1, now_u);
        if (last_value_json)
        {
            sqlite3_bind_text(st, 2, last_value_json->c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, watch_id.c_str(), -1, SQLITE_TRANSIENT);
        }
        else
        {
            sqlite3_bind_text(st, 2, watch_id.c_str(), -1, SQLITE_TRANSIENT);
        }
        bool ok = sqlite3_step(st) == SQLITE_DONE;
        sqlite3_finalize(st);
        return ok;
    }

    std::optional<std::int64_t>
    AlertsStore::insert_alert(const std::string &watch_id,
                              const std::string &session_id,
                              std::int64_t fired_at_u,
                              const std::string &payload_json,
                              std::string *err)
    {
        std::int64_t row = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (!db_)
            {
                if (err)
                    *err = "store not open";
                return std::nullopt;
            }
            sqlite3_stmt *st = nullptr;
            if (!prepare(
                    "INSERT INTO alerts (watch_id, session_id, fired_at_unix, payload_json)"
                    " VALUES (?,?,?,?)",
                    &st, err))
            {
                return std::nullopt;
            }
            sqlite3_bind_text(st, 1, watch_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(st, 3, fired_at_u);
            sqlite3_bind_text(st, 4, payload_json.c_str(), -1, SQLITE_TRANSIENT);
            int rc = sqlite3_step(st);
            sqlite3_finalize(st);
            if (rc != SQLITE_DONE)
            {
                if (err)
                    *err = std::string("sqlite step: ") + sqlite3_errmsg(db_);
                return std::nullopt;
            }
            row = sqlite3_last_insert_rowid(db_);
            // Bump the watch's last_fire_unix while we still hold the lock.
            sqlite3_stmt *up = nullptr;
            if (sqlite3_prepare_v2(
                    db_,
                    "UPDATE watches SET last_fire_unix=? WHERE watch_id=?", -1,
                    &up, nullptr) == SQLITE_OK)
            {
                sqlite3_bind_int64(up, 1, fired_at_u);
                sqlite3_bind_text(up, 2, watch_id.c_str(), -1, SQLITE_TRANSIENT);
                (void)sqlite3_step(up);
                sqlite3_finalize(up);
            }
        }
        // Notify long-poll waiters AFTER releasing mu_ so a woken waiter that
        // immediately calls has_undelivered() doesn't deadlock on mu_.
        {
            std::lock_guard<std::mutex> lk(cv_mu_);
        }
        cv_.notify_all();
        return row;
    }

    bool AlertsStore::has_undelivered(const std::string &session_id) const
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!db_)
            return false;
        sqlite3_stmt *st = nullptr;
        const char *sql = "SELECT 1 FROM alerts WHERE session_id=? "
                          "AND delivered_at_unix=0 LIMIT 1";
        if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK)
            return false;
        sqlite3_bind_text(st, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        const bool yes = sqlite3_step(st) == SQLITE_ROW;
        sqlite3_finalize(st);
        return yes;
    }

    bool AlertsStore::wait_for_undelivered(
        const std::string &session_id,
        std::chrono::steady_clock::time_point deadline,
        const std::shared_ptr<std::atomic<bool>> &cancel)
    {
        // Standard condition-variable pattern: hold cv_mu_ across BOTH the
        // predicate check and the wait. Previously this routine checked
        // has_undelivered() before acquiring cv_mu_, which permitted a classic
        // lost-wakeup race:
        //
        //   1. consumer calls has_undelivered() → returns false (no rows yet)
        //   2. producer's insert_alert() inserts, releases mu_, locks+unlocks
        //      cv_mu_, calls notify_all()  ← no waiter is parked yet, lost
        //   3. consumer locks cv_mu_ + cv_.wait_until() → blocks up to 1 s
        //
        // The 1-second internal poll bounded the latency, but the symptom was
        // wholly avoidable. By acquiring cv_mu_ first and re-checking the
        // predicate while holding it, the producer's notify either:
        //   * has already happened with the row visible to has_undelivered (so
        //     we return immediately), OR
        //   * is blocked on cv_mu_ until our wait_until() releases it, at which
        //     point notify_all() wakes us promptly.
        //
        // Lock order: cv_mu_ then mu_. The producer holds the two mutexes in
        // disjoint scopes (mu_ across the INSERT, cv_mu_ across the notify
        // ack), never both simultaneously, so this consumer order does not
        // create a deadlock.
        std::unique_lock<std::mutex> lk(cv_mu_);
        while (true)
        {
            if (cancel && cancel->load())
                return has_undelivered(session_id);
            if (has_undelivered(session_id))
                return true;
            const auto now = std::chrono::steady_clock::now();
            if (now >= deadline)
                return false;
            // The 1-second cap is retained as a defence against pathological
            // missed-cancel scenarios — cancel->load() is checked outside cv_,
            // so a slow trip needs the loop to come around. With the proper
            // mutex discipline in place, notify_all latency itself is bounded
            // only by scheduler wakeup, not the 1 s tick.
            const auto next = std::min(deadline, now + std::chrono::seconds(1));
            cv_.wait_until(lk, next);
        }
    }

    void AlertsStore::notify_all_waiters()
    {
        {
            std::lock_guard<std::mutex> lk(cv_mu_);
        }
        cv_.notify_all();
    }

    std::vector<PendingAlert>
    AlertsStore::drain_undelivered(const std::string &session_id,
                                   std::int64_t now_u)
    {
        std::lock_guard<std::mutex> lk(mu_);
        std::vector<PendingAlert> out;
        if (!db_)
            return out;
        sqlite3_stmt *st = nullptr;
        const char *sql = "SELECT alert_id, watch_id, session_id, fired_at_unix, payload_json"
                          " FROM alerts WHERE session_id=? AND delivered_at_unix=0"
                          " ORDER BY fired_at_unix";
        if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK)
            return out;
        sqlite3_bind_text(st, 1, session_id.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(st) == SQLITE_ROW)
        {
            PendingAlert p;
            p.alert_id = sqlite3_column_int64(st, 0);
            p.watch_id = col_text(st, 1);
            p.session_id = col_text(st, 2);
            p.fired_at_unix = sqlite3_column_int64(st, 3);
            p.payload_json = col_text(st, 4);
            out.push_back(std::move(p));
        }
        sqlite3_finalize(st);

        if (!out.empty())
        {
            sqlite3_stmt *up = nullptr;
            if (sqlite3_prepare_v2(
                    db_,
                    "UPDATE alerts SET delivered_at_unix=? "
                    "WHERE session_id=? AND delivered_at_unix=0",
                    -1, &up, nullptr) == SQLITE_OK)
            {
                sqlite3_bind_int64(up, 1, now_u);
                sqlite3_bind_text(up, 2, session_id.c_str(), -1, SQLITE_TRANSIENT);
                (void)sqlite3_step(up);
                sqlite3_finalize(up);
            }
        }
        return out;
    }

    std::size_t AlertsStore::purge_expired(std::int64_t now_u)
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (!db_)
            return 0;
        sqlite3_stmt *st = nullptr;
        if (sqlite3_prepare_v2(
                db_,
                "DELETE FROM alerts WHERE watch_id IN "
                "  (SELECT watch_id FROM watches WHERE expires_at_unix < ?)",
                -1, &st, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, now_u);
            (void)sqlite3_step(st);
            sqlite3_finalize(st);
        }
        if (sqlite3_prepare_v2(
                db_, "DELETE FROM watches WHERE expires_at_unix < ?", -1,
                &st, nullptr) != SQLITE_OK)
        {
            return 0;
        }
        sqlite3_bind_int64(st, 1, now_u);
        int rc = sqlite3_step(st);
        std::size_t n = static_cast<std::size_t>(sqlite3_changes(db_));
        sqlite3_finalize(st);
        return (rc == SQLITE_DONE) ? n : 0;
    }

    // ===========================================================================
    // Handlers
    // ===========================================================================

    WatchRegisterHandler::WatchRegisterHandler(std::shared_ptr<AlertsStore> store,
                                               AlertsConfig cfg)
        : store_(std::move(store)), cfg_(std::move(cfg)) {}

    CapabilityResult
    WatchRegisterHandler::handle(const Envelope &env, const CallContext &ctx)
    {
        json body = json::parse(payload_to_string(env.payload),
                                nullptr, /*allow_exceptions=*/false);
        if (body.is_discarded() || !body.is_object())
        {
            return error_result("payload is not a JSON object", "bad_request");
        }
        std::string symbol;
        int expires_in_hours = 720;
        if (body.contains("symbol") && body["symbol"].is_string())
        {
            symbol = body["symbol"].get<std::string>();
        }
        if (body.contains("expires_in_hours") && body["expires_in_hours"].is_number_integer())
        {
            expires_in_hours = body["expires_in_hours"].get<int>();
        }
        if (symbol.empty())
        {
            return error_result("'symbol' is required", "bad_request");
        }
        if (expires_in_hours < 1 || expires_in_hours > 720)
        {
            return error_result("'expires_in_hours' must be in [1, 720]", "bad_request");
        }
        if (!body.contains("condition") || !body["condition"].is_object())
        {
            return error_result("'condition' object is required", "bad_request");
        }
        const auto &cond = body["condition"];
        // Universal contract: a condition needs only a non-empty `kind`
        // string. The receptacle does not inspect params — that's the
        // evaluator MCP server's responsibility. An unsupported kind will
        // surface at first evaluation tick as a per-watch error rather
        // than at registration time.
        std::string kind;
        if (cond.contains("kind") && cond["kind"].is_string())
        {
            kind = cond["kind"].get<std::string>();
        }
        if (kind.empty())
        {
            return error_result("'condition.kind' is required (non-empty string)",
                                "bad_request");
        }
        // confirm_token is REQUIRED in the payload and MUST
        // match the envelope's reply_to (which the PolicyEngine already
        // consumed). This is defence-in-depth: the engine ensures the token is
        // valid and unused; the handler ensures the LLM didn't omit it (which
        // would be a prompt-engineering failure mode the schema is meant to
        // prevent).
        std::string confirm_token;
        if (body.contains("confirm_token") && body["confirm_token"].is_string())
        {
            confirm_token = body["confirm_token"].get<std::string>();
        }
        if (confirm_token.empty())
        {
            return error_result("'confirm_token' is required", "approval_required");
        }
        if (confirm_token != env.reply_to)
        {
            return error_result(
                "confirm_token does not match envelope.reply_to "
                "(LLM emitted token mismatch)",
                "approval_required");
        }
        // Forwarder-trust gate. Audit C3: default is now false
        // (cfg_.trust_all_forwarders=false). A peer-supplied notify_session_id
        // is honored only when the registering peer's device hash is in the
        // operator's trusted_forwarder_device_hashes allowlist. Without an
        // explicit allowlist entry, the watch pins notify_session_id to the
        // caller's own session — alerts arrive where the watch was registered.
        //
        // Why: with the old permissive default, any paired peer could request
        // alerts be delivered to any session ID it learned/guessed, carrying
        // attacker-influenced text into a push notification (see audit C3 +
        // H24). The Analyst↔Vault topology still works by listing
        // the Analyst bridge's device hash in the allowlist (or flipping
        // trust_all_forwarders=true if the operator opts back into permissive).
        //
        // Operators who run a multi-bridge deployment populate
        // trusted_forwarder_device_hashes with the bridge device hashes that
        // are explicitly allowed to redirect alerts.
        std::string notify_session_id = ctx.session_id;
        if (body.contains("notify_session_id") &&
            body["notify_session_id"].is_string() &&
            !body["notify_session_id"].get<std::string>().empty())
        {
            const std::string requested =
                body["notify_session_id"].get<std::string>();
            bool peer_trusted = cfg_.trust_all_forwarders;
            if (!peer_trusted && !ctx.peer_device_hash.empty())
            {
                for (const auto &h : cfg_.trusted_forwarder_device_hashes)
                {
                    if (h == ctx.peer_device_hash)
                    {
                        peer_trusted = true;
                        break;
                    }
                }
            }
            if (peer_trusted)
            {
                notify_session_id = requested;
            }
            else if (requested != ctx.session_id)
            {
                std::cerr << "[receptacle/alerts] ignoring peer-supplied "
                             "notify_session_id (trust_all_forwarders=false "
                             "and peer not in trusted_forwarder_device_hashes): "
                             "peer_device_hash="
                          << (ctx.peer_device_hash.empty()
                                  ? std::string("<none>")
                                  : ctx.peer_device_hash.substr(0, 12) + "...")
                          << " requested_session="
                          << requested.substr(0, 8) << "...\n";
            }
        }
        // Per-session cap.
        if (store_->count_active_for_session(ctx.session_id) >=
            cfg_.max_active_per_session)
        {
            return error_result("active watch cap reached for this session",
                                "limit_exceeded");
        }

        Watch w;
        w.session_id = ctx.session_id;
        w.notify_session_id = notify_session_id;
        w.peer_device_hash = ctx.peer_device_hash;
        w.symbol = symbol;
        w.kind = kind;
        w.params_json = cond.dump();
        w.created_at_unix = now_unix();
        w.expires_at_unix = w.created_at_unix +
                            static_cast<std::int64_t>(expires_in_hours) * 3600;
        std::string err;
        auto id = store_->insert_watch(w, &err);
        if (!id)
            return error_result("insert_watch: " + err, "store_error");
        json out = {
            {"watch_id", *id},
            {"symbol", symbol},
            {"kind", kind},
            {"expires_at", iso_utc_from_unix(w.expires_at_unix)},
        };
        return json_result(out);
    }

    CapabilityResult
    WatchUnregisterHandler::handle(const Envelope &env, const CallContext &ctx)
    {
        json body = json::parse(payload_to_string(env.payload), nullptr, false);
        if (body.is_discarded() || !body.is_object() ||
            !body.contains("watch_id") || !body["watch_id"].is_string())
        {
            return error_result("payload must be {'watch_id':...}", "bad_request");
        }
        const std::string id = body["watch_id"].get<std::string>();
        std::string err;
        bool removed = store_->delete_watch(id, ctx.session_id, &err);
        if (!err.empty())
            return error_result("delete_watch: " + err, "store_error");
        json out = {{"watch_id", id}, {"removed", removed}};
        return json_result(out);
    }

    CapabilityResult
    WatchListHandler::handle(const Envelope & /*env*/, const CallContext &ctx)
    {
        json arr = json::array();
        for (const auto &w : store_->list_watches_for_session(ctx.session_id))
        {
            json params = json::parse(w.params_json, nullptr, false);
            arr.push_back({
                {"watch_id", w.watch_id},
                {"symbol", w.symbol},
                {"kind", w.kind},
                {"params", params.is_discarded() ? json::object()
                                                 : std::move(params)},
                {"created_at", iso_utc_from_unix(w.created_at_unix)},
                {"expires_at", iso_utc_from_unix(w.expires_at_unix)},
                {"last_check_at", w.last_check_unix ? iso_utc_from_unix(w.last_check_unix)
                                                    : ""},
                {"last_fire_at", w.last_fire_unix ? iso_utc_from_unix(w.last_fire_unix)
                                                  : ""},
            });
        }
        return json_result({{"watches", std::move(arr)}});
    }

    CapabilityResult
    AlertsDrainHandler::handle(const Envelope &env, const CallContext &ctx)
    {
        // Optional long-poll: payload may include {"wait_seconds": 1..60}.
        // Without it, behave as a single-shot drain.
        int wait_seconds = 0;
        {
            json body = json::parse(payload_to_string(env.payload), nullptr, false);
            if (!body.is_discarded() && body.is_object() &&
                body.contains("wait_seconds") &&
                body["wait_seconds"].is_number_integer())
            {
                wait_seconds = body["wait_seconds"].get<int>();
                // Cap at 60s to stay well under the daemon's 30s reply-ack
                // timeout × the worst-case dispatch overhead — and to keep
                // the per-session lane responsive to other tool calls.
                if (wait_seconds < 0)
                    wait_seconds = 0;
                if (wait_seconds > 60)
                    wait_seconds = 60;
            }
        }
        if (wait_seconds > 0)
        {
            const auto deadline = std::chrono::steady_clock::now() +
                                  std::chrono::seconds(wait_seconds);
            (void)store_->wait_for_undelivered(ctx.session_id, deadline, ctx.cancel);
        }

        auto pending = store_->drain_undelivered(ctx.session_id, now_unix());
        json arr = json::array();
        for (const auto &p : pending)
        {
            json payload = json::parse(p.payload_json, nullptr, false);
            arr.push_back({
                {"alert_id", p.alert_id},
                {"watch_id", p.watch_id},
                {"fired_at", iso_utc_from_unix(p.fired_at_unix)},
                {"payload", payload.is_discarded() ? json::object()
                                                   : std::move(payload)},
            });
        }
        return json_result({
            {"alerts", std::move(arr)},
            {"count", pending.size()},
            {"as_of", iso_utc_from_unix(now_unix())},
            {"waited_seconds", wait_seconds},
        });
    }

    // ===========================================================================
    // Evaluator
    // ===========================================================================

    AlertsEvaluator::AlertsEvaluator(std::shared_ptr<AlertsStore> store,
                                     std::shared_ptr<McpServerManager> mcp_mgr,
                                     AlertsConfig cfg,
                                     PushSender push)
        : store_(std::move(store)), mcp_mgr_(std::move(mcp_mgr)),
          cfg_(std::move(cfg)), push_(std::move(push)) {}

    AlertsEvaluator::~AlertsEvaluator() { stop(); }

    void AlertsEvaluator::start()
    {
        bool expected = false;
        if (!running_.compare_exchange_strong(expected, true))
            return;
        thread_ = std::thread([this]
                              { loop(); });
    }

    void AlertsEvaluator::stop()
    {
        running_.store(false);
        shutdown_cv_.notify_all();
        // Wake any long-poll Analyst calls blocked in store_->wait_for_undelivered
        // so they return promptly instead of holding the per-session lane open
        // until their deadline.
        if (store_)
            store_->notify_all_waiters();
        if (thread_.joinable())
            thread_.join();
    }

    void AlertsEvaluator::loop()
    {
        auto next_purge = std::chrono::steady_clock::now() + std::chrono::hours(1);
        while (running_.load())
        {
            try
            {
                (void)tick_once();
            }
            catch (const std::exception &e)
            {
                std::cerr << "[receptacle/alerts] tick: " << e.what() << "\n";
            }
            if (std::chrono::steady_clock::now() > next_purge)
            {
                store_->purge_expired(now_unix());
                next_purge = std::chrono::steady_clock::now() + std::chrono::hours(1);
            }
            std::unique_lock<std::mutex> lk(shutdown_mu_);
            shutdown_cv_.wait_for(lk, cfg_.eval_interval,
                                  [this]
                                  { return !running_.load(); });
        }
    }

    // Build the JSON-RPC request for one evaluator.evaluate_watches call.
    // Watches are serialised in their full opaque shape so the evaluator
    // owns interpretation entirely.
    namespace
    {

        json watch_to_json(const Watch &w)
        {
            json params = json::parse(w.params_json, nullptr, false);
            if (params.is_discarded())
                params = json::object();
            json last_value = json::object();
            if (!w.last_value_json.empty())
            {
                auto lv = json::parse(w.last_value_json, nullptr, false);
                if (!lv.is_discarded())
                    last_value = lv;
            }
            return json{
                {"watch_id", w.watch_id},
                {"session_id", w.session_id},
                {"notify_session_id", w.notify_session_id},
                {"peer_device_hash", w.peer_device_hash},
                {"symbol", w.symbol},
                {"kind", w.kind},
                {"params", params},
                {"last_value", last_value},
                {"created_at_unix", w.created_at_unix},
                {"last_check_unix", w.last_check_unix},
                {"last_fire_unix", w.last_fire_unix},
            };
        }

    } // namespace

    std::size_t AlertsEvaluator::tick_once()
    {
        auto watches = store_->list_all_active();
        if (watches.empty())
            return 0;
        if (!mcp_mgr_ || cfg_.evaluator_server.empty())
        {
            // Watches accumulate state but the evaluator MCP isn't wired up.
            // Surface once per process; subsequent ticks stay quiet.
            static std::once_flag warned;
            std::call_once(warned, [&]
                           { std::cerr << "[receptacle/alerts] evaluator_server is unset; "
                                          "watches will never fire.\n"; });
            return 0;
        }
        auto client = mcp_mgr_->server(cfg_.evaluator_server);
        if (!client)
        {
            static std::once_flag warned;
            std::call_once(warned, [&]
                           { std::cerr << "[receptacle/alerts] evaluator_server '"
                                       << cfg_.evaluator_server << "' is not a configured "
                                                                   "mcp.call server.\n"; });
            return 0;
        }
        std::string serr;
        if (!client->start(&serr))
        {
            std::cerr << "[receptacle/alerts] evaluator unavailable: "
                      << serr << "\n";
            return 0;
        }

        const std::int64_t now_u = now_unix();

        // Pack every active watch into one batched request. The evaluator
        // can fan out internally however it likes (per-symbol caching,
        // shared news fetch, etc.) — that's its concern, not ours.
        json req_watches = json::array();
        for (const auto &w : watches)
            req_watches.push_back(watch_to_json(w));

        json req = {
            {"jsonrpc", "2.0"},
            {"id", "alerts-eval"},
            {"method", "tools/call"},
            {"params", {
                           {"name", cfg_.evaluator_tool},
                           {"arguments", {
                                             {"watches", req_watches},
                                             {"now_unix", now_u},
                                             {"eval_interval_secs", cfg_.eval_interval.count()},
                                             {"eval_interval_bars", cfg_.eval_interval_bars},
                                             {"eval_lookback_hours", cfg_.eval_lookback_hours},
                                         }},
                       }},
        };

        auto cancel = std::make_shared<std::atomic<bool>>(false);
        // nowait=true: a user-driven mcp.call (e.g. a 10-minute chat completion)
        // must not delay the alerts evaluator. If the server is busy with such a
        // call, skip this eval tick — we'll catch up on the next interval. See
        // audit C4 (lock-under-IO group).
        //
        // Timeout floor: 60 s. The Python sources inside watch_eval_mcp now do
        // ONE synchronous HTTP attempt per fetch — on 429 they spawn a
        // background asyncio retry task and return stale-or-fast-error to the
        // C++ side. The evaluate_watches RPC therefore returns within a single
        // network RTT regardless of upstream cool-down length, so the C++
        // `call_mu_` on watch_eval_mcp releases quickly and unrelated MCP
        // callers (and the analyst's tool loop on OTHER servers) aren't held
        // up by an upstream rate-limit storm. 60 s is enough headroom for the
        // FastMCP framing + sequential per-symbol single-attempt fan-out.
        auto resp = client->call_raw(
            req.dump(),
            std::max(std::chrono::milliseconds(cfg_.eval_interval),
                     std::chrono::milliseconds(60000)),
            cancel,
            mcp_mgr_->max_result_bytes(),
            /*nowait=*/true);
        if (resp.status == McpStatus::Busy)
        {
            // Quiet skip — the next eval tick will retry.
            return 0;
        }
        if (!resp.ok())
        {
            std::cerr << "[receptacle/alerts] evaluator call: "
                      << mcp_status_label(resp.status)
                      << (resp.error_message.empty()
                              ? ""
                              : " (" + resp.error_message + ")")
                      << "\n";
            return 0;
        }

        json parsed = json::parse(resp.raw_json, nullptr, false);
        if (parsed.is_discarded() || !parsed.contains("result"))
        {
            std::cerr << "[receptacle/alerts] evaluator response missing 'result'\n";
            return 0;
        }
        // FastMCP wraps the tool's dict in result.content[*].text. We accept
        // both that shape and a direct result.results array, so a hand-rolled
        // evaluator can skip the FastMCP framing.
        json results = json::array();
        const auto &result = parsed["result"];
        if (result.contains("content") && result["content"].is_array())
        {
            std::string text;
            for (const auto &c : result["content"])
            {
                if (c.is_object() && c.value("type", "") == "text" &&
                    c.contains("text"))
                {
                    text += c["text"].get<std::string>();
                }
            }
            json body = json::parse(text, nullptr, false);
            if (!body.is_discarded() && body.contains("results") &&
                body["results"].is_array())
            {
                results = body["results"];
            }
        }
        else if (result.contains("results") && result["results"].is_array())
        {
            results = result["results"];
        }
        if (results.empty())
            return 0;

        // Index watches by id so we use the store's canonical session_id
        // rather than trusting whatever the evaluator echoes back.
        std::unordered_map<std::string, const Watch *> by_id;
        for (const auto &w : watches)
            by_id.emplace(w.watch_id, &w);

        std::size_t fired = 0;
        for (const auto &r : results)
        {
            if (!r.is_object())
                continue;
            const std::string wid = r.value("watch_id", std::string{});
            auto it = by_id.find(wid);
            if (it == by_id.end())
                continue;
            const Watch &w = *it->second;

            // Per-watch errors are logged but don't block other watches.
            if (r.contains("error") && r["error"].is_string())
            {
                std::cerr << "[receptacle/alerts] evaluator(" << w.watch_id
                          << "): " << r["error"].get<std::string>() << "\n";
            }

            // Always persist the next state blob, even on no-fire — stateful
            // conditions (price_delta anchor, news dedup pin, …) need it.
            if (r.contains("next_last_value") && !r["next_last_value"].is_null())
            {
                const std::string lvs = r["next_last_value"].dump();
                (void)store_->record_check(w.watch_id, now_u, &lvs);
            }
            else
            {
                (void)store_->record_check(w.watch_id, now_u, nullptr);
            }

            const bool did_fire = r.value("fired", false);
            if (!did_fire || !r.contains("payload"))
                continue;
            // Keep insert/push keyed on the registering session_id (Vault↔Analyst):
            // that is what custom.alerts drain and the Analyst Deliver path use.
            // notify_session_id is a *phone* session on the Analyst daemon and
            // must ride inside the payload so the Analyst can forward there —
            // never as the Vault-side delivery key.
            std::string payload_str;
            {
                json payload_obj = r["payload"].is_string()
                                       ? json::parse(r["payload"].get<std::string>(), nullptr, false)
                                       : r["payload"];
                if (!payload_obj.is_discarded() && payload_obj.is_object())
                {
                    // Ensure Analyst forwarding always sees notify_session_id,
                    // even when the evaluator omitted or emptied it.
                    //
                    // The evaluator emits a y-agent/1 envelope whose `payload` is
                    // BASE64 of the body (the JSON form's rule — an object there
                    // decodes to an empty body). Decode, inject, re-encode. The
                    // object form is still accepted so an un-upgraded handler
                    // keeps working.
                    if (!w.notify_session_id.empty())
                    {
                        auto needs_route = [&](const json &body)
                        {
                            return !body.contains("notify_session_id") ||
                                   !body["notify_session_id"].is_string() ||
                                   body["notify_session_id"].get<std::string>().empty();
                        };
                        if (payload_obj.contains("payload") &&
                            payload_obj["payload"].is_string())
                        {
                            json body;
                            if (auto raw = base64_decode(
                                    payload_obj["payload"].get<std::string>()))
                            {
                                body = json::parse(raw->begin(), raw->end(), nullptr,
                                                   /*allow_exceptions=*/false);
                            }
                            if (body.is_object() && needs_route(body))
                            {
                                body["notify_session_id"] = w.notify_session_id;
                                const std::string re = body.dump();
                                payload_obj["payload"] = base64_encode(
                                    reinterpret_cast<const std::uint8_t *>(re.data()),
                                    re.size());
                            }
                        }
                        else if (payload_obj.contains("payload") &&
                                 payload_obj["payload"].is_object())
                        {
                            auto &inner = payload_obj["payload"];
                            if (needs_route(inner))
                            {
                                inner["notify_session_id"] = w.notify_session_id;
                            }
                        }
                        else if (needs_route(payload_obj))
                        {
                            payload_obj["notify_session_id"] = w.notify_session_id;
                        }
                    }
                    payload_str = payload_obj.dump();
                }
                else
                {
                    payload_str = r["payload"].is_string()
                                      ? r["payload"].get<std::string>()
                                      : r["payload"].dump();
                }
            }

            std::string err;
            auto rowid = store_->insert_alert(w.watch_id, w.session_id,
                                              now_u, payload_str, &err);
            if (!rowid)
            {
                std::cerr << "[receptacle/alerts] insert_alert: " << err << "\n";
                continue;
            }
            ++fired;
            // Dashboard marker: surfaces a fired alert on the live dashboard
            // without it having to poll alerts.db.
            std::cerr << "[receptacle] EVT alert_fired watch=" << w.watch_id
                      << " symbol=" << (w.symbol.empty() ? std::string("-") : w.symbol)
                      << " session=" << w.session_id.substr(0, 8)
                      << " notify="
                      << (w.notify_session_id.empty()
                              ? std::string("-")
                              : w.notify_session_id.substr(0, 8))
                      << "\n";
            if (push_)
            {
                std::vector<std::uint8_t> bytes(payload_str.begin(),
                                                payload_str.end());
                (void)push_(w.session_id, bytes);
            }
        }
        return fired;
    }

    // ===========================================================================
    // Bundle factory
    // ===========================================================================

    std::optional<AlertsBundle>
    build_alerts_bundle(const AlertsConfig &cfg,
                        std::shared_ptr<McpServerManager> mcp_mgr,
                        PushSender push,
                        std::string *err)
    {
        AlertsBundle b;
        b.store = std::make_shared<AlertsStore>();
        const std::string path = cfg.db_path.empty() ? default_db_path() : cfg.db_path;
        if (!b.store->open(path, err))
            return std::nullopt;
        b.watch_register = std::make_shared<WatchRegisterHandler>(b.store, cfg);
        b.watch_unregister = std::make_shared<WatchUnregisterHandler>(b.store);
        b.watch_list = std::make_shared<WatchListHandler>(b.store);
        b.alerts_drain = std::make_shared<AlertsDrainHandler>(b.store);
        b.evaluator = std::make_unique<AlertsEvaluator>(
            b.store, std::move(mcp_mgr), cfg, std::move(push));
        return b;
    }
} // namespace y_agent_receptacle
