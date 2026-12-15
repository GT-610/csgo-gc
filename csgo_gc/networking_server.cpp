#include "stdafx.h"
#include "networking_server.h"
#include "gc_shared.h"

constexpr uint32_t MaxConnectAttempts = 6;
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

NetworkingServer::NetworkingServer(ISteamNetworkingMessages *networkingMessages)
    : m_networkingMessages{ networkingMessages }
    , m_instance{ NewInstanceId() }
    , m_sessionRequest{ this, &NetworkingServer::OnSessionRequest }
    , m_sessionFailed{ this, &NetworkingServer::OnSessionFailed }
{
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

void NetworkingServer::ReceiveMessages(SharedGC &gc)
{
    if (m_clients.empty()) return;

    // Poll Steam once per callback, even when the channel stays busy. Leave
    // excess messages queued in Steam rather than holding them across frames.
    SteamNetworkingMessage_t *messages[32];
    const int count = m_networkingMessages->ReceiveMessagesOnChannel(NetMessageChannel, messages, std::size(messages));
    for (int i = 0; i < count; ++i)
    {
        auto *message = messages[i];
        const auto peer = message->m_identityPeer.GetSteamID64();
        const int size = message->m_cbSize;
        if (size >= 0 && HandleIncomingMessage(peer, message->GetData(), static_cast<uint32_t>(size)))
            gc.PostToGC(GCEvent::NetMessage, peer, message->GetData(), static_cast<uint32_t>(size), CacheGeneration(peer));
        message->Release();
    }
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
            session.failureBurstUsed = false;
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
        session.failureBurstUsed = false;
        return true;
    }
    if (message.IsProtobuf() && InventorySync::IsSOCacheMessage(message.TypeUnmasked()))
    {
        if (session.protocol == Protocol::Versioned) return false;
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

void NetworkingServer::InvalidateCache(uint64_t steamId, ClientSession &session, const char *reason,
    bool restartProbes)
{
    const auto previous = session.cacheSyncId.generation;
    const auto revision = session.cacheRevision;
    session.cacheSyncId = { m_instance, ++m_nextCacheGeneration };
    session.cacheReady = false;
    session.transportRecoveryPending = false;
    session.legacySnapshotReceived = false;
    session.cacheRevision = 0;
    if (restartProbes)
    {
        session.connectAttempts = 0;
        session.nextConnect = std::chrono::steady_clock::now();
    }
    Platform::Print("NetworkingServer: %s for %llu (transport generation %llu, cache generation %llu -> %llu, previous revision %llu)\n",
        reason, steamId, session.transportGeneration, previous, session.cacheSyncId.generation, revision);
    // Preserve a negotiated protocol until EndAuthSession; never silently downgrade.
}

void NetworkingServer::SendConnectMessage(uint64_t steamId, ClientSession &session,
    std::chrono::steady_clock::time_point now)
{
    GCMessageWrite message{ k_EMsgNetworkConnect };
    message.WriteUint32(static_cast<uint32_t>(session.ticket.size()));
    if (!session.ticket.empty())
        message.WriteData(session.ticket.data(), static_cast<uint32_t>(session.ticket.size()));
    InventorySync::WriteConnectExtension(message, session.cacheSyncId);
    EResult result = SendMessageToUser(m_networkingMessages, steamId,
        message.Data(), message.Size(), NetMessageHandshakeSendFlags);
    if (result == k_EResultNoConnection)
    {
        SteamNetworkingIdentity identity;
        identity.SetSteamID64(steamId);
        m_networkingMessages->CloseSessionWithUser(identity);
    }
    if (result == k_EResultOK) session.ordinaryRetryFailed = false;
    if (session.transportRecoveryPending && result == k_EResultOK)
    {
        // Steam accepted the send, but the peer may never receive the handshake.
        session.nextStatus = now;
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
    if (session.connectAttempts == MaxConnectAttempts && session.transportRecoveryPending)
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
    SendMessageToUser(m_networkingMessages, steamId, message.Data(), message.Size(), NetMessageHandshakeSendFlags);
    session.nextStatus = now + ConnectRetryIdleDelay;
}

void NetworkingServer::Update(std::chrono::steady_clock::time_point now)
{
    // Steam can deliver failures for many peers in one callback. Restart only
    // the oldest due recovery here; fresh logins still send their first hello immediately.
    ClientSession *recovery = nullptr;
    uint64_t recoveryPeer = 0;
    for (auto &[steamId, session] : m_clients)
    {
        if ((!session.cacheReady || session.transportRecoveryPending) && now >= session.nextConnect)
        {
            if (!session.failureBurstUsed) SendConnectMessage(steamId, session, now);
            else if (!recovery || session.nextConnect < recovery->nextConnect)
            {
                recovery = &session;
                recoveryPeer = steamId;
            }
        }
        else if (session.cacheReady && session.protocol == Protocol::Versioned && now >= session.nextStatus)
            SendStatus(steamId, session, now);
    }
    if (recovery) SendConnectMessage(recoveryPeer, *recovery, now);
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
    session.failureBurstUsed = false;
    session.ordinaryRetryFailed = false;
    InvalidateCache(steamId, session, "auth session started");
    SendConnectMessage(steamId, session, std::chrono::steady_clock::now());
}

void NetworkingServer::ClientDisconnected(uint64_t steamId)
{
    if (!m_clients.erase(steamId)) return;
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
            session.failureBurstUsed = false;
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
    auto it = m_clients.find(steamId);
    if (it == m_clients.end()) return;
    auto &session = it->second;
    const auto result = SendMessageToUser(m_networkingMessages, steamId, data, size, NetMessageSendFlags);
    if (result == k_EResultOK) session.ordinaryRetryFailed = false;
    if (result != k_EResultNoConnection || session.ordinaryRetryFailed) return;

    // Retry a broken send once. If even that fails, leave session restarts
    // to the scheduled probes instead of closing again on every kill event.
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    m_networkingMessages->CloseSessionWithUser(identity);
    HandleSessionFailed(steamId);
    session.ordinaryRetryFailed = SendMessageToUser(m_networkingMessages, steamId, data, size,
        NetMessageSendFlags) != k_EResultOK;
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
    auto it = m_clients.find(steamId);
    if (it == m_clients.end()) return;
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(steamId);
    if (!m_networkingMessages->AcceptSessionWithUser(identity)) return;
    auto &session = it->second;
    const auto now = std::chrono::steady_clock::now();
    if (session.failureBurstUsed)
    {
        // A live request can shorten the idle delay, but still shares the
        // recovery budget with the other peers in Update.
        if (!session.cacheReady)
            session.nextConnect = std::min(session.nextConnect, now + std::chrono::seconds{ 2 });
    }
    else if (!session.cacheReady)
        SendConnectMessage(steamId, session, now);
}

void NetworkingServer::HandleSessionFailed(uint64_t steamId)
{
    auto it = m_clients.find(steamId);
    if (it == m_clients.end()) return;
    auto &session = it->second;
    session.transportGeneration = ++m_nextTransportGeneration;
    // Steam can report a failure for each queued probe. Only the first failure
    // before inventory traffic resumes gets a fresh fast burst.
    const bool restartProbes = !session.failureBurstUsed;
    session.failureBurstUsed = true;
    if (session.protocol != Protocol::Versioned || !session.cacheReady)
    {
        InvalidateCache(steamId, session, "transport failed without a versioned baseline", restartProbes);
        return;
    }
    if (!restartProbes) return;

    session.transportRecoveryPending = true;
    session.connectAttempts = 0;
    session.nextConnect = std::chrono::steady_clock::now();
    // Keep the cache generation, including work already accepted into the game
    // queue. A replay of the in-flight batch will be deduplicated by revision.
    Platform::Print("NetworkingServer: transport failed for %llu (transport generation %llu, keeping cache generation %llu, revision %llu)\n",
        steamId, session.transportGeneration, session.cacheSyncId.generation, session.cacheRevision);
}
