#pragma once

#include <cstdint>

class CMsgGCCStrike15_v2_MatchList;

namespace LegacyTournaments
{
// The returned snapshot is immutable and contains no request-specific metadata.
const CMsgGCCStrike15_v2_MatchList *FindEvent(int32_t eventId);
}
