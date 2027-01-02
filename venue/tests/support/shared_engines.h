#pragma once

// Forced into every venue test by venue/CMakeLists.txt. Without it each test
// program compiles engines and shards of its own, which is most of the time
// its build takes. shared_engines.cpp compiles them once.

#include "lrvx-venue/matching_engine.h"
#include "lrvx-venue/sequenced_shard.h"
#include "lrvx/book/ladder_book.h"

#ifndef LRVX_VENUE_SHARED_ENGINE
#define LRVX_VENUE_SHARED_ENGINE extern template
#endif

namespace lrvx::venue
{
LRVX_VENUE_SHARED_ENGINE class MatchingEngine<MatchingBook>;
LRVX_VENUE_SHARED_ENGINE class MatchingEngine<LadderBook>;
LRVX_VENUE_SHARED_ENGINE class SequencedShard<>;
LRVX_VENUE_SHARED_ENGINE class SequencedShard<MatchingBook, 256, 256>;
}  // namespace lrvx::venue

namespace lrvx
{
LRVX_VENUE_SHARED_ENGINE class EventBus<venue::InboundCommandEvent, 1 << 16, 4>;
LRVX_VENUE_SHARED_ENGINE class EventBus<venue::EngineEventMsg, 1 << 16, 8>;
LRVX_VENUE_SHARED_ENGINE class EventBus<venue::InboundCommandEvent, 256, 4>;
LRVX_VENUE_SHARED_ENGINE class EventBus<venue::EngineEventMsg, 256, 8>;
}  // namespace lrvx
