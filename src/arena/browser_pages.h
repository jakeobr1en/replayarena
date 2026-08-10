#pragma once

#include "arena/leaderboard.h"
#include "arena/match_replay.h"
#include "arena/spectator.h"

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace replayarena::arena {

// Match browser page rendering (issue #37, SPEC 5.2): pure functions
// from verified data to HTML strings. The server (next PR) only routes
// and serves what these produce, so page content is unit-tested without
// a socket, exactly like the spectator's text rendering.
//
// Two rules carried over from the rest of the arena:
// - Escaping is load-bearing: statement text is adversarial model
//   output rendered into HTML, so everything interpolated into a page
//   goes through html_escape - names, reasons, hashes, transcripts,
//   all of it. The injection-shaped statements from the agent-parser
//   test plan are reused as test fixtures.
// - The transcript shown is the CLI spectator's rendering, escaped and
//   wrapped: one renderer, two frontends, and CLI/web agreement is a
//   testable property (SPEC 5.2), not a maintenance promise.

// The five characters RFC-safe HTML interpolation needs; everything
// else, including raw UTF-8, passes through verbatim.
inline std::string html_escape(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    switch (c) {
    case '&':
      out += "&amp;";
      break;
    case '<':
      out += "&lt;";
      break;
    case '>':
      out += "&gt;";
      break;
    case '"':
      out += "&quot;";
      break;
    case '\'':
      out += "&#39;";
      break;
    default:
      out += c;
    }
  }
  return out;
}

// What the server knows about one trace file after verifying it at
// startup. verdict holds a short human word ("verified", "divergence",
// "corrupt"); detail carries the reason for non-verified traces.
struct BrowserMatch {
  std::string trace_name;
  bool verified = false;
  std::string verdict;
  std::string detail;
  std::string winner; // "village" | "werewolves", empty when unverified
  std::size_t rounds = 0;
  std::string transcript_hash;
  std::vector<std::string> seat_models;
};

namespace browser_detail {

constexpr inline std::string_view kStyle =
    "body{font-family:monospace;max-width:72em;margin:2em auto;padding:0 1em;"
    "background:#111;color:#ddd}a{color:#8cf}h1,h2{color:#fff}"
    "table{border-collapse:collapse}td,th{border:1px solid #444;"
    "padding:.3em .8em;text-align:left}pre{background:#1a1a1a;padding:1em;"
    "overflow-x:auto}.bad{color:#f88}.ok{color:#8f8}";

inline std::string page(std::string_view title, std::string_view body) {
  std::string out = "<!DOCTYPE html>\n<html><head><meta charset=\"utf-8\"><title>";
  out += html_escape(title);
  out += "</title><style>";
  out += kStyle;
  out += "</style></head><body><h1>";
  out += html_escape(title);
  out += "</h1>\n";
  out += body;
  out += "\n<p><a href=\"/\">leaderboard</a> | <a href=\"/matches\">matches</a></p>"
         "</body></html>\n";
  return out;
}

inline std::string models_cell(const std::vector<std::string>& models) {
  std::string out;
  for (std::size_t i = 0; i < models.size(); ++i) {
    out += (i == 0 ? "" : ", ") + html_escape(models[i]);
  }
  return out;
}

} // namespace browser_detail

// "/" - the leaderboard table over the same aggregation the CLI prints,
// raw counts and integer percentages (fraction_cell), each row linking
// to the match list.
inline std::string render_leaderboard_page(const Leaderboard& board) {
  using namespace browser_detail;
  using leaderboard_detail::fraction_cell;
  std::string body = "<p>" + std::to_string(board.matches_counted) +
                     " verified matches; only verified traces are counted.</p>\n"
                     "<table><tr><th>model</th><th>overall</th><th>werewolf</th>"
                     "<th>village</th></tr>\n";
  for (const LeaderboardEntry& entry : board.entries) {
    body += "<tr><td>" + html_escape(entry.model) + "</td><td>" +
            html_escape(fraction_cell(entry.tally.wins(), entry.tally.seats())) + "</td><td>" +
            html_escape(fraction_cell(entry.tally.wolf_wins, entry.tally.wolf_seats)) +
            "</td><td>" +
            html_escape(fraction_cell(entry.tally.village_wins, entry.tally.village_seats)) +
            "</td></tr>\n";
  }
  body += "</table>\n";
  if (!board.excluded.empty()) {
    body += "<h2>Excluded traces</h2>\n<ul>\n";
    for (const ExcludedTrace& excluded : board.excluded) {
      body += "<li class=\"bad\">" + html_escape(excluded.name) + ": " +
              html_escape(excluded.reason) + "</li>\n";
    }
    body += "</ul>\n";
  }
  return page("replayarena leaderboard", body);
}

// "/matches" - one row per trace with its verification status. An
// unverified trace is listed and flagged, never linked to a transcript.
inline std::string render_matches_page(const std::vector<BrowserMatch>& matches) {
  using namespace browser_detail;
  std::string body = "<table><tr><th>trace</th><th>status</th><th>winner</th>"
                     "<th>rounds</th><th>models</th><th>transcript sha256</th></tr>\n";
  for (const BrowserMatch& match : matches) {
    body += "<tr><td>";
    if (match.verified) {
      body += "<a href=\"/match/" + html_escape(match.trace_name) + "\">" +
              html_escape(match.trace_name) + "</a>";
    } else {
      body += html_escape(match.trace_name);
    }
    body += "</td><td class=\"";
    body += match.verified ? "ok" : "bad";
    body += "\">" + html_escape(match.verdict);
    if (!match.verified && !match.detail.empty()) {
      body += ": " + html_escape(match.detail);
    }
    body += "</td><td>" + html_escape(match.winner) + "</td><td>" +
            (match.verified ? std::to_string(match.rounds) : std::string()) + "</td><td>" +
            models_cell(match.seat_models) + "</td><td>" + html_escape(match.transcript_hash) +
            "</td></tr>\n";
  }
  body += "</table>\n";
  return page("matches", body);
}

// "/match/<name>" - the spectator rendering for one VERIFIED match.
// The caller (the server) must not call this for unverified traces;
// the spectate rule (an unverified trace is not shown to a human)
// lives in the routing, tested there.
inline std::string render_match_page(const BrowserMatch& match,
                                     const std::vector<GameEvent>& transcript, bool omniscient) {
  using namespace browser_detail;
  std::string body =
      "<p class=\"ok\">verified; transcript sha256=" + html_escape(match.transcript_hash) +
      "</p>\n<p>";
  if (omniscient) {
    body += "omniscient view | <a href=\"/match/" + html_escape(match.trace_name) +
            "\">spectator view</a>";
  } else {
    body += "spectator view | <a href=\"/match/" + html_escape(match.trace_name) +
            "?view=omniscient\">omniscient view</a>";
  }
  body += "</p>\n<pre>" + html_escape(render_transcript(transcript, omniscient)) + "</pre>\n";
  return page(match.trace_name, body);
}

} // namespace replayarena::arena
