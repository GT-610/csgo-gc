#include "stdafx.h"
#include "networking_server.h"
#include "gc_shared.h"
#include "config.h"

constexpr uint32_t MaxConnectAttempts = 6;
// The provisional client socket waits 10 s for CONNECT. Probe at 0, 2 and 6 s;
// an idle, already bound client need not send any inventory in response.
constexpr uint32_t MaxSocketRecoveryAttempts = 3;
constexpr std::chrono::seconds ConnectRetryIdleDelay{ 60 };

static std::chrono::seconds ConnectRetryDelay(uint32_t attempts)
{
    std::chrono::seconds delay{ 2 };
    for (uint32_t i = 1; i < attempts && delay < std::chrono::seconds{ 30 }; ++i)
        delay *= 2;
    return std::min(delay, std::chrono::seconds{ 30 });
}

static uint64_t NewInstanceId()
{
    std::random_device random;
    uint64_t value = (uint64_t{ random() } << 32) | random();
    return value ? value : 1;
}

NetworkingServer::NetworkingServer(ISteamNetworkingMessages *networkingMessages,
    ISteamNetworkingSockets *sockets, ISteamNetworkingUtils *utils,
    bool probeEnabled, uint32_t pauseCallbacksMs, bool singleClose, uint32_t redialDelayMs, bool sync)
    : m_networkingMessages{ networkingMessages }
    , m_instance{ NewInstanceId() }
    , m_sessionRequest{ this, &NetworkingServer::OnSessionRequest }
    , m_sessionFailed{ this, &NetworkingServer::OnSessionFailed }
{
    m_socketsProbe.Configure(sockets, utils, probeEnabled, pauseCallbacksMs, singleClose, redialDelayMs, sync);
}

uint64_t NetworkingServer::TransportGeneration(uint64_t steamId) const
{
    auto it = m_clients.find(steamId);
    return it == m_clients.end() ? 0 : it->second.transportGeneration;
}

uint64_t NetworkingServer::CacheGeneration(uint64_t steamId) const
{
    return CacheSyncId(steamId).generation;
}

InventorySync::SyncId NetworkingServer::CacheSyncId(uint64_t steamId) const
{
    auto it = m_clients.find(steamId);
    return it == m_clients.end() ? InventorySync::SyncId{} : it->second.cacheSyncId;
}

uint64_t NetworkingServer::CacheRevision(uint64_t steamId) const
{
    auto it = m_clients.find(steamId);
    return it == m_clients.end() ? 0 : it->second.cacheRevision;
}

bool NetworkingServer::CacheReady(uint64_t steamId) const
{
    auto it = m_clients.find(steamId);
    return it != m_clients.end() && it->second.cacheReady;
}

void NetworkingServer::DrainSockets(SharedGC &gc)
{
    if (!m_socketsProbe.SyncEnabled()) return;
    using Type = NetworkingSocketsProbe::EventType;
    for (const auto &event : m_socketsProbe.Drain())
    {
        const auto it = m_clients.find(event.peer);
        if (it == m_clients.end() || it->second.authEpoch != event.epoch) continue;
        auto &session = it->second;
        if (event.type == Type::Connected)
        {
            const auto now = std::chrono::steady_clock::now();
            session.socket = event.handle;
            session.connectAttempts = 0;
            session.transportRecoveryPending = session.cacheReady;
            SendConnectMessage(event.peer, session, now);
            continue;
        }
        if (event.handle != session.socket) continue;
        if (event.type == Type::Closed)
        {
            session.socket = 0;
            session.transportGeneration = ++m_nextTransportGeneration;
            continue;
        }
        const auto size = static_cast<uint32_t>(event.payload.size());
        GCMessageRead message{ 0, event.payload.data(), size };
        if (!message.IsValid()) continue;
        if (message.TypeMasked() == k_EMsgNetworkInventoryBatch && !session.cacheReady
            && !m_droppedSnapshot && GetConfig().m_networkingSocketsProbeDropFirstSnapshot)
        {
            InventorySync::Batch batch;
            if (InventorySync::ReadBatch(message, batch) && batch.id == session.cacheSyncId && batch.full)
            {
                m_droppedSnapshot = true;
                Platform::Print("NetworkingServer: dropping first Sockets snapshot before validation handle=%u generation=%llu revision=%llu\n",
                    event.handle, session.cacheSyncId.generation, session.cacheRevision);
                m_socketsProbe.Interrupt(event.peer, event.handle);
                session.socket = 0;
                session.transportGeneration = ++m_nextTransportGeneration;
                continue;
            }
        }
        if (HandleIncomingMessage(event.peer, event.payload.data(), size))
            gc.PostToGC(GCEvent::NetMessage, event.peer, event.payload.data(), size, session.cacheSyncId.generation);
    }
}

bool NetworkingServer::ReceiveMessage(SteamNetworkingMessage_t *&message)
{
    if (m_socketsProbe.SyncEnabled()) return false;
    // A dropped/internal message must not stop polling other peers on the channel.
    while (m_networkingMessages->ReceiveMessagesOnChannel(NetMessageChannel, &message, 1))
    {
        if (message->GetSize() >= 0 && HandleIncomingMessage(message->m_identityPeer.GetSteamID64(),
            message->GetData(), static_cast<uint32_t>(message->GetSize()))) return true;
        message->Release();
    }
    return false;
}

bool NetworkingServer::HandleIncomingMessage(uint64_t steamId, const void *data, uint32_t size)
{
    auto it = m_clients.find(steamId);
    if (it == m_clients.end() || size > InventorySync::MaxPacketBytes) return false;
    auto &session = it->second;
    GCMessageRead message{ 0, data, size };
    if (!message.IsValid()) return false;
    if (!message.IsProtobuf() && message.TypeUnmasked() == k_EMsgNetworkInventoryResync)
    {
        InventorySync::SyncId id;
        const bool valid = InventorySync::ReadResyncRequest(message, id);
        const auto now = std::chrono::steady_clock::now();
        if (valid && id == session.cacheSyncId && now >= session.nextResync)
        {
            InvalidateCache(steamId, session, "client requested resync");
            session.nextResync = now + std::chrono::seconds{ 2 };
            SendConnectMessage(steamId, session, now);
        }
        else if (valid && id.instance == session.cacheSyncId.instance && id.generation <= session.cacheSyncId.generation
            && now >= session.nextConnect)
        {
            // A repeat request for the preceding generation reuses this handshake.
            SendConnectMessage(steamId, session, now);
        }
        return false;
    }
    if (!message.IsProtobuf() && message.TypeUnmasked() == k_EMsgNetworkInventoryBatch)
    {
        InventorySync::Batch batch;
        if (!InventorySync::ReadBatch(message, batch) || batch.id != session.cacheSyncId
            || session.protocol == Protocol::Legacy) return false;
        if (session.cacheReady && batch.revision <= session.cacheRevision)
        {
            // A replay for the retained cache shows the peer can send inventory again.
            session.transportRecoveryPending = false;
            SendStatus(steamId, session, std::chrono::steady_clock::now());
            return false;
        }
        if ((!session.cacheReady && !batch.full)
            || (session.cacheReady && batch.baseRevision != session.cacheRevision))
        {
            InvalidateCache(steamId, session, "missing baseline or revision gap");
            SendConnectMessage(steamId, session, std::chrono::steady_clock::now());
            return false;
        }
        // A batch for the current baseline shows that the peer can send again.
        // The worker still validates the bodies before any revision is committed.
        session.transportRecoveryPending = false;
        return true;
    }
    if (message.IsProtobuf() && InventorySync::IsSOCacheMessage(message.TypeUnmasked()))
    {
        if (m_socketsProbe.SyncEnabled() || session.protocol == Protocol::Versioned) return false;
        if (message.TypeUnmasked() == k_ESOMsg_CacheSubscribed)
            session.legacySnapshotReceived = true;
        // The worker and host preserve receive order. Early deltas can be
        // validated now, but only a committed snapshot lets them reach the game.
        if (!session.cacheReady && !session.legacySnapshotReceived) return false;
    }
    return true;
}

static EResult SendMessageToUser(ISteamNetworkingMessages *networkingMessages, uint64_t steamId,
    const void *data, uint32_t size, int flags)
{
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    EResult result = networkingMessages->SendMessageToUser(identity, data, size, flags, NetMessageChannel);
    if (result != k_EResultOK)
        Platform::Print("SendMessageToUser failed for %llu: %d\n", steamId, static_cast<int>(result));
    return result;
}

void NetworkingServer::InvalidateCache(uint64_t steamId, ClientSession &session, const char *reason)
{
    const auto previous = session.cacheSyncId.generation;
    const auto revision = session.cacheRevision;
    session.cacheSyncId = { m_instance, ++m_nextCacheGeneration };
    session.cacheReady = false;
    session.transportRecoveryPending = false;
    session.legacySnapshotReceived = false;
    session.cacheRevision = 0;
    session.connectAttempts = 0;
    session.nextConnect = std::chrono::steady_clock::now();
    Platform::Print("NetworkingServer: %s for %llu (transport generation %llu, cache generation %llu -> %llu, previous revision %llu)\n",
        reason, steamId, session.transportGeneration, previous, session.cacheSyncId.generation, revision);
    // Preserve a negotiated protocol until EndAuthSession; never silently downgrade.
}

EResult NetworkingServer::SendControl(uint64_t steamId, const ClientSession &session, const GCMessageWrite &message)
{
    if (m_socketsProbe.SyncEnabled())
        return m_socketsProbe.QueueSend(steamId, session.socket, message.Data(), message.Size());
    return SendMessageToUser(m_networkingMessages, steamId, message.Data(), message.Size(), NetMessageHandshakeSendFlags);
}

void NetworkingServer::SendConnectMessage(uint64_t steamId, ClientSession &session,
    std::chrono::steady_clock::time_point now)
{
    GCMessageWrite message{ k_EMsgNetworkConnect };
    message.WriteUint32(static_cast<uint32_t>(session.ticket.size()));
    if (!session.ticket.empty())
        message.WriteData(session.ticket.data(), static_cast<uint32_t>(session.ticket.size()));
    InventorySync::WriteConnectExtension(message, session.cacheSyncId);
    EResult result = SendControl(steamId, session, message);
    if (!m_socketsProbe.SyncEnabled() && result == k_EResultNoConnection)
    {
        SteamNetworkingIdentity identity;
        identity.SetSteamID64(steamId);
        m_networkingMessages->CloseSessionWithUser(identity);
    }
    if (session.transportRecoveryPending && result == k_EResultOK)
    {
        // Queueing CONNECT does not mean the client bound this socket. Repeat
        // the retained revision with each probe, always after the handshake.
        if (m_socketsProbe.SyncEnabled()) SendStatus(steamId, session, now);
        else session.nextStatus = now;
        Platform::Print("NetworkingServer: queued transport recovery handshake for %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
            steamId, session.transportGeneration, session.cacheSyncId.generation, session.cacheRevision);
    }
    if (!session.cacheReady && session.connectAttempts == 0)
        Platform::Print("NetworkingServer: requesting full SOCache from %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
            steamId, session.transportGeneration, session.cacheSyncId.generation, session.cacheRevision);
    else if (!session.cacheReady && session.connectAttempts == MaxConnectAttempts - 1)
        Platform::Print("NetworkingServer: %llu exhausted fast probes (transport generation %llu); continuing every 60s\n",
            steamId, session.transportGeneration);
    if (session.connectAttempts < MaxConnectAttempts) ++session.connectAttempts;
    const auto recoveryLimit = m_socketsProbe.SyncEnabled() ? MaxSocketRecoveryAttempts : MaxConnectAttempts;
    if (session.transportRecoveryPending && session.connectAttempts >= recoveryLimit)
    {
        session.transportRecoveryPending = false;
        Platform::Print("NetworkingServer: %llu exhausted transport recovery probes; retaining cache generation %llu\n",
            steamId, session.cacheSyncId.generation);
    }
    session.nextConnect = now + (session.connectAttempts >= MaxConnectAttempts
        ? ConnectRetryIdleDelay : ConnectRetryDelay(session.connectAttempts));
}

void NetworkingServer::SendStatus(uint64_t steamId, ClientSession &session,
    std::chrono::steady_clock::time_point now)
{
    auto message = InventorySync::BuildStatus({ session.cacheSyncId, session.cacheRevision, session.cacheReady });
    const auto result = SendControl(steamId, session, message);
    if (m_socketsProbe.SyncEnabled())
        Platform::Print("NetworkingServer: Sockets status peer=%llu handle=%u instance=%llu generation=%llu revision=%llu queue_result=%d\n",
            steamId, session.socket, session.cacheSyncId.instance, session.cacheSyncId.generation, session.cacheRevision, int(result));
    else if (m_socketsProbe.SingleCloseEnabled())
    {
        Platform::Print("NetworkingServer: Messages status for %llu (transport generation %llu, cache instance %llu, cache generation %llu, revision %llu, ready %d, recovery pending %d, send result %d)\n",
            steamId, session.transportGeneration, session.cacheSyncId.instance, session.cacheSyncId.generation,
            session.cacheRevision, int(session.cacheReady), int(session.transportRecoveryPending), static_cast<int>(result));
    }
    session.nextStatus = now + ConnectRetryIdleDelay;
}

void NetworkingServer::Update(std::chrono::steady_clock::time_point now)
{
    for (auto &[steamId, session] : m_clients)
    {
        if (m_socketsProbe.SyncEnabled() && !session.socket) continue;
        if ((!session.cacheReady || session.transportRecoveryPending) && now >= session.nextConnect) SendConnectMessage(steamId, session, now);
        else if (session.cacheReady && session.protocol == Protocol::Versioned && now >= session.nextStatus)
            SendStatus(steamId, session, now);
    }
}

void NetworkingServer::ClientConnected(uint64_t steamId, const void *ticket, uint32_t ticketSize)
{
    auto [it, inserted] = m_clients.try_emplace(steamId);
    auto &session = it->second;
    // Standard Steam pairs successful BeginAuthSession/EndAuthSession. This branch
    // is defensive for direct callers, not an expected duplicate Steam auth flow.
    if (!inserted) Platform::Print("Refreshing GC session for %llu\n", steamId);
    session.ticket.clear();
    if (ticket && ticketSize)
    {
        const auto *bytes = static_cast<const uint8_t *>(ticket);
        session.ticket.assign(bytes, bytes + ticketSize);
    }
    session.protocol = Protocol::Unknown;
    session.transportGeneration = ++m_nextTransportGeneration;
    session.transportRecoveryPending = false;
    InvalidateCache(steamId, session, "auth session started");
    session.authEpoch = session.transportGeneration;
    session.socket = 0;
    if (!m_socketsProbe.SyncEnabled()) SendConnectMessage(steamId, session, std::chrono::steady_clock::now());
    m_socketsProbe.ConnectToClient(steamId, session.authEpoch);
}

void NetworkingServer::ClientDisconnected(uint64_t steamId)
{
    if (!m_clients.erase(steamId)) return;
    m_socketsProbe.DisconnectClient(steamId);
    if (m_socketsProbe.SyncEnabled()) return;
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    m_networkingMessages->CloseChannelWithUser(identity, NetMessageChannel);
}

void NetworkingServer::ResetSOCache(uint64_t steamId)
{
    for (auto &[peer, session] : m_clients)
        if (!steamId || peer == steamId) InvalidateCache(peer, session, "game requested cache reset");
}

void NetworkingServer::RejectSync(const EventData &event)
{
    auto it = m_clients.find(event.id);
    if (it != m_clients.end() && event.generation == it->second.cacheSyncId.generation)
    {
        // Do not spin on a peer whose projected cache is persistently invalid.
        InvalidateCache(event.id, it->second, "cache batch failed validation");
        it->second.nextConnect += ConnectRetryIdleDelay;
        it->second.nextResync = it->second.nextConnect;
    }
}

bool NetworkingServer::DeliverValidatedEvent(const EventData &event,
    const std::function<void(uint32_t, std::vector<uint8_t> &&)> &deliver)
{
    auto it = m_clients.find(event.id);
    if (it == m_clients.end() || !event.generation || event.generation != it->second.cacheSyncId.generation)
        return false;
    auto &session = it->second;
    GCMessageRead message{ 0, event.buffer.data(), static_cast<uint32_t>(event.buffer.size()) };
    if (!message.IsValid()) return false;
    if (!message.IsProtobuf() && message.TypeUnmasked() == k_EMsgNetworkInventoryBatch)
    {
        InventorySync::Batch batch;
        if (!InventorySync::ReadBatch(message, batch) || batch.id != session.cacheSyncId
            || session.protocol == Protocol::Legacy) return false;
        if (session.cacheReady && batch.revision <= session.cacheRevision)
        {
            SendStatus(event.id, session, std::chrono::steady_clock::now());
            return false;
        }
        if (batch.full ? session.cacheReady : (!session.cacheReady || batch.baseRevision != session.cacheRevision))
            return false;
        // Called on the host thread: no callbacks consume half a batch before this
        // loop finishes. ACK means queued, not that server.dll applied the objects.
        for (auto &payload : batch.messages)
        {
            GCMessageRead inner{ 0, payload.data(), static_cast<uint32_t>(payload.size()) };
            deliver(inner.TypeMasked(), std::move(payload));
        }
        session.protocol = Protocol::Versioned;
        session.cacheReady = true;
        session.cacheRevision = batch.revision;
        if (batch.full)
            Platform::Print("NetworkingServer: queued versioned SOCache from %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
                event.id, session.transportGeneration, session.cacheSyncId.generation, session.cacheRevision);
        SendStatus(event.id, session, std::chrono::steady_clock::now());
        return true;
    }
    if (!message.IsProtobuf() && message.TypeUnmasked() != k_EMsgNetworkMusicKitMVPState) return false;
    if (message.IsProtobuf() && InventorySync::IsSOCacheMessage(message.TypeUnmasked()))
    {
        if (session.protocol == Protocol::Versioned) return false;
        if (message.TypeUnmasked() == k_ESOMsg_CacheSubscribed)
        {
            session.protocol = Protocol::Legacy;
            session.cacheReady = true;
        }
        else if (!session.cacheReady) return false;
    }
    auto payload = event.buffer;
    deliver(message.TypeMasked(), std::move(payload));
    return true;
}

void NetworkingServer::SendMessage(uint64_t steamId, const void *data, uint32_t size)
{
    if (!m_clients.contains(steamId)) return;
    if (m_socketsProbe.SyncEnabled())
    {
        m_socketsProbe.QueueSend(steamId, m_clients.at(steamId).socket, data, size);
        return;
    }
    if (SendMessageToUser(m_networkingMessages, steamId, data, size, NetMessageSendFlags)
        != k_EResultNoConnection) return;
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    m_networkingMessages->CloseSessionWithUser(identity);
    HandleSessionFailed(steamId);
    SendMessageToUser(m_networkingMessages, steamId, data, size, NetMessageSendFlags);
}

void NetworkingServer::SendHostEvent(const EventData &event)
{
    assert(event.type == static_cast<int>(HostEvent::NetMessage));
    if (event.generation && event.generation != CacheGeneration(event.id)) return;
    SendMessage(event.id, event.buffer.data(), static_cast<uint32_t>(event.buffer.size()));
}

void NetworkingServer::OnSessionRequest(SteamNetworkingMessagesSessionRequest_t *param)
{
    HandleSessionRequest(param->m_identityRemote.GetSteamID64());
}

void NetworkingServer::OnSessionFailed(SteamNetworkingMessagesSessionFailed_t *param)
{
    Platform::Print("OnSessionFailed: %s\n", param->m_info.m_szEndDebug);
    HandleSessionFailed(param->m_info.m_identityRemote.GetSteamID64());
}

void NetworkingServer::HandleSessionRequest(uint64_t steamId)
{
    if (m_socketsProbe.SyncEnabled()) return;
    auto it = m_clients.find(steamId);
    if (it == m_clients.end()) return;
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    m_networkingMessages->AcceptSessionWithUser(identity);
    auto &session = it->second;
    const auto now = std::chrono::steady_clock::now();
    if (!session.cacheReady || (session.transportRecoveryPending && now >= session.nextConnect))
        SendConnectMessage(steamId, session, now);
}

void NetworkingServer::HandleSessionFailed(uint64_t steamId)
{
    if (m_socketsProbe.SyncEnabled()) return;
    auto it = m_clients.find(steamId);
    if (it == m_clients.end()) return;
    auto &session = it->second;
    session.transportGeneration = ++m_nextTransportGeneration;
    if (session.protocol != Protocol::Versioned || !session.cacheReady)
    {
        InvalidateCache(steamId, session, "transport failed without a versioned baseline");
        return;
    }
    session.transportRecoveryPending = true;
    session.connectAttempts = 0;
    session.nextConnect = std::chrono::steady_clock::now();
    // Keep the cache generation, including work already accepted into the game
    // queue. A replay of the in-flight batch will be deduplicated by revision.
    Platform::Print("NetworkingServer: transport failed for %llu (transport generation %llu, keeping cache generation %llu, revision %llu)\n",
        steamId, session.transportGeneration, session.cacheSyncId.generation, session.cacheRevision);
}
