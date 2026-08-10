#pragma once

#include <locale>

namespace replayarena {

// libstdc++'s std::ctype<char> memoizes narrow() and widen() results
// lazily in shared per-facet caches using plain char writes. Two threads
// whose first std::regex compiles run concurrently race on those caches:
// cpp-httplib parses HTTP status and request lines with a thread_local
// regex, so the race fires the first time two client (or server) threads
// parse concurrently from cold. The competing writes store identical
// values, but an idempotent data race is still a data race - TSan reports
// it, and this project's bar is zero reports, not explained-away reports.
//
// The fix is to make the lazy initialization not lazy: touch every cache
// cell once, single-threaded, before any HTTP thread exists. Called from
// the constructors of components that own HTTP threads (OllamaBackend,
// MetricsEndpoint); the magic static makes repeat calls free.
inline void warm_ctype_caches() {
  static const bool warmed = [] {
    const auto warm = [](const std::locale& locale) {
      const auto& facet = std::use_facet<std::ctype<char>>(locale);
      for (int c = 1; c < 256; ++c) {
        (void)facet.narrow(static_cast<char>(c), '\0');
        (void)facet.widen(static_cast<char>(c));
      }
    };
    // The classic locale's facet and the global locale's facet are
    // normally the same object; warming both costs nothing and covers a
    // program that replaced the global locale.
    warm(std::locale::classic());
    warm(std::locale());
    return true;
  }();
  (void)warmed;
}

} // namespace replayarena
