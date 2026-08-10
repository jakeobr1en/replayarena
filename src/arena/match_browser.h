#pragma once

#include "arena/browser_pages.h"
#include "arena/game_events.h"
#include "arena/leaderboard.h"
#include "arena/match_replay.h"
#include "gateway/ctype_warmup.h"

#include <cstddef>
#include <httplib.h>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace replayarena::arena {

// The match browser server (issue #37, SPEC 5.2): a read-only window
// onto a directory of recorded matches. Single-process, no auth, no
// state - every page is assembled from data built once in the
// constructor, so handlers share only const data and need no locks.
//
// Verification happens up front: every trace is verified via
// replay_match before the first request is served, and the spectate
// rule holds on the web exactly as in the CLI - a trace that does not
// verify is listed with its verdict but never rendered as a
// transcript (404 on direct access).
//
// The HTTP layer sits outside the deterministic core, like the metrics
// endpoint: serving pages can never touch a scheduling decision or an
// RNG stream, and blocking I/O on a dedicated listener thread is fine.
class MatchBrowser {
 public:
  // traces: (file name, trace bytes), the same shape build_leaderboard
  // takes; the caller owns file I/O. Verification cost is paid here,
  // once, at startup.
  explicit MatchBrowser(const std::vector<std::pair<std::string, std::string>>& traces) {
    // Server-pool threads regex-parse their first request lines
    // concurrently; see ctype_warmup.h (the issue #24 race).
    warm_ctype_caches();

    for (const auto& [name, bytes] : traces) {
      MatchReplayResult result = replay_match(bytes);
      BrowserMatch summary;
      summary.trace_name = name;
      summary.verified = result.verdict == MatchReplayVerdict::kClean;
      if (summary.verified) {
        summary.verdict = "verified";
        summary.winner = result.winner == Team::kVillage ? "village" : "werewolves";
        summary.rounds = result.rounds;
        summary.transcript_hash = result.transcript_hash;
        summary.seat_models = result.meta->seat_models;
        verified_.emplace(name, VerifiedMatch{summary, std::move(result.transcript)});
      } else {
        summary.verdict = result.verdict == MatchReplayVerdict::kCorrupt ? "corrupt" : "divergence";
        summary.detail = result.detail;
      }
      summaries_.push_back(std::move(summary));
    }
    // Second verification pass inside build_leaderboard: startup-only
    // and O(traces); shared verification plumbing is not worth the
    // coupling until a directory is large enough to care.
    board_ = build_leaderboard(traces);

    server_.Get("/", [this](const httplib::Request&, httplib::Response& response) {
      response.set_content(render_leaderboard_page(board_), "text/html; charset=utf-8");
    });
    server_.Get("/matches", [this](const httplib::Request&, httplib::Response& response) {
      response.set_content(render_matches_page(summaries_), "text/html; charset=utf-8");
    });
    server_.Get(
        "/match/(.+)", [this](const httplib::Request& request, httplib::Response& response) {
          const auto found = verified_.find(request.matches[1]);
          if (found == verified_.end()) {
            // Unknown name or a trace that did not verify: same 404, so the
            // response does not distinguish "absent" from "refused".
            response.status = 404;
            response.set_content("no verified match by that name\n", "text/plain; charset=utf-8");
            return;
          }
          const bool omniscient = request.get_param_value("view") == "omniscient";
          response.set_content(
              render_match_page(found->second.summary, found->second.transcript, omniscient),
              "text/html; charset=utf-8");
        });
  }

  MatchBrowser(const MatchBrowser&) = delete;
  MatchBrowser& operator=(const MatchBrowser&) = delete;
  ~MatchBrowser() { stop(); }

  [[nodiscard]] std::size_t verified_count() const { return verified_.size(); }

  // Binds to an OS-assigned free port on host and serves until stop().
  // Returns the bound port, or 0 on failure. Not restartable after stop().
  [[nodiscard]] int start(const std::string& host) {
    const int port = server_.bind_to_any_port(host);
    if (port <= 0) {
      return 0;
    }
    serve();
    return port;
  }

  // Fixed-port variant. Returns false if the port cannot be bound.
  [[nodiscard]] bool start(const std::string& host, int port) {
    if (!server_.bind_to_port(host, port)) {
      return false;
    }
    serve();
    return true;
  }

  // CLI mode: binds a fixed port and serves on the CALLING thread until
  // the process ends. No listener thread exists, so there is no join to
  // race with; tests use start()/stop() instead.
  [[nodiscard]] bool serve_forever(const std::string& host, int port) {
    if (!server_.bind_to_port(host, port)) {
      return false;
    }
    return server_.listen_after_bind();
  }

  // Stops serving and joins the listener thread. Idempotent.
  void stop() {
    if (thread_.joinable()) {
      server_.stop();
      thread_.join();
    }
  }

 private:
  struct VerifiedMatch {
    BrowserMatch summary;
    std::vector<GameEvent> transcript;
  };

  void serve() {
    thread_ = std::thread([this] { server_.listen_after_bind(); });
    server_.wait_until_ready();
  }

  std::vector<BrowserMatch> summaries_;
  std::map<std::string, VerifiedMatch> verified_;
  Leaderboard board_;
  httplib::Server server_;
  std::thread thread_;
};

} // namespace replayarena::arena
