#include "legacy_tournaments.h"
#include "legacy_tournament_archive.pb.h"

namespace
{
constexpr unsigned char ArchiveBytes[] = {
#include "legacy_tournaments_data.inc"
};
}

const CMsgGCCStrike15_v2_MatchList *LegacyTournaments::FindEvent(int32_t eventId)
{
    if (eventId <= 0)
    {
        return nullptr;
    }

    static const auto archive = [] {
        csgo_gc::LegacyTournamentArchive data;
        if (!data.ParseFromArray(ArchiveBytes, sizeof(ArchiveBytes)))
        {
            data.Clear();
        }
        return data;
    }();

    for (const auto &event : archive.events())
    {
        if (event.accountid() == static_cast<uint32_t>(eventId))
        {
            return &event;
        }
    }
    return nullptr;
}
