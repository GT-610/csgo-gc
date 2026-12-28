#include "stdafx.h"
#include "networking_sockets_probe.h"
#include "platform.h"
#include "inventory_sync.h"
#include "inventory_sync_trace.h"

namespace
{
constexpr uint32_t ProbeMagic = 0x42504347; // GCPB
constexpr uint8_t ProbePing = 1;
constexpr uint8_t ProbePong = 2;
constexpr auto PingInterval = std::chrono::seconds{ 2 };
constexpr auto PingExpiry = std::chrono::seconds{ 30 };
constexpr auto SingleCloseDelay = std::chrono::seconds{ 8 };
constexpr size_t MaxQueuedEvents = 256;
constexpr int SingleCloseReason = k_ESteamNetConnectionEnd_AppException_Min + 47;
using ProbeClock = std::chrono::steady_clock;
// Serialises ISteamNetworkingSockets::RunCallbacks between the GC worker and
// the game-facing pump so only one thread dispatches its callbacks at a time.
std::timed_mutex s_pumpMutex;
thread_local bool InProbeWorkerPump{};
thread_local long long PrecedingPumpGapUs{ -1 };

long long ProbeMicroseconds(ProbeClock::duration elapsed)
{
    return std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count();
}

long long ProbeTimestamp(ProbeClock::time_point at)
{
    return ProbeMicroseconds(at.time_since_epoch());
}

struct ProbeFrame
{
    uint32_t magic;
    uint8_t type;
    uint8_t reserved[3]{};
    uint64_t sequence;
};
static_assert(sizeof(ProbeFrame) == 16);

int64_t SteadyClockNanoseconds()
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
}
}

std::atomic<NetworkingSocketsProbe *> NetworkingSocketsProbe::s_instance{};
std::mutex NetworkingSocketsProbe::s_callbackMutex;
std::atomic<uint64_t> NetworkingSocketsProbe::s_expectedClientPeer{};
std::atomic<int64_t> NetworkingSocketsProbe::s_pauseUntilTicks{};

NetworkingSocketsProbe::NetworkingSocketsProbe(Role role)
    : m_role{ role }
{
}

NetworkingSocketsProbe::~NetworkingSocketsProbe()
{
    Stop();
}

void NetworkingSocketsProbe::Configure(ISteamNetworkingSockets *sockets,
    ISteamNetworkingUtils *utils, bool enabled, uint32_t pauseCallbacksMs, bool singleClose,
    uint32_t redialDelayMs, bool sync, bool upgrade)
{
    assert(!m_started);
    m_sockets = sockets;
    m_utils = utils;
    m_enabled = enabled;
    // Forced sync owns the inventory transport outright. Upgrade mode runs the
    // same connection lifecycle but leaves Messages serving every other peer.
    m_forcedSync = enabled && sync;
    // A player opts in with the probe switch alone and must still be able to
    // answer an upgraded server's offer. Clients without forced sync therefore
    // run the upgrade-capable worker; servers retain their separate switch so
    // enabling a diagnostic probe does not offer Sockets to every player.
    m_upgrade = enabled && !sync && (upgrade || m_role == Role::Client);
    m_sync = m_forcedSync || m_upgrade;
    m_singleClose = enabled && singleClose;
    m_singleRedialDelay = std::chrono::milliseconds{ std::min(redialDelayMs, 30000u) };
    m_pauseCallbacksMs = std::min(pauseCallbacksMs, 120000u);
    m_pauseOnClose = m_sync && m_role == Role::Client && GetConfig().m_networkingSocketsProbePauseOnClose;
    if (m_sync && m_role == Role::Server)
        m_redialTimeoutMs = std::min(GetConfig().m_networkingSocketsProbeRedialTimeoutMs, 30000u);
}

bool NetworkingSocketsProbe::Start()
{
    if (m_started) return m_active.load(std::memory_order_acquire);
    if (!m_enabled) return false;
    if (!m_sockets || !m_utils)
    {
        Log("enabled but SteamNetworkingSockets or SteamNetworkingUtils is unavailable");
        return false;
    }

    NetworkingSocketsProbe *expected = nullptr;
    if (!s_instance.compare_exchange_strong(expected, this, std::memory_order_acq_rel)
        && expected != this)
    {
        Log("another NetworkingSockets probe owns the process callback");
        return false;
    }

    m_utils->InitRelayNetworkAccess();
    m_started = true;
    m_stopping = false;
    if (m_role == Role::Client)
    {
        SteamNetworkingConfigValue_t option{};
        option.SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
            reinterpret_cast<void *>(&OnConnectionStatusChanged));
        m_listenSocket = m_sockets->CreateListenSocketP2P(VirtualPort, 1, &option);
        if (m_listenSocket == k_HSteamListenSocket_Invalid)
        {
            Log("CreateListenSocketP2P failed");
            Stop();
            return false;
        }
        Log("client P2P probe listening", 0, m_listenSocket);
    }
    else
    {
        Log("server P2P probe initialized");
    }
    return true;
}

void NetworkingSocketsProbe::Tick()
{
    if (!m_enabled || m_stopping) return;
    if (!m_started && !Start()) return;

    // Only this thread dispatches the probe's manual callback pump or touches its handles.
    const bool trace = m_sync && GetConfig().m_networkingSyncTrace;
    if (m_singleClose || trace)
    {
        const auto pumpAt = ProbeClock::now();
        PrecedingPumpGapUs = m_previousPumpAt == ProbeClock::time_point{}
            ? -1 : ProbeMicroseconds(pumpAt - m_previousPumpAt);
        m_previousPumpAt = pumpAt;
    }
    {
        // Hold the pump only for the dispatch itself. A miss means the host
        // pass is inside RunCallbacks right now; the next tick is 10 ms away.
        std::unique_lock pump{ s_pumpMutex, std::defer_lock };
        if (!pump.try_lock_for(std::chrono::milliseconds{ 100 })) return;
        InProbeWorkerPump = true;
        m_sockets->RunCallbacks();
        InProbeWorkerPump = false;
    }
    if (trace)
    {
        static thread_local InventorySync::PumpTrace worker;
        worker.Finish("worker_gap", "worker_call", m_previousPumpAt);
    }
    // Everything below reads or writes connection and admission state that the
    // game thread also touches through AllowIncoming/BindClient/SendClient.
    // Never take this lock across the RunCallbacks pump above.
    std::lock_guard<std::recursive_mutex> clientLock{ m_clientMutex };
    ProcessStatusChanges();
    ProcessCommands();
    const auto now = std::chrono::steady_clock::now();
    if (m_sync) ServiceSync(now);
    ProcessSingleClose(now);
    ReceiveMessages();

    if (m_role == Role::Server)
    {
        for (const auto &[peer, connection] : m_serverConnections)
        {
            if (m_sync) continue;
            auto lastPing = m_lastPingByPeer.find(peer);
            if (lastPing == m_lastPingByPeer.end() || now - lastPing->second >= PingInterval)
                SendPing(connection);
        }

        for (auto it = m_sentPings.begin(); it != m_sentPings.end();)
        {
            if (now - it->second >= PingExpiry) it = m_sentPings.erase(it);
            else ++it;
        }
    }

    const bool paused = NormalCallbacksPaused();
    if (m_pauseAnnounced && !paused)
    {
        m_pauseAnnounced = false;
        InventorySync::TraceTransport("client_host_resume");
        Log("normal SteamAPI_RunCallbacks pause window ended");
    }
}

void NetworkingSocketsProbe::Stop()
{
    if (!m_started || m_stopping) return;
    std::lock_guard<std::recursive_mutex> clientLock{ m_clientMutex };
    m_stopping = true;

    if (m_role == Role::Client && m_clientConnection)
    {
        m_sockets->CloseConnection(m_clientConnection, 0, "probe stopped", false);
        m_clientConnection = 0;
    }
    for (const auto &[peer, connection] : m_serverConnections)
        m_sockets->CloseConnection(connection, 0, "probe stopped", false);
    if (m_pollGroup) m_sockets->DestroyPollGroup(std::exchange(m_pollGroup, 0));
    m_pollGroupFailed = false;
    m_serverConnections.clear();
    m_serverPeers.clear();
    m_dials.clear();
    m_pendingIncoming.clear();
    m_lastPingByPeer.clear();
    m_sentPings.clear();

    if (m_listenSocket)
    {
        m_sockets->CloseListenSocket(m_listenSocket);
        m_listenSocket = 0;
    }
    {
        std::unique_lock pump{ s_pumpMutex, std::defer_lock };
        if (pump.try_lock_for(std::chrono::milliseconds{ 100 })) m_sockets->RunCallbacks();
    }

    {
        std::lock_guard callbackLock{ s_callbackMutex };
        NetworkingSocketsProbe *expected = this;
        s_instance.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
    }
    {
        std::lock_guard statusLock{ m_statusChangeMutex };
        m_statusChanges.clear();
    }
    s_pauseUntilTicks.store(0, std::memory_order_release);
    m_active.store(false, std::memory_order_release);
    m_started = false;
}

bool NetworkingSocketsProbe::NormalCallbacksPaused() const
{
    return ShouldPauseNormalCallbacks();
}

bool NetworkingSocketsProbe::PumpSerialized()
{
    return s_instance.load(std::memory_order_acquire) != nullptr;
}

bool NetworkingSocketsProbe::EnterHostPump()
{
    // No probe, no serialisation: the server keeps its stock pump untouched.
    if (!s_instance.load(std::memory_order_acquire)) return false;
    if (!s_pumpMutex.try_lock()) return false;
    return true;
}

void NetworkingSocketsProbe::LeaveHostPump()
{
    s_pumpMutex.unlock();
}

bool NetworkingSocketsProbe::ShouldPauseNormalCallbacks()
{
    const int64_t until = s_pauseUntilTicks.load(std::memory_order_acquire);
    return until && SteadyClockNanoseconds() < until;
}

void NetworkingSocketsProbe::ConnectToClient(uint64_t steamId, uint64_t epoch, uint64_t attempt)
{
    if (m_role != Role::Server || !steamId || !m_enabled) return;
    std::lock_guard lock{ m_commandMutex };
    m_commands.push_back({ CommandType::Connect, steamId, epoch });
    m_commands.back().attempt = attempt;
}

void NetworkingSocketsProbe::DisconnectClient(uint64_t steamId)
{
    if (m_role != Role::Server || !steamId || !m_enabled) return;
    std::lock_guard lock{ m_commandMutex };
    m_commands.push_back({ CommandType::Disconnect, steamId });
}

void NetworkingSocketsProbe::ArmSingleClose(uint64_t steamId)
{
    if (m_role != Role::Client || !m_singleClose || !steamId) return;
    m_singleCloseArmedPeer.store(steamId, std::memory_order_release);
}

void NetworkingSocketsProbe::SetClientExpectedPeer(uint64_t steamId)
{
    s_expectedClientPeer.store(steamId, std::memory_order_release);
}

void NetworkingSocketsProbe::ProcessSingleClose(std::chrono::steady_clock::time_point now)
{
    if (!m_singleClose) return;
    if (m_role == Role::Server)
    {
        if (m_sync || !m_singleRedialPeer || now < m_singleRedialAt) return;
        const uint64_t peer = std::exchange(m_singleRedialPeer, 0);
        if (!m_serverConnections.contains(peer))
        {
            const auto dialAt = ProbeClock::now();
            Platform::Print("NetworkingSocketsProbe: single-close redial attempt peer=%llu configured_ms=%lld after_close_us=%lld dial_us=%lld\n",
                peer, static_cast<long long>(m_singleRedialDelay.count()),
                ProbeMicroseconds(dialAt - m_singleCloseObservedAt), ProbeTimestamp(dialAt));
            DialClient(peer);
        }
        return;
    }

    const uint64_t peer = m_singleCloseArmedPeer.load(std::memory_order_acquire);
    if (m_singleCloseFired || !peer || !m_clientConnection || !IsActive()
        || m_clientPeer != peer || (m_sync ? !m_bound : s_expectedClientPeer.load(std::memory_order_acquire) != peer))
    {
        m_singleCloseAt = {};
        return;
    }
    if (m_singleCloseAt == std::chrono::steady_clock::time_point{})
    {
        m_singleCloseAt = now + SingleCloseDelay;
        Log(m_sync ? "single-close armed after Sockets ACK" : "single-close armed after Messages ACK", peer, m_clientConnection);
        return;
    }
    if (now < m_singleCloseAt) return;

    m_singleCloseFired = true;
    const auto connection = m_clientConnection;
    if (m_sockets->CloseConnection(connection, SingleCloseReason, "issue192 controlled probe close", false))
    {
        m_clientConnection = 0;
        m_clientPeer = 0;
        m_active.store(false, std::memory_order_release);
        m_bound = false;
        Log("single-close fired", peer, connection);
    }
    else
    {
        Log("single-close failed", peer, connection);
    }
}

void NetworkingSocketsProbe::ProcessCommands()
{
    std::vector<Command> commands;
    {
        std::lock_guard lock{ m_commandMutex };
        commands.swap(m_commands);
        // m_commandBytes stays charged for the detached commands until they
        // are sent or retired, so concurrent producers cannot spend the same
        // budget again.
    }
    size_t detachedBytes = 0;
    for (const auto &command : commands) detachedBytes += command.payload.size();

    // Sends the SDK refused for a full queue keep their place for a later
    // tick. Anything queued behind them on the same connection waits too, so
    // order is preserved and the payload is not lost.
    std::vector<Command> carried;
    std::unordered_set<HSteamNetConnection> blocked;

    // Control first, then payload. Within each class the FIFO order is kept, so
    // a retried batch still replays exactly once and in sequence.
    for (int pass = 0; pass < 2; ++pass)
    for (auto &command : commands)
    {
        const bool isSend = command.type == CommandType::Send;
        const bool isInterrupt = command.type == CommandType::Interrupt;
        // Pass 0 sends the small control frames and interrupts; pass 1 sends
        // inventory payloads and runs connect/disconnect exactly once.
        if (isSend && command.priority != (pass == 0)) continue;
        if (isInterrupt && pass != 0) continue;
        if (!isSend && !isInterrupt && pass == 0) continue;
        if (isSend || isInterrupt)
        {
            const auto it = m_serverConnections.find(command.steamId);
            if (it == m_serverConnections.end() || it->second != command.handle) continue;
            if (command.type == CommandType::Interrupt)
            {
                InventorySync::TraceTransport("interrupt");
                ClosePeer(command.steamId, "issue192 controlled inventory interruption");
                Retry(command.steamId);
                continue;
            }
            if (blocked.contains(command.handle))
            {
                carried.push_back(std::move(command));
                continue;
            }
            auto result = m_sockets->SendMessageToConnection(command.handle, command.payload.data(),
                static_cast<uint32_t>(command.payload.size()), k_nSteamNetworkingSend_Reliable, nullptr);
            if (result == k_EResultLimitExceeded)
            {
                // The SDK queue is full right now, not permanently. Hold this
                // command and everything behind it on this connection.
                blocked.insert(command.handle);
                carried.push_back(std::move(command));
                continue;
            }
            if (result != k_EResultOK) Log("Sockets send failed", command.steamId, command.handle);
            continue;
        }
        if (m_singleRedialPeer == command.steamId) m_singleRedialPeer = 0;
        if (command.type == CommandType::Disconnect)
        {
            m_dials.erase(command.steamId);
            ClosePeer(command.steamId, "game auth session ended");
            continue;
        }

        if (m_serverConnections.contains(command.steamId))
            ClosePeer(command.steamId, "replacing probe connection for new auth session");
        if (m_sync)
        {
            // Queue the initial dial like any retry: ServiceSync admits one
            // peer per tick, so a join burst cannot dial everybody at once.
            m_dials[command.steamId] = { command.epoch };
            m_dials[command.steamId].offered = true;
            m_dials[command.steamId].attempt = command.attempt;
            continue;
        }
        DialClient(command.steamId);
    }

    size_t carriedBytes = 0;
    for (const auto &command : carried) carriedBytes += command.payload.size();
    {
        std::lock_guard lock{ m_commandMutex };
        if (!carried.empty())
            m_commands.insert(m_commands.begin(),
                std::make_move_iterator(carried.begin()), std::make_move_iterator(carried.end()));
        // Sends that succeeded or were dropped no longer hold a reservation;
        // carried ones kept theirs the whole time.
        m_commandBytes -= detachedBytes - carriedBytes;
    }
}

int NetworkingSocketsProbe::DialOptions(unsigned failures, SteamNetworkingConfigValue_t (&options)[2]) const
{
    options[0].SetPtr(k_ESteamNetworkingConfig_Callback_ConnectionStatusChanged,
        reinterpret_cast<void *>(&OnConnectionStatusChanged));
    // Limit the experiment to the first retry, never the original dial, later
    // exponential retries, an established connection, or a global Steam setting.
    if (!m_sync || failures != 1 || !m_redialTimeoutMs) return 1;
    options[1].SetInt32(k_ESteamNetworkingConfig_TimeoutInitial, static_cast<int32_t>(m_redialTimeoutMs));
    return 2;
}

void NetworkingSocketsProbe::DialClient(uint64_t steamId)
{
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    SteamNetworkingConfigValue_t options[2]{};
    const int count = DialOptions(m_sync ? m_dials.at(steamId).failures : 0, options);
    if (count == 2) InventorySync::TraceTransport("dial_timeout_ms", static_cast<int>(m_redialTimeoutMs));
    const auto dialAt = ProbeClock::now();
    const HSteamNetConnection connection = m_sockets->ConnectP2P(identity, VirtualPort, count, options);
    if (m_sync) InventorySync::TraceTransport("dial", connection != k_HSteamNetConnection_Invalid, dialAt);
    if (connection == k_HSteamNetConnection_Invalid)
    {
        Log("ConnectP2P failed", steamId);
        if (m_upgrade)
        {
            // No SDK Closed callback will follow a failed ConnectP2P call.
            // Tell the server immediately so it releases socketsRequested and
            // keeps serving this session over Messages.
            Publish(EventType::Closed, steamId, 0);
            return;
        }
        if (m_sync) Retry(steamId);
        return;
    }
    m_serverConnections[steamId] = connection;
    m_serverPeers[connection] = steamId;
    if (m_sync && !m_pollGroupFailed)
    {
        if (!m_pollGroup) m_pollGroup = m_sockets->CreatePollGroup();
        if (!m_pollGroup || !m_sockets->SetConnectionPollGroup(connection, m_pollGroup))
            DisablePollGroup();
        else InventorySync::TraceTransport("group_join");
    }
    TraceSocket("dial", connection);
    Log("server initiated P2P connection", steamId, connection);
}

void NetworkingSocketsProbe::OnConnectionStatusChanged(SteamNetConnectionStatusChangedCallback_t *info)
{
    if (!info) return;
    const auto callbackAt = ProbeClock::now();

    std::lock_guard callbackLock{ s_callbackMutex };
    NetworkingSocketsProbe *instance = s_instance.load(std::memory_order_acquire);
    if (!instance) return;

    std::lock_guard statusLock{ instance->m_statusChangeMutex };
    instance->m_statusChanges.push_back({ *info, callbackAt, ProbeClock::now(),
        InProbeWorkerPump ? PrecedingPumpGapUs : -1, InProbeWorkerPump });
}

void NetworkingSocketsProbe::ProcessStatusChanges()
{
    std::vector<StatusChange> changes;
    {
        std::lock_guard lock{ m_statusChangeMutex };
        changes.swap(m_statusChanges);
    }

    for (const StatusChange &change : changes)
        HandleConnectionStatusChanged(change);

    if (m_role != Role::Client || m_pendingIncoming.empty()) return;
    const uint64_t expectedPeer = s_expectedClientPeer.load(std::memory_order_acquire);
    const auto now = std::chrono::steady_clock::now();
    for (auto it = m_pendingIncoming.begin(); it != m_pendingIncoming.end();)
    {
        if (expectedPeer && expectedPeer == it->peer)
        {
            const auto pending = *it;
            it = m_pendingIncoming.erase(it);
            AcceptIncoming(pending.connection, pending.peer, pending.callbackAt);
        }
        else if ((expectedPeer && expectedPeer != it->peer)
            || now - it->started >= std::chrono::seconds{ 5 })
        {
            Log("closing P2P dialer that did not match a current GC handshake",
                it->peer, it->connection);
            m_sockets->CloseConnection(it->connection, 0, "GC handshake did not bind probe peer", false);
            it = m_pendingIncoming.erase(it);
        }
        else
        {
            ++it;
        }
    }
}

NetworkingSocketsProbe::Admission NetworkingSocketsProbe::IncomingSlot() const
{
    if (!m_allowIncoming) return Admission::NoTicket;
    if (!m_clientConnection) return Admission::Available;
    return m_bound ? Admission::Bound : Admission::Provisional;
}

bool NetworkingSocketsProbe::TryAcceptReplacement(HSteamNetConnection connection, uint64_t peer,
    ProbeClock::time_point callbackAt)
{
    if (!m_sync || IncomingSlot() != Admission::Provisional || m_clientPeer != peer
        || IsActive()) return false;
    // A redial can arrive while an unbound connection from the same game server
    // is still waiting for a route after its dialer timed out. It may also be a
    // late notification whose handle is already unusable. Attempt the new accept
    // first: if it fails, keep the existing provisional handle rather than
    // losing both. Only retire the old handle after the replacement succeeds.
    // This never replaces a bound session.
    const auto previous = m_clientConnection;
    TraceSocket("try_replace", previous, 0);
    AcceptIncoming(connection, peer, callbackAt);
    if (m_clientConnection != connection) return false;
    TraceSocket("retire_provisional", previous, 0);
    m_sockets->CloseConnection(previous, 0, "superseded by fresh redial", false);
    m_active.store(false, std::memory_order_release);
    m_bindDeadline = {};
    return true;
}

uint64_t NetworkingSocketsProbe::TraceNumber(HSteamNetConnection handle)
{
    if (!handle) return 0;
    for (uint64_t i = 0; i < m_traceHandles.size() && i < m_traceSequence; ++i)
    {
        const auto number = m_traceSequence - i;
        if (m_traceHandles[(number - 1) % m_traceHandles.size()] == handle) return number;
    }
    m_traceHandles[m_traceSequence % m_traceHandles.size()] = handle;
    return ++m_traceSequence;
}

void NetworkingSocketsProbe::TraceSocket(const char *stage, HSteamNetConnection handle, int result)
{
    if (!m_sync || !GetConfig().m_networkingSyncTrace) return;
    const auto number = TraceNumber(handle);
    const auto slot = TraceNumber(m_clientConnection);
    Platform::Print("SyncSocket: stage=%s us=%lld socket=%llu slot=%llu result=%d\n", stage,
        ProbeTimestamp(ProbeClock::now()), static_cast<unsigned long long>(number),
        static_cast<unsigned long long>(slot), result);
}

void NetworkingSocketsProbe::HandleConnectionStatusChanged(const StatusChange &change)
{
    const auto dispatchedAt = ProbeClock::now();
    if (m_stopping) return;
    const auto *info = &change.info;
    const auto state = info->m_info.m_eState;
    const auto peerId = info->m_info.m_identityRemote.GetSteamID64();

    if (m_sync && GetConfig().m_networkingSyncTrace)
    {
        TraceSocket("event", info->m_hConn, static_cast<int>(state));
        InventorySync::TraceTransport(change.viaWorkerPump ? "worker_event" : "external_event",
            static_cast<int>(state), change.callbackAt, dispatchedAt);
        if (state == k_ESteamNetworkingConnectionState_ClosedByPeer
            || state == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
        {
            TraceSocket("end", info->m_hConn, info->m_info.m_eEndReason);
            InventorySync::TraceTransport("closed", info->m_info.m_eEndReason, dispatchedAt, dispatchedAt);
        }
    }

    if (m_singleClose)
    {
        SteamNetConnectionInfo_t live{};
        const bool hasLive = m_sockets->GetConnectionInfo(info->m_hConn, &live);
        Platform::Print("NetworkingSocketsProbe: callback timing role=%s peer=%llu handle=%u event_old=%d event_state=%d event_end=%d live_state=%d live_end=%d worker_pump=%d pump_gap_us=%lld callback_us=%lld queued_us=%lld dispatch_us=%lld entry_to_queue_us=%lld queue_to_dispatch_us=%lld\n",
            m_role == Role::Client ? "client" : "server", peerId, info->m_hConn,
            static_cast<int>(info->m_eOldState), static_cast<int>(state), info->m_info.m_eEndReason,
            hasLive ? static_cast<int>(live.m_eState) : -1, hasLive ? live.m_eEndReason : 0,
            int(change.viaWorkerPump), change.precedingPumpGapUs, ProbeTimestamp(change.callbackAt),
            ProbeTimestamp(change.queuedAt),
            ProbeTimestamp(dispatchedAt), ProbeMicroseconds(change.queuedAt - change.callbackAt),
            ProbeMicroseconds(dispatchedAt - change.queuedAt));
    }

    if (m_role == Role::Client && info->m_info.m_hListenSocket == m_listenSocket
        && state == k_ESteamNetworkingConnectionState_Connecting)
    {
        const uint64_t expectedPeer = s_expectedClientPeer.load(std::memory_order_acquire);
        if (!info->m_info.m_identityRemote.GetSteamID().BGameServerAccount())
        {
            TraceSocket("reject_identity", info->m_hConn);
            Log("rejected P2P dialer that is not a game-server identity", peerId, info->m_hConn);
            m_sockets->CloseConnection(info->m_hConn, 0, "unexpected GC probe peer", false);
            return;
        }
        if (m_sync)
        {
            // No Messages bootstrap. Let the peer present a current game ticket,
            // but never release inventory merely because Steam accepted a socket.
            const auto admission = IncomingSlot();
            if (admission == Admission::Available)
            {
                AcceptIncoming(info->m_hConn, peerId, change.callbackAt);
                return;
            }
            if (admission == Admission::Provisional && m_clientPeer == peerId)
            {
                if (TryAcceptReplacement(info->m_hConn, peerId, change.callbackAt)) return;
                if (IsActive())
                {
                    TraceSocket("reject_connected_provisional", info->m_hConn);
                    m_sockets->CloseConnection(info->m_hConn, 0, "no available game join", false);
                }
                return;
            }
            if (GetConfig().m_networkingSyncTrace)
            {
                SteamNetConnectionInfo_t current{};
                const int live = m_clientConnection && m_sockets->GetConnectionInfo(m_clientConnection, &current)
                    ? static_cast<int>(current.m_eState) : -1;
                TraceSocket("slot_state", info->m_hConn, live);
                TraceSocket(admission == Admission::NoTicket ? "reject_no_ticket" :
                    admission == Admission::Bound ? "reject_bound" : "reject_provisional",
                    info->m_hConn, int(m_clientConnection && m_clientPeer == peerId));
            }
            m_sockets->CloseConnection(info->m_hConn, 0, "no available game join", false);
            return;
        }
        if (!expectedPeer)
        {
            m_pendingIncoming.push_back({ info->m_hConn, peerId, ProbeClock::now(), change.callbackAt });
            Log("deferring incoming P2P until the GC handshake identifies the server", peerId, info->m_hConn);
            return;
        }
        if (peerId != expectedPeer)
        {
            Log("rejected P2P dialer that differs from the authenticated GC server", peerId, info->m_hConn);
            m_sockets->CloseConnection(info->m_hConn, 0, "unexpected GC probe peer", false);
            return;
        }

        AcceptIncoming(info->m_hConn, peerId, change.callbackAt);
        return;
    }

    if (state == k_ESteamNetworkingConnectionState_Connected)
    {
        if (m_role == Role::Client)
        {
            if (m_clientConnection != info->m_hConn) return;
            const uint64_t expectedPeer = s_expectedClientPeer.load(std::memory_order_acquire);
            if (!info->m_info.m_identityRemote.GetSteamID().BGameServerAccount()
                || (!m_sync && expectedPeer && peerId != expectedPeer))
            {
                Log("closed connected probe with unexpected Steam identity", peerId, info->m_hConn);
                m_sockets->CloseConnection(info->m_hConn, 0, "unexpected GC probe peer", false);
                return;
            }
            m_clientConnection = info->m_hConn;
            m_clientPeer = peerId;
            m_active.store(true, std::memory_order_release);
            Log("client P2P probe connected", peerId, info->m_hConn);
            if (m_sync) m_bindDeadline = ProbeClock::now() + std::chrono::seconds{ 10 };
        }
        else
        {
            auto it = m_serverPeers.find(info->m_hConn);
            if (it == m_serverPeers.end()) return;
            m_active.store(true, std::memory_order_release);
            Log("server P2P probe connected", it->second, info->m_hConn);
            if (m_sync)
            {
                m_dials.at(it->second).failures = 0;
                Publish(EventType::Connected, it->second, info->m_hConn);
            }
            SendPing(info->m_hConn);
        }
        return;
    }

    if (state == k_ESteamNetworkingConnectionState_ClosedByPeer
        || state == k_ESteamNetworkingConnectionState_ProblemDetectedLocally)
    {
        Log(info->m_info.m_szEndDebug, peerId, info->m_hConn);
        if (m_role == Role::Client && m_clientConnection == info->m_hConn)
        {
            if (m_bound && m_pauseOnClose) MaybePauseCallbacks(true);
            m_bound = false;
            m_clientConnection = 0;
            m_clientPeer = 0;
            m_active.store(false, std::memory_order_release);
        }
        else
        {
            auto peer = m_serverPeers.find(info->m_hConn);
            if (peer != m_serverPeers.end())
            {
                if (m_sync)
                {
                    Publish(EventType::Closed, peer->second, info->m_hConn);
                    Retry(peer->second);
                }
                else if (m_singleClose && !m_singleCloseFired
                    && state == k_ESteamNetworkingConnectionState_ClosedByPeer
                    && info->m_info.m_eEndReason == SingleCloseReason)
                {
                    m_singleCloseFired = true;
                    m_singleRedialPeer = peer->second;
                    m_singleCloseObservedAt = ProbeClock::now();
                    m_singleRedialAt = m_singleCloseObservedAt + m_singleRedialDelay;
                    Log("single-close ClosedByPeer; scheduling one redial", peer->second, info->m_hConn);
                }
                m_serverConnections.erase(peer->second);
                m_lastPingByPeer.erase(peer->second);
                m_serverPeers.erase(peer);
                m_active.store(!m_serverConnections.empty(), std::memory_order_release);
            }
        }
        m_sockets->CloseConnection(info->m_hConn, 0, nullptr, false);
    }
}

void NetworkingSocketsProbe::MaybePauseCallbacks(bool boundClose)
{
    if (!m_pauseCallbacksMs || m_pauseOnClose != boundClose || (m_sync && m_pauseStarted)) return;
    const int64_t until = SteadyClockNanoseconds() + static_cast<int64_t>(m_pauseCallbacksMs) * 1000000;
    s_pauseUntilTicks.store(until, std::memory_order_release);
    m_pauseAnnounced = true;
    m_pauseStarted = true;
    InventorySync::TraceTransport("client_host_pause", static_cast<int>(m_pauseCallbacksMs));
    Log("pausing normal SteamAPI_RunCallbacks while the GC worker services Sockets");
}

void NetworkingSocketsProbe::AcceptIncoming(HSteamNetConnection connection, uint64_t peer,
    ProbeClock::time_point callbackAt)
{
    MaybePauseCallbacks(false);

    const bool logAccept = m_singleClose;
    SteamNetConnectionInfo_t before{};
    const bool hadInfo = logAccept && m_sockets->GetConnectionInfo(connection, &before);
    const auto acceptAt = ProbeClock::now();
    SteamNetConnectionInfo_t incoming{};
    TraceSocket("accept_state", connection,
        m_sockets->GetConnectionInfo(connection, &incoming) ? static_cast<int>(incoming.m_eState) : -1);
    const EResult accepted = m_sockets->AcceptConnection(connection);
    if (m_sync) InventorySync::TraceTransport("accept", static_cast<int>(accepted), acceptAt);
    TraceSocket("accept", connection, static_cast<int>(accepted));
    if (logAccept)
    {
        const auto acceptDone = ProbeClock::now();
        SteamNetConnectionInfo_t after{};
        const bool hasInfo = m_sockets->GetConnectionInfo(connection, &after);
        Platform::Print("NetworkingSocketsProbe: %s AcceptConnection result=%d before=%d before_end=%d after=%d end_reason=%d peer=%llu handle=%u accept_us=%lld callback_to_accept_us=%lld call_us=%lld\n",
            m_singleCloseFired ? "redial" : "initial", static_cast<int>(accepted),
            hadInfo ? static_cast<int>(before.m_eState) : -1, hadInfo ? before.m_eEndReason : 0,
            hasInfo ? static_cast<int>(after.m_eState) : -1, hasInfo ? after.m_eEndReason : 0,
            peer, connection, ProbeTimestamp(acceptAt), ProbeMicroseconds(acceptAt - callbackAt),
            ProbeMicroseconds(acceptDone - acceptAt));
    }
    if (accepted != k_EResultOK)
    {
        SteamNetConnectionInfo_t after{};
        TraceSocket("accept_failed_state", connection,
            m_sockets->GetConnectionInfo(connection, &after) ? static_cast<int>(after.m_eState) : -1);
        Log("AcceptConnection failed", peer, connection);
        m_sockets->CloseConnection(connection, 0, "probe accept failed", false);
        return;
    }

    m_clientConnection = connection;
    m_clientPeer = peer;
    Log(m_sync ? "accepted provisional game-server socket; awaiting ticket"
               : "accepted authenticated game-server P2P probe", peer, connection);
}

void NetworkingSocketsProbe::DisablePollGroup()
{
    // Keep all peers on one receive path even when attaching a later
    // connection fails. Destroying the group does not close the connections.
    if (m_pollGroup) m_sockets->DestroyPollGroup(std::exchange(m_pollGroup, 0));
    m_pollGroupFailed = true;
    Log("poll group unavailable; polling individual Sockets connections");
}

int NetworkingSocketsProbe::ReceiveCapacity(int requested)
{
    if (!m_sync || m_role != Role::Server) return requested;
    // The worker is the sole producer. The host can only free capacity while
    // we're in Steam. Never hold this mutex across a Steam call, or consume
    // reliable messages that we cannot publish to a temporarily stalled host.
    std::lock_guard lock{ m_eventMutex };
    if (m_events.size() >= MaxQueuedEvents) return 0;
    // Payloads are bounded individually but may be as large as MaxPacketBytes.
    // Reserve for the worst-case accepted message rather than average traffic.
    const size_t packets = (InventorySync::MaxPendingBytes - m_eventBytes) / InventorySync::MaxPacketBytes;
    return static_cast<int>(std::min({ static_cast<size_t>(requested), MaxQueuedEvents - m_events.size(), packets }));
}

void NetworkingSocketsProbe::ReceiveMessages()
{
    auto receive = [this](HSteamNetConnection single, uint64_t singlePeer)
    {
        SteamNetworkingMessage_t *messages[8]{};
        for (int left = 32; left > 0;)
        {
            const int capacity = ReceiveCapacity(std::min(left, 8));
            if (!capacity) break;
            const int count = m_pollGroup ? m_sockets->ReceiveMessagesOnPollGroup(m_pollGroup, messages, capacity)
                                          : m_sockets->ReceiveMessagesOnConnection(single, messages, capacity);
            if (count < 0 && m_pollGroup) DisablePollGroup();
            if (count <= 0) break;
            left -= count;
            for (int i = 0; i < count; ++i)
            {
                SteamNetworkingMessage_t *message = messages[i];
                const auto connection = m_pollGroup ? message->m_conn : single;
                auto peer = singlePeer;
                if (m_pollGroup)
                {
                    const auto it = m_serverPeers.find(connection);
                    if (it == m_serverPeers.end())
                    {
                        message->Release();
                        continue;
                    }
                    peer = it->second;
                }
                if (message->GetSize() == sizeof(ProbeFrame))
                {
                    ProbeFrame frame{};
                    memcpy(&frame, message->GetData(), sizeof(frame));
                    if (frame.magic == ProbeMagic)
                    {
                        if (m_role == Role::Client && frame.type == ProbePing)
                        {
                            Log("client worker received probe ping", peer, connection);
                            SendPong(connection, frame.sequence);
                        }
                        else if (m_role == Role::Server && frame.type == ProbePong)
                        {
                            const auto it = m_sentPings.find(frame.sequence);
                            if (it != m_sentPings.end())
                            {
                                const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - it->second).count();
                                m_sentPings.erase(it);
                                Platform::Print("NetworkingSocketsProbe: pong from %llu on connection %u after %lld ms\n",
                                    peer, connection, static_cast<long long>(elapsed));
                            }
                        }
                    }
                }
                else if (m_sync && message->GetSize() >= 18 && message->GetSize() <= InventorySync::MaxPacketBytes)
                {
                    Publish(EventType::Payload, peer, connection, message->GetData(), message->GetSize());
                }
                message->Release();
            }
            if (count < capacity) break;
        }
    };

    if (m_role == Role::Client)
    {
        if (m_clientConnection && (!m_sync || IsActive())) receive(m_clientConnection, m_clientPeer);
    }
    else if (m_pollGroup)
    {
        if (!m_serverConnections.empty()) receive(0, 0);
    }
    else
    {
        for (const auto &[peer, connection] : m_serverConnections)
            receive(connection, peer);
    }
}

void NetworkingSocketsProbe::Publish(EventType type, uint64_t peer, HSteamNetConnection handle,
    const void *data, uint32_t size)
{
    std::lock_guard lock{ m_eventMutex };
    // Never drop lifecycle events behind a burst of payloads. Unacknowledged
    // batches and handshakes can be retried if the game thread stalls.
    if (type == EventType::Payload && (m_events.size() >= MaxQueuedEvents || m_eventBytes + size > InventorySync::MaxPendingBytes)) return;
    uint64_t epoch = 0;
    uint64_t attempt = 0;
    if (m_role == Role::Server)
    {
        const auto dial = m_dials.find(peer);
        if (dial != m_dials.end())
        {
            epoch = dial->second.epoch;
            attempt = dial->second.attempt;
        }
    }
    auto &event = m_events.emplace_back(SocketEvent{ type, peer, epoch, handle });
    event.attempt = attempt;
    if (size)
    {
        const auto *bytes = static_cast<const uint8_t *>(data);
        event.payload.assign(bytes, bytes + size);
        m_eventBytes += size;
    }
}

std::vector<NetworkingSocketsProbe::SocketEvent> NetworkingSocketsProbe::Drain()
{
    std::vector<SocketEvent> events;
    std::lock_guard lock{ m_eventMutex };
    events.swap(m_events);
    m_eventBytes = 0;
    return events;
}

EResult NetworkingSocketsProbe::QueueSend(uint64_t peer, HSteamNetConnection handle, const void *data,
    uint32_t size, bool priority)
{
    if (!handle) return k_EResultNoConnection;
    std::lock_guard lock{ m_commandMutex };
    if (size > InventorySync::MaxPacketBytes || m_commandBytes + size > InventorySync::MaxPendingBytes)
        return k_EResultLimitExceeded;
    const auto *bytes = static_cast<const uint8_t *>(data);
    m_commands.push_back({ CommandType::Send, peer, 0, handle, priority, { bytes, bytes + size } });
    m_commandBytes += size;
    return k_EResultOK;
}

void NetworkingSocketsProbe::Interrupt(uint64_t peer, HSteamNetConnection handle)
{
    std::lock_guard lock{ m_commandMutex };
    m_commands.push_back({ CommandType::Interrupt, peer, 0, handle });
}

void NetworkingSocketsProbe::Retry(uint64_t peer)
{
    auto &dial = m_dials.at(peer);
    auto delay = dial.failures ? std::chrono::milliseconds{ 2000 << std::min(dial.failures, 4u) } : m_singleRedialDelay;
    ++dial.failures;
    dial.retryAt = ProbeClock::now() + delay;
    InventorySync::TraceTransport("retry", static_cast<int>(delay.count()));
    Platform::Print("NetworkingSocketsProbe: retry peer=%llu attempt=%u delay_ms=%lld\n",
        peer, dial.failures, static_cast<long long>(delay.count()));
}

void NetworkingSocketsProbe::ServiceSync(ProbeClock::time_point now)
{
    if (m_role == Role::Client)
    {
        if (IsActive() && !m_bound && now >= m_bindDeadline) CloseClient();
        return;
    }
    // One dial per tick. A retry that already failed yields to a peer that has
    // never connected, and a redial storm cannot rebuild every session at once.
    // Upgrade sessions dial only on a fresh Ready offer and never redial on
    // their own; they keep a working Messages fallback.
    const DialState *best = nullptr;
    uint64_t bestPeer = 0;
    for (const auto &entry : m_dials)
    {
        const auto &dial = entry.second;
        if (m_upgrade && !dial.offered) continue;
        if (m_serverConnections.contains(entry.first) || now < dial.retryAt) continue;
        if (!best || dial.failures < best->failures
            || (dial.failures == best->failures && dial.retryAt < best->retryAt))
        {
            best = &dial;
            bestPeer = entry.first;
        }
    }
    if (best)
    {
        // Consume the offer before dialling so a synchronous failure cannot
        // make the next tick dial it again without a new offer.
        m_dials[bestPeer].offered = false;
        DialClient(bestPeer);
    }
}

void NetworkingSocketsProbe::AllowIncoming(bool allow)
{
    std::lock_guard<std::recursive_mutex> clientLock{ m_clientMutex };
    m_allowIncoming = allow;
    if (!allow) CloseClient();
}

void NetworkingSocketsProbe::BindClient(uint64_t peer)
{
    std::lock_guard<std::recursive_mutex> clientLock{ m_clientMutex };
    m_bound = IsActive() && peer == m_clientPeer;
    TraceSocket("bind", m_clientConnection, m_bound);
    InventorySync::TraceTransport("bind", m_bound);
    if (m_bound) Log("bound Sockets session to game ticket", peer, m_clientConnection);
}

void NetworkingSocketsProbe::CloseClient()
{
    std::lock_guard<std::recursive_mutex> clientLock{ m_clientMutex };
    if (m_clientConnection) TraceSocket("release", m_clientConnection, m_bound);
    if (m_clientConnection) m_sockets->CloseConnection(m_clientConnection, 0, "game ticket unavailable", false);
    m_clientConnection = 0;
    m_clientPeer = 0;
    m_bound = false;
    m_active.store(false, std::memory_order_release);
}

EResult NetworkingSocketsProbe::SendClient(uint64_t peer, const void *data, uint32_t size)
{
    std::lock_guard<std::recursive_mutex> clientLock{ m_clientMutex };
    if (!m_bound || !IsActive() || m_clientPeer != peer) return k_EResultNoConnection;
    return m_sockets->SendMessageToConnection(m_clientConnection, data, size, k_nSteamNetworkingSend_Reliable, nullptr);
}

void NetworkingSocketsProbe::SendPing(HSteamNetConnection connection)
{
    ProbeFrame frame{ ProbeMagic, ProbePing, {}, ++m_nextSequence };
    const EResult result = m_sockets->SendMessageToConnection(connection, &frame, sizeof(frame),
        k_nSteamNetworkingSend_Reliable, nullptr);
    if (result == k_EResultOK)
    {
        const auto now = std::chrono::steady_clock::now();
        m_sentPings[frame.sequence] = now;
        for (const auto &[peer, handle] : m_serverConnections)
            if (handle == connection) m_lastPingByPeer[peer] = now;
        Log("sent worker-thread probe ping", 0, connection);
    }
    else
    {
        Log("probe ping send failed", 0, connection);
    }
}

void NetworkingSocketsProbe::SendPong(HSteamNetConnection connection, uint64_t sequence)
{
    ProbeFrame frame{ ProbeMagic, ProbePong, {}, sequence };
    const EResult result = m_sockets->SendMessageToConnection(connection, &frame, sizeof(frame),
        k_nSteamNetworkingSend_Reliable, nullptr);
    if (result == k_EResultOK)
        Log("client worker sent probe pong", m_clientPeer, connection);
    else
        Log("probe pong send failed", m_clientPeer, connection);
}

void NetworkingSocketsProbe::ClosePeer(uint64_t steamId, const char *reason)
{
    auto it = m_serverConnections.find(steamId);
    if (it == m_serverConnections.end()) return;
    const HSteamNetConnection connection = it->second;
    m_serverConnections.erase(it);
    m_serverPeers.erase(connection);
    m_lastPingByPeer.erase(steamId);
    m_sockets->CloseConnection(connection, 0, reason, false);
    m_active.store(!m_serverConnections.empty(), std::memory_order_release);
}

void NetworkingSocketsProbe::Log(const char *message, uint64_t peer, HSteamNetConnection connection) const
{
    Platform::Print("NetworkingSocketsProbe: %s (role=%s peer=%llu handle=%u)\n",
        message, m_role == Role::Client ? "client" : "server", peer, connection);
}
