#include "arena/browser_pages.h"
#include "arena/game_events.h"
#include "arena/leaderboard.h"
#include "arena/roles.h"
#include "arena/spectator.h"

#include <gtest/gtest.h>
#include <string>
#include <vector>

// Browser page rendering (issue #37, SPEC 5.2). Escaping is the
// load-bearing part: statement text is adversarial model output landing
// in HTML, so the injection-shaped inputs from the agent-parser test
// plan reappear here as escaping fixtures.
namespace replayarena::arena {
namespace {

TEST(BrowserPages, EscapesEveryDangerousCharacter) {
  EXPECT_EQ(html_escape("<script>alert('x&y\"z')</script>"),
            "&lt;script&gt;alert(&#39;x&amp;y&quot;z&#39;)&lt;/script&gt;");
  EXPECT_EQ(html_escape("plain text, no changes."), "plain text, no changes.");
  EXPECT_EQ(html_escape(""), "");
}

// A statement crafted like markup must render inert everywhere it can
// appear: transcripts, names, reasons.
TEST(BrowserPages, InjectionShapedStatementsRenderInert) {
  const std::vector<Role> roles = {Role::kVillager, Role::kWerewolf, Role::kSeer, Role::kVillager,
                                   Role::kVillager};
  std::vector<GameEvent> transcript;
  transcript.emplace_back(RolesAssigned{roles});
  transcript.emplace_back(DayBegan{1});
  transcript.emplace_back(
      StatementMade{1, "<img src=x onerror=\"alert(1)\"> vote for <b>player3</b>"});
  transcript.emplace_back(MatchEnded{Team::kVillage, 1});

  BrowserMatch match;
  match.trace_name = "m.trace";
  match.verified = true;
  match.transcript_hash = "abc";
  const std::string html = render_match_page(match, transcript, /*omniscient=*/false);
  EXPECT_EQ(html.find("<img"), std::string::npos);
  EXPECT_EQ(html.find("onerror=\"alert"), std::string::npos);
  EXPECT_NE(html.find("&lt;img src=x onerror=&quot;alert(1)&quot;&gt;"), std::string::npos);
}

// The transcript inside the page is the CLI spectator's rendering,
// escaped - one renderer, two frontends (SPEC 5.2), asserted.
TEST(BrowserPages, MatchPageEmbedsTheCliSpectatorRendering) {
  const std::vector<Role> roles = {Role::kVillager, Role::kWerewolf, Role::kSeer, Role::kVillager,
                                   Role::kVillager};
  std::vector<GameEvent> transcript;
  transcript.emplace_back(RolesAssigned{roles});
  transcript.emplace_back(NightBegan{1});
  transcript.emplace_back(WolfVoteCast{1, 0});
  transcript.emplace_back(PlayerDied{0, DeathCause::kWolfKill, 1, false});
  transcript.emplace_back(MatchEnded{Team::kWerewolves, 1});

  BrowserMatch match;
  match.trace_name = "m.trace";
  match.verified = true;
  match.transcript_hash = "abc";
  for (const bool omniscient : {false, true}) {
    const std::string html = render_match_page(match, transcript, omniscient);
    const std::string embedded =
        "<pre>" + html_escape(render_transcript(transcript, omniscient)) + "</pre>";
    EXPECT_NE(html.find(embedded), std::string::npos) << "omniscient=" << omniscient;
  }
  // The default view page hides what the spectator hides.
  const std::string default_view = render_match_page(match, transcript, false);
  EXPECT_EQ(default_view.find("votes to kill"), std::string::npos);
}

TEST(BrowserPages, LeaderboardPageListsEntriesAndExclusions) {
  Leaderboard board;
  board.matches_counted = 2;
  board.entries = {{"alpha & co", ModelTally{1, 1, 3, 2}}};
  board.excluded = {{"bad.trace", "corrupt: <not readable>"}};
  const std::string html = render_leaderboard_page(board);
  EXPECT_NE(html.find("alpha &amp; co"), std::string::npos);
  EXPECT_NE(html.find("3/4 (75.0%)"), std::string::npos);
  EXPECT_NE(html.find("corrupt: &lt;not readable&gt;"), std::string::npos);
  EXPECT_EQ(html.find("<not readable>"), std::string::npos);
  EXPECT_NE(html.find("2 verified matches"), std::string::npos);
}

// Unverified traces are listed and flagged but never linked: the
// spectate rule surfacing in the list page.
TEST(BrowserPages, MatchesPageLinksOnlyVerifiedTraces) {
  BrowserMatch good;
  good.trace_name = "good.trace";
  good.verified = true;
  good.verdict = "verified";
  good.winner = "village";
  good.rounds = 2;
  good.transcript_hash = "aaaa";
  good.seat_models = {"a", "b"};
  BrowserMatch bad;
  bad.trace_name = "bad.trace";
  bad.verified = false;
  bad.verdict = "corrupt";
  bad.detail = "trace is not readable";

  const std::string html = render_matches_page({good, bad});
  EXPECT_NE(html.find("<a href=\"/match/good.trace\">good.trace</a>"), std::string::npos);
  EXPECT_EQ(html.find("<a href=\"/match/bad.trace\">"), std::string::npos);
  EXPECT_NE(html.find("class=\"bad\">corrupt: trace is not readable"), std::string::npos);
}

TEST(BrowserPages, EveryPageCarriesNavigationAndFrame) {
  const std::string html = render_leaderboard_page(Leaderboard{});
  EXPECT_NE(html.find("<!DOCTYPE html>"), std::string::npos);
  EXPECT_NE(html.find("<a href=\"/\">leaderboard</a>"), std::string::npos);
  EXPECT_NE(html.find("<a href=\"/matches\">matches</a>"), std::string::npos);
}

} // namespace
} // namespace replayarena::arena
