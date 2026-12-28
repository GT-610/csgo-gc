#pragma once

#include <steam/isteamnetworkingsockets.h>
#include <steam/isteamnetworkingutils.h>

namespace SyncTests { struct SocketRecovery; struct UpgradeNegotiation; }

class NetworkingSocketsProbe
{
public:
    enum class Role { Client, Server };

    static constexpr int VirtualPort = 47;

    explicit NetworkingSocketsProbe(Role role);
    ~NetworkingSocketsProbe();
    NetworkingSocketsProbe(const NetworkingSocketsProbe &) = delete;
    NetworkingSocketsProbe &operator=(const NetworkingSocketsProbe &) = delete;

    void Configure(ISteamNetworkingSockets *sockets, ISteamNetworkingUtils *utils,
        bool enabled, uint32_t pauseCallbacksMs = 0, bool singleClose = false, uint32_t redialDelayMs = 2000,
        bool sync = false, bool upgrade = false);
    bool Start();
    void Tick();
    void Stop();
    bool IsActive() const { return m_active.load(std::memory_order_acquire); }
    bool Enabled() const { return m_enabled; }
    bool SyncEnabled() const { return m_sync; }
    // Upgrade mode keeps the Messages path alive for every peer and only moves
    // a session to Sockets after that peer has offered to accept one.
    bool UpgradeEnabled() const { return m_upgrade; }
    bool ForcedSync() const { return m_forcedSync; }
    bool SingleCloseEnabled() const { return m_singleClose; }
    bool NormalCallbacksPaused() const;
    static bool ShouldPauseNormalCallbacks();

    // ISteamNetworkingSockets dispatches callbacks from every RunCallbacks
    // caller, so the GC worker and the game-facing pump must not enter it at
    // the same time. The worker owns the call; the host pump only takes a pass
    // when the worker is idle, and skips that pass otherwise. Both are no-ops
    // while the probe is disabled, so stock behavior is untouched.
    // True once a probe owns the interface pump, so callers know a failed
    // EnterHostPump means "worker is inside RunCallbacks", not "probe off".
    static bool PumpSerialized();
    static bool EnterHostPump();
    static void LeaveHostPump();
    struct HostPumpLock
    {
        HostPumpLock() : held{ EnterHostPump() } {}
        ~HostPumpLock()
        {
            if (held) LeaveHostPump();
        }
        HostPumpLock(const HostPumpLock &) = delete;
        HostPumpLock &operator=(const HostPumpLock &) = delete;
        explicit operator bool() const { return held; }
        bool held;
    };

    // These queue work for the owning GC worker; they never call Steam on the caller thread.
    void ConnectToClient(uint64_t steamId, uint64_t epoch = 0, uint64_t attempt = 0);
    void DisconnectClient(uint64_t steamId);
    void ArmSingleClose(uint64_t steamId);
    static void SetClientExpectedPeer(uint64_t steamId);

    // Server host <-> worker. Epoch is the auth session, not the cache revision.
    enum class EventType { Connected, Closed, Payload };
    struct SocketEvent
    {
        EventType type;
        uint64_t peer;
        uint64_t epoch;
        HSteamNetConnection handle;
        std::vector<uint8_t> payload{};
        // Identifies the dial attempt that produced this event, so a stale
        // closure cannot be mistaken for the current offer.
        uint64_t attempt{};
    };
    std::vector<SocketEvent> Drain();
    // Control frames (handshake, status) jump ahead of inventory payloads so a
    // large batch never delays the small frame that unblocks it.
    EResult QueueSend(uint64_t peer, HSteamNetConnection handle, const void *data, uint32_t size,
        bool priority = false);
    void Interrupt(uint64_t peer, HSteamNetConnection handle);

    // Client worker only. A connected socket is provisional until ticket validation.
    void AllowIncoming(bool allow);
    bool Bound() const { return m_bound; }
    void BindClient(uint64_t peer);
    void CloseClient();
    EResult SendClient(uint64_t peer, const void *data, uint32_t size);

private:
    friend struct SyncTests::SocketRecovery;
    friend struct SyncTests::UpgradeNegotiation;
    enum class CommandType { Connect, Disconnect, Send, Interrupt };
    struct Command
    {
        CommandType type;
        uint64_t steamId;
        uint64_t epoch{};
        HSteamNetConnection handle{};
        bool priority{};
        std::vector<uint8_t> payload{};
        uint64_t attempt{};
    };
    struct PendingIncoming
    {
        HSteamNetConnection connection;
        uint64_t peer;
        std::chrono::steady_clock::time_point started;
        std::chrono::steady_clock::time_point callbackAt;
    };
    struct StatusChange
    {
        SteamNetConnectionStatusChangedCallback_t info;
        std::chrono::steady_clock::time_point callbackAt;
        std::chrono::steady_clock::time_point queuedAt;
        long long precedingPumpGapUs;
        bool viaWorkerPump;
    };

    static void OnConnectionStatusChanged(SteamNetConnectionStatusChangedCallback_t *info);
    enum class Admission { Available, NoTicket, Provisional, Bound };
    Admission IncomingSlot() const;
    bool TryAcceptReplacement(HSteamNetConnection connection, uint64_t peer,
        std::chrono::steady_clock::time_point callbackAt);
    uint64_t TraceNumber(HSteamNetConnection handle);
    void TraceSocket(const char *stage, HSteamNetConnection handle, int result = 0);
    void HandleConnectionStatusChanged(const StatusChange &change);
    void ProcessCommands();
    void ProcessStatusChanges();
    void ProcessSingleClose(std::chrono::steady_clock::time_point now);
    void MaybePauseCallbacks(bool boundClose);
    int DialOptions(unsigned failures, SteamNetworkingConfigValue_t (&options)[2]) const;
    void DialClient(uint64_t steamId);
    void AcceptIncoming(HSteamNetConnection connection, uint64_t peer,
        std::chrono::steady_clock::time_point callbackAt);
    void DisablePollGroup();
    int ReceiveCapacity(int requested);
    void ReceiveMessages();
    void Publish(EventType type, uint64_t peer, HSteamNetConnection handle,
        const void *data = nullptr, uint32_t size = 0);
    void Retry(uint64_t peer);
    void ServiceSync(std::chrono::steady_clock::time_point now);
    void SendPing(HSteamNetConnection connection);
    void SendPong(HSteamNetConnection connection, uint64_t sequence);
    void ClosePeer(uint64_t steamId, const char *reason);
    void Log(const char *message, uint64_t peer = 0, HSteamNetConnection connection = 0) const;

    ISteamNetworkingSockets *m_sockets{};
    ISteamNetworkingUtils *m_utils{};
    const Role m_role;
    uint32_t m_pauseCallbacksMs{};
    bool m_pauseOnClose{};
    uint32_t m_redialTimeoutMs{};
    HSteamListenSocket m_listenSocket{};
    HSteamNetPollGroup m_pollGroup{};
    bool m_pollGroupFailed{};
    HSteamNetConnection m_clientConnection{};
    uint64_t m_clientPeer{};
    // Worker-only, bounded even when the SDK never reports a final None event.
    std::array<HSteamNetConnection, 32> m_traceHandles{};
    uint64_t m_traceSequence{};
    std::unordered_map<uint64_t, HSteamNetConnection> m_serverConnections;
    std::unordered_map<HSteamNetConnection, uint64_t> m_serverPeers;
    std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> m_lastPingByPeer;
    std::unordered_map<uint64_t, std::chrono::steady_clock::time_point> m_sentPings;
    // Guards the client-side connection/admission fields below. The worker
    // updates them from Tick() while the game thread may call AllowIncoming,
    // BindClient or SendClient during a handshake or a Messages send.
    std::recursive_mutex m_clientMutex;
    std::mutex m_commandMutex;
    std::vector<Command> m_commands;
    size_t m_commandBytes{};
    std::mutex m_eventMutex;
    std::vector<SocketEvent> m_events;
    size_t m_eventBytes{};
    struct DialState
    {
        uint64_t epoch;
        unsigned failures{};
        std::chrono::steady_clock::time_point retryAt{};
        // A fresh offer is admitted once. Upgrade peers never redial on their
        // own; they wait for another offer after a failure or a close.
        bool offered{};
        uint64_t attempt{};
    };
    std::unordered_map<uint64_t, DialState> m_dials;
    bool m_sync{};
    bool m_upgrade{};
    bool m_forcedSync{};
    bool m_allowIncoming{};
    std::atomic<bool> m_bound{};
    bool m_pauseStarted{};
    std::chrono::steady_clock::time_point m_bindDeadline{};
    std::vector<PendingIncoming> m_pendingIncoming;
    std::mutex m_statusChangeMutex;
    std::vector<StatusChange> m_statusChanges;
    std::atomic<bool> m_active{};
    std::atomic<uint64_t> m_singleCloseArmedPeer{};
    uint64_t m_singleRedialPeer{};
    std::chrono::milliseconds m_singleRedialDelay{ 2000 };
    std::chrono::steady_clock::time_point m_previousPumpAt{};
    std::chrono::steady_clock::time_point m_singleCloseAt{};
    std::chrono::steady_clock::time_point m_singleCloseObservedAt{};
    std::chrono::steady_clock::time_point m_singleRedialAt{};
    uint64_t m_nextSequence{};
    bool m_enabled{};
    bool m_singleClose{};
    bool m_singleCloseFired{};
    bool m_started{};
    bool m_stopping{};
    bool m_pauseAnnounced{};

    static std::atomic<NetworkingSocketsProbe *> s_instance;
    static std::mutex s_callbackMutex;
    static std::atomic<uint64_t> s_expectedClientPeer;
    static std::atomic<int64_t> s_pauseUntilTicks;
};
