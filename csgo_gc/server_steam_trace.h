#pragma once

#include "platform.h"
#include <array>
#include <chrono>
#include <cstdint>

// Host-thread breadcrumbs for a server core dump. A call is visible before
// entering Steam; elapsedUs == -1 means it has not returned. No payloads.
class ServerSteamTrace
{
public:
    using Clock = std::chrono::steady_clock;
    enum class Op { Callbacks, Receive, Accept, CloseChannel, CloseSession, Connect, Status, Ordinary, Count };

    struct Entry
    {
        const char *operation{};
        uint64_t peer{};
        int64_t startedUs{};
        int64_t elapsedUs{};
        int result{};
    };

    Entry &Begin(Op op, uint64_t peer, Clock::time_point start = Clock::now())
    {
        static constexpr const char *names[]{ "RunCallbacks", "ReceiveMessagesOnChannel", "AcceptSessionWithUser",
            "CloseChannelWithUser", "CloseSessionWithUser", "SendConnect", "SendStatus", "SendOrdinary" };
        static_assert(std::size(names) == static_cast<size_t>(Op::Count));
        auto &entry = m_recent[m_next++ % m_recent.size()];
        entry = { names[static_cast<size_t>(op)], peer, Micros(start), -1, 0 };
        return entry;
    }

    void Finish(Entry &entry, int result, Clock::time_point end = Clock::now())
    {
        entry.result = result;
        entry.elapsedUs = Micros(end) - entry.startedUs;
        if (entry.elapsedUs < 20000) return;
        if (end < m_nextWarning)
        {
            ++m_suppressed;
            return;
        }
        m_nextWarning = end + std::chrono::seconds{ 5 };
        Platform::Print("NetworkingServer: slow Steam call %s peer=%llu elapsed_us=%lld result=%d suppressed=%u\n",
            entry.operation, static_cast<unsigned long long>(entry.peer), static_cast<long long>(entry.elapsedUs),
            result, m_suppressed);
        m_suppressed = 0;
    }

    template<typename Invoke>
    auto Measure(Op op, uint64_t peer, Invoke invoke)
    {
        auto &entry = Begin(op, peer);
        const auto result = invoke();
        Finish(entry, static_cast<int>(result));
        return result;
    }

private:
    static int64_t Micros(Clock::time_point now)
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
    }

    std::array<Entry, 64> m_recent{};
    size_t m_next{};
    Clock::time_point m_nextWarning{};
    unsigned m_suppressed{};
};
