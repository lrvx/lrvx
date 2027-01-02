/*
 * lrvx Engine
 * Developed by lrvx contributors (https://github.com/lrvx)
 *
 * Copyright (c) 2025 lrvx contributors
 * Licensed under the MIT License. See LICENSE file in the project root for full
 * license information.
 *
 * "What happened to account N between t1 and t2."
 *
 * Replays a venue snapshot plus its journal segments and prints the events
 * inside a window, with the sequencer timestamps they were produced under and
 * a digest over the whole replayed stream. The digest is the part that makes
 * the extract evidence rather than a story: compared against the live run's,
 * equal digests say this replay took the path the venue took.
 *
 * The replay itself is in lrvx-venue/journal_window.h and is tested there.
 * This file is argument parsing and printing, deliberately.
 */
#include "lrvx-venue/journal_window.h"
#include "lrvx-venue/matching_book.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

using namespace lrvx;
using namespace lrvx::venue;

namespace
{

void usage(const char* argv0)
{
  std::fprintf(stderr,
               "usage: %s --symbol N --from NS --to NS [--account N] [--snapshot FILE]\n"
               "          [--tick RAW --min-price RAW --max-price RAW]\n"
               "          [--ledger [--venue-account N]\n"
               "                    [--fee-tier MINNOTIONAL:MAKERBPS:TAKERBPS]... | --no-ledger]\n"
               "          SEGMENT...\n"
               "\n"
               "  --from/--to   sequencer nanoseconds, both ends included\n"
               "  --account     0 or omitted = every account\n"
               "  --snapshot    applied before the segments, as recovery does\n"
               "  --ledger      the venue kept balances\n"
               "  --venue-account  the account its fees went to\n"
               "  --fee-tier    one tier of its fee schedule, a negative rate is a rebate\n"
               "  --no-ledger   the venue kept none\n"
               "\n"
               "A history that moves money is refused without --ledger or --no-ledger:\n"
               "whether the venue kept balances decides which of its orders were filled.\n"
               "\n"
               "The instrument parameters must match the engine that WROTE the\n"
               "journal: raw fixed-point state restored under other scales is\n"
               "silently reinterpreted, which is why they are asked for rather\n"
               "than guessed.\n",
               argv0);
}

int64_t asI64(const char* s) { return std::strtoll(s, nullptr, 10); }
uint64_t asU64(const char* s) { return std::strtoull(s, nullptr, 10); }

// MINNOTIONAL:MAKERBPS:TAKERBPS, three finite numbers and nothing else.
bool parseFeeTier(const char* s, FeeTier& out)
{
  double v[3];
  for (int i = 0; i < 3; ++i)
  {
    char* end = nullptr;
    v[i] = std::strtod(s, &end);
    if (end == s || *end != (i < 2 ? ':' : '\0') || !std::isfinite(v[i]))
    {
      return false;
    }
    s = end + 1;
  }
  out = FeeTier{v[0], v[1], v[2]};
  return v[0] >= 0;
}

}  // namespace

int main(int argc, char** argv)
{
  SymbolConfig cfg;
  std::string snapshot;
  std::vector<std::string> segments;
  WindowQuery q;
  bool haveSymbol = false;
  bool haveFrom = false;
  bool haveTo = false;
  int64_t tickRaw = 0;
  int64_t minPriceRaw = 0;
  int64_t maxPriceRaw = 0;
  bool withLedger = false;
  bool withoutLedger = false;
  bool haveVenueAccount = false;
  uint64_t venueAccount = 0;
  bool haveFees = false;
  FeeSchedule fees;

  for (int i = 1; i < argc; ++i)
  {
    const std::string a = argv[i];
    auto next = [&](const char* what) -> const char*
    {
      if (i + 1 >= argc)
      {
        std::fprintf(stderr, "%s needs a value\n", what);
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--symbol")
    {
      cfg.id = static_cast<SymbolId>(asU64(next("--symbol")));
      haveSymbol = true;
    }
    else if (a == "--from")
    {
      q.fromNs = asI64(next("--from"));
      haveFrom = true;
    }
    else if (a == "--to")
    {
      q.toNs = asI64(next("--to"));
      haveTo = true;
    }
    else if (a == "--account")
    {
      q.account = asU64(next("--account"));
    }
    else if (a == "--snapshot")
    {
      snapshot = next("--snapshot");
    }
    else if (a == "--tick")
    {
      tickRaw = asI64(next("--tick"));
    }
    else if (a == "--min-price")
    {
      minPriceRaw = asI64(next("--min-price"));
    }
    else if (a == "--max-price")
    {
      maxPriceRaw = asI64(next("--max-price"));
    }
    else if (a == "--ledger")
    {
      withLedger = true;
    }
    else if (a == "--no-ledger")
    {
      withoutLedger = true;
    }
    else if (a == "--venue-account")
    {
      venueAccount = asU64(next("--venue-account"));
      haveVenueAccount = true;
    }
    else if (a == "--fee-tier")
    {
      const char* text = next("--fee-tier");
      FeeTier tier;
      if (!parseFeeTier(text, tier))
      {
        std::fprintf(stderr, "--fee-tier takes MINNOTIONAL:MAKERBPS:TAKERBPS, not '%s'\n", text);
        return 2;
      }
      fees.addTier(tier.minNotional30d, tier.makerBps, tier.takerBps);
      haveFees = true;
    }
    else if (a == "-h" || a == "--help")
    {
      usage(argv[0]);
      return 0;
    }
    else if (!a.empty() && a[0] == '-')
    {
      std::fprintf(stderr, "unknown option: %s\n", a.c_str());
      usage(argv[0]);
      return 2;
    }
    else
    {
      segments.push_back(a);
    }
  }

  if (!haveSymbol || !haveFrom || !haveTo || segments.empty())
  {
    usage(argv[0]);
    return 2;
  }
  if (q.fromNs > q.toNs)
  {
    std::fprintf(stderr, "--from is after --to\n");
    return 2;
  }
  if (withLedger && withoutLedger)
  {
    std::fprintf(stderr, "--ledger and --no-ledger exclude each other\n");
    return 2;
  }
  if ((haveFees || haveVenueAccount) && !withLedger)
  {
    std::fprintf(stderr, "%s needs --ledger\n", haveFees ? "--fee-tier" : "--venue-account");
    return 2;
  }
  cfg.tickSize = Price::fromRaw(tickRaw);
  cfg.minPrice = Price::fromRaw(minPriceRaw);
  cfg.maxPrice = Price::fromRaw(maxPriceRaw);

  Ledger ledger;
  WindowSetup<MatchingBook> setup;
  if (withLedger)
  {
    setup = [&](MatchingEngine<MatchingBook>& eng)
    {
      eng.setLedger(&ledger, venueAccount);
      if (haveFees)
      {
        eng.setFeeSchedule(fees);
      }
    };
  }
  else if (withoutLedger)
  {
    setup = [](MatchingEngine<MatchingBook>&) {};
  }

  WindowResult r;
  try
  {
    r = replayWindow<MatchingBook>(cfg, snapshot, segments, q, setup);
  }
  catch (const WindowWiringError&)
  {
    std::fprintf(stderr,
                 "refused: the history moves money: give --ledger (with the venue's "
                 "--venue-account and --fee-tier) if the venue kept balances, --no-ledger if it "
                 "kept none\n");
    return 3;
  }
  catch (const std::runtime_error& e)
  {
    // Not softened into a partial answer. A short history that looks complete
    // is the one outcome a dispute cannot survive.
    std::fprintf(stderr, "refused: %s\n", e.what());
    return 3;
  }
  if (!r.tornTail.empty())
  {
    std::fprintf(stderr, "note: %s\n", r.tornTail.c_str());
  }

  std::printf("# records replayed: %llu\n", static_cast<unsigned long long>(r.recordsReplayed));
  std::printf("# events total: %llu, in window: %llu, after account filter: %zu\n",
              static_cast<unsigned long long>(r.eventsTotal),
              static_cast<unsigned long long>(r.eventsInWindow), r.events.size());
  std::printf("# stream digest: %016llx\n", static_cast<unsigned long long>(r.streamDigest));
  for (const WindowEvent& we : r.events)
  {
    std::printf("%lld\t%zu\t%llu\n", static_cast<long long>(we.ts), we.event.index(),
                static_cast<unsigned long long>(accountOf(we.event)));
  }
  return 0;
}
