#pragma once

#include "inventory_sync.h"
#include "networking_retry.h"
#include "server_steam_trace.h"

struct EventData;
class SharedGC;

// Main-thread transport and commit state. ServerGC validates bodies on its worker;
// only DeliverValidatedEvent may advance the cache revision and acknowledge it.
class NetworkingServer
{
public:
    NetworkingServer(ISteamNetworkingMessages *networkingMessages);
    void ReceiveMessages(SharedGC &gc);
    // Worker results and the game queue belong to a cache baseline.
    uint64_t CacheGeneration(uint64_t steamId) const;
    uint64_t TransportGeneration(uint64_t steamId) const;
    InventorySync::SyncId CacheSyncId(uint64_t steamId) const;
    uint64_t CacheRevision(uint64_t steamId) const;
    bool CacheReady(uint64_t steamId) const;
    void ClientConnected(uint64_t steamId, const void *ticket, uint32_t ticketSize,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    void ClientDisconnected(uint64_t steamId);
    void Update(std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());

    // Returns false for internal/dropped messages; true means send to ServerGC.
    bool HandleIncomingMessage(uint64_t steamId, const void *data, uint32_t size);
    void HandleSessionRequest(uint64_t steamId);
    void HandleSessionFailed(uint64_t steamId,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    void ResetSOCache(uint64_t steamId = 0);
    void RejectSync(const EventData &event);
    bool DeliverValidatedEvent(const EventData &event,
        const std::function<void(uint32_t, std::vector<uint8_t> &&)> &deliver);

    void SendMessage(uint64_t steamId, const void *data, uint32_t size);
    void SendHostEvent(const EventData &event);

private:
    using Op = ServerSteamTrace::Op;
    enum class Protocol { Unknown, Legacy, Versioned };
    enum class StatusKind { BatchAck, Scheduled };
    struct ClientSession
    {
        std::vector<uint8_t> ticket;
        NetRetry::Backoff backoff;
        bool sentProbe{};
        bool expeditedProbe{};
        bool deferProbe{};
        bool repeatConnect{};
        bool allowOrdinary{};
        std::chrono::steady_clock::time_point nextConnect{};
        std::chrono::steady_clock::time_point nextStatus{};
        std::chrono::steady_clock::time_point nextResync{};
        NetRetry::TidalBudget::Lane lane{ NetRetry::TidalBudget::Lane::FirstConnect };
        uint64_t transportGeneration{};
        InventorySync::SyncId cacheSyncId;
        uint64_t cacheRevision{};
        Protocol protocol{};
        bool cacheReady{};
        bool transportRecoveryPending{};
        bool legacySnapshotReceived{};

        NetRetry::OrdinaryQueue ordinary;
    };

    void InvalidateCache(uint64_t steamId, ClientSession &session, const char *reason);
    EResult SendToUser(Op op, uint64_t steamId, const void *data, uint32_t size, int flags);
    void CloseSession(uint64_t steamId);
    void SendStatus(uint64_t steamId, ClientSession &session, StatusKind kind,
        std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now());
    void SendConnectMessage(uint64_t steamId, ClientSession &session,
        std::chrono::steady_clock::time_point now);
    void MarkHealthy(ClientSession &session, std::chrono::steady_clock::time_point now);
    void FlushOrdinary(uint64_t steamId, ClientSession &session,
        std::chrono::steady_clock::time_point now);

    ISteamNetworkingMessages *const m_networkingMessages;
    const uint64_t m_instance;
    uint64_t m_nextTransportGeneration{};
    uint64_t m_nextCacheGeneration{};
    NetRetry::TidalBudget m_budget;
    ServerSteamTrace m_steamTrace;
    std::unordered_map<uint64_t, ClientSession> m_clients;

    STEAM_GAMESERVER_CALLBACK(NetworkingServer, OnSessionRequest,
        SteamNetworkingMessagesSessionRequest_t, m_sessionRequest);
    STEAM_GAMESERVER_CALLBACK(NetworkingServer, OnSessionFailed,
        SteamNetworkingMessagesSessionFailed_t, m_sessionFailed);
};
