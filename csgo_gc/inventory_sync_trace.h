#pragma once

#include "config.h"
#include "gc_message.h"
#include "platform.h"
#include <chrono>
#include <cstring>

namespace InventorySync
{
using TraceClock = std::chrono::steady_clock;

inline long long Micros(TraceClock::duration d)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(d).count();
}

// Keep the callback entry timestamp even if the worker handles it much later.
// Record on dispatch, never while holding a Steam callback or queue lock.
inline void TraceTransport(const char *stage, int result = 0,
    TraceClock::time_point start = {}, TraceClock::time_point end = {})
{
    if (!GetConfig().m_networkingSyncTrace) return;
    if (end == TraceClock::time_point{}) end = TraceClock::now();
    if (start == TraceClock::time_point{}) start = end;
    Platform::Print("SyncTransport: stage=%s us=%lld elapsed_us=%lld result=%d\n",
        stage, Micros(start.time_since_epoch()), Micros(end - start), result);
}

// Report long gaps between entries separately from time spent in RunCallbacks.
// Instances are thread-local or worker-owned. Avoid logging every frame.
struct PumpTrace
{
    TraceClock::time_point previous{};

    void Finish(const char *gap, const char *call, TraceClock::time_point entered,
        TraceClock::time_point returned = TraceClock::now())
    {
        if (previous != TraceClock::time_point{} && entered - previous >= std::chrono::milliseconds{ 250 })
            TraceTransport(gap, 0, previous, entered);
        previous = entered;
        if (returned - entered >= std::chrono::milliseconds{ 50 })
            TraceTransport(call, 0, entered, returned);
    }
};

// No peer, ticket or object identifiers. Compare clocks only on the same host.
// The game queue holds the original SO, not its private envelope; use FIFO
// order for enqueue/retrieve events in a single-peer trial, not a guessed revision.
inline void Trace(const char *stage, uint64_t revision, size_t bytes = 0, uint32_t type = 0, size_t count = 0)
{
    if (!GetConfig().m_networkingSyncTrace) return;
    const auto stamp = TraceClock::now().time_since_epoch();
    Platform::Print("InventorySync: stage=%s us=%lld revision=%llu bytes=%zu type=%u count=%zu\n",
        stage, Micros(stamp),
        static_cast<unsigned long long>(revision), bytes, type, count);
}

// Compare a loadout independently of SO iteration order, account, names and IDs.
// This is a diagnostic checksum, not a protocol field or an authentication test.
struct LoadoutSummary
{
    unsigned items{}, equipped{}, painted{}, slots{};
    uint64_t checksum{ 14695981039346656037ull };
    bool operator==(const LoadoutSummary &) const = default;
};

inline std::optional<LoadoutSummary> SummarizeLoadout(const void *data, uint32_t size)
{
    GCMessageRead read{ 0, data, size };
    CMsgSOCacheSubscribed cache;
    if (!read.IsValid() || read.TypeMasked() != (k_ESOMsg_CacheSubscribed | ProtobufMask)
        || !read.ReadProtobuf(cache)) return {};
    LoadoutSummary result;
    std::vector<std::array<uint32_t, 6>> rows;
    for (const auto &section : cache.objects())
    {
        if (section.type_id() != SOTypeItem) continue;
        for (const auto &bytes : section.object_data())
        {
            CSOEconItem item;
            if (!item.ParseFromString(bytes)) return {};
            ++result.items;
            if (!item.equipped_state_size()) continue;
            ++result.equipped;
            std::array<uint32_t, 3> paint{};
            for (const auto &attr : item.attribute())
            {
                if (attr.def_index() < ItemSchema::AttributeTexturePrefab
                    || attr.def_index() > ItemSchema::AttributeTextureWear) continue;
                if (attr.value_bytes().size() != sizeof(uint32_t)) return {};
                std::memcpy(&paint[attr.def_index() - ItemSchema::AttributeTexturePrefab],
                    attr.value_bytes().data(), sizeof(uint32_t));
            }
            if (paint[0]) ++result.painted;
            for (const auto &slot : item.equipped_state())
                rows.push_back({ slot.new_class(), slot.new_slot(), item.def_index(), paint[0], paint[1], paint[2] });
        }
    }
    std::sort(rows.begin(), rows.end());
    result.slots = static_cast<unsigned>(rows.size());
    for (const auto &row : rows)
        for (uint32_t word : row) result.checksum = (result.checksum ^ word) * 1099511628211ull;
    return result;
}

inline void TraceLoadout(const char *stage, const void *data, uint32_t size)
{
    if (!GetConfig().m_networkingSyncTrace) return;
    const auto summary = SummarizeLoadout(data, size);
    if (!summary) return Platform::Print("SyncLoadout: stage=%s invalid\n", stage);
    Platform::Print("SyncLoadout: stage=%s items=%u equipped=%u painted=%u slots=%u checksum=%llu\n",
        stage, summary->items, summary->equipped, summary->painted, summary->slots,
        static_cast<unsigned long long>(summary->checksum));
}
}
