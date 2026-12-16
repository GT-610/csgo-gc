#include "stdafx.h"
#include "networking_client.h"
#include "gc_client.h"

NetworkingClient::NetworkingClient(ISteamNetworkingMessages *networkingMessages)
    : m_networkingMessages{ networkingMessages }
    , m_sessionRequest{ this, &NetworkingClient::OnSessionRequest }
    , m_sessionFailed{ this, &NetworkingClient::OnSessionFailed }
{
}

void NetworkingClient::SetNetworkingMessages(ISteamNetworkingMessages *networkingMessages)
{
    assert(networkingMessages);
    m_networkingMessages = networkingMessages;
}

void NetworkingClient::Update(ClientGC *gc, std::chrono::steady_clock::time_point now)
{
    if (m_clearGCContext && gc)
    {
        gc->PostToGC(GCEvent::SOCacheRequest, 0, nullptr, 0, m_gcEventGeneration);
        m_clearGCContext = false;
    }
    if (m_tickets.empty() && !m_serverSteamId) return;
    SteamNetworkingMessage_t *message;
    while (m_networkingMessages->ReceiveMessagesOnChannel(NetMessageChannel, &message, 1))
    {
        if (message->m_cbSize >= 0)
            HandleIncomingMessage(gc, message->m_identityPeer.GetSteamID64(), message->GetData(),
                message->GetSize(), now);
        message->Release();
    }
    if (gc && std::exchange(m_refreshMusicKitState, false))
        gc->PostToGC(GCEvent::RefreshMusicKitState, m_serverSteamId, nullptr, 0, m_gcEventGeneration);
    m_backoff.Refill(now);
    Pump(now);
    FlushOrdinary(now);
}

void NetworkingClient::HandleIncomingMessage(ClientGC *gc, uint64_t steamId, const void *data, uint32_t size,
    std::chrono::steady_clock::time_point now)
{
    if (size > InventorySync::MaxPacketBytes) return;
    GCMessageRead message{ 0, data, size };
    if (!message.IsValid()) return;
    if (HandleMessage(gc, steamId, message, now)) return;
    if (gc && m_serverSteamId && steamId == m_serverSteamId)
        gc->PostToGC(GCEvent::NetMessage, steamId, data, size, m_gcEventGeneration);
}

bool NetworkingClient::HandleMessage(ClientGC *gc, uint64_t steamId, GCMessageRead &message,
    std::chrono::steady_clock::time_point now)
{
    if (message.IsProtobuf()) return false;
    if (message.TypeUnmasked() == k_EMsgNetworkConnect)
    {
        uint32_t ticketSize = message.ReadUint32();
        const void *ticket = message.ReadData(ticketSize);
        if (!message.IsValid() || !ticketSize) return true;
        InventorySync::SyncId id;
        auto extension = InventorySync::ReadConnectExtension(message, id);
        if (extension == InventorySync::ExtensionResult::Malformed) return true;
        bool validTicket = false;
        for (auto &[handle, auth] : m_tickets)
        {
            if (auth.buffer.size() == ticketSize && !memcmp(auth.buffer.data(), ticket, ticketSize))
            {
                auth.steamId = steamId;
                validTicket = true;
                break;
            }
        }
        if (!validTicket) return true;
        if (extension != InventorySync::ExtensionResult::Supported) id = {};
        if (steamId == m_serverSteamId && m_cacheSyncId.IsValid())
        {
            // Once negotiated, neither a delayed legacy packet nor an old epoch may
            // replace this baseline. A repeated handshake is not a new snapshot.
            if (!id.IsValid() || m_retiredInstances.contains(id.instance)
                || (id.instance == m_cacheSyncId.instance && id.generation < m_cacheSyncId.generation)) return true;
            if (id == m_cacheSyncId)
            {
                if (m_cacheRevision)
                    Platform::Print("NetworkingClient: same-cache handshake from %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
                        steamId, m_transportGeneration, m_cacheSyncId.generation, m_cacheRevision);
                // A repeated handshake proves the server is alive, but it is not a
                // successful sync and must not hand out fresh fast probes.
                Pump(now);
                return true;
            }
            if (id.instance != m_cacheSyncId.instance) m_retiredInstances.insert(m_cacheSyncId.instance);
        }
        else m_retiredInstances.clear();
        ClearPending();
        // A new cache generation on the same transport is not a new login.
        if (steamId != m_serverSteamId || id.instance != m_cacheSyncId.instance) m_backoff = {};
        m_backoff.Interrupted();
        m_ordinary = {};
        m_failureRecorded = false;
        m_cacheSyncId = id;
        if (m_serverSteamId != steamId) ++m_transportGeneration;
        m_serverSteamId = steamId;
        ++m_gcEventGeneration;
        m_resync = false;
        m_clearGCContext = false;
        m_refreshMusicKitState = false;
        m_waitingSnapshot = id.IsValid();
        Platform::Print("NetworkingClient: %s SOCache handshake with %llu (transport generation %llu, cache generation %llu, revision %llu)\n",
            id.IsValid() ? "versioned" : "legacy", steamId, m_transportGeneration,
            id.generation, m_cacheRevision);
        if (gc) gc->PostToGC(GCEvent::SOCacheRequest, steamId, nullptr, 0, m_gcEventGeneration);
        return true;
    }
    if (message.TypeUnmasked() == k_EMsgNetworkInventoryStatus)
    {
        InventorySync::Status status;
        if (steamId != m_serverSteamId || !InventorySync::ReadStatus(message, status)
            || !m_cacheSyncId.IsValid() || status.id != m_cacheSyncId || m_resync) return true;
        if (!status.ready)
        {
            Platform::Print("NetworkingClient: server reports missing cache (transport generation %llu, cache generation %llu, local revision %llu)\n",
                m_transportGeneration, status.id.generation, m_cacheRevision);
            if (m_cacheRevision) RequestResync("server reported a missing baseline");
            return true;
        }
        if (status.revision == m_cacheRevision)
        {
            // An old status does not acknowledge an outstanding delta.
            if (m_inFlight.empty() && !m_retryPending)
            {
                m_backoff.Healthy(now);
                m_failureRecorded = false;
            }
            return true;
        }
        if (status.revision < m_cacheRevision) return true; // delayed status is not a rollback
        if (m_inFlight.empty() || status.revision != m_cacheRevision + 1)
        {
            RequestResync("server revision did not match the in-flight batch");
            return true;
        }
        m_cacheRevision = status.revision;
        m_inFlight.clear();
        m_retryPending = false;
        m_backoff.Healthy(now);
        m_failureRecorded = false;
        m_nextSend = now;
        Pump(now);
        return true;
    }
    // Private frames never reach client.dll, including unknown/misdirected frames.
    return message.TypeUnmasked() == k_EMsgNetworkInventoryBatch
        || message.TypeUnmasked() == k_EMsgNetworkInventoryResync;
}

void NetworkingClient::ClearPending()
{
    m_pending = {};
    m_pendingBytes = 0;
    m_inFlight.clear();
    m_cacheRevision = 0;
    m_waitingSnapshot = false;
    m_retryPending = false;
    m_nextSend = {};
}

void NetworkingClient::RequestResync(const char *reason)
{
    if (!m_cacheSyncId.IsValid() || m_resync) return;
    const auto previousRevision = m_cacheRevision;
    ClearPending();
    ++m_gcEventGeneration; // invalidate work already queued to or from ClientGC
    m_clearGCContext = true;
    m_resync = true;
    m_backoff.Interrupted();
    Platform::Print("NetworkingClient: requesting SOCache resync with %llu (transport generation %llu, cache generation %llu, previous revision %llu): %s\n",
        m_serverSteamId, m_transportGeneration, m_cacheSyncId.generation, previousRevision, reason);
}

void NetworkingClient::Pump(std::chrono::steady_clock::time_point now)
{
    if (!m_serverSteamId || !m_cacheSyncId.IsValid() || now < m_nextSend) return;
    auto send = [&](const void *data, uint32_t size)
    {
        if (m_retryPending) m_backoff.Retried();
        const bool sent = SendRaw(data, size) == k_EResultOK;
        if (!sent) m_backoff.Interrupted();
        m_retryPending = true;
        m_nextSend = now + m_backoff.Delay(RetrySeed());
        return sent;
    };
    if (m_resync)
    {
        auto request = InventorySync::BuildResyncRequest(m_cacheSyncId);
        send(request.Data(), request.Size());
        return;
    }
    if (m_inFlight.empty())
    {
        while (m_inFlight.empty())
        {
            if (m_pending.empty()) return;
            auto &payload = m_pending.front();
            GCMessageRead inner{ 0, payload.data(), static_cast<uint32_t>(payload.size()) };
            if (!inner.IsProtobuf() && inner.TypeUnmasked() == k_EMsgNetworkMusicKitMVPState)
            {
                // Keep the legacy private frame, but send it only after earlier SO batches commit.
                if (!send(payload.data(), static_cast<uint32_t>(payload.size()))) return;
                m_pendingBytes -= payload.size();
                m_pending.pop();
                m_retryPending = false; // Direct state has no ACK.
                m_nextSend = now;
                continue;
            }
            InventorySync::Batch batch;
            batch.id = m_cacheSyncId;
            batch.baseRevision = m_cacheRevision;
            batch.revision = m_cacheRevision + 1;
            batch.full = inner.TypeUnmasked() == k_ESOMsg_CacheSubscribed;
            m_pendingBytes -= payload.size();
            batch.messages.push_back(std::move(payload));
            m_pending.pop();
            auto message = InventorySync::BuildBatch(batch);
            const auto *bytes = static_cast<const uint8_t *>(message.Data());
            m_inFlight.assign(bytes, bytes + message.Size());
        }
    }
    send(m_inFlight.data(), static_cast<uint32_t>(m_inFlight.size()));
}

void NetworkingClient::SendHostEvent(const EventData &event, std::chrono::steady_clock::time_point now)
{
    if (!m_serverSteamId || event.id != m_serverSteamId || event.generation != m_gcEventGeneration) return;
    GCMessageRead message{ 0, event.buffer.data(), static_cast<uint32_t>(event.buffer.size()) };
    if (!message.IsValid()) return;
    const bool isSOCache = message.IsProtobuf() && InventorySync::IsSOCacheMessage(message.TypeUnmasked());
    const bool isMusicKitState = !message.IsProtobuf() && message.TypeUnmasked() == k_EMsgNetworkMusicKitMVPState;
    if (!m_cacheSyncId.IsValid() || (!isSOCache && !isMusicKitState))
    {
        SendMessage(event.buffer.data(), static_cast<uint32_t>(event.buffer.size()), now);
        return;
    }
    if (m_resync) return;
    if (message.TypeUnmasked() == k_ESOMsg_CacheSubscribed)
    {
        if (!m_waitingSnapshot) { RequestResync("unexpected full snapshot"); return; }
        m_waitingSnapshot = false;
    }
    else if (m_waitingSnapshot) return;
    // Keep a single in-flight message and a bounded FIFO. Every emitted SO retains
    // its exact order; ACK loss replays only the envelope, not the game operation.
    if (event.buffer.size() > InventorySync::MaxPacketBytes - 128
        || m_pendingBytes + event.buffer.size() > InventorySync::MaxPendingBytes
        || m_cacheRevision == UINT64_MAX)
    {
        RequestResync("pending sync exceeded its limits");
        return;
    }
    m_pending.push(event.buffer);
    m_pendingBytes += event.buffer.size();
    Pump(now);
}

EResult NetworkingClient::SendRaw(const void *data, uint32_t size, int flags)
{
    if (!m_serverSteamId) return k_EResultNoConnection;
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(m_serverSteamId);
    EResult result = m_networkingMessages->SendMessageToUser(identity, data, size,
        flags, NetMessageChannel);
    if (result != k_EResultOK)
        Platform::Print("NetworkingClient: send to %llu failed: %d\n", m_serverSteamId, static_cast<int>(result));
    return result;
}

void NetworkingClient::FlushOrdinary(std::chrono::steady_clock::time_point now)
{
    if (m_ordinary.Flush(RetrySeed(), now, [&](const void *data, uint32_t size)
    {
        return SendRaw(data, size, NetMessageSendFlags) == k_EResultOK;
    })) return;
    SteamNetworkingIdentity identity;
    identity.SetSteamID64(m_serverSteamId);
    m_networkingMessages->CloseSessionWithUser(identity);
    HandleSessionFailed(m_serverSteamId);
}

void NetworkingClient::SendMessage(const void *data, uint32_t size, std::chrono::steady_clock::time_point now)
{
    if (!m_serverSteamId) return;
    m_ordinary.Push(data, size);
    FlushOrdinary(now);
}

void NetworkingClient::SetAuthTicket(uint32_t handle, const void *data, uint32_t size)
{
    if (m_tickets.contains(handle)) ClearAuthTicket(handle);
    auto &ticket = m_tickets[handle];
    if (size)
    {
        const auto *bytes = static_cast<const uint8_t *>(data);
        ticket.buffer.assign(bytes, bytes + size);
    }
}

void NetworkingClient::ClearAuthTicket(uint32_t handle)
{
    auto it = m_tickets.find(handle);
    if (it == m_tickets.end()) return;
    if (it->second.steamId)
    {
        SteamNetworkingIdentity identity;
        identity.SetSteamID64(it->second.steamId);
        m_networkingMessages->CloseChannelWithUser(identity, NetMessageChannel);
        if (it->second.steamId == m_serverSteamId)
        {
            m_serverSteamId = 0;
            m_cacheSyncId = {};
            m_retiredInstances.clear();
            ClearPending();
            m_backoff = {};
            m_ordinary = {};
            ++m_gcEventGeneration;
            m_clearGCContext = true;
            m_refreshMusicKitState = false;
            m_resync = false;
        }
    }
    m_tickets.erase(it);
}

void NetworkingClient::HandleSessionFailed(uint64_t steamId)
{
    if (!steamId || steamId != m_serverSteamId) return;

    ++m_transportGeneration;
    // A failure never refills the retry budget or moves the next probe earlier.
    // It only ends the stability window that was earning credits back.
    m_backoff.Interrupted();
    if (!m_failureRecorded)
    {
        m_failureRecorded = true;
        m_refreshMusicKitState = true;
    }
    Platform::Print("NetworkingClient: transport failed for %llu (transport generation %llu, cache generation %llu, revision %llu); retaining pending sync state\n",
        steamId, m_transportGeneration, m_cacheSyncId.generation, m_cacheRevision);
}

void NetworkingClient::OnSessionRequest(SteamNetworkingMessagesSessionRequest_t *param)
{
    if (param->m_identityRemote.GetSteamID().BGameServerAccount())
        m_networkingMessages->AcceptSessionWithUser(param->m_identityRemote);
}

void NetworkingClient::OnSessionFailed(SteamNetworkingMessagesSessionFailed_t *param)
{
    Platform::Print("NetworkingClient::OnSessionFailed: %s\n", param->m_info.m_szEndDebug);
    HandleSessionFailed(param->m_info.m_identityRemote.GetSteamID64());
}
