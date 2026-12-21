// Y-agent SDK
// Copyright (c) 2026 Y Communications Corp. All rights reserved.
//
// Part of the Y-Agent SDK. You may use, modify and redistribute this file,
// in source or binary form, only for use with the Y Network, provided this
// notice is retained. The current license can be obtained at:
//     https://y-communications.com/licenses/Y-Agent-License-1.0.html
//
// SPDX-License-Identifier: Y-Agent-License-1.0

// Step 11 — SearxngProvider parse + URL build tests.
//
// We intentionally do NOT stand up a real SearXNG fixture server here.
// These tests check the provider interface and helpers without network I/O.
#include <catch2/catch_test_macros.hpp>

#include "y_llm_bridge/web_search.h"

using y_llm_bridge::SearchStatus;
using y_llm_bridge::SearxngProvider;

TEST_CASE("searxng: provider name is available through the provider interface",
          "[web_search][provider]")
{
  SearxngProvider provider({});
  const y_llm_bridge::WebSearchProvider &backend = provider;
  REQUIRE(backend.provider_name() == "searxng");
}

TEST_CASE("searxng: build_search_url percent-encodes the query",
          "[web_search][url]")
{
  const auto u = SearxngProvider::build_search_url(
      "http://localhost:8888", "current iPhone price", 5);
  REQUIRE(u.find("/search?format=json&safesearch=1&q=") != std::string::npos);
  REQUIRE(u.find("current%20iPhone%20price") != std::string::npos);
}

TEST_CASE("searxng: build_search_url tolerates trailing slashes on base_url",
          "[web_search][url]")
{
  const auto u = SearxngProvider::build_search_url(
      "http://localhost:8888///", "foo", 3);
  // No double slash before /search.
  REQUIRE(u.find("/search?") != std::string::npos);
  REQUIRE(u.find("///search?") == std::string::npos);
}

TEST_CASE("searxng: parse_response extracts title/url/content",
          "[web_search][parse]")
{
  const std::string body = R"({
      "query": "test",
      "results": [
        {"title": "First hit",  "url": "https://a.example/1",
         "content": "snippet 1"},
        {"title": "Second hit", "url": "https://a.example/2",
         "content": "snippet 2"}
      ]
    })";
  const auto r = SearxngProvider::parse_response(body, 5);
  REQUIRE(r.status == SearchStatus::Ok);
  REQUIRE(r.hits.size() == 2);
  REQUIRE(r.hits[0].title == "First hit");
  REQUIRE(r.hits[0].url == "https://a.example/1");
  REQUIRE(r.hits[0].content == "snippet 1");
  REQUIRE(r.hits[1].url == "https://a.example/2");
}

TEST_CASE("searxng: parse_response respects max_results cap",
          "[web_search][parse]")
{
  const std::string body = R"({
      "results": [
        {"title": "1", "url": "https://x/1", "content": "a"},
        {"title": "2", "url": "https://x/2", "content": "b"},
        {"title": "3", "url": "https://x/3", "content": "c"},
        {"title": "4", "url": "https://x/4", "content": "d"}
      ]
    })";
  const auto r = SearxngProvider::parse_response(body, 2);
  REQUIRE(r.status == SearchStatus::Ok);
  REQUIRE(r.hits.size() == 2);
  REQUIRE(r.hits[1].url == "https://x/2");
}

TEST_CASE("searxng: parse_response drops hits with no title and no url",
          "[web_search][parse]")
{
  const std::string body = R"({
      "results": [
        {"title": "", "url": "", "content": "useless"},
        {"title": "Real", "url": "https://x/y", "content": "ok"}
      ]
    })";
  const auto r = SearxngProvider::parse_response(body, 5);
  REQUIRE(r.status == SearchStatus::Ok);
  REQUIRE(r.hits.size() == 1);
  REQUIRE(r.hits[0].title == "Real");
}

TEST_CASE("searxng: parse_response -> MalformedResponse on bad JSON",
          "[web_search][parse][error]")
{
  auto r = SearxngProvider::parse_response("not json{}", 5);
  REQUIRE(r.status == SearchStatus::MalformedResponse);
  REQUIRE(!r.error_message.empty());
}

TEST_CASE("searxng: parse_response -> MalformedResponse when results missing",
          "[web_search][parse][error]")
{
  auto r = SearxngProvider::parse_response(R"({"query": "x"})", 5);
  REQUIRE(r.status == SearchStatus::MalformedResponse);
  REQUIRE(r.error_message.find("results") != std::string::npos);
}

TEST_CASE("searxng: search() with empty base_url -> NotConfigured",
          "[web_search][provider]")
{
  SearxngProvider::Config cfg;
  cfg.base_url = "";
  SearxngProvider provider(std::move(cfg));
  const auto r = provider.search("anything", 5);
  REQUIRE(r.status == SearchStatus::NotConfigured);
}

TEST_CASE("searxng: search() with empty query -> Internal",
          "[web_search][provider]")
{
  SearxngProvider::Config cfg;
  cfg.base_url = "http://localhost:8888";
  SearxngProvider provider(std::move(cfg));
  const auto r = provider.search("", 5);
  REQUIRE(r.status == SearchStatus::Internal);
  REQUIRE(r.error_message.find("empty") != std::string::npos);
}
