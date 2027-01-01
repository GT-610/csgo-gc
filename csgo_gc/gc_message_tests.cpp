#include "stdafx.h"
#include "gc_client.h"
#include "gc_message.h"
#include "keyvalue.h"
#include "mm_probe.h"
#include "networking_client.h"
#include "networking_server.h"
#include "gc_server.h"
#include "rcon_server.h"
#include "test_filesystem.h"

struct RconServerTestAccess
{
    static std::string Execute(RconServer &server, std::string command)
    {
        return server.ExecuteCommand(std::move(command));
    }
};

#include <bit>
#include <cstring>
#include <cstdio>

namespace Platform
{

static std::atomic<uint32_t> g_printCount{};

void Print(const char *, ...)
{
    g_printCount.fetch_add(1, std::memory_order_relaxed);
}

void *ModuleFactory(std::string_view)
{
    // Tests run without the game, so the gametypes interface must resolve to
    // nothing. This keeps the music kit gate on its conservative path.
    return nullptr;
}

bool UpdateGraffitiKey(std::string_view, const void *, const void *, size_t)
{
    return true;
}

}

S_API void S_CALLTYPE SteamAPI_RegisterCallback(CCallbackBase *, int)
{
}

S_API void S_CALLTYPE SteamAPI_UnregisterCallback(CCallbackBase *)
{
}

ISteamNetworkingSockets::~ISteamNetworkingSockets() {}

struct InventoryTestAccess
{
    static size_t ForceNextInsertionToRehash(Inventory &inventory)
    {
        auto &items = inventory.m_items;
        items.rehash(items.size());
        items.max_load_factor((static_cast<float>(items.size()) + 0.5f)
            / static_cast<float>(items.bucket_count()));
        return items.bucket_count();
    }

    static bool Rehashed(const Inventory &inventory, size_t previousBuckets)
    {
        return inventory.m_items.bucket_count() != previousBuckets;
    }
};

template<typename T>
static bool ValueAt(const uint8_t *data, size_t offset, T expected)
{
    T actual{};
    std::memcpy(&actual, data + offset, sizeof(actual));
    return actual == expected;
}

static bool MalformedMessageLengthsAreRejected()
{
    constexpr uint32_t Type = k_EMsgGCClientHello | ProtobufMask;
    const uint32_t lengths[]{ 1, 8, 0x7fffffffu, 0x80000000u, 0xfffffff8u, 0xffffffffu };
    for (uint32_t length : lengths)
    {
        const uint32_t header[]{ Type, length };
        GCMessageRead reader{ 0, header, sizeof(header) };
        if (reader.IsValid() || reader.ReadData(0))
        {
            return false;
        }
    }

    const uint32_t header[]{ Type, 0 };
    for (uint32_t size = 0; size < sizeof(header); ++size)
    {
        GCMessageRead reader{ 0, header, size };
        if (reader.IsValid())
        {
            return false;
        }
    }

    GCMessageRead nullReader{ 0, nullptr, sizeof(header) };
    GCMessageRead reader{ 0, header, sizeof(header) };
    if (nullReader.IsValid() || !reader.IsValid() || !reader.ReadData(0))
    {
        return false;
    }
    // This length wraps offset + size to zero on x86.
    if (reader.ReadData(0xfffffff8u) || reader.IsValid())
    {
        return false;
    }

    GCMessageRead endReader{ 0, header, sizeof(header) };
    CMsgClientHello emptyBody;
    if (!endReader.ReadProtobuf(emptyBody) || !endReader.IsValid()
        || endReader.ReadData(1) || endReader.IsValid())
    {
        return false;
    }

    // No access beyond the actual header should occur: reject the claimed
    // payload before calling protobuf's int-sized ParseFromArray API.
    GCMessageRead largeBody{ 0, header, 0xffffffffu };
    return !largeBody.ReadProtobuf(emptyBody) && !largeBody.IsValid();
}

static bool ProtobufHeaderAcceptsOptionalRoutingFields()
{
    constexpr uint32_t Type = k_EMsgGCClientHello | ProtobufMask;
    CMsgProtoBufHeader header;
    header.set_source_app_id(730);
    header.set_job_id_target(42);
    std::vector<uint8_t> frame(2 * sizeof(uint32_t) + header.ByteSizeLong());
    const auto headerSize = static_cast<uint32_t>(header.ByteSizeLong());
    std::memcpy(frame.data(), &Type, sizeof(Type));
    std::memcpy(frame.data() + sizeof(Type), &headerSize, sizeof(headerSize));
    if (!header.SerializeToArray(frame.data() + 2 * sizeof(uint32_t), headerSize))
    {
        return false;
    }

    GCMessageRead reader{ 0, frame.data(), static_cast<uint32_t>(frame.size()) };
    CMsgClientHello hello;
    return reader.IsValid() && reader.JobId() == JobIdInvalid && reader.ReadProtobuf(hello);
}

static bool ExtendedCraftResponseSerialization()
{
    constexpr int16_t responseIndex = 12;
    constexpr uint64_t craftedItemId = 0x1122334455667788ull;

    GCMessageWrite message = BuildCraftResponseMessage(
        responseIndex,
        k_EGCMsgResponseOK,
        craftedItemId);

    const auto *data = static_cast<const uint8_t *>(message.Data());
    size_t offset = 0;

    bool valid = ValueAt(data, offset, static_cast<uint32_t>(k_EMsgGCCraftResponse));
    offset += sizeof(uint32_t);
    valid &= ValueAt(data, offset, uint32_t{ 0 });
    offset += sizeof(uint32_t);
    valid &= ValueAt(data, offset, uint64_t{ 0 });
    offset += sizeof(uint64_t);
    valid &= ValueAt(data, offset, uint16_t{ 1 });
    offset += sizeof(uint16_t);
    valid &= ValueAt(data, offset, JobIdInvalid);
    offset += sizeof(uint64_t);
    valid &= ValueAt(data, offset, JobIdInvalid);
    offset += sizeof(uint64_t);
    valid &= ValueAt(data, offset, responseIndex);
    offset += sizeof(int16_t);
    valid &= ValueAt(data, offset, static_cast<uint32_t>(k_EGCMsgResponseOK));
    offset += sizeof(uint32_t);
    valid &= ValueAt(data, offset, uint16_t{ 1 });
    offset += sizeof(uint16_t);
    valid &= ValueAt(data, offset, craftedItemId);
    offset += sizeof(uint64_t);

    return valid && offset == message.Size();
}

static bool TruncatedCraftRequestGetsInvalidResponse()
{
    constexpr int16_t recipe = -3;

    GCMessageWrite request{ k_EMsgGCCraft };
    request.WriteUint16(static_cast<uint16_t>(recipe));

    ClientGC gc{ 76561197960265729ull };
    gc.PostToGC(GCEvent::Message, k_EMsgGCCraft, request.Data(), request.Size());

    std::vector<EventData> events;
    EventData responseEvent;
    bool foundResponse = false;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 1 };
    while (!foundResponse && std::chrono::steady_clock::now() < deadline)
    {
        gc.GetHostEvents(events);
        for (EventData &event : events)
        {
            if (event.type == static_cast<int>(HostEvent::Message)
                && event.id == k_EMsgGCCraftResponse)
            {
                responseEvent = std::move(event);
                foundResponse = true;
                break;
            }
        }

        events.clear();
        if (!foundResponse)
        {
            std::this_thread::yield();
        }
    }

    if (!foundResponse)
    {
        return false;
    }

    const auto *data = responseEvent.buffer.data();
    constexpr size_t responseBodyOffset = sizeof(uint32_t) + sizeof(uint32_t)
        + sizeof(uint64_t) + sizeof(uint16_t) + sizeof(uint64_t) + sizeof(uint64_t);

    return ValueAt(data, responseBodyOffset, recipe)
        && ValueAt(data, responseBodyOffset + sizeof(int16_t),
            static_cast<uint32_t>(k_EGCMsgResponseInvalid))
        && ValueAt(data, responseBodyOffset + sizeof(int16_t) + sizeof(uint32_t), uint16_t{ 0 })
        && responseEvent.buffer.size()
            == responseBodyOffset + sizeof(int16_t) + sizeof(uint32_t) + sizeof(uint16_t);
}

static bool BasicStructHeaderSerializationIsUnchanged()
{
    constexpr uint32_t messageType = 1;
    GCMessageWrite message{ messageType };

    const auto *data = static_cast<const uint8_t *>(message.Data());
    size_t offset = 0;

    bool valid = ValueAt(data, offset, messageType);
    offset += sizeof(uint32_t);
    valid &= ValueAt(data, offset, uint32_t{ 0 });
    offset += sizeof(uint32_t);
    valid &= ValueAt(data, offset, uint64_t{ 0 });
    offset += sizeof(uint64_t);
    valid &= ValueAt(data, offset, uint16_t{ 0 });
    offset += sizeof(uint16_t);

    return valid && offset == message.Size();
}

class TestSteamNetworkingMessages final : public ISteamNetworkingMessages
{
public:
    EResult SendMessageToUser(const SteamNetworkingIdentity &identity, const void *data, uint32 size,
        int flags, int) override
    {
        sentSteamIds.push_back(identity.GetSteamID64());
        const auto *bytes = static_cast<const uint8_t *>(data);
        sentPayloads.emplace_back(bytes, bytes + size);
        sentFlags.push_back(flags);

        if (queuedSendResultIndex < queuedSendResults.size())
        {
            return queuedSendResults[queuedSendResultIndex++];
        }

        return sendResult;
    }

    int ReceiveMessagesOnChannel(int channel, SteamNetworkingMessage_t **out, int capacity) override
    {
        ++receiveCalls;
        if (channel != NetMessageChannel) return 0;
        int count = 0;
        while (!incoming.empty() && count < capacity)
        {
            out[count++] = incoming.front();
            incoming.pop();
        }
        return count;
    }

    bool AcceptSessionWithUser(const SteamNetworkingIdentity &identity) override
    {
        acceptedSteamIds.push_back(identity.GetSteamID64());
        return true;
    }

    bool CloseSessionWithUser(const SteamNetworkingIdentity &identity) override
    {
        closedSteamIds.push_back(identity.GetSteamID64());
        return true;
    }

    bool CloseChannelWithUser(const SteamNetworkingIdentity &identity, int) override
    {
        closedChannelSteamIds.push_back(identity.GetSteamID64());
        return true;
    }

    ESteamNetworkingConnectionState GetSessionConnectionInfo(
        const SteamNetworkingIdentity &, SteamNetConnectionInfo_t *,
        SteamNetworkingQuickConnectionStatus *) override
    {
        return k_ESteamNetworkingConnectionState_None;
    }

    EResult sendResult{ k_EResultOK };
    // When set, overrides sendResult for the Nth send, then falls back to sendResult.
    std::vector<EResult> queuedSendResults;
    size_t queuedSendResultIndex{};
    int receiveCalls{};
    std::queue<SteamNetworkingMessage_t *> incoming;
    std::vector<uint64_t> sentSteamIds;
    std::vector<std::vector<uint8_t>> sentPayloads;
    std::vector<int> sentFlags;
    std::vector<uint64_t> acceptedSteamIds;
    std::vector<uint64_t> closedSteamIds;
    std::vector<uint64_t> closedChannelSteamIds;
};

// Finish the callback that queued a handshake and run the next pass. No time
// elapses: a callback boundary alone must not refill the transport budget.
static void AdvanceServerPasses(NetworkingServer &server, NetRetry::Time now = std::chrono::steady_clock::now(),
    unsigned passes = 2)
{
    for (unsigned i = 0; i < passes; ++i) server.Update(now);
}

static bool NetworkingClientRefreshesInterfacesAndSkipsIdlePolling()
{
    TestSteamNetworkingMessages first;
    TestSteamNetworkingMessages second;

    NetworkingClient networking{ &first };
    networking.Update(nullptr);

    const uint8_t ticket = 1;
    networking.SetAuthTicket(1, &ticket, sizeof(ticket));
    networking.Update(nullptr);
    networking.SetNetworkingMessages(&second);
    networking.Update(nullptr);
    networking.ClearAuthTicket(1);
    networking.Update(nullptr);

    return first.receiveCalls == 1 && second.receiveCalls == 1;
}

static bool NetworkingServerPreservesHostEventSteamId()
{
    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };

    constexpr uint64_t SteamId = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    networking.ClientConnected(SteamId, &Ticket, sizeof(Ticket));

    EventData event;
    event.type = static_cast<int>(HostEvent::NetMessage);
    event.id = SteamId;
    event.buffer = { 1, 2, 3, 4 };
    networking.SendHostEvent(event);
    if (!messages.sentPayloads.empty()) return false;
    networking.Update();
    if (!messages.sentPayloads.empty()) return false;
    networking.Update();
    return messages.sentSteamIds.size() == 2
        && messages.sentFlags.front() == NetMessageSendFlags
        && messages.sentSteamIds.back() == SteamId
        && messages.sentPayloads.back() == event.buffer;
}

static bool NetworkingServerRefreshesTicketOnDuplicateConnect()
{
    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };

    constexpr uint64_t SteamId = 76561198083722517ull;
    const uint8_t firstTicket[]{ 1, 2, 3 };
    const uint8_t secondTicket[]{ 4, 5 };

    networking.ClientConnected(SteamId, firstTicket, sizeof(firstTicket));
    networking.Update();
    networking.SendMessage(SteamId, firstTicket, sizeof(firstTicket));
    networking.ClientConnected(SteamId, secondTicket, sizeof(secondTicket));
    networking.Update();
    if (!messages.sentPayloads.empty()) return false;
    networking.Update();

    // The basic GC message header is 18 bytes, followed by the ticket size and the
    // ticket itself.
    constexpr size_t TicketSizeOffset = 4 + 4 + 8 + 2;
    if (messages.sentPayloads.size() != 1)
    {
        return false;
    }

    const std::vector<uint8_t> &payload = messages.sentPayloads.back();
    if (payload.size() < TicketSizeOffset + sizeof(uint32_t) + sizeof(secondTicket))
    {
        return false;
    }

    uint32_t ticketSize{};
    std::memcpy(&ticketSize, payload.data() + TicketSizeOffset, sizeof(ticketSize));

    return ticketSize == sizeof(secondTicket)
        && std::equal(std::begin(secondTicket), std::end(secondTicket),
            payload.begin() + TicketSizeOffset + sizeof(uint32_t));
}

static std::vector<uint8_t> BuildServerSocacheMessage(uint64_t steamId)
{
    CMsgSOCacheSubscribed subscribed;
    subscribed.set_version(1);
    subscribed.mutable_owner_soid()->set_type(SoIdTypeSteamId);
    subscribed.mutable_owner_soid()->set_id(steamId);

    GCMessageWrite write{ k_ESOMsg_CacheSubscribed, subscribed };
    const auto *data = static_cast<const uint8_t *>(write.Data());
    return { data, data + write.Size() };
}

// Two Hello messages bracket the worker task as an ordered test barrier. These
// tests inspect validation output, so lifecycle reset events from the barrier are
// deliberately not dispatched to NetworkingServer.
static std::optional<std::vector<EventData>> CollectServerEvents(ServerGC &gc, const std::function<void()> &post)
{
    CMsgServerHello hello;
    GCMessageWrite write{ k_EMsgGCServerHello, hello };
    gc.PostToGC(GCEvent::Message, write.TypeMasked(), write.Data(), write.Size());
    post();
    gc.PostToGC(GCEvent::Message, write.TypeMasked(), write.Data(), write.Size());
    std::vector<EventData> result;
    int welcomes = 0;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 2 };
    while (welcomes < 2 && std::chrono::steady_clock::now() < deadline)
    {
        std::vector<EventData> events;
        gc.GetHostEvents(events);
        for (auto &event : events)
        {
            if (event.type == static_cast<int>(HostEvent::Message)
                && (event.id & ~ProtobufMask) == k_EMsgGCServerWelcome) ++welcomes;
            result.push_back(std::move(event));
        }
        std::this_thread::yield();
    }
    if (welcomes != 2)
    {
        std::printf("Timed out waiting for the server GC worker barrier\n");
        return std::nullopt;
    }
    return result;
}

static std::optional<std::vector<EventData>> ValidateServerPayload(ServerGC &gc, uint64_t steamId,
    uint64_t generation, const void *data, uint32_t size)
{
    return CollectServerEvents(gc, [&] { gc.PostToGC(GCEvent::NetMessage, steamId, data, size, generation); });
}

static bool AcceptServerSOCache(NetworkingServer &networking, uint64_t steamId,
    const void *data, uint32_t size)
{
    if (!networking.HandleIncomingMessage(steamId, data, size)) return false;
    ServerGC gc;
    auto events = ValidateServerPayload(gc, steamId, networking.CacheGeneration(steamId), data, size);
    if (!events) return false;
    for (const auto &event : *events)
        if (event.type == static_cast<int>(HostEvent::ValidatedNetMessage))
            return networking.DeliverValidatedEvent(event, [](uint32_t, std::vector<uint8_t> &&) {});
    return false;
}

static bool NetworkingServerBatchesReceivesOnlyWhileConnected()
{
    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };
    ServerGC gc;
    networking.ReceiveMessages(gc);
    if (messages.receiveCalls) return false;

    constexpr uint64_t SteamId = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    networking.ClientConnected(SteamId, &Ticket, sizeof(Ticket));
    AdvanceServerPasses(networking);
    auto payload = BuildServerSocacheMessage(SteamId);
    struct TestMessage : SteamNetworkingMessage_t
    {
        TestMessage() = default;
        int releases{};
    } batch[33]{};
    for (auto &message : batch)
    {
        message.m_identityPeer.SetSteamID64(SteamId);
        message.m_pData = payload.data();
        message.m_cbSize = static_cast<int>(payload.size());
        message.m_pfnRelease = [](SteamNetworkingMessage_t *m) { ++static_cast<TestMessage *>(m)->releases; };
        messages.incoming.push(&message);
    }
    // A dropped message must not stop delivery to the next peer in the batch.
    batch[0].m_identityPeer.SetSteamID64(SteamId + 1);
    auto events = CollectServerEvents(gc, [&] { networking.ReceiveMessages(gc); });
    if (!events || messages.receiveCalls != 1 || messages.incoming.size() != 1 || batch[32].releases) return false;
    int validated = 0;
    for (const auto &event : *events)
    {
        if (event.type != static_cast<int>(HostEvent::ValidatedNetMessage)) continue;
        if (event.id != SteamId || event.generation != networking.CacheGeneration(SteamId)
            || event.buffer != payload) return false;
        ++validated;
    }
    if (validated != 31) return false;
    networking.ReceiveMessages(gc);
    for (const auto &message : batch)
        if (message.releases != 1) return false;
    networking.ClientDisconnected(SteamId);
    networking.ReceiveMessages(gc);
    return messages.receiveCalls == 2 && messages.incoming.empty();
}

static bool NetworkingServerRetriesConnectUntilSocacheArrives()
{
    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };

    constexpr uint64_t SteamId = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    networking.ClientConnected(SteamId, &Ticket, sizeof(Ticket));
    const auto connected = std::chrono::steady_clock::now();

    if (!messages.sentPayloads.empty()) return false;
    networking.Update(connected);
    if (!messages.sentPayloads.empty()) return false;
    networking.Update(connected);
    bool valid = messages.sentPayloads.size() == 1
        && messages.sentFlags.back() == NetMessageSendFlags;

    // Nothing is due yet.
    networking.Update(connected);
    valid &= messages.sentPayloads.size() == 1;

    // The first retry is the base delay after the initial send.
    networking.Update(connected + std::chrono::seconds{ 3 });
    valid &= messages.sentPayloads.size() == 2 && messages.sentFlags.back() == NetMessageHandshakeSendFlags;

    // The socache answers the handshake, so the retries stop for good.
    const std::vector<uint8_t> socache = BuildServerSocacheMessage(SteamId);
    if (!AcceptServerSOCache(networking, SteamId, socache.data(), static_cast<uint32_t>(socache.size()))) return false;

    networking.Update(connected + std::chrono::seconds{ 120 });
    valid &= messages.sentPayloads.size() == 2;

    return valid;
}

static bool NetworkingServerRetriesHandshakeOnSessionRequest()
{
    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };

    constexpr uint64_t SteamId = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    networking.ClientConnected(SteamId, &Ticket, sizeof(Ticket));
    AdvanceServerPasses(networking);
    networking.HandleSessionRequest(SteamId);
    if (messages.sentPayloads.size() != 1) return false;
    networking.Update();
    if (messages.sentPayloads.size() != 1) return false;
    networking.HandleSessionRequest(SteamId);
    networking.Update();
    bool valid = messages.sentPayloads.size() == 2
        && messages.acceptedSteamIds.size() == 2
        && messages.acceptedSteamIds.back() == SteamId;

    // Accept the transport each time, but only the first live request may
    // expedite a probe until we actually get a healthy inventory baseline.
    for (int i = 0; i < 10; ++i)
    {
        networking.HandleSessionFailed(SteamId);
        networking.HandleSessionRequest(SteamId);
        networking.Update();
    }
    valid &= messages.sentPayloads.size() == 2 && messages.acceptedSteamIds.size() == 12;

    // Peers we have no session with are not accepted and get nothing.
    networking.HandleSessionRequest(0x1234);
    valid &= messages.sentPayloads.size() == 2 && messages.acceptedSteamIds.size() == 12;

    return valid;
}

static bool NetworkingServerRetriesHandshakeAfterSessionFailure()
{
    using namespace std::chrono_literals;
    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };

    constexpr uint64_t SteamId = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    networking.ClientConnected(SteamId, &Ticket, sizeof(Ticket));
    AdvanceServerPasses(networking);
    const std::vector<uint8_t> socache = BuildServerSocacheMessage(SteamId);
    if (!AcceptServerSOCache(networking, SteamId, socache.data(), static_cast<uint32_t>(socache.size()))) return false;

    const auto failed = std::chrono::steady_clock::now() + 120s;
    networking.Update(failed);
    bool valid = messages.sentPayloads.size() == 1;

    // Legacy cache must be fetched again, but not in the failure callback.
    networking.HandleSessionFailed(SteamId, failed);
    networking.Update(failed + 1539ms);
    valid &= !networking.CacheReady(SteamId) && messages.sentPayloads.size() == 1;
    networking.Update(failed + 1540ms);
    valid &= messages.sentPayloads.size() == 2;

    return valid;
}

// Exact jittered delays for peer 76561198083722517. Step to each deadline
// rather than relying on the host's frame rate or time spent in the GC worker.
static std::chrono::steady_clock::time_point ExhaustConnectBurst(
    NetworkingServer &networking, std::chrono::steady_clock::time_point connected)
{
    using namespace std::chrono_literals;
    auto time = connected;
    AdvanceServerPasses(networking, connected);
    for (auto delay : { 1540ms, 3840ms, 8880ms, 12160ms, 27600ms })
    {
        time += delay;
        networking.Update(time);
    }

    return time;
}

static bool NetworkingServerKeepsProbingAfterFastBurst()
{
    using namespace std::chrono_literals;
    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };

    constexpr uint64_t SteamId = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    const auto connected = std::chrono::steady_clock::now();
    networking.ClientConnected(SteamId, &Ticket, sizeof(Ticket), connected);
    const auto burstEnd = ExhaustConnectBurst(networking, connected);
    bool valid = messages.sentPayloads.size() == 6;

    // The burst is spent, but the handshake keeps probing: a client that was not ready
    // during the burst has to be able to recover without reconnecting.
    networking.Update(burstEnd + 49799ms);
    valid &= messages.sentPayloads.size() == 6;
    networking.Update(burstEnd + 49800ms);
    valid &= messages.sentPayloads.size() == 7;

    networking.Update(burstEnd + 49800ms + 99599ms);
    valid &= messages.sentPayloads.size() == 7;

    networking.Update(burstEnd + 49800ms + 99600ms);
    valid &= messages.sentPayloads.size() == 8;

    // The probe stops as soon as the socache answers it.
    const std::vector<uint8_t> socache = BuildServerSocacheMessage(SteamId);
    if (!AcceptServerSOCache(networking, SteamId, socache.data(), static_cast<uint32_t>(socache.size()))) return false;

    networking.Update(burstEnd + std::chrono::seconds{ 600 });
    valid &= messages.sentPayloads.size() == 8;

    return valid;
}

static bool NetworkingServerRetriesHandshakeOnSessionRequestAfterBurst()
{
    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };

    constexpr uint64_t SteamId = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    networking.ClientConnected(SteamId, &Ticket, sizeof(Ticket));
    const auto connected = std::chrono::steady_clock::now();

    const auto burstEnd = ExhaustConnectBurst(networking, connected);
    if (messages.sentPayloads.size() != 6)
    {
        return false;
    }

    // A session request means the path is up right now, so it is worth a connect
    // message even though the fast burst is spent.
    networking.HandleSessionRequest(SteamId);
    if (messages.sentPayloads.size() != 6) return false;
    AdvanceServerPasses(networking, burstEnd);
    bool valid = messages.sentPayloads.size() == 7
        && messages.acceptedSteamIds.size() == 1
        && messages.acceptedSteamIds.back() == SteamId;

    // A session that already answered does not get another connect message.
    const std::vector<uint8_t> socache = BuildServerSocacheMessage(SteamId);
    if (!AcceptServerSOCache(networking, SteamId, socache.data(), static_cast<uint32_t>(socache.size()))) return false;
    networking.HandleSessionRequest(SteamId);
    AdvanceServerPasses(networking, burstEnd);
    valid &= messages.sentPayloads.size() == 7;

    return valid;
}

static bool RetryCreditsRequireStableSync()
{
    using namespace std::chrono_literals;
    constexpr uint64_t SteamId = 76561198083722517ull;
    const auto now = std::chrono::steady_clock::now();
    NetRetry::Backoff retry;
    for (int i = 0; i < 5; ++i) retry.Retried();
    retry.Healthy(now);
    retry.Refill(now + 29999ms);
    if (retry.Delay(SteamId) != 49800ms) return false;
    retry.Interrupted();
    retry.Refill(now + 120s);
    if (retry.Delay(SteamId) != 49800ms) return false;
    retry.Healthy(now + 120s);
    retry.Healthy(now + 140s); // Further ACKs don't postpone the first credit.
    retry.Refill(now + 150s);
    auto one = retry;
    if (one.Delay(SteamId) != 1540ms) return false;
    one.Retried();
    if (one.Delay(SteamId) != 49800ms) return false;
    retry.Refill(now + 165s);
    retry.Retried();
    if (retry.Delay(SteamId) != 3840ms) return false;
    retry.Retried();
    return retry.Delay(SteamId) == 49800ms;
}

static bool RetryJitterAndIdleCap()
{
    using namespace std::chrono_literals;
    std::unordered_set<int64_t> observed;
    for (uint64_t peer = 1; peer <= 128; ++peer)
    {
        auto delay = NetRetry::Jitter(2s, peer, 1);
        if (delay < 1500ms || delay > 2500ms || delay != NetRetry::Jitter(2s, peer, 1)) return false;
        observed.insert(delay.count());
    }
    return observed.size() > 1 && NetRetry::IdleProbeDelay(0) == 60s
        && NetRetry::IdleProbeDelay(3) == 480s && NetRetry::IdleProbeDelay(4) == 600s
        && NetRetry::IdleProbeDelay(1000) == 600s;
}

// With no probe running, the host pump guard must be inert: a stock server
// keeps its original SteamAPI/SteamGameServer callback dispatch untouched.
static bool HostPumpGuardIsInertWithoutProbe()
{
    if (NetworkingSocketsProbe::PumpSerialized()) return false;
    if (NetworkingSocketsProbe::EnterHostPump()) return false;
    return true;
}

static bool TidalBudgetReservesAndLending()
{
    using namespace std::chrono_literals;
    using Lane = NetRetry::TidalBudget::Lane;
    NetRetry::TidalBudget budget;
    const auto now = std::chrono::steady_clock::now();
    for (int i = 0; i < 4; ++i) if (!budget.TryTake(Lane::FirstConnect, now)) return false;
    if (budget.TryTake(Lane::FirstConnect, now) || !budget.TryTake(Lane::Recovery, now)
        || !budget.TryTake(Lane::Recovery, now) || budget.TryTake(Lane::Recovery, now)
        || !budget.TryTake(Lane::Resync, now) || budget.TryTake(Lane::Resync, now)) return false;
    // All reserves are empty: only one shared token is available at 500ms.
    if (budget.TryTake(Lane::Resync, now + 499ms) || !budget.TryTake(Lane::Resync, now + 500ms)
        || budget.TryTake(Lane::Recovery, now + 500ms) || !budget.TryTake(Lane::FirstConnect, now + 500ms)) return false;
    // With the other two lanes idle, resync can borrow after just 200ms.
    NetRetry::TidalBudget idle;
    return idle.TryTake(Lane::Resync, now) && idle.TryTake(Lane::Resync, now + 200ms)
        && !idle.TryTake(Lane::Resync, now + 200ms) && idle.TryTake(Lane::Recovery, now + 200ms);
}

static bool NetworkingServerBoundsRepeatedSessionFailures()
{
    using namespace std::chrono_literals;
    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };
    constexpr uint64_t SteamId = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    const auto start = std::chrono::steady_clock::now();
    networking.ClientConnected(SteamId, &Ticket, sizeof(Ticket), start);
    AdvanceServerPasses(networking, start);
    auto due = start;
    size_t sent = 1;
    const auto cache = networking.CacheSyncId(SteamId);
    for (auto delay : { 1540ms, 3840ms, 8880ms, 12160ms, 27600ms, 49800ms, 99600ms })
    {
        const auto old = networking.TransportGeneration(SteamId);
        networking.HandleSessionFailed(SteamId, due);
        if (networking.TransportGeneration(SteamId) == old || networking.CacheSyncId(SteamId) != cache) return false;
        due += delay;
        networking.Update(due - 1ms);
        if (messages.sentPayloads.size() != sent) return false;
        networking.HandleSessionFailed(SteamId, due);
        networking.Update(due);
        if (messages.sentPayloads.size() != ++sent || networking.CacheSyncId(SteamId) != cache) return false;
    }
    const auto socache = BuildServerSocacheMessage(SteamId);
    if (!AcceptServerSOCache(networking, SteamId, socache.data(), static_cast<uint32_t>(socache.size()))) return false;
    networking.HandleSessionFailed(SteamId, due);
    networking.Update(due + 49799ms);
    if (messages.sentPayloads.size() != sent) return false;
    networking.Update(due + 49800ms);
    return messages.sentPayloads.size() == sent + 1;
}

static bool SilentPeersLeaveRoomForNewLogins()
{
    using namespace std::chrono_literals;
    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };
    constexpr uint64_t First = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    const auto now = std::chrono::steady_clock::now();
    for (uint64_t peer = First; peer < First + 10; ++peer)
        networking.ClientConnected(peer, &Ticket, sizeof(Ticket), now);
    AdvanceServerPasses(networking, now, 3);
    AdvanceServerPasses(networking, now + 1250ms, 3);
    if (messages.sentSteamIds.size() != 10) return false;

    // All sends returned OK, but no SOCache or failure callback arrived.
    // Every retry is due. Only recovery and shared capacity may be spent.
    AdvanceServerPasses(networking, now + 4s, 3);
    if (messages.sentSteamIds.size() != 16) return false;
    for (uint64_t peer = First + 10; peer < First + 14; ++peer)
        networking.ClientConnected(peer, &Ticket, sizeof(Ticket), now + 4s);
    AdvanceServerPasses(networking, now + 4s, 3);
    return messages.sentSteamIds.size() == 20 && messages.sentSteamIds[16] == First + 10
        && messages.sentSteamIds.back() == First + 13;
}

static bool NetworkingServerSpreadsSimultaneousFailures()
{
    using namespace std::chrono_literals;
    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };
    constexpr uint64_t First = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    const auto now = std::chrono::steady_clock::now();
    for (uint64_t peer = First; peer < First + 10; ++peer)
        networking.ClientConnected(peer, &Ticket, sizeof(Ticket), now);
    for (int i = 0; i < 100; ++i) networking.Update(now);
    if (messages.sentSteamIds.size() != 4) return false;
    networking.Update(now + 500ms);
    if (messages.sentSteamIds.size() != 6) return false;
    AdvanceServerPasses(networking, now + 1250ms);
    if (messages.sentSteamIds.size() != 10
        || std::unordered_set<uint64_t>(messages.sentSteamIds.begin(), messages.sentSteamIds.end()).size() != 10)
        return false;
    for (uint64_t peer = First; peer < First + 10; ++peer)
        networking.HandleSessionFailed(peer, now + 1250ms);
    for (int i = 0; i < 100; ++i) networking.Update(now + 4s);
    if (messages.sentSteamIds.size() != 16) return false; // two recovery + four shared
    // Even with recovery queued, resync and first connects retain their reserves.
    networking.ResetSOCache(messages.sentSteamIds.back());
    networking.ResetSOCache(messages.sentSteamIds[14]);
    networking.Update(now + 4s);
    if (messages.sentSteamIds.size() != 17) return false;
    for (uint64_t peer = First + 10; peer < First + 14; ++peer)
        networking.ClientConnected(peer, &Ticket, sizeof(Ticket), now + 4s);
    AdvanceServerPasses(networking, now + 4s, 3);
    if (messages.sentSteamIds.size() != 21) return false;
    AdvanceServerPasses(networking, now + 6s, 3);
    std::unordered_set<uint64_t> recovered;
    for (size_t i = 10; i < messages.sentSteamIds.size(); ++i)
        if (messages.sentSteamIds[i] < First + 10) recovered.insert(messages.sentSteamIds[i]);
    return recovered.size() == 10 && messages.closedSteamIds.empty();
}

static bool NetworkingServerDefersOrdinaryThroughFailedProbes()
{
    using namespace std::chrono_literals;
    constexpr uint64_t Peer = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    TestSteamNetworkingMessages wire;
    NetworkingServer server{ &wire };
    const auto start = std::chrono::steady_clock::now();
    wire.queuedSendResults = { k_EResultNoConnection, k_EResultConnectFailed, k_EResultOK };
    server.ClientConnected(Peer, &Ticket, sizeof(Ticket), start);
    const auto stale = BuildServerSocacheMessage(Peer);
    if (server.HandleIncomingMessage(Peer, stale.data(), static_cast<uint32_t>(stale.size()))) return false;
    server.HandleSessionRequest(Peer);
    server.SendMessage(Peer, &Ticket, sizeof(Ticket));
    server.Update(start);
    if (!wire.sentPayloads.empty()) return false;
    server.Update(start);
    AdvanceServerPasses(server, start + 1539ms, 10);
    if (wire.sentPayloads.size() != 1 || wire.closedSteamIds != std::vector<uint64_t>{ Peer }) return false;
    server.Update(start + 1540ms);
    server.Update(start + 1540ms + 3839ms);
    if (wire.sentPayloads.size() != 2 || wire.closedSteamIds.size() != 1) return false;
    server.Update(start + 1540ms + 3840ms);
    return wire.sentFlags == std::vector<int>{ NetMessageSendFlags, NetMessageHandshakeSendFlags,
        NetMessageHandshakeSendFlags, NetMessageSendFlags } && wire.sentPayloads.back() == std::vector<uint8_t>{ Ticket };
}

static bool NetworkingServerBoundsMixedLoginStorms()
{
    using namespace std::chrono_literals;
    constexpr uint64_t First = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    for (const size_t count : { 32u, 64u })
    {
        TestSteamNetworkingMessages wire;
        NetworkingServer server{ &wire };
        auto now = std::chrono::steady_clock::now();
        for (size_t i = 0; i < count; ++i) server.ClientConnected(First + i, &Ticket, sizeof(Ticket), now);
        server.Update(now);
        if (!wire.sentSteamIds.empty()) return false;
        std::unordered_set<uint64_t> attempted;
        auto step = [&]
        {
            const auto before = wire.sentSteamIds.size();
            server.Update(now);
            if (wire.sentSteamIds.size() > before + 2) return false;
            for (size_t i = before; i < wire.sentSteamIds.size(); ++i) attempted.insert(wire.sentSteamIds[i]);
            now += 16ms;
            return true;
        };
        // Silent clients are already retrying while the tail of the burst logs in.
        wire.sendResult = k_EResultConnectFailed;
        for (int i = 0; i < 2100 && attempted.size() < count; ++i) if (!step()) return false;
        if (attempted.size() != count) return false;
        for (size_t i = 0; i < count; ++i) server.HandleSessionFailed(First + i, now);
        // Idle long enough to fill all buckets. Make room for a fresh login with
        // older recovery deadlines queued, then require progress on both lanes.
        now += 800s;
        server.ClientDisconnected(First);
        server.ClientConnected(First + count, &Ticket, sizeof(Ticket), now);
        wire.sendResult = k_EResultOK;
        attempted.clear();
        if (!step() || attempted.size() != 2 || attempted.contains(First + count)) return false;
        if (!step() || attempted.size() != 4 || !attempted.contains(First + count)) return false;
        for (int i = 0; i < 2100 && attempted.size() < count; ++i) if (!step()) return false;
        if (attempted.size() != count || attempted.contains(First)) return false;
    }
    return true;
}

static bool ServerSteamTraceRecordsAndThrottlesSlowCalls()
{
    using namespace std::chrono_literals;
    ServerSteamTrace trace;
    const auto before = Platform::g_printCount.load();
    const auto start = ServerSteamTrace::Clock::time_point{} + 1s;
    auto &call = trace.Begin(ServerSteamTrace::Op::Connect, 123, start);
    if (call.peer != 123 || call.startedUs != 1000000 || call.elapsedUs != -1) return false;
    trace.Finish(call, k_EResultConnectFailed, start + 19999us);
    if (call.elapsedUs != 19999 || call.result != 35 || Platform::g_printCount.load() != before) return false;
    for (int i = 0; i < 128; ++i)
    {
        const auto time = start + 1s + i * 25ms;
        auto &receive = trace.Begin(ServerSteamTrace::Op::Receive, 0, time);
        trace.Finish(receive, 32, time + 20ms);
        if (receive.result != 32 || receive.elapsedUs != 20000) return false;
    }
    if (Platform::g_printCount.load() != before + 1) return false;
    auto &accept = trace.Begin(ServerSteamTrace::Op::Accept, 456, start + 6s);
    trace.Finish(accept, 1, start + 6s + 20ms);
    return Platform::g_printCount.load() == before + 2;
}

static bool OrdinaryQueueBoundsPendingWork()
{
    NetRetry::OrdinaryQueue queue;
    for (uint32_t i = 0; i < 260; ++i) queue.Push(&i, sizeof(i));
    uint32_t expected = 4;
    const auto now = std::chrono::steady_clock::now();
    if (!queue.Flush(1, now, [&](const void *data, uint32_t size)
    {
        if (size != sizeof(expected) || memcmp(data, &expected, size)) return false;
        ++expected;
        return true;
    }) || expected != 260) return false;
    std::vector<uint8_t> payload(1024 * 1024 + 1);
    for (uint8_t i = 0; i < 4; ++i)
    {
        payload.front() = i;
        queue.Push(payload.data(), 400000);
    }
    queue.Push(payload.data(), static_cast<uint32_t>(payload.size()));
    std::vector<uint8_t> sent;
    queue.Flush(1, now, [&](const void *data, uint32_t)
    {
        sent.push_back(*static_cast<const uint8_t *>(data));
        return true;
    });
    return sent == std::vector<uint8_t>{ 2, 3 };
}

static bool NetworkingServerRetriesOrdinaryBeforeClosingSession()
{
    using namespace std::chrono_literals;
    constexpr uint64_t SteamId = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    constexpr uint8_t Payload[]{ 9, 8, 7 };

    // A healthy session sends once and leaves the channel alone.
    {
        TestSteamNetworkingMessages messages;
        NetworkingServer networking{ &messages };
        networking.ClientConnected(SteamId, &Ticket, sizeof(Ticket));
        AdvanceServerPasses(networking);

        networking.SendMessage(SteamId, Payload, sizeof(Payload));

        if (messages.sentPayloads.size() != 2 || !messages.closedChannelSteamIds.empty()
            || !messages.closedSteamIds.empty()
            || messages.sentFlags.back() != NetMessageSendFlags)
        {
            return false;
        }
    }

    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };
    networking.ClientConnected(SteamId, &Ticket, sizeof(Ticket));
    AdvanceServerPasses(networking);
    const auto full = BuildServerSocacheMessage(SteamId);
    if (!AcceptServerSOCache(networking, SteamId, full.data(), static_cast<uint32_t>(full.size()))) return false;
    messages.queuedSendResults = { k_EResultNoConnection, k_EResultOK };
    messages.sendResult = k_EResultNoConnection;
    networking.SendMessage(SteamId, Payload, sizeof(Payload));
    networking.SendMessage(SteamId, &Ticket, sizeof(Ticket));
    const auto now = std::chrono::steady_clock::now();
    networking.Update(now + 500ms);
    if (messages.sentPayloads.size() != 2 || !messages.closedSteamIds.empty()) return false;
    networking.Update(now + 2s); // Success resets the failure streak before the next payload.
    if (messages.sentPayloads.size() != 4 || messages.sentPayloads[1] != messages.sentPayloads[2]
        || messages.sentPayloads[3] != std::vector<uint8_t>{ Ticket }) return false;
    networking.Update(now + 4s);
    if (messages.sentPayloads.size() != 5 || !messages.closedSteamIds.empty()) return false;
    networking.Update(now + 7s);
    if (messages.sentPayloads.size() != 6 || messages.closedSteamIds != std::vector<uint64_t>{ SteamId }
        || !messages.closedChannelSteamIds.empty() || networking.CacheReady(SteamId)) return false;
    for (size_t i = 1; i < messages.sentFlags.size(); ++i)
        if (messages.sentFlags[i] != NetMessageSendFlags) return false;
    messages.sendResult = k_EResultOK;
    networking.Update(now + 10s);
    return messages.sentPayloads.size() == 7 && messages.sentFlags.back() == NetMessageHandshakeSendFlags;
}

static bool NetworkingServerForgetsClientOnDisconnect()
{
    TestSteamNetworkingMessages messages;
    NetworkingServer networking{ &messages };

    constexpr uint64_t SteamId = 76561198083722517ull;
    constexpr uint8_t Ticket = 1;
    networking.ClientConnected(SteamId, &Ticket, sizeof(Ticket));
    networking.HandleSessionRequest(SteamId);
    networking.Update();
    networking.ClientDisconnected(SteamId);

    AdvanceServerPasses(networking, std::chrono::steady_clock::now() + std::chrono::seconds{ 120 });
    networking.HandleSessionRequest(SteamId);
    return messages.sentPayloads.empty() && messages.acceptedSteamIds == std::vector<uint64_t>{ SteamId }
        && messages.closedChannelSteamIds == std::vector<uint64_t>{ SteamId };
}

static bool WaitForHostMessage(ClientGC &gc, uint32_t type, EventData &result,
    uint64_t *microTransactionId = nullptr)
{
    std::vector<EventData> events;
    bool foundMessage = false;
    bool foundMicroTransaction = microTransactionId == nullptr;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 1 };
    while (std::chrono::steady_clock::now() < deadline)
    {
        gc.GetHostEvents(events);
        for (EventData &event : events)
        {
            if (!foundMessage
                && event.type == static_cast<int>(HostEvent::Message)
                && (event.id & ~ProtobufMask) == type)
            {
                result = std::move(event);
                foundMessage = true;
            }
            else if (microTransactionId
                && event.type == static_cast<int>(HostEvent::MicroTransactionResponse))
            {
                *microTransactionId = event.id;
                foundMicroTransaction = true;
            }
        }

        if (foundMessage && foundMicroTransaction)
        {
            return true;
        }

        events.clear();
        std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
    }

    return false;
}

static bool WaitForHostMessagesUntil(ClientGC &gc, uint32_t terminalType,
    std::vector<EventData> &result)
{
    std::vector<EventData> events;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 1 };
    while (std::chrono::steady_clock::now() < deadline)
    {
        gc.GetHostEvents(events);
        bool foundTerminal = false;
        for (EventData &event : events)
        {
            if (event.type != static_cast<int>(HostEvent::Message))
            {
                continue;
            }

            const uint32_t type = static_cast<uint32_t>(event.id) & ~ProtobufMask;
            foundTerminal |= type == terminalType;
            result.emplace_back(std::move(event));
        }

        if (foundTerminal)
        {
            return true;
        }

        events.clear();
        std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
    }

    return false;
}

static bool HostMessageNotReceived(ClientGC &gc, uint32_t type,
    std::chrono::milliseconds duration = std::chrono::milliseconds{ 100 })
{
    std::vector<EventData> events;
    auto deadline = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < deadline)
    {
        gc.GetHostEvents(events);
        for (const EventData &event : events)
        {
            if (event.type == static_cast<int>(HostEvent::Message)
                && (event.id & ~ProtobufMask) == type)
            {
                return false;
            }
        }

        events.clear();
        std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
    }

    return true;
}

static bool HostMessageOrNetMessageNotReceived(ClientGC &gc, uint32_t type,
    std::chrono::milliseconds duration = std::chrono::seconds{ 1 })
{
    std::vector<EventData> events;
    auto deadline = std::chrono::steady_clock::now() + duration;
    while (std::chrono::steady_clock::now() < deadline)
    {
        gc.GetHostEvents(events);
        for (const EventData &event : events)
        {
            if ((event.type == static_cast<int>(HostEvent::Message)
                    || event.type == static_cast<int>(HostEvent::NetMessage))
                && (event.id & ~ProtobufMask) == type)
            {
                return false;
            }
        }

        events.clear();
        std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
    }

    return true;
}

template<typename T>
static bool ParseHostProtobuf(const EventData &event, T &message)
{
    GCMessageRead messageRead{ 0, event.buffer.data(), static_cast<uint32_t>(event.buffer.size()) };
    return messageRead.IsValid() && messageRead.IsProtobuf() && messageRead.ReadProtobuf(message);
}

template<typename T>
static bool ParseHostJobProtobuf(const EventData &event, uint64_t jobId, T &message)
{
    constexpr size_t HeaderPrefixSize = sizeof(uint32_t) + sizeof(uint32_t);
    if (event.buffer.size() < HeaderPrefixSize)
    {
        return false;
    }

    const uint8_t *data = event.buffer.data();
    uint32_t type = 0;
    uint32_t headerSize = 0;
    std::memcpy(&type, data, sizeof(type));
    std::memcpy(&headerSize, data + sizeof(type), sizeof(headerSize));
    if (!(type & ProtobufMask)
        || !headerSize
        || HeaderPrefixSize + headerSize > event.buffer.size())
    {
        return false;
    }

    CMsgProtoBufHeader header;
    if (!header.ParseFromArray(data + HeaderPrefixSize, headerSize)
        || header.job_id_target() != jobId)
    {
        return false;
    }

    const size_t bodyOffset = HeaderPrefixSize + headerSize;
    return message.ParseFromArray(data + bodyOffset, event.buffer.size() - bodyOffset);
}

template<typename T>
static void SendGCProtobuf(ClientGC &gc, uint32_t type, const T &message)
{
    GCMessageWrite messageWrite{ type, message };
    gc.PostToGC(GCEvent::Message, messageWrite.TypeMasked(), messageWrite.Data(), messageWrite.Size());
}

static bool SendGCProtobufJobData(ClientGC &gc, uint32_t type,
    const void *data, uint32_t size, uint64_t jobId)
{
    CMsgProtoBufHeader header;
    header.set_job_id_source(jobId);

    std::string headerData;
    if (!header.SerializeToString(&headerData))
    {
        return false;
    }

    const uint32_t prefix[]{ type | ProtobufMask, static_cast<uint32_t>(headerData.size()) };
    std::vector<uint8_t> frame(sizeof(prefix) + headerData.size() + size);
    std::memcpy(frame.data(), prefix, sizeof(prefix));
    std::memcpy(frame.data() + sizeof(prefix), headerData.data(), headerData.size());
    if (size)
    {
        std::memcpy(frame.data() + sizeof(prefix) + headerData.size(), data, size);
    }
    gc.PostToGC(GCEvent::Message, prefix[0], frame.data(), frame.size());
    return true;
}

template<typename T>
static bool SendGCProtobufJob(ClientGC &gc, uint32_t type,
    const T &message, uint64_t jobId)
{
    std::string messageData;
    return message.SerializeToString(&messageData)
        && SendGCProtobufJobData(gc, type, messageData.data(),
            static_cast<uint32_t>(messageData.size()), jobId);
}

static bool IsMinimalPlayerProfile(
    const CMsgGCCStrike15_v2_MatchmakingGC2ClientHello &profile,
    uint32_t accountId)
{
    return profile.has_account_id()
        && profile.account_id() == accountId
        && !profile.has_ongoingmatch()
        && !profile.has_global_stats()
        && !profile.has_penalty_seconds()
        && !profile.has_penalty_reason()
        && !profile.has_vac_banned()
        && !profile.has_ranking()
        && !profile.has_commendation()
        && !profile.has_medals()
        && !profile.has_player_level()
        && !profile.has_player_cur_xp()
        && profile.rankings_size() == 0;
}

static bool PlayerProfileRequestsReturnMinimalProfiles()
{
    ClientGC gc{ 76561197960265729ull };

    CMsgGCCStrike15_v2_ClientRequestPlayersProfile request;
    request.set_account_id(123456);
    request.set_request_level(0x20);
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_ClientRequestPlayersProfile, request);

    EventData event;
    CMsgGCCStrike15_v2_PlayersProfile response;
    bool valid = WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_PlayersProfile, event)
        && ParseHostProtobuf(event, response)
        && !response.has_request_id()
        && response.account_profiles_size() == 1
        && IsMinimalPlayerProfile(response.account_profiles(0), 123456);

    request.Clear();
    request.set_request_id__deprecated(42);
    request.add_account_ids__deprecated(111);
    request.add_account_ids__deprecated(222);
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_ClientRequestPlayersProfile, request);

    event = {};
    response.Clear();
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_PlayersProfile, event)
        && ParseHostProtobuf(event, response)
        && response.has_request_id()
        && response.request_id() == 42
        && response.account_profiles_size() == 2
        && IsMinimalPlayerProfile(response.account_profiles(0), 111)
        && IsMinimalPlayerProfile(response.account_profiles(1), 222);

    return valid;
}

static bool InventoryPersistenceProtectsFiles()
{
    constexpr const char *InventoryDirectory = "csgo_gc";
    constexpr const char *InventoryPath = "csgo_gc/inventory.txt";
    constexpr std::string_view MalformedInventory{ "\"items\"\n{\n\"2\"\n{\n" };

    if (!TestFilesystem::MakeDirectory(InventoryDirectory))
    {
        return false;
    }

    FILE *f = fopen(InventoryPath, "wb");
    if (!f)
    {
        return false;
    }

    bool wroteFile = fwrite(MalformedInventory.data(), 1, MalformedInventory.size(), f)
        == MalformedInventory.size();
    wroteFile &= fclose(f) == 0;
    if (!wroteFile)
    {
        return false;
    }

    {
        Inventory inventory{ 76561197960265729ull };
    }

    bool preserved = LoadFile(InventoryPath) == MalformedInventory;
    TestFilesystem::RemoveFile(InventoryPath);

    {
        Inventory inventory{ 76561197960265729ull };
    }

    KeyValue savedInventory{ "inventory" };
    bool validEmptyInventory = savedInventory.ParseFromFile(InventoryPath)
        && savedInventory.GetNumber<int>("format_version") == 1;

    TestFilesystem::RemoveFile(InventoryPath);
    TestFilesystem::RemoveDirectory(InventoryDirectory);
    return preserved && validEmptyInventory;
}

static bool InventoryPersistenceOrderIsCanonical()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    constexpr const char *InventoryPath = "csgo_gc/inventory.txt";
    constexpr uint32_t HighItemIds[] = { 12, 3, 25, 1, 40, 7 };
    constexpr uint32_t SortedHighItemIds[] = { 1, 3, 7, 12, 25, 40 };

    TestFilesystem::RemoveFile(InventoryPath);
    if (!TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    auto writeUnsortedFixture = [&]() {
        KeyValue root{ "inventory" };
        root.AddNumber("format_version", 1);
        KeyValue &items = root.AddSubkey("items");
        for (uint32_t highItemId : HighItemIds)
        {
            KeyValue &item = items.AddSubkey(std::to_string(highItemId));
            item.AddNumber("inventory", 1073741824u + highItemId);
            item.AddNumber("def_index", 7 + highItemId);
            item.AddNumber("quality", 9);
            item.AddNumber("origin", 3);
            item.AddNumber("rarity", 6);
            // Deliberate slot conflict between two items so that subscription
            // order decides which one the client reports as equipped.
            KeyValue &equipped = item.AddSubkey("equipped_state");
            equipped.AddNumber("2", highItemId <= 7 ? 0 : 1);
        }
        return root.WriteToFile(InventoryPath);
    };

    auto subscriptionItemIds = [](Inventory &inventory) {
        std::vector<uint64_t> ids;
        CMsgSOCacheSubscribed message;
        inventory.BuildCacheSubscription(message, false);
        for (const CMsgSOCacheSubscribed_SubscribedType &object : message.objects())
        {
            if (object.type_id() != SOTypeItem)
            {
                continue;
            }
            for (const std::string &data : object.object_data())
            {
                CSOEconItem item;
                if (!item.ParseFromString(data))
                {
                    return std::vector<uint64_t>{};
                }
                ids.push_back(item.id());
            }
        }
        return ids;
    };

    bool valid = writeUnsortedFixture();
    std::string firstSavedFile;
    std::vector<uint64_t> expectedIds;

    for (int launch = 0; launch < 6 && valid; ++launch)
    {
        if (launch > 0 && launch % 2 == 0)
        {
            // Restore the exact original backup before every launch, just as
            // players restoring a saved inventory.txt do.
            valid &= writeUnsortedFixture();
        }
        if (!valid)
        {
            break;
        }

        Inventory inventory{ SteamId };
        valid &= inventory.Save();
        if (!valid)
        {
            break;
        }

        const std::string savedText = LoadFile(InventoryPath);
        std::vector<uint64_t> ids = subscriptionItemIds(inventory);

        if (launch == 0)
        {
            firstSavedFile = savedText;
            for (uint32_t highItemId : SortedHighItemIds)
            {
                expectedIds.push_back((static_cast<uint64_t>(highItemId) << 32)
                    | (SteamId & 0xffffffffu));
            }
        }
        else
        {
            valid &= savedText == firstSavedFile && ids == expectedIds;
        }

        KeyValue parsed{ "inventory" };
        valid &= parsed.ParseFromFile(InventoryPath);
        const KeyValue *itemsKey = valid ? parsed.GetSubkey("items") : nullptr;
        valid &= itemsKey
            && itemsKey->SubkeyCount() == sizeof(SortedHighItemIds) / sizeof(SortedHighItemIds[0]);
        if (valid)
        {
            size_t index = 0;
            for (const KeyValue &itemKey : *itemsKey)
            {
                if (FromString<uint32_t>(itemKey.Name()) != SortedHighItemIds[index])
                {
                    valid = false;
                    break;
                }
                ++index;
            }
        }
    }

    TestFilesystem::RemoveFile(InventoryPath);
    TestFilesystem::RemoveDirectory("csgo_gc");
    return valid;
}

static bool StatsSubscriptionDuplicatesKeepNewest()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    constexpr uint32_t AccountId = SteamId & UINT32_MAX;
    constexpr uint64_t OldSubscriptionId = (uint64_t{ 3 } << 32) | AccountId;
    constexpr uint64_t NewSubscriptionId = (uint64_t{ 9 } << 32) | AccountId;
    constexpr uint64_t OtherItemId = (uint64_t{ 6 } << 32) | AccountId;
    constexpr const char *InventoryPath = "csgo_gc/inventory.txt";

    TestFilesystem::RemoveFile(InventoryPath);
    if (!TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    KeyValue inventoryKey{ "inventory" };
    inventoryKey.AddNumber("format_version", 1);
    KeyValue &items = inventoryKey.AddSubkey("items");
    auto addItem = [&](uint32_t highItemId, uint32_t defIndex, uint32_t position) {
        KeyValue &item = items.AddSubkey(std::to_string(highItemId));
        item.AddNumber("def_index", defIndex);
        item.AddNumber("inventory", position);
    };
    addItem(3, ItemSchema::ItemStatsSubscription, 30);
    addItem(6, 7, 60);
    addItem(9, ItemSchema::ItemStatsSubscription, 90);
    if (!inventoryKey.WriteToFile(InventoryPath))
    {
        TestFilesystem::RemoveFile(InventoryPath);
        TestFilesystem::RemoveDirectory("csgo_gc");
        return false;
    }

    bool valid = true;
    {
        Inventory inventory{ SteamId };
        const CSOEconItem *newSubscription = inventory.GetItem(NewSubscriptionId);
        std::optional<Inventory::StatsSubscriptionState> subscription
            = inventory.GetStatsSubscription();
        valid &= inventory.ItemCount() == 2
            && !inventory.GetItem(OldSubscriptionId)
            && newSubscription
            && newSubscription->def_index() == ItemSchema::ItemStatsSubscription
            && newSubscription->inventory() == 90
            && inventory.GetItem(OtherItemId)
            && subscription
            && subscription->itemId == NewSubscriptionId
            && subscription->timeInitiated != 0
            && subscription->timeNextCycle > subscription->timeInitiated;
    }

    KeyValue persisted{ "inventory" };
    const KeyValue *persistedItems = nullptr;
    valid &= persisted.ParseFromFile(InventoryPath);
    if (valid)
    {
        persistedItems = persisted.GetSubkey("items");
        const KeyValue *subscription = persisted.GetSubkey("stats_subscription");
        valid &= persistedItems
            && persistedItems->SubkeyCount() == 2
            && !persistedItems->GetSubkey("3")
            && persistedItems->GetSubkey("6")
            && persistedItems->GetSubkey("9")
            && persistedItems->GetSubkey("9")->GetNumber<uint32_t>("inventory") == 90
            && subscription
            && subscription->GetNumber<uint32_t>("time_initiated") != 0;
    }

    TestFilesystem::RemoveFile(InventoryPath);
    TestFilesystem::RemoveDirectory("csgo_gc");
    return valid;
}

static int EquippedSlotForClass(const CSOEconItem &item, uint32_t classId)
{
    int slot = -1;
    for (const CSOEconItemEquipped &equipped : item.equipped_state())
    {
        if (equipped.new_class() == classId)
        {
            if (slot != -1)
            {
                return -2;
            }
            slot = static_cast<int>(equipped.new_slot());
        }
    }
    return slot;
}

static uint64_t DefaultEquipKey(uint32_t classId, uint32_t slotId)
{
    return (static_cast<uint64_t>(classId) << 32) | slotId;
}

static bool ApplyDefaultEquipUpdates(const CMsgSOMultipleObjects &update,
    std::unordered_map<uint64_t, uint32_t> &defaultEquips)
{
    for (const CMsgSOMultipleObjects_SingleObject &object : update.objects_modified())
    {
        if (object.type_id() != SOTypeDefaultEquippedDefinitionInstanceClient)
        {
            continue;
        }

        CSOEconDefaultEquippedDefinitionInstanceClient defaultEquip;
        if (!defaultEquip.ParseFromString(object.object_data())
            || !defaultEquip.has_class_id() || !defaultEquip.has_slot_id())
        {
            return false;
        }

        uint64_t key = DefaultEquipKey(defaultEquip.class_id(), defaultEquip.slot_id());
        if (defaultEquip.item_definition())
        {
            defaultEquips[key] = defaultEquip.item_definition();
        }
        else
        {
            defaultEquips.erase(key);
        }
    }

    return true;
}

static bool DefaultEquipMatches(const std::unordered_map<uint64_t, uint32_t> &defaultEquips,
    uint32_t defIndex, uint32_t classId, uint32_t slotId)
{
    auto it = defaultEquips.find(DefaultEquipKey(classId, slotId));
    return it != defaultEquips.end() && it->second == defIndex;
}

static std::unordered_map<uint64_t, uint32_t> SnapshotDefaultEquips(Inventory &inventory)
{
    CMsgSOCacheSubscribed subscription;
    inventory.BuildCacheSubscription(subscription, false);

    std::unordered_map<uint64_t, uint32_t> defaultEquips;
    for (const CMsgSOCacheSubscribed_SubscribedType &type : subscription.objects())
    {
        if (type.type_id() != SOTypeDefaultEquippedDefinitionInstanceClient)
        {
            continue;
        }

        for (const std::string &data : type.object_data())
        {
            CSOEconDefaultEquippedDefinitionInstanceClient defaultEquip;
            if (defaultEquip.ParseFromString(data) && defaultEquip.item_definition())
            {
                defaultEquips[DefaultEquipKey(defaultEquip.class_id(), defaultEquip.slot_id())]
                    = defaultEquip.item_definition();
            }
        }
    }

    return defaultEquips;
}

static bool WriteLoadoutFixture()
{
    if (!TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    KeyValue inventory{ "inventory" };
    inventory.AddNumber("format_version", 1);
    KeyValue &items = inventory.AddSubkey("items");

    auto addItem = [&](const char *highItemId, uint32_t defIndex, uint32_t class2Slot,
                       bool equipForClass3)
    {
        KeyValue &item = items.AddSubkey(highItemId);
        item.AddNumber("def_index", defIndex);
        KeyValue &equippedState = item.AddSubkey("equipped_state");
        equippedState.AddNumber("2", class2Slot);
        if (equipForClass3)
        {
            equippedState.AddNumber("3", class2Slot);
        }
    };

    addItem("1", 7, 1, true);
    addItem("2", 8, 2, false);
    addItem("3", 10, 3, false);

    KeyValue &defaultEquips = inventory.AddSubkey("default_equips");
    KeyValue &defaultEquip = defaultEquips.AddSubkey("9");
    defaultEquip.AddNumber("class_id", 2);
    defaultEquip.AddNumber("slot_id", 4);
    KeyValue &otherDefaultEquip = defaultEquips.AddSubkey("11");
    otherDefaultEquip.AddNumber("class_id", 2);
    otherDefaultEquip.AddNumber("slot_id", 6);
    return inventory.WriteToFile("csgo_gc/inventory.txt");
}

static bool LoadoutStateTransitionsPreserveClassesAndSwapSlots()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    constexpr uint64_t Item1 = (uint64_t{ 1 } << 32) | (SteamId & UINT32_MAX);
    constexpr uint64_t Item2 = (uint64_t{ 2 } << 32) | (SteamId & UINT32_MAX);
    constexpr uint64_t Item3 = (uint64_t{ 3 } << 32) | (SteamId & UINT32_MAX);
    constexpr uint64_t DefaultItem = ItemIdDefaultItemMask | 9;

    TestFilesystem::RemoveFile("csgo_gc/inventory.txt");
    if (!WriteLoadoutFixture())
    {
        return false;
    }

    bool valid = true;
    {
        Inventory inventory{ SteamId };
        uint64_t version = inventory.Version();
        valid &= version != 0;
        std::unordered_map<uint64_t, uint32_t> clientDefaultEquips{
            { DefaultEquipKey(2, 4), 9 },
            { DefaultEquipKey(2, 6), 11 },
        };

        CMsgSOMultipleObjects unequip;
        valid &= inventory.EquipItem(Item1, 2, 0xffff, false, unequip);
        valid &= unequip.version() == version + 1 && inventory.Version() == unequip.version();
        version = inventory.Version();
        const CSOEconItem *item1 = inventory.GetItem(Item1);
        valid &= item1 && EquippedSlotForClass(*item1, 2) == -1
            && EquippedSlotForClass(*item1, 3) == 1;

        CMsgSOMultipleObjects unchangedUnequip;
        valid &= !inventory.EquipItem(Item1, 2, 0xffff, false, unchangedUnequip)
            && !unchangedUnequip.has_version()
            && unchangedUnequip.objects_modified_size() == 0;

        CMsgSOMultipleObjects move;
        valid &= inventory.EquipItem(Item2, 2, 5, false, move);
        valid &= move.version() == version + 1 && inventory.Version() == move.version();
        version = inventory.Version();
        const CSOEconItem *item2 = inventory.GetItem(Item2);
        valid &= item2 && EquippedSlotForClass(*item2, 2) == 5;

        CMsgSOMultipleObjects uniqueSwap;
        valid &= inventory.EquipItem(Item2, 2, 3, true, uniqueSwap);
        valid &= uniqueSwap.version() == version + 1
            && inventory.Version() == uniqueSwap.version()
            && uniqueSwap.objects_modified_size() >= 2;
        version = inventory.Version();
        item2 = inventory.GetItem(Item2);
        const CSOEconItem *item3 = inventory.GetItem(Item3);
        valid &= item2 && item3
            && EquippedSlotForClass(*item2, 2) == 3
            && EquippedSlotForClass(*item3, 2) == -1;

        CMsgSOMultipleObjects defaultSwap;
        valid &= inventory.EquipItem(DefaultItem, 2, 3, true, defaultSwap);
        valid &= defaultSwap.version() == version + 1
            && inventory.Version() == defaultSwap.version()
            && ApplyDefaultEquipUpdates(defaultSwap, clientDefaultEquips)
            && DefaultEquipMatches(clientDefaultEquips, 9, 2, 3)
            && DefaultEquipMatches(clientDefaultEquips, 11, 2, 6)
            && !clientDefaultEquips.contains(DefaultEquipKey(2, 4));
        version = inventory.Version();
        item1 = inventory.GetItem(Item1);
        item2 = inventory.GetItem(Item2);
        valid &= item1 && item2
            && EquippedSlotForClass(*item1, 3) == 1
            && EquippedSlotForClass(*item2, 2) == 4;

        CMsgSOMultipleObjects defaultToDefaultSwap;
        valid &= inventory.EquipItem(DefaultItem, 2, 6, true, defaultToDefaultSwap);
        valid &= defaultToDefaultSwap.version() == version + 1
            && inventory.Version() == defaultToDefaultSwap.version()
            && ApplyDefaultEquipUpdates(defaultToDefaultSwap, clientDefaultEquips)
            && DefaultEquipMatches(clientDefaultEquips, 11, 2, 3)
            && DefaultEquipMatches(clientDefaultEquips, 9, 2, 6)
            && clientDefaultEquips == SnapshotDefaultEquips(inventory);
    }

    TestFilesystem::RemoveFile("csgo_gc/inventory.txt");
    TestFilesystem::RemoveDirectory("csgo_gc");
    return valid;
}

static bool GameServerInventoryUpdatesOnlyIncludeEquipment()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    auto itemId = [](uint64_t highId) { return (highId << 32) | (SteamId & UINT32_MAX); };
    TestFilesystem::RemoveFile("csgo_gc/inventory.txt");
    if (!WriteLoadoutFixture())
        return false;
    KeyValue fixture{ "inventory" };
    if (!fixture.ParseFromFile("csgo_gc/inventory.txt"))
        return false;
    for (const char *id : { "4", "5" })
        fixture.GetSubkey("items")->AddSubkey(id).AddNumber("def_index", 7);
    if (!fixture.WriteToFile("csgo_gc/inventory.txt")
        || !TestFilesystem::MakeDirectory("csgo")
        || !TestFilesystem::MakeDirectory("csgo/scripts")
        || !TestFilesystem::MakeDirectory("csgo/scripts/items"))
        return false;
    KeyValue schema{ "root" };
    schema.AddSubkey("items_game").AddSubkey("items")
        .AddSubkey("7").AddString("name", "weapon_ak47");
    if (!schema.WriteToFile("csgo/scripts/items/items_game.txt"))
        return false;

    bool valid = true;
    {
        ClientGC gc{ SteamId };
        std::vector<EventData> events;
        auto drain = [&]()
        {
            // A synchronous RCON command is a worker-thread barrier, so absence
            // assertions do not depend on a polling timeout or scheduler timing.
            valid &= gc.RunRconCommand("list_items").rfind("OK", 0) == 0;
            events.clear();
            gc.GetHostEvents(events);
        };
        auto checkUpdates = [&](std::initializer_list<uint64_t> clientIds,
                                std::initializer_list<uint64_t> serverIds)
        {
            std::vector<uint64_t> actualClient, actualServer;
            int clientMessages = 0, serverMessages = 0;
            uint64_t clientVersion = 0, serverVersion = 0;
            for (const EventData &event : events)
            {
                GCMessageRead read{ 0, event.buffer.data(), static_cast<uint32_t>(event.buffer.size()) };
                if (read.TypeUnmasked() != k_ESOMsg_UpdateMultiple)
                    continue;
                CMsgSOMultipleObjects update;
                valid &= read.ReadProtobuf(update) && update.owner_soid().id() == SteamId;
                bool server = event.type == static_cast<int>(HostEvent::NetMessage);
                if (server) { ++serverMessages; serverVersion = update.version(); }
                else { ++clientMessages; clientVersion = update.version(); }
                for (const auto &object : update.objects_modified())
                {
                    if (object.type_id() == SOTypeItem)
                    {
                        CSOEconItem item;
                        valid &= item.ParseFromString(object.object_data());
                        (server ? actualServer : actualClient).push_back(item.id());
                    }
                }
            }
            std::vector<uint64_t> expectedClient{ clientIds }, expectedServer{ serverIds };
            std::sort(actualClient.begin(), actualClient.end());
            std::sort(actualServer.begin(), actualServer.end());
            std::sort(expectedClient.begin(), expectedClient.end());
            std::sort(expectedServer.begin(), expectedServer.end());
            bool matches = actualClient == expectedClient && actualServer == expectedServer
                && clientMessages == 1 && serverMessages == (serverIds.size() ? 1 : 0)
                && (!serverMessages || clientVersion == serverVersion);
            if (!matches)
            {
                std::cerr << "Equipment routing mismatch: client messages=" << clientMessages
                    << " server messages=" << serverMessages << " client ids=";
                for (uint64_t id : actualClient) std::cerr << id << ',';
                std::cerr << " server ids=";
                for (uint64_t id : actualServer) std::cerr << id << ',';
                std::cerr << '\n';
            }
            valid &= matches;
        };
        auto equip = [&](uint64_t id, uint32_t team, uint32_t slot)
        {
            CMsgAdjustItemEquippedState request;
            request.set_item_id(id);
            request.set_new_class(team);
            request.set_new_slot(slot);
            GCMessageWrite write{ k_EMsgGCAdjustItemEquippedState, request };
            gc.PostToGC(GCEvent::Message, write.TypeMasked(), write.Data(), write.Size());
            drain();
        };
        auto positions = [&](std::initializer_list<uint64_t> ids, uint32_t position)
        {
            CMsgSetItemPositions request;
            for (uint64_t id : ids)
            {
                auto *item = request.add_item_positions();
                item->set_item_id(id);
                item->set_position(position++);
            }
            GCMessageWrite write{ k_EMsgGCSetItemPositions, request };
            gc.PostToGC(GCEvent::Message, write.TypeMasked(), write.Data(), write.Size());
            drain();
        };
        // Older clients address items by the 32-bit item id, which this GC
        // stores in the high half of the full id (the low half is the account).
        auto legacyPositions = [&](std::initializer_list<uint64_t> ids, uint32_t position)
        {
            CMsgSetItemPositions request;
            for (uint64_t id : ids)
            {
                auto *item = request.add_item_positions();
                item->set_legacy_item_id(static_cast<uint32_t>(id >> 32));
                item->set_position(position++);
            }
            GCMessageWrite write{ k_EMsgGCSetItemPositions, request };
            gc.PostToGC(GCEvent::Message, write.TypeMasked(), write.Data(), write.Size());
            drain();
        };
        auto checkSingle = [&](uint32_t type, bool serverExpected)
        {
            int clientMessages = 0, serverMessages = 0;
            for (const EventData &event : events)
            {
                GCMessageRead read{ 0, event.buffer.data(), static_cast<uint32_t>(event.buffer.size()) };
                if (read.TypeUnmasked() != type)
                    continue;
                CMsgSOSingleObject object;
                valid &= read.ReadProtobuf(object) && object.type_id() == SOTypeItem
                    && object.owner_soid().id() == SteamId;
                if (event.type == static_cast<int>(HostEvent::NetMessage)) ++serverMessages;
                else ++clientMessages;
            }
            valid &= clientMessages == 1 && serverMessages == (serverExpected ? 1 : 0);
        };

        gc.PostToGC(GCEvent::SOCacheRequest, 0, nullptr, 0);
        drain();
        int subscriptions = 0;
        for (const EventData &event : events)
        {
            if (event.type == static_cast<int>(HostEvent::NetMessage))
            {
                CMsgSOCacheSubscribed subscription;
                valid &= ParseHostProtobuf(event, subscription);
                ++subscriptions;
                for (const auto &type : subscription.objects())
                    if (type.type_id() == SOTypeItem) valid &= type.object_data_size() == 3;
            }
        }
        valid &= subscriptions == 1;
        if (!valid) std::cerr << "Equipment subscription failed, count=" << subscriptions << '\n';
        positions({ itemId(1), itemId(4) }, 100);
        checkUpdates({ itemId(1), itemId(4) }, { itemId(1) });
        positions({ itemId(4), itemId(5) }, 200);
        checkUpdates({ itemId(4), itemId(5) }, {});
        equip(itemId(4), 2, 1); // Displaced item remains equipped for class 3.
        checkUpdates({ itemId(1), itemId(4) }, { itemId(1), itemId(4) });
        equip(itemId(1), 3, 0xffff); // Final unequip must still reach the server.
        checkUpdates({ itemId(1) }, { itemId(1) });
        positions({ itemId(1) }, 300);
        checkUpdates({ itemId(1) }, {});
        valid &= gc.RunRconCommand("remove_item " + std::to_string(itemId(4))) == "OK removed";
        drain();
        checkSingle(k_ESOMsg_Destroy, true);
        valid &= gc.RunRconCommand("remove_item " + std::to_string(itemId(5))) == "OK removed";
        drain();
        checkSingle(k_ESOMsg_Destroy, false);
        valid &= gc.RunRconCommand("give_item 7").rfind("OK item_ids=", 0) == 0;
        drain();
        checkSingle(k_ESOMsg_Create, false);

        // A legacy-only id must resolve to the same item as the full id.
        legacyPositions({ itemId(1) }, 400);
        checkUpdates({ itemId(1) }, {});
        legacyPositions({ itemId(1) }, 500);
        checkUpdates({ itemId(1) }, {});
    }
    TestFilesystem::RemoveFile("csgo/scripts/items/items_game.txt");
    TestFilesystem::RemoveDirectory("csgo/scripts/items");
    TestFilesystem::RemoveDirectory("csgo/scripts");
    TestFilesystem::RemoveDirectory("csgo");
    TestFilesystem::RemoveFile("csgo_gc/inventory.txt");
    TestFilesystem::RemoveDirectory("csgo_gc");
    return valid;
}

static bool SOCacheVersionNegotiationAndRefresh()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    TestFilesystem::RemoveFile("csgo_gc/inventory.txt");
    if (!TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    bool valid = true;
    {
        ClientGC gc{ SteamId };

        CMsgClientHello hello;
        hello.set_version(1);
        GCMessageWrite helloMessage{ k_EMsgGCClientHello, hello };
        gc.PostToGC(GCEvent::Message, helloMessage.TypeMasked(), helloMessage.Data(), helloMessage.Size());

        EventData event;
        CMsgClientWelcome welcome;
        valid &= WaitForHostMessage(gc, k_EMsgGCClientWelcome, event)
            && ParseHostProtobuf(event, welcome)
            && welcome.outofdate_subscribed_caches_size() == 1
            && welcome.uptodate_subscribed_caches_size() == 0;

        uint64_t version = 0;
        if (welcome.outofdate_subscribed_caches_size() == 1)
        {
            const CMsgSOCacheSubscribed &subscription = welcome.outofdate_subscribed_caches(0);
            version = subscription.version();
            valid &= version != 0
                && subscription.has_owner_soid()
                && subscription.owner_soid().type() == SoIdTypeSteamId
                && subscription.owner_soid().id() == SteamId;

            bool foundAccount = false;
            bool foundPersona = false;
            for (const CMsgSOCacheSubscribed_SubscribedType &type : subscription.objects())
            {
                if (type.type_id() == SOTypeGameAccountClient && type.object_data_size() == 1)
                {
                    CSOEconGameAccountClient account;
                    foundAccount = account.ParseFromString(type.object_data(0));
                    valid &= foundAccount && !account.has_elevated_timestamp();
                    // no config.txt is present in the test environment, so the
                    // default frozen prime state must be reported
                    valid &= foundAccount && account.elevated_state() == ElevatedStatePrime;
                }
                else if (type.type_id() == SOTypePersonaDataPublic && type.object_data_size() == 1)
                {
                    CSOPersonaDataPublic personaData;
                    foundPersona = personaData.ParseFromString(type.object_data(0));
                    valid &= foundPersona && personaData.elevated_state();
                }
            }
            valid &= foundAccount && foundPersona;
        }

        CMsgClientHello currentHello;
        CMsgSOCacheHaveVersion *haveVersion = currentHello.add_socache_have_versions();
        haveVersion->mutable_soid()->set_type(SoIdTypeSteamId);
        haveVersion->mutable_soid()->set_id(SteamId);
        haveVersion->set_version(version);
        GCMessageWrite currentHelloMessage{ k_EMsgGCClientHello, currentHello };
        gc.PostToGC(GCEvent::Message, currentHelloMessage.TypeMasked(), currentHelloMessage.Data(),
            currentHelloMessage.Size());

        event = {};
        welcome.Clear();
        valid &= WaitForHostMessage(gc, k_EMsgGCClientWelcome, event)
            && ParseHostProtobuf(event, welcome)
            && welcome.outofdate_subscribed_caches_size() == 0
            && welcome.uptodate_subscribed_caches_size() == 1;
        if (welcome.uptodate_subscribed_caches_size() == 1)
        {
            const CMsgSOCacheSubscriptionCheck &check = welcome.uptodate_subscribed_caches(0);
            valid &= check.version() == version
                && check.has_owner_soid()
                && check.owner_soid().type() == SoIdTypeSteamId
                && check.owner_soid().id() == SteamId;
        }

        CMsgSOCacheSubscriptionRefresh refresh;
        refresh.mutable_owner_soid()->set_type(SoIdTypeSteamId);
        refresh.mutable_owner_soid()->set_id(SteamId);
        GCMessageWrite refreshMessage{ k_ESOMsg_CacheSubscriptionRefresh, refresh };
        gc.PostToGC(GCEvent::Message, refreshMessage.TypeMasked(), refreshMessage.Data(),
            refreshMessage.Size());

        event = {};
        CMsgSOCacheSubscribed refreshed;
        valid &= WaitForHostMessage(gc, k_ESOMsg_CacheSubscribed, event)
            && ParseHostProtobuf(event, refreshed)
            && refreshed.version() == version
            && refreshed.owner_soid().id() == SteamId;
    }

    TestFilesystem::RemoveFile("csgo_gc/inventory.txt");
    TestFilesystem::RemoveDirectory("csgo_gc");
    return valid;
}

static void RemoveCustomizationFixtures()
{
    TestFilesystem::RemoveFile("csgo_gc/inventory.txt");
    TestFilesystem::RemoveFile("csgo_gc/unusual_loot_lists.txt");
    TestFilesystem::RemoveFile("csgo_gc/gc_loot_lists.txt");
    TestFilesystem::RemoveFile("csgo/scripts/items/items_game.txt");
    TestFilesystem::RemoveDirectory("csgo/scripts/items");
    TestFilesystem::RemoveDirectory("csgo/scripts");
    TestFilesystem::RemoveDirectory("csgo");
    TestFilesystem::RemoveDirectory("csgo_gc");
}

static bool ParseItemObject(const CMsgSOSingleObject &object, CSOEconItem &item);

static bool WriteCasketFixture(uint64_t steamId)
{
    if (!TestFilesystem::MakeDirectory("csgo")
        || !TestFilesystem::MakeDirectory("csgo/scripts")
        || !TestFilesystem::MakeDirectory("csgo/scripts/items")
        || !TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    KeyValue schema{ "root" };
    KeyValue &itemsGame = schema.AddSubkey("items_game");
    KeyValue &attributes = itemsGame.AddSubkey("attributes");
    for (uint32_t id : { ItemSchema::AttributeCasketItemsCount,
        ItemSchema::AttributeCasketModificationDate,
        ItemSchema::AttributeCasketIdLow, ItemSchema::AttributeCasketIdHigh })
    {
        attributes.AddSubkey(std::to_string(id)).AddNumber("stored_as_integer", 1);
    }

    KeyValue &schemaItems = itemsGame.AddSubkey("items");
    schemaItems.AddSubkey("7").AddString("name", "weapon_ak47");
    schemaItems.AddSubkey(std::to_string(ItemSchema::ItemCasket))
        .AddString("name", "storage_unit");

    const uint64_t casketId = (uint64_t{ 1 } << 32) | (steamId & UINT32_MAX);
    KeyValue inventory{ "inventory" };
    inventory.AddNumber("format_version", 1);
    KeyValue &ownedItems = inventory.AddSubkey("items");
    auto addItem = [&](uint32_t highId, uint32_t defIndex) -> KeyValue &
    {
        KeyValue &item = ownedItems.AddSubkey(std::to_string(highId));
        item.AddNumber("def_index", defIndex);
        item.AddNumber("quality", ItemSchema::QualityUnique);
        item.AddNumber("origin", ItemOriginTraded);
        item.AddNumber("rarity", ItemSchema::RarityCommon);
        return item;
    };

    addItem(1, ItemSchema::ItemCasket).AddSubkey("attributes")
        .AddNumber(std::to_string(ItemSchema::AttributeCasketItemsCount), 1);

    KeyValue &storedItem = addItem(2, 7);
    KeyValue &storedAttributes = storedItem.AddSubkey("attributes");
    storedAttributes.AddNumber(std::to_string(ItemSchema::AttributeCasketIdLow),
        static_cast<uint32_t>(casketId));
    storedAttributes.AddNumber(std::to_string(ItemSchema::AttributeCasketIdHigh),
        static_cast<uint32_t>(casketId >> 32));

    KeyValue &equippedItem = addItem(3, 7);
    equippedItem.AddSubkey("equipped_state").AddNumber("2", 1);

    return schema.WriteToFile("csgo/scripts/items/items_game.txt")
        && inventory.WriteToFile("csgo_gc/inventory.txt");
}

static bool SendCasketRequest(ClientGC &gc, uint32_t type, uint64_t casketId,
    uint64_t itemId, std::vector<EventData> &events)
{
    CMsgCasketItem request;
    request.set_casket_item_id(casketId);
    if (itemId)
    {
        request.set_item_item_id(itemId);
    }
    GCMessageWrite write{ type, request };
    gc.PostToGC(GCEvent::Message, write.TypeMasked(), write.Data(), write.Size());
    return WaitForHostMessagesUntil(gc, k_EMsgGCItemCustomizationNotification, events);
}

static bool CasketContentsAreLoadedOnDemand()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    auto itemId = [](uint32_t highId)
    {
        return (uint64_t{ highId } << 32) | (SteamId & UINT32_MAX);
    };
    const uint64_t CasketId = itemId(1);
    const uint64_t StoredItemId = itemId(2);
    const uint64_t EquippedItemId = itemId(3);

    RemoveCustomizationFixtures();
    if (!WriteCasketFixture(SteamId))
    {
        RemoveCustomizationFixtures();
        return false;
    }

    bool valid = true;
    {
        ClientGC gc{ SteamId };
        CMsgClientHello hello;
        hello.set_version(1);
        GCMessageWrite helloWrite{ k_EMsgGCClientHello, hello };
        gc.PostToGC(GCEvent::Message, helloWrite.TypeMasked(), helloWrite.Data(), helloWrite.Size());

        EventData event;
        CMsgClientWelcome welcome;
        valid &= WaitForHostMessage(gc, k_EMsgGCClientWelcome, event)
            && ParseHostProtobuf(event, welcome)
            && welcome.outofdate_subscribed_caches_size() == 1;
        if (welcome.outofdate_subscribed_caches_size() == 1)
        {
            std::unordered_set<uint64_t> clientItems;
            for (const auto &type : welcome.outofdate_subscribed_caches(0).objects())
            {
                if (type.type_id() != SOTypeItem)
                    continue;
                for (const std::string &data : type.object_data())
                {
                    CSOEconItem item;
                    valid &= item.ParseFromString(data);
                    if (item.has_id()) clientItems.insert(item.id());
                }
            }
            valid &= clientItems == std::unordered_set<uint64_t>{ CasketId, EquippedItemId }
                && !clientItems.contains(StoredItemId);
        }

        valid &= gc.RunRconCommand("list_items").rfind("OK", 0) == 0;
        std::vector<EventData> events;
        gc.GetHostEvents(events);

        valid &= SendCasketRequest(gc, k_EMsgGCCasketItemLoadContents,
            CasketId, 0, events)
            && events.size() == 2
            && (static_cast<uint32_t>(events[0].id) & ~ProtobufMask) == k_ESOMsg_Create
            && (static_cast<uint32_t>(events[1].id) & ~ProtobufMask)
                == k_EMsgGCItemCustomizationNotification;
        if (events.size() == 2)
        {
            CMsgSOSingleObject create;
            CSOEconItem item;
            CMsgGCItemCustomizationNotification notification;
            valid &= ParseHostProtobuf(events[0], create)
                && ParseItemObject(create, item) && item.id() == StoredItemId
                && ParseHostProtobuf(events[1], notification)
                && notification.request() == k_EGCItemCustomizationNotification_CasketContents
                && notification.item_id_size() == 1
                && notification.item_id(0) == CasketId;
        }

        events.clear();
        valid &= SendCasketRequest(gc, k_EMsgGCCasketItemLoadContents,
            CasketId, 0, events)
            && events.size() == 1
            && (static_cast<uint32_t>(events[0].id) & ~ProtobufMask)
                == k_EMsgGCItemCustomizationNotification;

        gc.PostToGC(GCEvent::SOCacheRequest, 0, nullptr, 0);
        valid &= gc.RunRconCommand("list_items").rfind("OK", 0) == 0;
        events.clear();
        gc.GetHostEvents(events);
        int serverSubscriptions = 0;
        for (const EventData &serverEvent : events)
        {
            if (serverEvent.type != static_cast<int>(HostEvent::NetMessage))
            {
                continue;
            }
            GCMessageRead serverRead{ 0, serverEvent.buffer.data(),
                static_cast<uint32_t>(serverEvent.buffer.size()) };
            if (!serverRead.IsValid()
                || serverRead.TypeUnmasked() != k_ESOMsg_CacheSubscribed)
            {
                continue;
            }
            ++serverSubscriptions;
            CMsgSOCacheSubscribed subscription;
            valid &= ParseHostProtobuf(serverEvent, subscription);
            std::unordered_set<uint64_t> serverItems;
            for (const auto &type : subscription.objects())
            {
                if (type.type_id() != SOTypeItem)
                    continue;
                for (const std::string &data : type.object_data())
                {
                    CSOEconItem item;
                    valid &= item.ParseFromString(data);
                    if (item.has_id()) serverItems.insert(item.id());
                }
            }
            const bool serverItemsMatch
                = serverItems == std::unordered_set<uint64_t>{ EquippedItemId };
            if (!serverItemsMatch)
            {
                std::cerr << "Unexpected server inventory ids:";
                for (uint64_t id : serverItems) std::cerr << ' ' << id;
                std::cerr << '\n';
            }
            valid &= serverItemsMatch;
        }
        if (serverSubscriptions != 1)
        {
            std::cerr << "Expected one server subscription, got " << serverSubscriptions
                << " from " << events.size() << " events\n";
            for (const EventData &serverEvent : events)
            {
                std::cerr << "  event=" << serverEvent.type << " id=" << serverEvent.id << '\n';
            }
        }
        valid &= serverSubscriptions == 1;

        events.clear();
        const bool depositMessages
            = SendCasketRequest(gc, k_EMsgGCCasketItemAdd,
                CasketId, EquippedItemId, events)
            && events.size() == 3
            && (static_cast<uint32_t>(events[0].id) & ~ProtobufMask) == k_ESOMsg_Update
            && (static_cast<uint32_t>(events[1].id) & ~ProtobufMask) == k_ESOMsg_Update
            && (static_cast<uint32_t>(events[2].id) & ~ProtobufMask)
                == k_EMsgGCItemCustomizationNotification;
        if (!depositMessages)
        {
            std::cerr << "Deposit events:";
            for (const EventData &depositEvent : events)
                std::cerr << ' ' << (static_cast<uint32_t>(depositEvent.id) & ~ProtobufMask);
            std::cerr << '\n';
        }
        valid &= depositMessages;
        if (events.size() == 3)
        {
            CMsgSOSingleObject itemUpdate, casketUpdate;
            CSOEconItem depositedItem, updatedCasket;
            CMsgGCItemCustomizationNotification notification;
            valid &= ParseHostProtobuf(events[0], itemUpdate)
                && ParseItemObject(itemUpdate, depositedItem)
                && depositedItem.id() == EquippedItemId
                && depositedItem.equipped_state_size() == 0
                && ParseHostProtobuf(events[1], casketUpdate)
                && ParseItemObject(casketUpdate, updatedCasket)
                && updatedCasket.id() == CasketId
                && ParseHostProtobuf(events[2], notification)
                && notification.request() == k_EGCItemCustomizationNotification_CasketAdded;

            uint32_t casketIdLow = 0;
            uint32_t casketIdHigh = 0;
            bool hasCasketIdLow = false;
            bool hasCasketIdHigh = false;
            for (const CSOEconItemAttribute &attribute : depositedItem.attribute())
            {
                if (attribute.def_index() == ItemSchema::AttributeCasketIdLow
                    && attribute.value_bytes().size() == sizeof(casketIdLow))
                {
                    std::memcpy(&casketIdLow, attribute.value_bytes().data(), sizeof(casketIdLow));
                    hasCasketIdLow = true;
                }
                else if (attribute.def_index() == ItemSchema::AttributeCasketIdHigh
                    && attribute.value_bytes().size() == sizeof(casketIdHigh))
                {
                    std::memcpy(&casketIdHigh, attribute.value_bytes().data(), sizeof(casketIdHigh));
                    hasCasketIdHigh = true;
                }
            }
            valid &= hasCasketIdLow && hasCasketIdHigh
                && casketIdLow == static_cast<uint32_t>(CasketId)
                && casketIdHigh == static_cast<uint32_t>(CasketId >> 32);
        }

        events.clear();
        valid &= SendCasketRequest(gc, k_EMsgGCCasketItemLoadContents,
            CasketId, 0, events)
            && events.size() == 1
            && (static_cast<uint32_t>(events[0].id) & ~ProtobufMask)
                == k_EMsgGCItemCustomizationNotification;

        events.clear();
        const bool depositedWithdrawMessages
            = SendCasketRequest(gc, k_EMsgGCCasketItemExtract,
                CasketId, EquippedItemId, events)
            && events.size() == 3
            && (static_cast<uint32_t>(events[0].id) & ~ProtobufMask) == k_ESOMsg_Update
            && (static_cast<uint32_t>(events[1].id) & ~ProtobufMask) == k_ESOMsg_Update
            && (static_cast<uint32_t>(events[2].id) & ~ProtobufMask)
                == k_EMsgGCItemCustomizationNotification;
        if (!depositedWithdrawMessages)
        {
            std::cerr << "Deposited withdraw events:";
            for (const EventData &withdrawEvent : events)
                std::cerr << ' ' << (static_cast<uint32_t>(withdrawEvent.id) & ~ProtobufMask);
            std::cerr << '\n';
        }
        valid &= depositedWithdrawMessages;
        if (events.size() == 3)
        {
            CMsgSOSingleObject itemUpdate, casketUpdate;
            CSOEconItem withdrawnItem, updatedCasket;
            CMsgGCItemCustomizationNotification notification;
            valid &= ParseHostProtobuf(events[0], itemUpdate)
                && ParseItemObject(itemUpdate, withdrawnItem)
                && withdrawnItem.id() == EquippedItemId
                && ParseHostProtobuf(events[1], casketUpdate)
                && ParseItemObject(casketUpdate, updatedCasket)
                && updatedCasket.id() == CasketId
                && ParseHostProtobuf(events[2], notification)
                && notification.request() == k_EGCItemCustomizationNotification_CasketRemoved;
            for (const CSOEconItemAttribute &attribute : withdrawnItem.attribute())
            {
                valid &= attribute.def_index() != ItemSchema::AttributeCasketIdLow
                    && attribute.def_index() != ItemSchema::AttributeCasketIdHigh;
            }
        }

        events.clear();
        const bool knownWithdrawMessages
            = SendCasketRequest(gc, k_EMsgGCCasketItemExtract,
                CasketId, StoredItemId, events)
            && events.size() == 3
            && (static_cast<uint32_t>(events[0].id) & ~ProtobufMask) == k_ESOMsg_Update
            && (static_cast<uint32_t>(events[1].id) & ~ProtobufMask) == k_ESOMsg_Update
            && (static_cast<uint32_t>(events[2].id) & ~ProtobufMask)
                == k_EMsgGCItemCustomizationNotification;
        if (!knownWithdrawMessages)
        {
            std::cerr << "Known withdraw events:";
            for (const EventData &withdrawEvent : events)
                std::cerr << ' ' << (static_cast<uint32_t>(withdrawEvent.id) & ~ProtobufMask);
            std::cerr << '\n';
        }
        valid &= knownWithdrawMessages;
        if (events.size() == 3)
        {
            std::unordered_set<uint64_t> updatedItems;
            for (size_t i = 0; i < 2; ++i)
            {
                CMsgSOSingleObject update;
                CSOEconItem item;
                valid &= ParseHostProtobuf(events[i], update)
                    && ParseItemObject(update, item);
                if (item.has_id()) updatedItems.insert(item.id());
            }
            CMsgGCItemCustomizationNotification notification;
            valid &= updatedItems == std::unordered_set<uint64_t>{ CasketId, StoredItemId }
                && ParseHostProtobuf(events[2], notification)
                && notification.request() == k_EGCItemCustomizationNotification_CasketRemoved;
        }
    }

    RemoveCustomizationFixtures();
    if (!WriteCasketFixture(SteamId))
    {
        RemoveCustomizationFixtures();
        return false;
    }
    {
        ClientGC gc{ SteamId };
        CMsgClientHello hello;
        hello.set_version(1);
        GCMessageWrite helloWrite{ k_EMsgGCClientHello, hello };
        gc.PostToGC(GCEvent::Message, helloWrite.TypeMasked(), helloWrite.Data(), helloWrite.Size());
        EventData event;
        CMsgClientWelcome welcome;
        valid &= WaitForHostMessage(gc, k_EMsgGCClientWelcome, event)
            && ParseHostProtobuf(event, welcome)
            && welcome.outofdate_subscribed_caches_size() == 1;

        valid &= gc.RunRconCommand("list_items").rfind("OK", 0) == 0;
        std::vector<EventData> events;
        gc.GetHostEvents(events);
        const bool unseenWithdrawMessages
            = SendCasketRequest(gc, k_EMsgGCCasketItemExtract,
                CasketId, StoredItemId, events)
            && events.size() == 3
            && (static_cast<uint32_t>(events[0].id) & ~ProtobufMask) == k_ESOMsg_Create
            && (static_cast<uint32_t>(events[1].id) & ~ProtobufMask) == k_ESOMsg_Update
            && (static_cast<uint32_t>(events[2].id) & ~ProtobufMask)
                == k_EMsgGCItemCustomizationNotification;
        if (!unseenWithdrawMessages)
        {
            std::cerr << "Unseen withdraw events:";
            for (const EventData &withdrawEvent : events)
                std::cerr << ' ' << (static_cast<uint32_t>(withdrawEvent.id) & ~ProtobufMask);
            std::cerr << '\n';
        }
        valid &= unseenWithdrawMessages;
        if (events.size() == 3)
        {
            CMsgSOSingleObject create, update;
            CSOEconItem createdItem, updatedCasket;
            valid &= ParseHostProtobuf(events[0], create)
                && ParseItemObject(create, createdItem)
                && createdItem.id() == StoredItemId
                && ParseHostProtobuf(events[1], update)
                && ParseItemObject(update, updatedCasket)
                && updatedCasket.id() == CasketId;
        }
    }

    RemoveCustomizationFixtures();
    return valid;
}

static bool WriteCustomizationFixtures()
{
    if (!TestFilesystem::MakeDirectory("csgo")
        || !TestFilesystem::MakeDirectory("csgo/scripts")
        || !TestFilesystem::MakeDirectory("csgo/scripts/items")
        || !TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    KeyValue schema{ "root" };
    KeyValue &itemsGame = schema.AddSubkey("items_game");

    KeyValue &attributes = itemsGame.AddSubkey("attributes");
    attributes.AddSubkey(std::to_string(ItemSchema::AttributeStickerId0))
        .AddNumber("stored_as_integer", 1);
    attributes.AddSubkey(std::to_string(ItemSchema::AttributeStickerWear0))
        .AddString("attribute_type", "float");
    attributes.AddSubkey(std::to_string(ItemSchema::AttributeStickerScale0))
        .AddString("attribute_type", "float");
    attributes.AddSubkey(std::to_string(ItemSchema::AttributeStickerRotation0))
        .AddString("attribute_type", "float");
    attributes.AddSubkey(std::to_string(ItemSchema::AttributeCustomName))
        .AddString("attribute_type", "string");

    KeyValue &items = itemsGame.AddSubkey("items");
    KeyValue &weapon = items.AddSubkey("7");
    weapon.AddString("name", "weapon_ak47");
    weapon.AddString("item_rarity", "uncommon");
    KeyValue &weaponCapabilities = weapon.AddSubkey("capabilities");
    weaponCapabilities.AddNumber("can_sticker", 1);
    weaponCapabilities.AddNumber("nameable", 1);

    items.AddSubkey(std::to_string(ItemSchema::ItemSticker)).AddString("name", "sticker");
    items.AddSubkey("999").AddString("name", "name_tag");

    KeyValue inventory{ "inventory" };
    inventory.AddNumber("format_version", 1);
    KeyValue &inventoryItems = inventory.AddSubkey("items");

    auto addSticker = [&](const char *highItemId, uint32_t stickerKit)
    {
        KeyValue &item = inventoryItems.AddSubkey(highItemId);
        item.AddNumber("def_index", ItemSchema::ItemSticker);
        item.AddNumber("origin", ItemOriginTraded);
        item.AddNumber("rarity", ItemSchema::RarityCommon);
        item.AddSubkey("attributes")
            .AddNumber(std::to_string(ItemSchema::AttributeStickerId0), stickerKit);
    };
    auto addNameTag = [&](const char *highItemId)
    {
        KeyValue &item = inventoryItems.AddSubkey(highItemId);
        item.AddNumber("def_index", 999);
        item.AddNumber("origin", ItemOriginTraded);
        item.AddNumber("rarity", ItemSchema::RarityCommon);
    };

    addSticker("1", 101);
    addSticker("2", 102);
    addNameTag("3");
    addNameTag("4");

    KeyValue unusualLootLists{ "unusual_loot_lists" };
    KeyValue gcLootLists{ "gc_loot_lists" };
    return schema.WriteToFile("csgo/scripts/items/items_game.txt")
        && inventory.WriteToFile("csgo_gc/inventory.txt")
        && unusualLootLists.WriteToFile("csgo_gc/unusual_loot_lists.txt")
        && gcLootLists.WriteToFile("csgo_gc/gc_loot_lists.txt");
}

static bool ParseItemObject(const CMsgSOSingleObject &object, CSOEconItem &item)
{
    return object.type_id() == SOTypeItem && item.ParseFromString(object.object_data());
}

static bool WriteRehashFixtures()
{
    if (!WriteCustomizationFixtures())
    {
        return false;
    }
    KeyValue schema{ "root" };
    KeyValue inventory{ "inventory" };
    if (!schema.ParseFromFile("csgo/scripts/items/items_game.txt")
        || !inventory.ParseFromFile("csgo_gc/inventory.txt"))
    {
        return false;
    }
    KeyValue &game = *schema.GetSubkey("items_game");
    KeyValue &attributes = *game.GetSubkey("attributes");
    for (uint32_t id : { ItemSchema::AttributeSpraysRemaining,
        ItemSchema::AttributeTexturePrefab, ItemSchema::AttributeTextureSeed })
    {
        attributes.AddSubkey(std::to_string(id)).AddNumber("stored_as_integer", 1);
    }
    attributes.AddSubkey(std::to_string(ItemSchema::AttributeTextureWear))
        .AddString("attribute_type", "float");
    KeyValue &items = *game.GetSubkey("items");
    items.AddSubkey(std::to_string(ItemSchema::ItemSpray)).AddString("name", "spray");
    items.AddSubkey(std::to_string(ItemSchema::ItemSprayPaint)).AddString("name", "spraypaint");
    for (const char *id : { "1001", "1002" })
    {
        KeyValue &crate = items.AddSubkey(id);
        crate.AddString("name", std::string{ "crate_" } + id);
        crate.AddString("loot_list_name", "rehash_loot");
    }
    game.AddSubkey("client_loot_lists").AddSubkey("rehash_loot")
        .AddNumber("weapon_ak47", 1);
    KeyValue &paintKits = game.AddSubkey("paint_kits");
    paintKits.AddSubkey("101").AddString("name", "rehash_input");
    paintKits.AddSubkey("102").AddString("name", "rehash_output");
    KeyValue &rarities = game.AddSubkey("paint_kits_rarity");
    rarities.AddString("rehash_input", "common");
    rarities.AddString("rehash_output", "uncommon");
    KeyValue &collection = game.AddSubkey("item_sets").AddSubkey("rehash_collection");
    collection.AddNumber("is_collection", 1);
    KeyValue &collectionItems = collection.AddSubkey("items");
    collectionItems.AddNumber("[rehash_input]weapon_ak47", 1);
    collectionItems.AddNumber("[rehash_output]weapon_ak47", 1);

    KeyValue &owned = *inventory.GetSubkey("items");
    auto addItem = [&](uint32_t id, uint32_t defIndex) -> KeyValue &
    {
        KeyValue &item = owned.AddSubkey(std::to_string(id));
        item.AddNumber("def_index", defIndex);
        item.AddNumber("quality", ItemSchema::QualityUnique);
        item.AddNumber("origin", ItemOriginTraded);
        item.AddNumber("rarity", ItemSchema::RarityUncommon);
        return item;
    };
    addItem(5, ItemSchema::ItemSpray);
    addItem(6, 1001);
    addItem(7, 1002);
    for (uint32_t id = 8; id < 18; ++id)
    {
        KeyValue &itemAttributes = addItem(id, 7).AddSubkey("attributes");
        itemAttributes.AddNumber(std::to_string(ItemSchema::AttributeTexturePrefab), 101);
        itemAttributes.AddNumber(std::to_string(ItemSchema::AttributeTextureWear), 0.25f);
    }
    return schema.WriteToFile("csgo/scripts/items/items_game.txt")
        && inventory.WriteToFile("csgo_gc/inventory.txt");
}

static bool InventoryInsertionsSurviveRehash()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    auto itemId = [](uint32_t high) { return (uint64_t{ high } << 32) | (SteamId & 0xffffffffull); };
    bool valid = true;
    for (int path = 0; path < 6; ++path)
    {
        if (!WriteRehashFixtures())
        {
            RemoveCustomizationFixtures();
            return false;
        }
        {
            Inventory inventory{ SteamId };
            size_t buckets = InventoryTestAccess::ForceNextInsertionToRehash(inventory);
            CMsgSOSingleObject create, destroy, unusedKey;
            CMsgGCItemCustomizationNotification notification;
            uint64_t consumedId = 0;
            uint64_t createdId = 0;
            bool success = false;
            if (path == 0)
            {
                consumedId = itemId(5);
                Inventory::UseItemResult result;
                success = inventory.UseItem(consumedId, result);
                destroy = result.destroy;
                if (result.notification.item_id_size())
                {
                    createdId = result.notification.item_id(0);
                }
            }
            else if (path == 1)
            {
                consumedId = itemId(6);
                success = inventory.UnlockCrate(consumedId, 0, destroy, unusedKey, create, notification);
            }
            else if (path == 2)
            {
                consumedId = itemId(7);
                success = inventory.OpenSouvenirPackage(consumedId, destroy, create, notification);
            }
            else if (path == 3)
            {
                consumedId = itemId(1);
                CMsgApplySticker request;
                request.set_sticker_item_id(consumedId);
                request.set_sticker_slot(0);
                request.set_baseitem_defidx(7);
                success = inventory.ApplySticker(request, create, destroy, notification);
            }
            else if (path == 4)
            {
                consumedId = itemId(3);
                success = inventory.NameBaseItem(consumedId, 7, "rehash", create, destroy, notification);
            }
            else
            {
                std::vector<uint64_t> inputs;
                for (uint32_t id = 8; id < 18; ++id)
                {
                    inputs.push_back(itemId(id));
                }
                std::vector<CMsgSOSingleObject> destroyed;
                int16_t recipe = -1;
                success = inventory.TradeUp(inputs, destroyed, create, recipe);
                valid &= destroyed.size() == inputs.size();
                for (size_t i = 0; i < destroyed.size(); ++i)
                {
                    CSOEconItem removed;
                    valid &= i < inputs.size() && ParseItemObject(destroyed[i], removed)
                        && removed.id() == inputs[i] && !inventory.GetItem(inputs[i]);
                }
            }
            if (path != 0)
            {
                CSOEconItem created;
                valid &= ParseItemObject(create, created);
                createdId = created.id();
            }
            if (consumedId)
            {
                CSOEconItem removed;
                valid &= ParseItemObject(destroy, removed) && removed.id() == consumedId
                    && !inventory.GetItem(consumedId);
            }
            valid &= success && createdId && inventory.GetItem(createdId)
                && InventoryTestAccess::Rehashed(inventory, buckets);
            std::printf("Inventory rehash path %d: %s\n", path, success ? "completed" : "FAILED");
        }
    }
    RemoveCustomizationFixtures();
    return valid;
}

static bool ParseRecurringSubscriptionObject(const CMsgSOSingleObject &object,
    CSOAccountRecurringSubscription &subscription)
{
    return object.type_id() == SOTypeAccountRecurringSubscription
        && subscription.ParseFromString(object.object_data());
}

static bool HasAttribute(const CSOEconItem &item, uint32_t defIndex)
{
    for (const CSOEconItemAttribute &attribute : item.attribute())
    {
        if (attribute.def_index() == defIndex)
        {
            return true;
        }
    }
    return false;
}

static bool GetUint32Attribute(const CSOEconItem &item, uint32_t defIndex, uint32_t &value)
{
    for (const CSOEconItemAttribute &attribute : item.attribute())
    {
        if (attribute.def_index() == defIndex && attribute.value_bytes().size() == sizeof(value))
        {
            std::memcpy(&value, attribute.value_bytes().data(), sizeof(value));
            return true;
        }
    }

    return false;
}

static bool ScrapeStickerUntilRemoved(Inventory &inventory, uint64_t itemId,
    bool expectDestroyed, std::string_view expectedName)
{
    CMsgApplySticker scrape;
    scrape.set_item_item_id(itemId);
    scrape.set_sticker_slot(0);

    for (int i = 0; i < 12; i++)
    {
        CMsgSOSingleObject update;
        CMsgSOSingleObject destroy;
        CMsgGCItemCustomizationNotification notification;
        if (!inventory.ScrapeSticker(scrape, update, destroy, notification))
        {
            return false;
        }

        const CSOEconItem *item = inventory.GetItem(itemId);
        if (!item)
        {
            CSOEconItem destroyedItem;
            return expectDestroyed
                && !update.has_object_data()
                && ParseItemObject(destroy, destroyedItem)
                && destroyedItem.id() == itemId
                && notification.request() == k_EGCItemCustomizationNotification_RemoveSticker
                && notification.item_id_size() == 1
                && notification.item_id(0) == (ItemIdDefaultItemMask | 7);
        }

        if (!HasAttribute(*item, ItemSchema::AttributeStickerId0))
        {
            CSOEconItem updatedItem;
            return !expectDestroyed
                && ParseItemObject(update, updatedItem)
                && !destroy.has_object_data()
                && updatedItem.id() == itemId
                && updatedItem.attribute_size() == 1
                && updatedItem.attribute(0).def_index() == ItemSchema::AttributeCustomName
                && inventory.GetItemSchema().AttributeString(&updatedItem.attribute(0)) == expectedName
                && notification.request() == k_EGCItemCustomizationNotification_RemoveSticker
                && notification.item_id_size() == 1
                && notification.item_id(0) == itemId;
        }
    }

    return false;
}

static bool BaseItemCustomizationsPreserveRemainingState()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    auto itemId = [&](uint32_t highItemId)
    {
        return (static_cast<uint64_t>(highItemId) << 32) | (SteamId & UINT32_MAX);
    };

    RemoveCustomizationFixtures();
    if (!WriteCustomizationFixtures())
    {
        RemoveCustomizationFixtures();
        return false;
    }

    bool valid = true;
    {
        Inventory inventory{ SteamId };

        CMsgApplySticker applyToBase;
        applyToBase.set_sticker_item_id(itemId(1));
        applyToBase.set_sticker_slot(0);
        applyToBase.set_baseitem_defidx(7);
        CMsgSOSingleObject stickerCreate;
        CMsgSOSingleObject stickerDestroy;
        CMsgGCItemCustomizationNotification stickerNotification;
        valid &= inventory.ApplySticker(applyToBase, stickerCreate, stickerDestroy,
            stickerNotification);

        CSOEconItem stickerClone;
        valid &= ParseItemObject(stickerCreate, stickerClone)
            && stickerClone.origin() == ItemOriginBaseItem
            && stickerClone.rarity() == ItemSchema::RarityDefault;

        CMsgSOSingleObject nameUpdate;
        CMsgSOSingleObject nameTagDestroy;
        CMsgGCItemCustomizationNotification nameNotification;
        valid &= inventory.NameItem(itemId(3), stickerClone.id(), "named",
            nameUpdate, nameTagDestroy, nameNotification);
        valid &= ScrapeStickerUntilRemoved(inventory, stickerClone.id(), false, "named");

        CMsgSOSingleObject removeNameUpdate;
        CMsgSOSingleObject removeNameDestroy;
        CMsgGCItemCustomizationNotification removeNameNotification;
        valid &= inventory.RemoveItemName(stickerClone.id(), removeNameUpdate,
            removeNameDestroy, removeNameNotification);
        CSOEconItem destroyedStickerClone;
        valid &= !inventory.GetItem(stickerClone.id())
            && !removeNameUpdate.has_object_data()
            && ParseItemObject(removeNameDestroy, destroyedStickerClone)
            && destroyedStickerClone.id() == stickerClone.id();

        CMsgSOSingleObject nameCreate;
        CMsgSOSingleObject secondNameTagDestroy;
        CMsgGCItemCustomizationNotification secondNameNotification;
        valid &= inventory.NameBaseItem(itemId(4), 7, "named", nameCreate,
            secondNameTagDestroy, secondNameNotification);

        CSOEconItem nameClone;
        valid &= ParseItemObject(nameCreate, nameClone)
            && nameClone.origin() == ItemOriginBaseItem
            && nameClone.rarity() == ItemSchema::RarityDefault;

        CMsgApplySticker applyToNamedClone;
        applyToNamedClone.set_sticker_item_id(itemId(2));
        applyToNamedClone.set_sticker_slot(0);
        applyToNamedClone.set_item_item_id(nameClone.id());
        CMsgSOSingleObject secondStickerUpdate;
        CMsgSOSingleObject secondStickerDestroy;
        CMsgGCItemCustomizationNotification secondStickerNotification;
        valid &= inventory.ApplySticker(applyToNamedClone, secondStickerUpdate,
            secondStickerDestroy, secondStickerNotification);

        CMsgSOSingleObject secondRemoveNameUpdate;
        CMsgSOSingleObject secondRemoveNameDestroy;
        CMsgGCItemCustomizationNotification secondRemoveNameNotification;
        valid &= inventory.RemoveItemName(nameClone.id(), secondRemoveNameUpdate,
            secondRemoveNameDestroy, secondRemoveNameNotification);
        const CSOEconItem *unnamedClone = inventory.GetItem(nameClone.id());
        CSOEconItem updatedUnnamedClone;
        valid &= unnamedClone
            && unnamedClone->custom_name().empty()
            && !HasAttribute(*unnamedClone, ItemSchema::AttributeCustomName)
            && HasAttribute(*unnamedClone, ItemSchema::AttributeStickerId0)
            && ParseItemObject(secondRemoveNameUpdate, updatedUnnamedClone)
            && !secondRemoveNameDestroy.has_object_data();

        valid &= ScrapeStickerUntilRemoved(inventory, nameClone.id(), true, {});
    }

    RemoveCustomizationFixtures();
    return valid;
}

static void RemoveStatTrakFixtures()
{
    TestFilesystem::RemoveFile("csgo_gc/inventory.txt");
    TestFilesystem::RemoveFile("csgo_gc/unusual_loot_lists.txt");
    TestFilesystem::RemoveFile("csgo_gc/gc_loot_lists.txt");
    TestFilesystem::RemoveFile("csgo/scripts/items/items_game.txt");
    TestFilesystem::RemoveDirectory("csgo/scripts/items");
    TestFilesystem::RemoveDirectory("csgo/scripts");
    TestFilesystem::RemoveDirectory("csgo");
    TestFilesystem::RemoveDirectory("csgo_gc");
}

static bool WriteStatTrakFixtures()
{
    if (!TestFilesystem::MakeDirectory("csgo")
        || !TestFilesystem::MakeDirectory("csgo/scripts")
        || !TestFilesystem::MakeDirectory("csgo/scripts/items")
        || !TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    KeyValue schema{ "root" };
    KeyValue &itemsGame = schema.AddSubkey("items_game");
    KeyValue &attributes = itemsGame.AddSubkey("attributes");
    attributes.AddSubkey(std::to_string(ItemSchema::AttributeKillEater))
        .AddNumber("stored_as_integer", 1);
    attributes.AddSubkey(std::to_string(ItemSchema::AttributeKillEaterScoreType))
        .AddNumber("stored_as_integer", 1);

    KeyValue &items = itemsGame.AddSubkey("items");
    items.AddSubkey(std::to_string(ItemSchema::ItemStatTrakSwapTool))
        .AddString("name", "stattrak_swap_tool");
    KeyValue &bundle = items.AddSubkey(std::to_string(ItemSchema::ItemStatTrakSwapToolBundle));
    bundle.AddString("name", "crate_stattrak_swap_tool");
    bundle.AddString("loot_list_name", "bundle_tool_stattrak_swap");

    auto addKnifeDefinition = [&](uint32_t defIndex, const char *name)
    {
        KeyValue &knife = items.AddSubkey(std::to_string(defIndex));
        knife.AddString("name", name);
        knife.AddSubkey("capabilities").AddNumber("can_stattrack_swap", 1);
    };
    addKnifeDefinition(500, "weapon_knife");
    addKnifeDefinition(507, "weapon_knife_karambit");

    KeyValue inventory{ "inventory" };
    inventory.AddNumber("format_version", 1);
    KeyValue &inventoryItems = inventory.AddSubkey("items");

    auto addItem = [&](const char *highItemId, uint32_t defIndex, uint32_t quality,
        uint32_t rarity)
    {
        KeyValue &item = inventoryItems.AddSubkey(highItemId);
        item.AddNumber("def_index", defIndex);
        item.AddNumber("quality", quality);
        item.AddNumber("origin", ItemOriginTraded);
        item.AddNumber("rarity", rarity);
        return &item;
    };

    addItem("1", ItemSchema::ItemStatTrakSwapToolBundle,
        ItemSchema::QualityUnique, ItemSchema::RarityCommon);
    addItem("2", ItemSchema::ItemStatTrakSwapTool,
        ItemSchema::QualityUnique, ItemSchema::RarityCommon);

    KeyValue *karambit = addItem("3", 507,
        ItemSchema::QualityUnusual, ItemSchema::RarityAncient);
    KeyValue &karambitAttributes = karambit->AddSubkey("attributes");
    karambitAttributes.AddNumber(std::to_string(ItemSchema::AttributeKillEater), 7);
    karambitAttributes.AddNumber(std::to_string(ItemSchema::AttributeKillEaterScoreType), 0);

    KeyValue *bayonet = addItem("4", 500,
        ItemSchema::QualityUnusual, ItemSchema::RarityAncient);
    KeyValue &bayonetAttributes = bayonet->AddSubkey("attributes");
    bayonetAttributes.AddNumber(std::to_string(ItemSchema::AttributeKillEater), 60);
    bayonetAttributes.AddNumber(std::to_string(ItemSchema::AttributeKillEaterScoreType), 0);

    KeyValue unusualLootLists{ "unusual_loot_lists" };
    KeyValue gcLootLists{ "gc_loot_lists" };
    return schema.WriteToFile("csgo/scripts/items/items_game.txt")
        && inventory.WriteToFile("csgo_gc/inventory.txt")
        && unusualLootLists.WriteToFile("csgo_gc/unusual_loot_lists.txt")
        && gcLootLists.WriteToFile("csgo_gc/gc_loot_lists.txt");
}

static bool ItemAcknowledgementPreservesAttributeBits()
{
    struct Cleanup
    {
        ~Cleanup() { RemoveStatTrakFixtures(); }
    } cleanup;
    if (!TestFilesystem::MakeDirectory("csgo")
        || !TestFilesystem::MakeDirectory("csgo/scripts")
        || !TestFilesystem::MakeDirectory("csgo/scripts/items")
        || !TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    KeyValue schema{ "root" };
    KeyValue &itemsGame = schema.AddSubkey("items_game");
    itemsGame.AddSubkey("items").AddSubkey("7").AddString("name", "weapon_ak47");
    KeyValue &attributes = itemsGame.AddSubkey("attributes");
    attributes.AddSubkey("8").AddNumber("stored_as_integer", 0);
    attributes.AddSubkey("80").AddNumber("stored_as_integer", 1);

    const struct WearCase
    {
        const char *text;
        float value;
    } wearCases[]{
        { "0.375000", 0.375f },
        { "0.0000004", 0.0000004f },
        { "0.6543219", 0.6543219f },
    };

    constexpr uint64_t SteamId = 76561197960265729ull;
    constexpr uint32_t KillEaterValue = 12345;
    KeyValue fixture{ "inventory" };
    fixture.AddNumber("format_version", 1);
    KeyValue &items = fixture.AddSubkey("items");
    CMsgSetItemPositions request;
    for (size_t i = 0; i < std::size(wearCases); ++i)
    {
        const uint64_t highItemId = i + 1;
        KeyValue &item = items.AddSubkey(std::to_string(highItemId));
        item.AddNumber("def_index", 7);
        KeyValue &itemAttributes = item.AddSubkey("attributes");
        itemAttributes.AddString("8", wearCases[i].text);
        itemAttributes.AddNumber("80", KillEaterValue);

        auto *position = request.add_item_positions();
        position->set_item_id((highItemId << 32) | (SteamId & UINT32_MAX));
        position->set_position(static_cast<uint32_t>(highItemId));
    }
    if (!schema.WriteToFile("csgo/scripts/items/items_game.txt")
        || !fixture.WriteToFile("csgo_gc/inventory.txt"))
    {
        return false;
    }

    const auto checkPreviews = [&](Inventory &inventory)
    {
        std::vector<CMsgItemAcknowledged> acknowledgements;
        CMsgSOMultipleObjects update;
        if (!inventory.SetItemPositions(request, acknowledgements, update)
            || acknowledgements.size() != std::size(wearCases))
        {
            return false;
        }

        for (size_t i = 0; i < std::size(wearCases); ++i)
        {
            const auto &preview = acknowledgements[i].iteminfo();
            if (preview.itemid() != request.item_positions(static_cast<int>(i)).item_id()
                || !preview.has_paintwear() || preview.paintwear() != std::bit_cast<uint32_t>(wearCases[i].value)
                || !preview.has_killeatervalue() || preview.killeatervalue() != KillEaterValue)
            {
                return false;
            }
        }

        return true;
    };

    {
        Inventory inventory{ SteamId };
        if (!checkPreviews(inventory) || !inventory.Save())
        {
            return false;
        }
    }

    Inventory reloaded{ SteamId };
    return checkPreviews(reloaded);
}

static bool MegaBundlesCreateAllEventPacks()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    auto makeRange = [](uint32_t first, uint32_t last)
    {
        std::vector<uint32_t> definitions;
        for (uint32_t defIndex = first; defIndex <= last; ++defIndex)
        {
            definitions.push_back(defIndex);
        }
        return definitions;
    };
    const struct BundleCase
    {
        uint32_t defIndex;
        uint32_t firstPack;
        uint32_t lastPack;
        std::vector<uint32_t> expectedDefinitions;
    } cases[]{
        { 4343, 4289, 4342, [&] {
            std::vector<uint32_t> definitions = makeRange(4289, 4322);
            const std::vector<uint32_t> autographAndOrganizer = makeRange(4327, 4342);
            definitions.insert(definitions.end(), autographAndOrganizer.begin(), autographAndOrganizer.end());
            return definitions;
        }() },
        { 4395, 4357, 4394, [&] {
            std::vector<uint32_t> definitions = makeRange(4357, 4390);
            definitions.insert(definitions.end(), 8, 4393);
            definitions.insert(definitions.end(), 8, 4394);
            return definitions;
        }() },
        { 4462, 4406, 4455, [&] {
            std::vector<uint32_t> definitions = makeRange(4406, 4455);
            for (uint32_t excluded : { 4429, 4454 })
            {
                definitions.erase(std::remove(definitions.begin(), definitions.end(), excluded), definitions.end());
            }
            return definitions;
        }() },
        { 4476, 4406, 4473, [&] {
            std::vector<uint32_t> definitions = makeRange(4406, 4455);
            for (uint32_t excluded : { 4407, 4429, 4432, 4454 })
            {
                definitions.erase(std::remove(definitions.begin(), definitions.end(), excluded), definitions.end());
            }
            definitions.insert(definitions.end(), { 4472, 4473 });
            return definitions;
        }() },
        { 4480, 4406, 4455, [&] {
            std::vector<uint32_t> definitions = makeRange(4406, 4455);
            for (uint32_t excluded : { 4407, 4432 })
            {
                definitions.erase(std::remove(definitions.begin(), definitions.end(), excluded), definitions.end());
            }
            return definitions;
        }() },
        { 4539, 4483, 4532, makeRange(4483, 4532) },
    };

    RemoveStatTrakFixtures();
    if (!TestFilesystem::MakeDirectory("csgo")
        || !TestFilesystem::MakeDirectory("csgo/scripts")
        || !TestFilesystem::MakeDirectory("csgo/scripts/items")
        || !TestFilesystem::MakeDirectory("csgo_gc"))
    {
        RemoveStatTrakFixtures();
        return false;
    }

    KeyValue schema{ "root" };
    KeyValue &itemsGame = schema.AddSubkey("items_game");
    KeyValue &items = itemsGame.AddSubkey("items");
    for (const BundleCase &test : cases)
    {
        KeyValue &bundle = items.AddSubkey(std::to_string(test.defIndex));
        bundle.AddString("name", "event_mega_bundle");
        bundle.AddString("item_type", "self_opening_purchase");
        bundle.AddString("loot_list_name", "intentionally_missing_bundle_loot_list");
        for (uint32_t defIndex = test.firstPack; defIndex <= test.lastPack; ++defIndex)
        {
            KeyValue &pack = items.AddSubkey(std::to_string(defIndex));
            pack.AddString("name", defIndex == 4289 ? "ordinary_capsule" : "event_pack");
            if (defIndex == 4289)
            {
                pack.AddString("item_type", "self_opening_purchase");
                pack.AddString("loot_list_name", "ordinary_capsule_loot");
            }
        }
    }
    // Definition 4289 is also a self-opening purchase, but is not a mega bundle.
    items.AddSubkey("9000").AddString("name", "weapon_ak47");
    itemsGame.AddSubkey("client_loot_lists")
        .AddSubkey("ordinary_capsule_loot").AddNumber("weapon_ak47", 1);
    KeyValue inventory{ "inventory" };
    inventory.AddNumber("format_version", 1);
    KeyValue &inventoryItems = inventory.AddSubkey("items");
    for (size_t index = 0; index <= std::size(cases); ++index)
    {
        KeyValue &item = inventoryItems.AddSubkey(std::to_string(index + 1));
        item.AddNumber("def_index", index == std::size(cases) ? 4289 : cases[index].defIndex);
        item.AddNumber("quality", ItemSchema::QualityUnique);
        item.AddNumber("origin", ItemOriginTraded);
        item.AddNumber("rarity", ItemSchema::RarityCommon);
    }
    KeyValue emptyLoot{ "gc_loot_lists" };
    KeyValue unusualLoot{ "unusual_loot_lists" };
    bool valid = schema.WriteToFile("csgo/scripts/items/items_game.txt")
        && inventory.WriteToFile("csgo_gc/inventory.txt")
        && emptyLoot.WriteToFile("csgo_gc/gc_loot_lists.txt")
        && unusualLoot.WriteToFile("csgo_gc/unusual_loot_lists.txt");
    if (valid)
    {
        ClientGC gc{ SteamId };
        for (size_t index = 0; index < std::size(cases); ++index)
        {
            const BundleCase &test = cases[index];
            GCMessageWrite request{ k_EMsgGCUnlockCrate };
            request.WriteUint64(0);
            const uint64_t bundleId = (static_cast<uint64_t>(index + 1) << 32)
                | (SteamId & UINT32_MAX);
            request.WriteUint64(bundleId);
            gc.PostToGC(GCEvent::Message, request.TypeMasked(), request.Data(), request.Size());
            std::vector<EventData> events;
            valid &= WaitForHostMessagesUntil(gc, k_EMsgGCItemCustomizationNotification, events);
            std::unordered_set<uint64_t> createdIds;
            std::unordered_set<uint64_t> notifiedIds;
            std::vector<uint32_t> definitions;
            int destroyed = 0;
            int notifications = 0;
            for (const EventData &event : events)
            {
                const uint32_t type = static_cast<uint32_t>(event.id) & ~ProtobufMask;
                if (type == k_ESOMsg_Create || type == k_ESOMsg_Destroy)
                {
                    CMsgSOSingleObject object;
                    CSOEconItem item;
                    const bool parsed = ParseHostProtobuf(event, object)
                        && ParseItemObject(object, item);
                    valid &= parsed;
                    if (!parsed)
                    {
                        continue;
                    }
                    if (type == k_ESOMsg_Destroy)
                    {
                        valid &= item.id() == bundleId;
                        ++destroyed;
                    }
                    else
                    {
                        valid &= item.origin() == ItemOriginCrate
                            && item.def_index() >= test.firstPack
                            && item.def_index() <= test.lastPack
                            && createdIds.insert(item.id()).second;
                        definitions.push_back(item.def_index());
                    }
                }
                else if (type == k_EMsgGCItemCustomizationNotification)
                {
                    CMsgGCItemCustomizationNotification notification;
                    const bool parsed = ParseHostProtobuf(event, notification);
                    valid &= parsed;
                    if (parsed)
                    {
                        valid &= notification.request()
                            == k_EGCItemCustomizationNotification_UnlockCrate;
                        notifiedIds.insert(notification.item_id().begin(), notification.item_id().end());
                        valid &= static_cast<size_t>(notification.item_id_size()) == notifiedIds.size();
                    }
                    ++notifications;
                }
            }
            std::vector<uint32_t> expectedDefinitions = test.expectedDefinitions;
            std::sort(definitions.begin(), definitions.end());
            std::sort(expectedDefinitions.begin(), expectedDefinitions.end());
            valid &= definitions == expectedDefinitions
                && createdIds == notifiedIds && destroyed == 1 && notifications == 1;
        }

        // A normal self-opening capsule still produces one random loot-list item.
        GCMessageWrite capsuleRequest{ k_EMsgGCUnlockCrate };
        capsuleRequest.WriteUint64(0);
        const uint64_t capsuleId = (static_cast<uint64_t>(std::size(cases) + 1) << 32)
            | (SteamId & UINT32_MAX);
        capsuleRequest.WriteUint64(capsuleId);
        gc.PostToGC(GCEvent::Message, capsuleRequest.TypeMasked(),
            capsuleRequest.Data(), capsuleRequest.Size());
        std::vector<EventData> capsuleEvents;
        valid &= WaitForHostMessagesUntil(gc, k_EMsgGCItemCustomizationNotification, capsuleEvents);
        int capsuleCreated = 0;
        int capsuleDestroyed = 0;
        int capsuleNotified = 0;
        uint64_t capsuleRewardId = 0;
        for (const EventData &event : capsuleEvents)
        {
            const uint32_t type = static_cast<uint32_t>(event.id) & ~ProtobufMask;
            if (type == k_ESOMsg_Create || type == k_ESOMsg_Destroy)
            {
                CMsgSOSingleObject object;
                CSOEconItem item;
                const bool parsed = ParseHostProtobuf(event, object)
                    && ParseItemObject(object, item);
                valid &= parsed;
                if (!parsed)
                {
                    continue;
                }
                if (type == k_ESOMsg_Create)
                {
                    valid &= item.def_index() == 9000 && item.origin() == ItemOriginCrate;
                    capsuleRewardId = item.id();
                    ++capsuleCreated;
                }
                else
                {
                    valid &= item.id() == capsuleId;
                    ++capsuleDestroyed;
                }
            }
            else if (type == k_EMsgGCItemCustomizationNotification)
            {
                CMsgGCItemCustomizationNotification capsuleNotification;
                valid &= ParseHostProtobuf(event, capsuleNotification);
                valid &= capsuleNotification.request()
                    == k_EGCItemCustomizationNotification_UnlockCrate
                    && capsuleNotification.item_id_size() == 1;
                if (capsuleNotification.item_id_size() == 1)
                {
                    valid &= capsuleNotification.item_id(0) == capsuleRewardId;
                }
                ++capsuleNotified;
            }
        }
        valid &= capsuleCreated == 1 && capsuleDestroyed == 1 && capsuleNotified == 1;
    }
    RemoveStatTrakFixtures();
    return valid;
}

static bool StatTrakSwapToolTwoPackCreatesTwoTools()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    auto itemId = [&](uint32_t highItemId)
    {
        return (static_cast<uint64_t>(highItemId) << 32) | (SteamId & UINT32_MAX);
    };

    RemoveStatTrakFixtures();
    if (!WriteStatTrakFixtures())
    {
        RemoveStatTrakFixtures();
        return false;
    }

    bool valid = true;
    {
        ClientGC gc{ SteamId };
        GCMessageWrite request{ k_EMsgGCUnlockCrate };
        request.WriteUint64(0);
        request.WriteUint64(itemId(1));
        gc.PostToGC(GCEvent::Message, request.TypeMasked(), request.Data(), request.Size());

        std::vector<EventData> events;
        valid &= WaitForHostMessagesUntil(gc, k_EMsgGCItemCustomizationNotification, events);

        int createCount = 0;
        int destroyCount = 0;
        int notificationCount = 0;
        std::unordered_set<uint64_t> createdIds;
        std::unordered_set<uint64_t> notifiedIds;
        for (const EventData &event : events)
        {
            const uint32_t type = static_cast<uint32_t>(event.id) & ~ProtobufMask;
            if (type == k_ESOMsg_Create)
            {
                CMsgSOSingleObject object;
                CSOEconItem item;
                const bool parsed = ParseHostProtobuf(event, object) && ParseItemObject(object, item);
                valid &= parsed;
                if (parsed)
                {
                    valid &= item.def_index() == ItemSchema::ItemStatTrakSwapTool
                        && item.origin() == ItemOriginCrate
                        && createdIds.insert(item.id()).second;
                }
                ++createCount;
            }
            else if (type == k_ESOMsg_Destroy)
            {
                CMsgSOSingleObject object;
                CSOEconItem item;
                valid &= ParseHostProtobuf(event, object)
                    && ParseItemObject(object, item)
                    && item.id() == itemId(1);
                ++destroyCount;
            }
            else if (type == k_EMsgGCItemCustomizationNotification)
            {
                CMsgGCItemCustomizationNotification notification;
                const bool parsed = ParseHostProtobuf(event, notification);
                valid &= parsed;
                if (parsed)
                {
                    valid &= notification.request()
                        == k_EGCItemCustomizationNotification_UnlockCrate;
                    for (uint64_t id : notification.item_id())
                    {
                        notifiedIds.insert(id);
                    }
                }
                ++notificationCount;
            }
        }

        valid &= createCount == 2
            && destroyCount == 1
            && notificationCount == 1
            && createdIds.size() == 2
            && createdIds == notifiedIds;
    }

    RemoveStatTrakFixtures();
    return valid;
}

static bool UnusualStatTrakKnivesCanSwapCounters()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    auto itemId = [&](uint32_t highItemId)
    {
        return (static_cast<uint64_t>(highItemId) << 32) | (SteamId & UINT32_MAX);
    };

    RemoveStatTrakFixtures();
    if (!WriteStatTrakFixtures())
    {
        RemoveStatTrakFixtures();
        return false;
    }

    bool valid = true;
    {
        ClientGC gc{ SteamId };
        CMsgApplyStatTrakSwap request;
        request.set_tool_item_id(itemId(2));
        request.set_item_1_item_id(itemId(3));
        request.set_item_2_item_id(itemId(4));
        SendGCProtobuf(gc, k_EMsgGCStatTrakSwap, request);

        std::vector<EventData> events;
        valid &= WaitForHostMessagesUntil(gc, k_EMsgGCItemCustomizationNotification, events);

        int updateCount = 0;
        int destroyCount = 0;
        int notificationCount = 0;
        const std::unordered_set<uint64_t> expectedWeaponIds{ itemId(3), itemId(4) };
        std::unordered_set<uint64_t> updatedIds;
        std::unordered_set<uint64_t> notifiedIds;
        for (const EventData &event : events)
        {
            const uint32_t type = static_cast<uint32_t>(event.id) & ~ProtobufMask;
            if (type == k_ESOMsg_Update)
            {
                CMsgSOSingleObject object;
                CSOEconItem item;
                const bool parsed = ParseHostProtobuf(event, object) && ParseItemObject(object, item);
                valid &= parsed;
                if (parsed)
                {
                    uint32_t counter = 0;
                    valid &= updatedIds.insert(item.id()).second
                        && item.quality() == ItemSchema::QualityUnusual
                        && GetUint32Attribute(item, ItemSchema::AttributeKillEater, counter);
                    if (item.id() == itemId(3))
                    {
                        valid &= counter == 60;
                    }
                    else if (item.id() == itemId(4))
                    {
                        valid &= counter == 7;
                    }
                    else
                    {
                        valid = false;
                    }
                }
                ++updateCount;
            }
            else if (type == k_ESOMsg_Destroy)
            {
                CMsgSOSingleObject object;
                CSOEconItem item;
                valid &= ParseHostProtobuf(event, object)
                    && ParseItemObject(object, item)
                    && item.id() == itemId(2);
                ++destroyCount;
            }
            else if (type == k_EMsgGCItemCustomizationNotification)
            {
                CMsgGCItemCustomizationNotification notification;
                const bool parsed = ParseHostProtobuf(event, notification);
                valid &= parsed;
                if (parsed)
                {
                    valid &= notification.request()
                        == k_EGCItemCustomizationNotification_StatTrakSwap;
                    for (uint64_t id : notification.item_id())
                    {
                        notifiedIds.insert(id);
                    }
                }
                ++notificationCount;
            }
        }

        valid &= updateCount == 2
            && destroyCount == 1
            && notificationCount == 1
            && updatedIds == expectedWeaponIds
            && notifiedIds == expectedWeaponIds;
    }

    RemoveStatTrakFixtures();
    return valid;
}

static bool WriteStoreFixtures()
{
    if (!TestFilesystem::MakeDirectory("csgo")
        || !TestFilesystem::MakeDirectory("csgo/scripts")
        || !TestFilesystem::MakeDirectory("csgo/scripts/items")
        || !TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    KeyValue schema{ "root" };
    KeyValue &itemsGame = schema.AddSubkey("items_game");
    KeyValue &items = itemsGame.AddSubkey("items");
    items.AddSubkey("7").AddString("name", "weapon_ak47");
    KeyValue &crate = items.AddSubkey("8");
    crate.AddString("name", "crate_test");
    crate.AddString("loot_list_name", "crate_test");
    KeyValue &coupon = items.AddSubkey("9");
    coupon.AddString("name", "coupon_test");
    coupon.AddString("item_type", "coupon");
    coupon.AddString("loot_list_name", "coupon_test_loot");
    KeyValue &unavailableCoupon = items.AddSubkey("10");
    unavailableCoupon.AddString("name", "coupon_unavailable");
    unavailableCoupon.AddString("item_type", "coupon");
    unavailableCoupon.AddString("loot_list_name", "coupon_missing_loot");
    KeyValue &fallbackCoupon = items.AddSubkey("11");
    fallbackCoupon.AddString("name", "coupon_fallback");
    fallbackCoupon.AddString("item_type", "coupon");
    fallbackCoupon.AddString("loot_list_name", "coupon_test_loot");
    items.AddSubkey(std::to_string(ItemSchema::ItemStatsSubscription))
        .AddString("name", "subscription1");
    KeyValue &lootLists = itemsGame.AddSubkey("client_loot_lists");
    lootLists.AddSubkey("coupon_test_loot").AddNumber("weapon_ak47", 1);

    KeyValue unusualLootLists{ "unusual_loot_lists" };
    unusualLootLists.AddSubkey("empty");

    KeyValue priceSheet{ "price_sheet" };
    KeyValue &store = priceSheet.AddSubkey("store");
    store.AddNumber("featured_item_index", 7);
    KeyValue &bannerLayout = store.AddSubkey("store_banner_layout");
    bannerLayout.AddSubkey("8").AddNumber("market_link", 1);
    KeyValue &couponBanner = bannerLayout.AddSubkey("9");
    couponBanner.AddString("custom_format", "coupon");
    couponBanner.AddNumber("linked_coupon", 10);
    bannerLayout.AddSubkey("10").AddString("custom_format", "coupon");
    bannerLayout.AddSubkey("11").AddString("custom_format", "coupon");
    bannerLayout.AddSubkey("9999").AddString("custom_format", "double");
    KeyValue &entries = store.AddSubkey("entries");
    KeyValue &priceTemplate = entries.AddSubkey("offline_price_template");
    priceTemplate.AddString("item_link", "weapon_ak47");
    KeyValue &prices = priceTemplate.AddSubkey("prices");
    prices.AddNumber("USD", 99);
    prices.AddNumber("CNY", 700);
    KeyValue &couponEntry = entries.AddSubkey("coupon_test");
    couponEntry.AddString("item_link", "coupon_test");
    KeyValue &couponPrices = couponEntry.AddSubkey("prices");
    couponPrices.AddNumber("USD", 123);
    couponPrices.AddNumber("CNY", 888);

    return schema.WriteToFile("csgo/scripts/items/items_game.txt")
        && unusualLootLists.WriteToFile("csgo_gc/unusual_loot_lists.txt")
        && priceSheet.WriteToFile("csgo_gc/price_sheet.txt");
}

static void RemoveStoreFixtures()
{
    TestFilesystem::RemoveFile("csgo_gc/inventory.txt");
    TestFilesystem::RemoveFile("csgo_gc/unusual_loot_lists.txt");
    TestFilesystem::RemoveFile("csgo_gc/price_sheet.txt");
    TestFilesystem::RemoveFile("csgo/scripts/items/items_game.txt");
    TestFilesystem::RemoveDirectory("csgo/scripts/items");
    TestFilesystem::RemoveDirectory("csgo/scripts");
    TestFilesystem::RemoveDirectory("csgo");
    TestFilesystem::RemoveDirectory("csgo_gc");
}

static bool StorePurchasesFinalizeTransactionally()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    RemoveStoreFixtures();
    if (!WriteStoreFixtures())
    {
        RemoveStoreFixtures();
        return false;
    }

    bool valid = true;
    {
        ClientGC gc{ SteamId };

        CMsgClientHello hello;
        SendGCProtobuf(gc, k_EMsgGCClientHello, hello);
        EventData event;
        CMsgClientWelcome welcome;
        valid &= WaitForHostMessage(gc, k_EMsgGCClientWelcome, event)
            && ParseHostProtobuf(event, welcome)
            && welcome.outofdate_subscribed_caches_size() == 1;

        uint64_t initialCacheVersion = welcome.outofdate_subscribed_caches_size() == 1
            ? welcome.outofdate_subscribed_caches(0).version() : 0;
        CMsgGCCStrike15_v2_MatchmakingGC2ClientHello matchmakingHello;
        valid &= matchmakingHello.ParseFromString(welcome.game_data2());
        uint32_t priceSheetVersion = matchmakingHello.global_stats().pricesheet_version();

        // The client welcome and the deprecated store region fields must agree,
        // and the singular ranking mirrors the competitive rank.
        valid &= welcome.currency() == GCStoreCurrency
            && welcome.txn_country_code() == GCStoreCountry
            && welcome.location().country() == GCStoreCountry
            && matchmakingHello.has_ranking()
            && matchmakingHello.ranking().account_id() == static_cast<uint32_t>(SteamId)
            && matchmakingHello.ranking().rank_id() == GetConfig().m_competitiveRank
            && matchmakingHello.ranking().wins() == GetConfig().m_competitiveWins;

        CMsgStoreGetUserData storeData;
        storeData.set_price_sheet_version(0);
        SendGCProtobuf(gc, k_EMsgGCStoreGetUserData, storeData);
        event = {};
        CMsgStoreGetUserDataResponse storeDataResponse;
        constexpr std::string_view DisabledMarketLink{
            "market_link\0" "0\0", sizeof("market_link\0" "0\0") - 1
        };
        constexpr std::string_view CrateEntryWithPrices{
            "\0" "crate_test\0"
            "\1" "item_link\0" "crate_test\0"
            "\1" "category_tags\0" "Misc\0"
            "\0" "prices\0"
            "\1" "USD\0" "99\0"
            "\1" "CNY\0" "700\0"
            "\x0b" "\x0b",
            sizeof("\0" "crate_test\0"
                "\1" "item_link\0" "crate_test\0"
                "\1" "category_tags\0" "Misc\0"
                "\0" "prices\0"
                "\1" "USD\0" "99\0"
                "\1" "CNY\0" "700\0"
                "\x0b" "\x0b") - 1
        };
        valid &= WaitForHostMessage(gc, k_EMsgGCStoreGetUserDataResponse, event)
            && ParseHostProtobuf(event, storeDataResponse)
            && storeDataResponse.result() == 1
            && storeDataResponse.price_sheet_version() == priceSheetVersion
            && !storeDataResponse.price_sheet().empty()
            && storeDataResponse.price_sheet().find("crate_test") != std::string::npos
            && storeDataResponse.price_sheet().find(DisabledMarketLink) != std::string::npos
            && storeDataResponse.price_sheet().find(CrateEntryWithPrices) != std::string::npos;

        CMsgGCStorePurchaseInit purchaseInit;
        CGCStorePurchaseInit_LineItem *lineItem = purchaseInit.add_line_items();
        lineItem->set_item_def_id(8);
        lineItem->set_quantity(2);
        SendGCProtobuf(gc, k_EMsgGCStorePurchaseInit, purchaseInit);
        event = {};
        uint64_t authorizationTransactionId = 0;
        CMsgGCStorePurchaseInitResponse initResponse;
        valid &= WaitForHostMessage(gc, k_EMsgGCStorePurchaseInitResponse, event,
                &authorizationTransactionId)
            && ParseHostProtobuf(event, initResponse)
            && initResponse.result() == 1
            && initResponse.txn_id() != 0
            && authorizationTransactionId == initResponse.txn_id()
            && initResponse.item_ids_size() == 0;

        CMsgClientHello currentHello;
        CMsgSOCacheHaveVersion *haveVersion = currentHello.add_socache_have_versions();
        haveVersion->mutable_soid()->set_type(SoIdTypeSteamId);
        haveVersion->mutable_soid()->set_id(SteamId);
        haveVersion->set_version(initialCacheVersion);
        SendGCProtobuf(gc, k_EMsgGCClientHello, currentHello);
        event = {};
        welcome.Clear();
        valid &= WaitForHostMessage(gc, k_EMsgGCClientWelcome, event)
            && ParseHostProtobuf(event, welcome)
            && welcome.uptodate_subscribed_caches_size() == 1;

        CMsgGCStorePurchaseFinalize wrongFinalize;
        wrongFinalize.set_txn_id(initResponse.txn_id() + 1);
        SendGCProtobuf(gc, k_EMsgGCStorePurchaseFinalize, wrongFinalize);
        event = {};
        CMsgGCStorePurchaseFinalizeResponse finalizeResponse;
        valid &= WaitForHostMessage(gc, k_EMsgGCStorePurchaseFinalizeResponse, event)
            && ParseHostProtobuf(event, finalizeResponse)
            && finalizeResponse.result() != 1
            && finalizeResponse.item_ids_size() == 0;

        CMsgGCStorePurchaseFinalize finalize;
        finalize.set_txn_id(initResponse.txn_id());
        SendGCProtobuf(gc, k_EMsgGCStorePurchaseFinalize, finalize);
        event = {};
        finalizeResponse.Clear();
        valid &= WaitForHostMessage(gc, k_EMsgGCStorePurchaseFinalizeResponse, event)
            && ParseHostProtobuf(event, finalizeResponse)
            && finalizeResponse.result() == 1
            && finalizeResponse.item_ids_size() == 2;

        SendGCProtobuf(gc, k_EMsgGCClientHello, currentHello);
        event = {};
        welcome.Clear();
        valid &= WaitForHostMessage(gc, k_EMsgGCClientWelcome, event)
            && ParseHostProtobuf(event, welcome)
            && welcome.outofdate_subscribed_caches_size() == 1;
        if (welcome.outofdate_subscribed_caches_size() == 1)
        {
            const CMsgSOCacheSubscribed &subscription = welcome.outofdate_subscribed_caches(0);
            valid &= subscription.version() != initialCacheVersion;

            std::unordered_map<uint64_t, uint32_t> snapshotItems;
            for (const CMsgSOCacheSubscribed_SubscribedType &type : subscription.objects())
            {
                if (type.type_id() != SOTypeItem)
                {
                    continue;
                }
                for (const std::string &objectData : type.object_data())
                {
                    CSOEconItem item;
                    if (item.ParseFromString(objectData))
                    {
                        snapshotItems.emplace(item.id(), item.def_index());
                    }
                }
            }

            valid &= snapshotItems.size() == 2;
            for (uint64_t itemId : finalizeResponse.item_ids())
            {
                auto item = snapshotItems.find(itemId);
                valid &= item != snapshotItems.end() && item->second == 8;
            }
        }

        SendGCProtobuf(gc, k_EMsgGCStorePurchaseFinalize, finalize);
        event = {};
        finalizeResponse.Clear();
        valid &= WaitForHostMessage(gc, k_EMsgGCStorePurchaseFinalizeResponse, event)
            && ParseHostProtobuf(event, finalizeResponse)
            && finalizeResponse.result() != 1;
    }

    RemoveStoreFixtures();
    return valid;
}

static bool LegacyStorePriceSheetMatchesClientSchema()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    RemoveStoreFixtures();
    if (!WriteStoreFixtures())
    {
        RemoveStoreFixtures();
        return false;
    }

    bool valid = true;
    {
        ClientGC gc{ SteamId };

        CMsgStoreGetUserData storeData;
        storeData.set_price_sheet_version(0);
        SendGCProtobuf(gc, k_EMsgGCStoreGetUserData, storeData);

        EventData event;
        CMsgStoreGetUserDataResponse response;
        constexpr std::string_view UnavailableCouponBanner{
            "\0" "10\0" "\1" "custom_format\0" "coupon\0",
            sizeof("\0" "10\0" "\1" "custom_format\0" "coupon\0") - 1
        };
        constexpr std::string_view UnknownBanner{
            "\0" "9999\0" "\1" "custom_format\0" "double\0",
            sizeof("\0" "9999\0" "\1" "custom_format\0" "double\0") - 1
        };
        constexpr std::string_view LinkedCoupon{
            "linked_coupon\0" "10\0",
            sizeof("linked_coupon\0" "10\0") - 1
        };
        constexpr std::string_view ExistingCouponPrice{
            "\0" "coupon_test\0"
            "\1" "item_link\0" "coupon_test\0"
            "\0" "prices\0"
            "\1" "USD\0" "123\0"
            "\1" "CNY\0" "888\0",
            sizeof("\0" "coupon_test\0"
                "\1" "item_link\0" "coupon_test\0"
                "\0" "prices\0"
                "\1" "USD\0" "123\0"
                "\1" "CNY\0" "888\0") - 1
        };
        constexpr std::string_view FallbackCouponPrice{
            "\0" "coupon_fallback\0"
            "\1" "item_link\0" "coupon_fallback\0"
            "\1" "category_tags\0" "Misc\0"
            "\0" "prices\0"
            "\1" "USD\0" "99\0"
            "\1" "CNY\0" "700\0",
            sizeof("\0" "coupon_fallback\0"
                "\1" "item_link\0" "coupon_fallback\0"
                "\1" "category_tags\0" "Misc\0"
                "\0" "prices\0"
                "\1" "USD\0" "99\0"
                "\1" "CNY\0" "700\0") - 1
        };
        valid &= WaitForHostMessage(gc, k_EMsgGCStoreGetUserDataResponse, event)
            && ParseHostProtobuf(event, response)
            && response.result() == 1
            && response.price_sheet().find(UnavailableCouponBanner) == std::string::npos
            && response.price_sheet().find(UnknownBanner) == std::string::npos
            && response.price_sheet().find(LinkedCoupon) == std::string::npos
            && response.price_sheet().find(ExistingCouponPrice) != std::string::npos
            && response.price_sheet().find(FallbackCouponPrice) != std::string::npos
            // older clients read only the deprecated store region fields
            && response.currency_deprecated() == GCStoreCurrency
            && response.country_deprecated() == GCStoreCountry;

        CMsgGCStorePurchaseInit invalidPurchase;
        CGCStorePurchaseInit_LineItem *lineItem = invalidPurchase.add_line_items();
        lineItem->set_item_def_id(10);
        lineItem->set_quantity(1);
        SendGCProtobuf(gc, k_EMsgGCStorePurchaseInit, invalidPurchase);
        event = {};
        CMsgGCStorePurchaseInitResponse initResponse;
        valid &= WaitForHostMessage(gc, k_EMsgGCStorePurchaseInitResponse, event)
            && ParseHostProtobuf(event, initResponse)
            && initResponse.result() != 1;

        CMsgGCStorePurchaseInit purchase;
        lineItem = purchase.add_line_items();
        lineItem->set_item_def_id(9);
        lineItem->set_quantity(1);
        SendGCProtobuf(gc, k_EMsgGCStorePurchaseInit, purchase);
        event = {};
        initResponse.Clear();
        valid &= WaitForHostMessage(gc, k_EMsgGCStorePurchaseInitResponse, event)
            && ParseHostProtobuf(event, initResponse)
            && initResponse.result() == 1
            && initResponse.txn_id() != 0;

        CMsgGCStorePurchaseFinalize finalize;
        finalize.set_txn_id(initResponse.txn_id());
        SendGCProtobuf(gc, k_EMsgGCStorePurchaseFinalize, finalize);

        std::vector<EventData> finalizeEvents;
        CMsgGCStorePurchaseFinalizeResponse finalizeResponse;
        CMsgSOSingleObject create;
        CSOEconItem purchasedItem;
        bool foundFinalize = false;
        bool foundCreate = false;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCStorePurchaseFinalizeResponse, finalizeEvents);
        for (const EventData &finalizeEvent : finalizeEvents)
        {
            uint32_t type = static_cast<uint32_t>(finalizeEvent.id) & ~ProtobufMask;
            if (type == k_ESOMsg_Create)
            {
                foundCreate = ParseHostProtobuf(finalizeEvent, create)
                    && ParseItemObject(create, purchasedItem);
            }
            else if (type == k_EMsgGCStorePurchaseFinalizeResponse)
            {
                foundFinalize = ParseHostProtobuf(finalizeEvent, finalizeResponse);
            }
        }

        valid &= foundFinalize
            && foundCreate
            && finalizeResponse.result() == 1
            && finalizeResponse.item_ids_size() == 1
            && purchasedItem.id() == finalizeResponse.item_ids(0)
            && purchasedItem.def_index() == 7;
    }

    RemoveStoreFixtures();
    return valid;
}

static bool StatsSubscriptionPurchasesRejectDuplicates()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    RemoveStoreFixtures();
    if (!WriteStoreFixtures())
    {
        RemoveStoreFixtures();
        return false;
    }

    bool valid = true;
    uint64_t subscriptionItemId = 0;
    {
        ClientGC gc{ SteamId };
        EventData event;
        CMsgGCStorePurchaseInitResponse initResponse;

        CMsgGCStorePurchaseInit invalidQuantity;
        CGCStorePurchaseInit_LineItem *lineItem = invalidQuantity.add_line_items();
        lineItem->set_item_def_id(ItemSchema::ItemStatsSubscription);
        lineItem->set_quantity(2);
        SendGCProtobuf(gc, k_EMsgGCStorePurchaseInit, invalidQuantity);
        valid &= WaitForHostMessage(gc, k_EMsgGCStorePurchaseInitResponse, event)
            && ParseHostProtobuf(event, initResponse)
            && initResponse.result() != 1
            && initResponse.item_ids_size() == 0;

        CMsgGCStorePurchaseInit purchaseInit;
        lineItem = purchaseInit.add_line_items();
        lineItem->set_item_def_id(ItemSchema::ItemStatsSubscription);
        lineItem->set_quantity(1);
        SendGCProtobuf(gc, k_EMsgGCStorePurchaseInit, purchaseInit);
        event = {};
        initResponse.Clear();
        uint64_t authorizationTransactionId = 0;
        valid &= WaitForHostMessage(gc, k_EMsgGCStorePurchaseInitResponse, event,
                &authorizationTransactionId)
            && ParseHostProtobuf(event, initResponse)
            && initResponse.result() == 1
            && initResponse.txn_id() != 0
            && authorizationTransactionId == initResponse.txn_id();

        CMsgGCStorePurchaseFinalize finalize;
        finalize.set_txn_id(initResponse.txn_id());
        SendGCProtobuf(gc, k_EMsgGCStorePurchaseFinalize, finalize);

        std::vector<EventData> finalizeEvents;
        CMsgGCStorePurchaseFinalizeResponse finalizeResponse;
        CSOEconItem purchasedItem;
        CSOAccountRecurringSubscription recurringSubscription;
        CMsgGCHRecurringSubscriptionStatusChange status;
        bool foundItemCreate = false;
        bool foundSubscriptionCreate = false;
        bool foundFinalize = false;
        bool foundStatus = false;
        size_t itemCreateIndex = SIZE_MAX;
        size_t subscriptionCreateIndex = SIZE_MAX;
        size_t finalizeIndex = SIZE_MAX;
        size_t statusIndex = SIZE_MAX;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCRecurringSubscriptionStatus, finalizeEvents);
        for (size_t i = 0; i < finalizeEvents.size(); i++)
        {
            const EventData &finalizeEvent = finalizeEvents[i];
            const uint32_t type = static_cast<uint32_t>(finalizeEvent.id) & ~ProtobufMask;
            if (type == k_ESOMsg_Create)
            {
                CMsgSOSingleObject create;
                if (!ParseHostProtobuf(finalizeEvent, create))
                {
                    valid = false;
                }
                else if (ParseItemObject(create, purchasedItem))
                {
                    foundItemCreate = true;
                    itemCreateIndex = i;
                }
                else if (ParseRecurringSubscriptionObject(create, recurringSubscription))
                {
                    foundSubscriptionCreate = true;
                    subscriptionCreateIndex = i;
                }
            }
            else if (type == k_EMsgGCStorePurchaseFinalizeResponse)
            {
                foundFinalize = ParseHostProtobuf(finalizeEvent, finalizeResponse);
                finalizeIndex = i;
            }
            else if (type == k_EMsgGCRecurringSubscriptionStatus)
            {
                foundStatus = ParseHostProtobuf(finalizeEvent, status);
                statusIndex = i;
            }
        }

        valid &= foundItemCreate
            && foundSubscriptionCreate
            && foundFinalize
            && foundStatus
            && itemCreateIndex < subscriptionCreateIndex
            && subscriptionCreateIndex < finalizeIndex
            && finalizeIndex < statusIndex
            && finalizeResponse.result() == 1
            && finalizeResponse.item_ids_size() == 1;
        if (finalizeResponse.item_ids_size() == 1)
        {
            subscriptionItemId = finalizeResponse.item_ids(0);
        }
        valid &= subscriptionItemId
            && purchasedItem.id() == subscriptionItemId
            && purchasedItem.def_index() == ItemSchema::ItemStatsSubscription
            && recurringSubscription.time_initiated() != 0
            && recurringSubscription.time_next_cycle() > recurringSubscription.time_initiated()
            && status.steamid() == SteamId
            && status.agreementid() == subscriptionItemId
            && status.active();

        SendGCProtobuf(gc, k_EMsgGCStorePurchaseInit, purchaseInit);
        event = {};
        initResponse.Clear();
        valid &= WaitForHostMessage(gc, k_EMsgGCStorePurchaseInitResponse, event)
            && ParseHostProtobuf(event, initResponse)
            && initResponse.result() != 1
            && initResponse.item_ids_size() == 0;
    }

    {
        ClientGC gc{ SteamId };

        CMsgClientHello hello;
        SendGCProtobuf(gc, k_EMsgGCClientHello, hello);

        std::vector<EventData> helloEvents;
        CMsgClientWelcome welcome;
        CMsgGCHRecurringSubscriptionStatusChange status;
        CMsgGCCStrike15_ClientDeepStats deepStats;
        bool foundWelcome = false;
        bool foundCachedSubscription = false;
        uint32_t cachedTimeInitiated = 0;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCCStrike15_v2_ClientGCRankUpdate, helloEvents);
        for (const EventData &helloEvent : helloEvents)
        {
            const uint32_t type = static_cast<uint32_t>(helloEvent.id) & ~ProtobufMask;
            if (type == k_EMsgGCClientWelcome)
            {
                foundWelcome = ParseHostProtobuf(helloEvent, welcome);
                if (foundWelcome && welcome.outofdate_subscribed_caches_size() == 1)
                {
                    for (const CMsgSOCacheSubscribed_SubscribedType &objects
                        : welcome.outofdate_subscribed_caches(0).objects())
                    {
                        if (objects.type_id() != SOTypeAccountRecurringSubscription
                            || objects.object_data_size() != 1)
                        {
                            continue;
                        }

                        CSOAccountRecurringSubscription cachedSubscription;
                        foundCachedSubscription
                            = cachedSubscription.ParseFromString(objects.object_data(0));
                        if (foundCachedSubscription)
                        {
                            cachedTimeInitiated = cachedSubscription.time_initiated();
                            valid &= cachedTimeInitiated != 0
                                && cachedSubscription.time_next_cycle() > cachedTimeInitiated;
                        }
                    }
                }
            }
        }

        valid &= foundWelcome
            && foundCachedSubscription
            && HostMessageNotReceived(gc, k_EMsgGCRecurringSubscriptionStatus)
            && HostMessageNotReceived(gc, k_EMsgGCCStrike15_ClientDeepStats);

        constexpr uint64_t SubscriptionStatusJobId = 4748001;
        CMsgGCHRecurringSubscriptionStatusChange statusRequest;
        valid &= SendGCProtobufJob(gc, k_EMsgGCRecurringSubscriptionStatus,
            statusRequest, SubscriptionStatusJobId);
        EventData event;
        status.Clear();
        valid &= WaitForHostMessage(gc, k_EMsgGCRecurringSubscriptionStatus, event)
            && ParseHostJobProtobuf(event, SubscriptionStatusJobId, status)
            && status.steamid() == SteamId
            && status.agreementid() == subscriptionItemId
            && status.active();

        constexpr uint64_t DeepStatsJobId = 4748002;
        CMsgGCCStrike15_ClientDeepStats deepStatsRequest;
        deepStatsRequest.set_account_id(SteamId & UINT32_MAX);
        deepStatsRequest.mutable_range()->set_begin(cachedTimeInitiated);
        deepStatsRequest.mutable_range()->set_end(cachedTimeInitiated + 100);
        deepStatsRequest.mutable_range()->set_frozen(false);
        valid &= SendGCProtobufJob(gc, k_EMsgGCCStrike15_ClientDeepStats,
            deepStatsRequest, DeepStatsJobId);
        event = {};
        deepStats.Clear();
        valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_ClientDeepStats, event)
            && ParseHostJobProtobuf(event, DeepStatsJobId, deepStats)
            && deepStats.account_id() == (SteamId & UINT32_MAX)
            && deepStats.has_range()
            && deepStats.range().begin() == cachedTimeInitiated
            && deepStats.range().end() == cachedTimeInitiated + 100
            && deepStats.range().frozen()
            && deepStats.matches_size() == 0;

        CMsgGCStorePurchaseInit purchaseInit;
        CGCStorePurchaseInit_LineItem *lineItem = purchaseInit.add_line_items();
        lineItem->set_item_def_id(ItemSchema::ItemStatsSubscription);
        lineItem->set_quantity(1);
        SendGCProtobuf(gc, k_EMsgGCStorePurchaseInit, purchaseInit);

        event = {};
        CMsgGCStorePurchaseInitResponse initResponse;
        valid &= WaitForHostMessage(gc, k_EMsgGCStorePurchaseInitResponse, event)
            && ParseHostProtobuf(event, initResponse)
            && initResponse.result() != 1;
    }

    KeyValue persisted{ "inventory" };
    valid &= subscriptionItemId
        && persisted.ParseFromFile("csgo_gc/inventory.txt");
    if (valid)
    {
        const KeyValue *items = persisted.GetSubkey("items");
        size_t subscriptionCount = 0;
        if (items)
        {
            for (const KeyValue &item : *items)
            {
                subscriptionCount += item.GetNumber<uint32_t>("def_index")
                    == ItemSchema::ItemStatsSubscription;
            }
        }
        valid &= items
            && subscriptionCount == 1
            && items->GetSubkey(std::to_string(subscriptionItemId >> 32));
    }

    {
        ClientGC gc{ SteamId };
        GCMessageWrite deleteRequest{ k_EMsgGCDelete };
        deleteRequest.WriteUint64(subscriptionItemId);
        gc.PostToGC(GCEvent::Message, deleteRequest.TypeMasked(),
            deleteRequest.Data(), deleteRequest.Size());

        std::vector<EventData> deleteEvents;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCRecurringSubscriptionStatus, deleteEvents);

        bool foundItemDestroy = false;
        bool foundSubscriptionDestroy = false;
        bool foundInactiveStatus = false;
        size_t itemDestroyIndex = SIZE_MAX;
        size_t subscriptionDestroyIndex = SIZE_MAX;
        size_t statusIndex = SIZE_MAX;
        for (size_t i = 0; i < deleteEvents.size(); ++i)
        {
            const EventData &deleteEvent = deleteEvents[i];
            const uint32_t type = static_cast<uint32_t>(deleteEvent.id) & ~ProtobufMask;
            if (type == k_ESOMsg_Destroy)
            {
                CMsgSOSingleObject object;
                if (!ParseHostProtobuf(deleteEvent, object))
                {
                    valid = false;
                    continue;
                }

                CSOEconItem item;
                CSOAccountRecurringSubscription subscription;
                if (ParseItemObject(object, item))
                {
                    foundItemDestroy = item.id() == subscriptionItemId;
                    itemDestroyIndex = i;
                }
                else if (ParseRecurringSubscriptionObject(object, subscription))
                {
                    foundSubscriptionDestroy = true;
                    subscriptionDestroyIndex = i;
                }
            }
            else if (type == k_EMsgGCRecurringSubscriptionStatus)
            {
                CMsgGCHRecurringSubscriptionStatusChange status;
                foundInactiveStatus = ParseHostProtobuf(deleteEvent, status)
                    && status.steamid() == SteamId
                    && status.agreementid() == 0
                    && !status.active();
                statusIndex = i;
            }
        }

        valid &= foundItemDestroy
            && foundSubscriptionDestroy
            && foundInactiveStatus
            && itemDestroyIndex < subscriptionDestroyIndex
            && subscriptionDestroyIndex < statusIndex;
    }

    KeyValue afterDelete{ "inventory" };
    valid &= afterDelete.ParseFromFile("csgo_gc/inventory.txt")
        && !afterDelete.GetSubkey("stats_subscription");
    if (valid)
    {
        const KeyValue *items = afterDelete.GetSubkey("items");
        if (items)
        {
            for (const KeyValue &item : *items)
            {
                valid &= item.GetNumber<uint32_t>("def_index")
                    != ItemSchema::ItemStatsSubscription;
            }
        }
    }

    RemoveStoreFixtures();
    return valid;
}

static void RemovePrestigeFixtures()
{
    TestFilesystem::RemoveFile("csgo_gc/inventory.txt");
    TestFilesystem::RemoveFile("csgo_gc/unusual_loot_lists.txt");
    TestFilesystem::RemoveFile("csgo/scripts/items/items_game.txt");
    TestFilesystem::RemoveFile("csgo/steam.inf");
    TestFilesystem::RemoveDirectory("csgo/scripts/items");
    TestFilesystem::RemoveDirectory("csgo/scripts");
    TestFilesystem::RemoveDirectory("csgo");
    TestFilesystem::RemoveDirectory("csgo_gc");
}

static bool WriteTextFile(const char *path, std::string_view contents)
{
    FILE *file = fopen(path, "wb");
    if (!file)
    {
        return false;
    }

    bool written = fwrite(contents.data(), 1, contents.size(), file) == contents.size();
    written &= fclose(file) == 0;
    return written;
}

static bool WritePrestigeFixtures(std::string_view versionDate)
{
    if (!TestFilesystem::MakeDirectory("csgo")
        || !TestFilesystem::MakeDirectory("csgo/scripts")
        || !TestFilesystem::MakeDirectory("csgo/scripts/items")
        || !TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    KeyValue schema{ "root" };
    KeyValue &itemsGame = schema.AddSubkey("items_game");
    itemsGame.AddSubkey("prefabs")
        .AddSubkey("prestige_coin")
        .AddString("item_type", "prestige_coin");

    KeyValue &items = itemsGame.AddSubkey("items");
    auto addMedal = [&](uint32_t defIndex, uint32_t year)
    {
        KeyValue &item = items.AddSubkey(std::to_string(defIndex));
        item.AddString("name", std::string{ "prestige coin " }.append(std::to_string(year)));
        item.AddString("prefab", "prestige_coin");
        item.AddSubkey("attributes").AddNumber("prestige year", year);
    };

    addMedal(1376, 2019);
    addMedal(1377, 2019);
    addMedal(4873, 2023);
    addMedal(4874, 2023);

    KeyValue unusualLootLists{ "unusual_loot_lists" };
    unusualLootLists.AddSubkey("empty");

    KeyValue inventory{ "inventory" };
    inventory.AddNumber("format_version", 1);
    KeyValue &playerState = inventory.AddSubkey("player_state");
    playerState.AddNumber("configured_level", GetConfig().m_level);
    playerState.AddNumber("configured_xp", GetConfig().m_xp);
    playerState.AddNumber("level", CSGOMaxPlayerLevel);
    playerState.AddNumber("xp", 4999);
    inventory.AddSubkey("items");

    std::string steamInf{ "ClientVersion=1569\nVersionDate=" };
    steamInf.append(versionDate.data(), versionDate.size());
    steamInf.push_back('\n');

    return schema.WriteToFile("csgo/scripts/items/items_game.txt")
        && unusualLootLists.WriteToFile("csgo_gc/unusual_loot_lists.txt")
        && inventory.WriteToFile("csgo_gc/inventory.txt")
        && WriteTextFile("csgo/steam.inf", steamInf);
}

static bool SetPersistedPlayerProgress(int level, int xp)
{
    KeyValue inventory{ "inventory" };
    if (!inventory.ParseFromFile("csgo_gc/inventory.txt"))
    {
        return false;
    }

    KeyValue *playerState = inventory.GetSubkey("player_state");
    if (!playerState)
    {
        return false;
    }

    playerState->SetString("level", std::to_string(level));
    playerState->SetString("xp", std::to_string(xp));
    return inventory.WriteToFile("csgo_gc/inventory.txt");
}

static bool PersistedPlayerProgressIs(int level, int xp)
{
    KeyValue inventory{ "inventory" };
    if (!inventory.ParseFromFile("csgo_gc/inventory.txt"))
    {
        return false;
    }

    const KeyValue *playerState = inventory.GetSubkey("player_state");
    return playerState
        && playerState->GetNumber<int>("level") == level
        && playerState->GetNumber<int>("xp") == xp;
}

static bool PersistedItemHasDefIndex(uint64_t itemId, uint32_t defIndex)
{
    KeyValue inventory{ "inventory" };
    if (!inventory.ParseFromFile("csgo_gc/inventory.txt"))
    {
        return false;
    }

    const KeyValue *items = inventory.GetSubkey("items");
    if (!items)
    {
        return false;
    }

    const KeyValue *item = items->GetSubkey(std::to_string(itemId >> 32));
    return item && item->GetNumber<uint32_t>("def_index") == defIndex;
}

static bool RequestPrestigeInquiry(ClientGC &gc,
    CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin &response)
{
    CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin request;
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin, request);

    EventData event;
    return WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin, event)
        && ParseHostProtobuf(event, response);
}

static bool RequestPrestigeJob(ClientGC &gc,
    const CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin &request,
    uint64_t jobId,
    CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin &response)
{
    EventData event;
    return SendGCProtobufJob(gc,
        k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin,
        request,
        jobId)
        && WaitForHostMessage(gc,
            k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin,
            event)
        && ParseHostJobProtobuf(event, jobId, response);
}

static bool ValidatePrestigeClaimEvents(const std::vector<EventData> &events,
    bool expectedCreate, uint32_t expectedDefIndex, uint64_t expectedItemId,
    uint64_t &actualItemId)
{
    size_t itemEventIndex = events.size();
    size_t responseEventIndex = events.size();
    bool foundPersona = false;
    bool foundMatchmakingHello = false;
    bool foundResponse = false;
    CMsgSOSingleObject itemData;
    CMsgSOSingleObject personaData;
    CSOEconItem item;
    CSOPersonaDataPublic persona;
    CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin response;

    for (size_t i = 0; i < events.size(); i++)
    {
        uint32_t type = static_cast<uint32_t>(events[i].id) & ~ProtobufMask;
        if (type == k_ESOMsg_Create || type == k_ESOMsg_Update)
        {
            CMsgSOSingleObject object;
            if (!ParseHostProtobuf(events[i], object))
            {
                return false;
            }

            if (object.type_id() == SOTypeItem)
            {
                uint32_t expectedType = expectedCreate
                    ? static_cast<uint32_t>(k_ESOMsg_Create)
                    : static_cast<uint32_t>(k_ESOMsg_Update);
                if (type != expectedType
                    || !item.ParseFromString(object.object_data()))
                {
                    return false;
                }
                itemData = object;
                itemEventIndex = i;
            }
            else if (object.type_id() == SOTypePersonaDataPublic)
            {
                if (!persona.ParseFromString(object.object_data()))
                {
                    return false;
                }
                personaData = object;
                foundPersona = true;
            }
        }
        else if (type == k_EMsgGCCStrike15_v2_MatchmakingGC2ClientHello)
        {
            CMsgGCCStrike15_v2_MatchmakingGC2ClientHello hello;
            foundMatchmakingHello = ParseHostProtobuf(events[i], hello)
                && hello.player_level() == 1
                && hello.player_cur_xp() == 0;
        }
        else if (type == k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin)
        {
            foundResponse = ParseHostProtobuf(events[i], response);
            responseEventIndex = i;
        }
    }

    actualItemId = item.id();
    return itemEventIndex < responseEventIndex
        && item.def_index() == expectedDefIndex
        && (!expectedItemId || item.id() == expectedItemId)
        && item.origin() == ItemOriginLevelUpReward
        && (!expectedCreate
            || item.inventory() == InventoryUnacknowledged(UnacknowledgedLevelUpReward))
        && foundPersona
        && persona.player_level() == 1
        && itemData.version() < personaData.version()
        && foundMatchmakingHello
        && foundResponse
        && response.defindex() == expectedDefIndex
        && response.upgradeid() == item.id()
        && response.prestigetime() != 0;
}

static bool ServiceMedalsFollowBuildYearAndPersistPrestige()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    RemovePrestigeFixtures();

    bool valid = WritePrestigeFixtures("Mar 28 2019");
    if (valid)
    {
        ClientGC gc{ SteamId };
        CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin response;
        valid &= RequestPrestigeInquiry(gc, response)
            && response.defindex() == 1376
            && !response.has_upgradeid()
            && !response.has_prestigetime();

        constexpr uint64_t InquiryJobId = 101;
        CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin jobRequest;
        response.Clear();
        valid &= RequestPrestigeJob(gc, jobRequest, InquiryJobId, response)
            && response.defindex() == 1376
            && !response.has_upgradeid()
            && !response.has_prestigetime();

        constexpr uint64_t MalformedJobId = 102;
        constexpr uint8_t MalformedRequest[]{ 0x80 };
        EventData event;
        response.Clear();
        valid &= SendGCProtobufJobData(gc,
            k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin,
            MalformedRequest,
            sizeof(MalformedRequest),
            MalformedJobId)
            && WaitForHostMessage(gc,
                k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin,
                event)
            && ParseHostJobProtobuf(event, MalformedJobId, response)
            && response.ByteSizeLong() == 0;
    }

    RemovePrestigeFixtures();
    valid &= WritePrestigeFixtures("invalid");

    uint64_t medalItemId = 0;
    if (valid)
    {
        ClientGC gc{ SteamId };
        CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin inquiry;
        valid &= RequestPrestigeInquiry(gc, inquiry)
            && inquiry.defindex() == 4873
            && !inquiry.has_upgradeid();

        CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin staleClaim;
        staleClaim.set_defindex(4874);
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin, staleClaim);
        valid &= HostMessageNotReceived(gc,
            k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin);

        constexpr uint64_t StaleClaimJobId = 103;
        CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin rejectedResponse;
        valid &= RequestPrestigeJob(gc, staleClaim, StaleClaimJobId, rejectedResponse)
            && rejectedResponse.ByteSizeLong() == 0;

        inquiry.Clear();
        valid &= RequestPrestigeInquiry(gc, inquiry) && inquiry.defindex() == 4873;

        CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin claim;
        claim.set_defindex(4873);
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin, claim);

        std::vector<EventData> events;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin, events)
            && ValidatePrestigeClaimEvents(events, true, 4873, 0, medalItemId);

        CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin ineligibleInquiry;
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin,
            ineligibleInquiry);
        valid &= HostMessageNotReceived(gc,
            k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin);

        constexpr uint64_t IneligibleJobId = 104;
        rejectedResponse.Clear();
        valid &= RequestPrestigeJob(gc,
            ineligibleInquiry,
            IneligibleJobId,
            rejectedResponse)
            && rejectedResponse.ByteSizeLong() == 0;
    }

    valid &= medalItemId != 0
        && PersistedPlayerProgressIs(1, 0)
        && PersistedItemHasDefIndex(medalItemId, 4873);

    if (valid)
    {
        ClientGC gc{ SteamId };
        CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin inquiry;
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin, inquiry);
        valid &= HostMessageNotReceived(gc,
            k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin);

        CMsgClientHello hello;
        SendGCProtobuf(gc, k_EMsgGCClientHello, hello);
        EventData event;
        CMsgClientWelcome welcome;
        CMsgGCCStrike15_v2_MatchmakingGC2ClientHello matchmakingHello;
        valid &= WaitForHostMessage(gc, k_EMsgGCClientWelcome, event)
            && ParseHostProtobuf(event, welcome)
            && matchmakingHello.ParseFromString(welcome.game_data2())
            && matchmakingHello.player_level() == 1
            && matchmakingHello.player_cur_xp() == 0;
    }

    valid &= SetPersistedPlayerProgress(CSGOMaxPlayerLevel, 4999);
    if (valid)
    {
        ClientGC gc{ SteamId };
        CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin inquiry;
        valid &= RequestPrestigeInquiry(gc, inquiry)
            && inquiry.defindex() == 4874
            && inquiry.upgradeid() == medalItemId;

        CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin claim;
        claim.set_defindex(4874);
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin, claim);

        std::vector<EventData> events;
        uint64_t upgradedItemId = 0;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin, events)
            && ValidatePrestigeClaimEvents(events, false, 4874, medalItemId, upgradedItemId)
            && upgradedItemId == medalItemId;
    }

    valid &= PersistedPlayerProgressIs(1, 0)
        && PersistedItemHasDefIndex(medalItemId, 4874)
        && SetPersistedPlayerProgress(CSGOMaxPlayerLevel, 4999);

    if (valid)
    {
        ClientGC gc{ SteamId };
        CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin inquiry;
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin, inquiry);
        valid &= HostMessageNotReceived(gc,
            k_EMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin);

        constexpr uint64_t MissingPlanJobId = 105;
        CMsgGCCStrike15_v2_Client2GCRequestPrestigeCoin rejectedResponse;
        valid &= RequestPrestigeJob(gc,
            inquiry,
            MissingPlanJobId,
            rejectedResponse)
            && rejectedResponse.ByteSizeLong() == 0;
    }

    RemovePrestigeFixtures();
    return valid;
}

static void RemoveTournamentAccessFixtures()
{
    TestFilesystem::RemoveFile("csgo_gc/inventory.txt");
    TestFilesystem::RemoveFile("csgo_gc/unusual_loot_lists.txt");
    TestFilesystem::RemoveFile("csgo_gc/gc_loot_lists.txt");
    TestFilesystem::RemoveFile("csgo/scripts/items/items_game.txt");
    TestFilesystem::RemoveDirectory("csgo/scripts/items");
    TestFilesystem::RemoveDirectory("csgo/scripts");
    TestFilesystem::RemoveDirectory("csgo");
    TestFilesystem::RemoveDirectory("csgo_gc");
}

static bool WriteTournamentAccessFixtures(std::initializer_list<uint32_t> inventoryDefIndexes)
{
    if (!TestFilesystem::MakeDirectory("csgo")
        || !TestFilesystem::MakeDirectory("csgo/scripts")
        || !TestFilesystem::MakeDirectory("csgo/scripts/items")
        || !TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    KeyValue schema{ "root" };
    KeyValue &itemsGame = schema.AddSubkey("items_game");
    KeyValue &attributes = itemsGame.AddSubkey("attributes");
    auto addIntegerAttribute = [&](uint32_t defIndex, const char *name)
    {
        KeyValue &attribute = attributes.AddSubkey(std::to_string(defIndex));
        attribute.AddString("name", name);
        attribute.AddNumber("stored_as_integer", 1);
    };
    addIntegerAttribute(ItemSchema::AttributeStickerId0, "sticker slot 0 id");
    addIntegerAttribute(ItemSchema::AttributeTournamentEventId, "tournament event id");
    addIntegerAttribute(ItemSchema::AttributeCampaignId, "campaign id");
    addIntegerAttribute(ItemSchema::AttributeCampaignCompletionBitfield,
        "campaign completion bitfield");
    addIntegerAttribute(ItemSchema::AttributeOperationDropsAwardedPurchased,
        "operation drops awarded 1");
    addIntegerAttribute(ItemSchema::AttributeOperationDropsAwardedRedeemed,
        "operation drops awarded 0");

    KeyValue &prefabs = itemsGame.AddSubkey("prefabs");
    prefabs.AddSubkey("fan_token");
    prefabs.AddSubkey("fan_shield");

    KeyValue &passPrefab = prefabs.AddSubkey("paris_pass");
    passPrefab.AddString("prefab", "fan_token");
    KeyValue &passEvent = passPrefab.AddSubkey("attributes")
        .AddSubkey("tournament event id");
    passEvent.AddNumber("value", 21);

    KeyValue &journalPrefab = prefabs.AddSubkey("paris_journal");
    journalPrefab.AddString("prefab", "fan_shield");
    KeyValue &journalAttributes = journalPrefab.AddSubkey("attributes");
    journalAttributes.AddSubkey("tournament event id").AddNumber("value", 21);
    auto addGenerated = [&](const char *name, uint32_t value)
    {
        KeyValue &attribute = journalAttributes.AddSubkey(name);
        attribute.AddNumber("value", value);
        attribute.AddNumber("force_gc_to_generate", 1);
    };
    addGenerated("sticker slot 0 id", 6732);
    addGenerated("campaign id", 15);
    addGenerated("campaign completion bitfield", 1);
    addGenerated("operation drops awarded 1", 0);
    addGenerated("operation drops awarded 0", 0);

    KeyValue &items = itemsGame.AddSubkey("items");
    auto addItemDefinition = [&](uint32_t defIndex, const char *name, const char *prefab)
    {
        KeyValue &item = items.AddSubkey(std::to_string(defIndex));
        item.AddString("name", name);
        item.AddString("prefab", prefab);
    };
    addItemDefinition(100, "tournament_pass_paris2023", "paris_pass");
    addItemDefinition(101, "tournament_pass_paris2023_pack", "paris_pass");
    addItemDefinition(102, "tournament_pass_paris2023_charge", "paris_pass");
    addItemDefinition(200, "tournament_journal_paris2023", "paris_journal");

    KeyValue inventory{ "inventory" };
    inventory.AddNumber("format_version", 1);
    KeyValue &inventoryItems = inventory.AddSubkey("items");
    uint32_t highItemId = 1;
    for (uint32_t defIndex : inventoryDefIndexes)
    {
        KeyValue &item = inventoryItems.AddSubkey(std::to_string(highItemId++));
        item.AddNumber("def_index", defIndex);
        item.AddNumber("origin", ItemOriginPurchased);
    }

    KeyValue unusualLootLists{ "unusual_loot_lists" };
    KeyValue gcLootLists{ "gc_loot_lists" };
    return schema.WriteToFile("csgo/scripts/items/items_game.txt")
        && inventory.WriteToFile("csgo_gc/inventory.txt")
        && unusualLootLists.WriteToFile("csgo_gc/unusual_loot_lists.txt")
        && gcLootLists.WriteToFile("csgo_gc/gc_loot_lists.txt");
}

static uint64_t TournamentFixtureItemId(uint64_t steamId, uint32_t highItemId)
{
    return (static_cast<uint64_t>(highItemId) << 32) | (steamId & UINT32_MAX);
}

static bool ValidateTournamentActivationEvents(const std::vector<EventData> &events,
    uint64_t consumedItemId, uint32_t journalMessageType, uint32_t expectedTokens,
    uint64_t &journalItemId)
{
    size_t destroyIndex = events.size();
    size_t journalIndex = events.size();
    size_t notificationIndex = events.size();
    CSOEconItem journal;
    bool valid = true;

    for (size_t i = 0; i < events.size(); i++)
    {
        const uint32_t type = static_cast<uint32_t>(events[i].id) & ~ProtobufMask;
        if (type == k_ESOMsg_Destroy)
        {
            CMsgSOSingleObject object;
            CSOEconItem consumed;
            valid &= destroyIndex == events.size()
                && ParseHostProtobuf(events[i], object)
                && ParseItemObject(object, consumed)
                && consumed.id() == consumedItemId;
            destroyIndex = i;
        }
        else if (type == journalMessageType)
        {
            CMsgSOSingleObject object;
            valid &= journalIndex == events.size()
                && ParseHostProtobuf(events[i], object)
                && ParseItemObject(object, journal)
                && journal.def_index() == 200;
            journalIndex = i;
        }
        else if (type == k_EMsgGCItemCustomizationNotification)
        {
            CMsgGCItemCustomizationNotification notification;
            const bool parsed = ParseHostProtobuf(events[i], notification);
            valid &= notificationIndex == events.size()
                && parsed
                && notification.request()
                    == k_EGCItemCustomizationNotification_ActivateFanToken
                && notification.item_id_size() == 1;
            if (parsed && notification.item_id_size() == 1)
            {
                journalItemId = notification.item_id(0);
            }
            notificationIndex = i;
        }
    }

    uint32_t tokenCount = 0;
    valid &= destroyIndex < journalIndex
        && journalIndex < notificationIndex
        && journal.id() == journalItemId
        && GetUint32Attribute(journal,
            ItemSchema::AttributeOperationDropsAwardedPurchased, tokenCount)
        && tokenCount == expectedTokens;
    return valid;
}

static bool ViewerPassActivationCreatesAndPersistsJournal()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    RemoveTournamentAccessFixtures();
    if (!WriteTournamentAccessFixtures({ 100, 100 }))
    {
        RemoveTournamentAccessFixtures();
        return false;
    }

    const uint64_t passId = TournamentFixtureItemId(SteamId, 1);
    const uint64_t duplicatePassId = TournamentFixtureItemId(SteamId, 2);
    uint64_t journalId = 0;
    bool valid = true;
    {
        ClientGC gc{ SteamId };
        CMsgUseItem request;
        request.set_item_id(passId);
        SendGCProtobuf(gc, k_EMsgGCUseItemRequest, request);

        std::vector<EventData> events;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCItemCustomizationNotification, events)
            && ValidateTournamentActivationEvents(events, passId,
                k_ESOMsg_Create, 0, journalId);

        request.set_item_id(duplicatePassId);
        SendGCProtobuf(gc, k_EMsgGCUseItemRequest, request);
        valid &= HostMessageNotReceived(gc, k_EMsgGCItemCustomizationNotification);
    }

    {
        Inventory persisted{ SteamId };
        const CSOEconItem *journal = persisted.GetItem(journalId);
        uint32_t stickerId = 0;
        uint32_t campaignId = 0;
        uint32_t completion = 0;
        uint32_t purchased = 0;
        uint32_t redeemed = 0;
        valid &= !persisted.GetItem(passId)
            && persisted.GetItem(duplicatePassId)
            && journal
            && journal->origin() == ItemOriginPurchased
            && journal->inventory() == InventoryUnacknowledged(UnacknowledgedPurchased)
            && GetUint32Attribute(*journal, ItemSchema::AttributeStickerId0, stickerId)
            && stickerId == 6732
            && GetUint32Attribute(*journal, ItemSchema::AttributeCampaignId, campaignId)
            && campaignId == 15
            && GetUint32Attribute(*journal,
                ItemSchema::AttributeCampaignCompletionBitfield, completion)
            && completion == 1
            && GetUint32Attribute(*journal,
                ItemSchema::AttributeOperationDropsAwardedPurchased, purchased)
            && purchased == 0
            && GetUint32Attribute(*journal,
                ItemSchema::AttributeOperationDropsAwardedRedeemed, redeemed)
            && redeemed == 0;
    }

    RemoveTournamentAccessFixtures();
    return valid;
}

static bool ViewerPassTokenPacksUpdatePersistedJournal()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    RemoveTournamentAccessFixtures();
    if (!WriteTournamentAccessFixtures({ 101, 102 }))
    {
        RemoveTournamentAccessFixtures();
        return false;
    }

    const uint64_t packId = TournamentFixtureItemId(SteamId, 1);
    const uint64_t tokenId = TournamentFixtureItemId(SteamId, 2);
    uint64_t journalId = 0;
    bool valid = true;
    {
        ClientGC gc{ SteamId };
        CMsgUseItem request;
        request.set_item_id(packId);
        SendGCProtobuf(gc, k_EMsgGCUseItemRequest, request);

        std::vector<EventData> events;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCItemCustomizationNotification, events)
            && ValidateTournamentActivationEvents(events, packId,
                k_ESOMsg_Create, 3, journalId);

        request.set_item_id(tokenId);
        SendGCProtobuf(gc, k_EMsgGCUseItemRequest, request);
        events.clear();
        uint64_t updatedJournalId = 0;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCItemCustomizationNotification, events)
            && ValidateTournamentActivationEvents(events, tokenId,
                k_ESOMsg_Update, 4, updatedJournalId)
            && updatedJournalId == journalId;
    }

    {
        Inventory persisted{ SteamId };
        const CSOEconItem *journal = persisted.GetItem(journalId);
        uint32_t purchased = 0;
        valid &= !persisted.GetItem(packId)
            && !persisted.GetItem(tokenId)
            && journal
            && GetUint32Attribute(*journal,
                ItemSchema::AttributeOperationDropsAwardedPurchased, purchased)
            && purchased == 4;
    }

    RemoveTournamentAccessFixtures();
    valid &= WriteTournamentAccessFixtures({ 102 });
    if (valid)
    {
        ClientGC gc{ SteamId };
        CMsgUseItem request;
        request.set_item_id(TournamentFixtureItemId(SteamId, 1));
        SendGCProtobuf(gc, k_EMsgGCUseItemRequest, request);
        valid &= HostMessageNotReceived(gc, k_EMsgGCItemCustomizationNotification);
    }
    {
        Inventory persisted{ SteamId };
        valid &= persisted.GetItem(TournamentFixtureItemId(SteamId, 1)) != nullptr;
    }

    RemoveTournamentAccessFixtures();
    return valid;
}

static bool SouvenirTokenInitializesMissingPurchasedCount()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    RemoveTournamentAccessFixtures();
    if (!WriteTournamentAccessFixtures({ 200, 102 }))
    {
        RemoveTournamentAccessFixtures();
        return false;
    }

    const uint64_t journalId = TournamentFixtureItemId(SteamId, 1);
    const uint64_t tokenId = TournamentFixtureItemId(SteamId, 2);
    bool valid = true;
    {
        ClientGC gc{ SteamId };
        CMsgUseItem request;
        request.set_item_id(tokenId);
        SendGCProtobuf(gc, k_EMsgGCUseItemRequest, request);

        std::vector<EventData> events;
        uint64_t updatedJournalId = 0;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCItemCustomizationNotification, events)
            && ValidateTournamentActivationEvents(events, tokenId,
                k_ESOMsg_Update, 1, updatedJournalId)
            && updatedJournalId == journalId;
    }

    {
        Inventory persisted{ SteamId };
        const CSOEconItem *journal = persisted.GetItem(journalId);
        uint32_t purchased = 0;
        valid &= !persisted.GetItem(tokenId)
            && journal
            && GetUint32Attribute(*journal,
                ItemSchema::AttributeOperationDropsAwardedPurchased, purchased)
            && purchased == 1;
    }

    RemoveTournamentAccessFixtures();
    return valid;
}

// Issue 113: the tournament spray popup persists the chosen graffiti through
// InventoryAPI.SetItemAttributeValueAsync, which the client sends as
// k_EMsgGCModifyItemAttribute. The GC ignored that message entirely, so the
// selection never reached the SOCache and the game kept spraying the previous
// graffiti. The journal's own event must not gate the update: a Rio 2022
// graffiti has to be storable on a journal from any tournament. Only that one
// item-and-attribute combination may be written from the client.
static bool TournamentJournalAcceptsCrossEventGraffiti()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    constexpr uint32_t Rio2022GraffitiId = 6085;
    constexpr uint32_t Rio2022TeamGraffitiId = 6061;
    constexpr uint32_t UnknownAttributeDefIndex = 65000;

    RemoveTournamentAccessFixtures();
    if (!WriteTournamentAccessFixtures({ 100, 100 }))
    {
        RemoveTournamentAccessFixtures();
        return false;
    }

    const uint64_t passId = TournamentFixtureItemId(SteamId, 1);
    const uint64_t sparePassId = TournamentFixtureItemId(SteamId, 2);
    const uint64_t missingItemId = TournamentFixtureItemId(SteamId, 0x4000);
    uint64_t journalId = 0;
    bool valid = true;
    {
        ClientGC gc{ SteamId };

        // Activating the pass creates the journal with its default selection.
        CMsgUseItem activation;
        activation.set_item_id(passId);
        SendGCProtobuf(gc, k_EMsgGCUseItemRequest, activation);

        std::vector<EventData> activationEvents;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCItemCustomizationNotification, activationEvents)
            && ValidateTournamentActivationEvents(activationEvents, passId,
                k_ESOMsg_Create, 0, journalId);

        auto selectGraffiti = [&](uint64_t itemId, uint32_t defIndex,
            uint32_t graffitiId, CSOEconItem &item)
        {
            CMsgModifyItemAttribute request;
            request.set_item_id(itemId);
            request.set_attr_defidx(defIndex);
            request.set_attr_value(graffitiId);
            SendGCProtobuf(gc, k_EMsgGCModifyItemAttribute, request);

            EventData event;
            CMsgSOSingleObject update;
            return WaitForHostMessage(gc, k_ESOMsg_Update, event)
                && ParseHostProtobuf(event, update)
                && ParseItemObject(update, item)
                && item.id() == itemId;
        };

        CSOEconItem updated;
        uint32_t stickerId = 0;
        valid &= selectGraffiti(journalId, ItemSchema::AttributeStickerId0,
                Rio2022GraffitiId, updated)
            && GetUint32Attribute(updated, ItemSchema::AttributeStickerId0, stickerId)
            && stickerId == Rio2022GraffitiId
            // Selecting a graffiti must not migrate the journal to the event the
            // graffiti came from; it stays the Paris journal it was created as.
            && updated.def_index() == 200;

        // A second, different cross-event selection must also be accepted.
        updated.Clear();
        valid &= selectGraffiti(journalId, ItemSchema::AttributeStickerId0,
                Rio2022TeamGraffitiId, updated)
            && GetUint32Attribute(updated, ItemSchema::AttributeStickerId0, stickerId)
            && stickerId == Rio2022TeamGraffitiId;

        // Only the journal's graffiti attribute is writable from the client. A
        // non-journal item must be refused even though it is owned, since def
        // index 113 is also the first weapon sticker slot.
        CMsgModifyItemAttribute notAJournal;
        notAJournal.set_item_id(sparePassId);
        notAJournal.set_attr_defidx(ItemSchema::AttributeStickerId0);
        notAJournal.set_attr_value(Rio2022GraffitiId);
        SendGCProtobuf(gc, k_EMsgGCModifyItemAttribute, notAJournal);
        valid &= HostMessageNotReceived(gc, k_ESOMsg_Update);

        // Other GC-managed attributes on the journal itself are refused too, so
        // the client cannot reach the campaign or token counters this way.
        CMsgModifyItemAttribute otherAttribute;
        otherAttribute.set_item_id(journalId);
        otherAttribute.set_attr_defidx(ItemSchema::AttributeCampaignId);
        otherAttribute.set_attr_value(999);
        SendGCProtobuf(gc, k_EMsgGCModifyItemAttribute, otherAttribute);
        valid &= HostMessageNotReceived(gc, k_ESOMsg_Update);

        // A def index the schema has no storage type for is refused as well,
        // since the attribute encoder cannot encode it.
        CMsgModifyItemAttribute unknown;
        unknown.set_item_id(journalId);
        unknown.set_attr_defidx(UnknownAttributeDefIndex);
        unknown.set_attr_value(1);
        SendGCProtobuf(gc, k_EMsgGCModifyItemAttribute, unknown);
        valid &= HostMessageNotReceived(gc, k_ESOMsg_Update);

        // An unknown item id is equally rejected.
        CMsgModifyItemAttribute missing;
        missing.set_item_id(missingItemId);
        missing.set_attr_defidx(ItemSchema::AttributeStickerId0);
        missing.set_attr_value(Rio2022GraffitiId);
        SendGCProtobuf(gc, k_EMsgGCModifyItemAttribute, missing);
        valid &= HostMessageNotReceived(gc, k_ESOMsg_Update);
    }

    {
        Inventory persisted{ SteamId };
        const CSOEconItem *journal = persisted.GetItem(journalId);
        const CSOEconItem *sparePass = persisted.GetItem(sparePassId);
        uint32_t stickerId = 0;
        uint32_t campaignId = 0;
        valid &= journal
            && journal->def_index() == 200
            && GetUint32Attribute(*journal, ItemSchema::AttributeStickerId0, stickerId)
            && stickerId == Rio2022TeamGraffitiId
            // The refused campaign write left no trace.
            && GetUint32Attribute(*journal, ItemSchema::AttributeCampaignId, campaignId)
            && campaignId == 15
            // The refused non-journal write left no trace either.
            && sparePass
            && sparePass->def_index() == 100
            && !HasAttribute(*sparePass, ItemSchema::AttributeStickerId0);
    }

    RemoveTournamentAccessFixtures();
    return valid;
}

static void RemoveSeasonalOperationFixtures()
{
    TestFilesystem::RemoveFile("csgo_gc/inventory.txt");
    TestFilesystem::RemoveFile("csgo_gc/unusual_loot_lists.txt");
    TestFilesystem::RemoveFile("csgo_gc/gc_loot_lists.txt");
    TestFilesystem::RemoveFile("csgo/scripts/items/items_game.txt");
    TestFilesystem::RemoveDirectory("csgo/scripts/items");
    TestFilesystem::RemoveDirectory("csgo/scripts");
    TestFilesystem::RemoveDirectory("csgo");
    TestFilesystem::RemoveDirectory("csgo_gc");
}

static bool WriteSeasonalOperationFixtures()
{
    if (!TestFilesystem::MakeDirectory("csgo")
        || !TestFilesystem::MakeDirectory("csgo/scripts")
        || !TestFilesystem::MakeDirectory("csgo/scripts/items")
        || !TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    KeyValue schema{ "root" };
    KeyValue &itemsGame = schema.AddSubkey("items_game");
    KeyValue &prefabs = itemsGame.AddSubkey("prefabs");
    KeyValue &seasonPass = prefabs.AddSubkey("season_pass");
    seasonPass.AddSubkey("tool").AddString("type", "season_pass");
    prefabs.AddSubkey("operation_coin");
    KeyValue &seasonCoin = prefabs.AddSubkey("season11_coin");
    seasonCoin.AddString("prefab", "operation_coin");
    seasonCoin.AddSubkey("attributes").AddNumber("season access", 10);

    KeyValue &items = itemsGame.AddSubkey("items");
    KeyValue &pass = items.AddSubkey("4758");
    pass.AddString("name", "CommunitySeasonEleven2021");
    pass.AddString("prefab", "season_pass");
    pass.AddSubkey("attributes").AddNumber("season access", 10);

    KeyValue &coin = items.AddSubkey("4759");
    coin.AddString("name", "CommunitySeasonEleven2021 Coin 1");
    coin.AddString("prefab", "season11_coin");
    coin.AddNumber("min_ilevel", 1);
    coin.AddNumber("max_ilevel", 1);

    KeyValue &operation = itemsGame.AddSubkey("seasonaloperations").AddSubkey("10");
    operation.AddSubkey("quest_mission_card").AddNumber("id", 9051);
    operation.AddSubkey("quest_mission_card").AddNumber("id", 9052);

    KeyValue inventory{ "inventory" };
    inventory.AddNumber("format_version", 1);
    KeyValue &inventoryItems = inventory.AddSubkey("items");
    for (uint32_t highItemId = 1; highItemId <= 2; highItemId++)
    {
        KeyValue &item = inventoryItems.AddSubkey(std::to_string(highItemId));
        item.AddNumber("def_index", 4758);
        item.AddNumber("origin", ItemOriginPurchased);
    }

    KeyValue unusualLootLists{ "unusual_loot_lists" };
    KeyValue gcLootLists{ "gc_loot_lists" };
    return schema.WriteToFile("csgo/scripts/items/items_game.txt")
        && inventory.WriteToFile("csgo_gc/inventory.txt")
        && unusualLootLists.WriteToFile("csgo_gc/unusual_loot_lists.txt")
        && gcLootLists.WriteToFile("csgo_gc/gc_loot_lists.txt");
}

static bool FindSeasonalOperation(const CMsgSOCacheSubscribed &subscription,
    uint32_t seasonValue, CSOAccountSeasonalOperation &result)
{
    for (const CMsgSOCacheSubscribed_SubscribedType &type : subscription.objects())
    {
        if (type.type_id() != SOTypeAccountSeasonalOperation)
        {
            continue;
        }

        for (const std::string &data : type.object_data())
        {
            CSOAccountSeasonalOperation operation;
            if (operation.ParseFromString(data) && operation.season_value() == seasonValue)
            {
                result = std::move(operation);
                return true;
            }
        }
    }

    return false;
}

static bool SeasonPassActivationCreatesAndPersistsOperationState()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    RemoveSeasonalOperationFixtures();
    if (!WriteSeasonalOperationFixtures())
    {
        RemoveSeasonalOperationFixtures();
        return false;
    }

    const uint64_t passId = TournamentFixtureItemId(SteamId, 1);
    const uint64_t duplicatePassId = TournamentFixtureItemId(SteamId, 2);
    uint64_t coinId = 0;
    bool valid = true;
    {
        ClientGC gc{ SteamId };
        CMsgUseItem request;
        request.set_item_id(passId);
        SendGCProtobuf(gc, k_EMsgGCUseItemRequest, request);

        std::vector<EventData> events;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCItemCustomizationNotification, events);

        size_t destroyIndex = events.size();
        size_t coinIndex = events.size();
        size_t operationIndex = events.size();
        size_t notificationIndex = events.size();
        CSOAccountSeasonalOperation operation;
        for (size_t i = 0; i < events.size(); i++)
        {
            const uint32_t type = static_cast<uint32_t>(events[i].id) & ~ProtobufMask;
            if (type == k_ESOMsg_Destroy)
            {
                CMsgSOSingleObject object;
                CSOEconItem destroyed;
                valid &= ParseHostProtobuf(events[i], object)
                    && ParseItemObject(object, destroyed)
                    && destroyed.id() == passId;
                destroyIndex = i;
            }
            else if (type == k_ESOMsg_Create)
            {
                CMsgSOSingleObject object;
                valid &= ParseHostProtobuf(events[i], object);
                if (object.type_id() == SOTypeItem)
                {
                    CSOEconItem coin;
                    valid &= coin.ParseFromString(object.object_data())
                        && coin.def_index() == 4759;
                    coinId = coin.id();
                    coinIndex = i;
                }
                else if (object.type_id() == SOTypeAccountSeasonalOperation)
                {
                    valid &= operation.ParseFromString(object.object_data());
                    operationIndex = i;
                }
            }
            else if (type == k_EMsgGCItemCustomizationNotification)
            {
                CMsgGCItemCustomizationNotification notification;
                valid &= ParseHostProtobuf(events[i], notification)
                    && notification.request()
                        == k_EGCItemCustomizationNotification_ActivateOperationCoin
                    && notification.item_id_size() == 1;
                if (notification.item_id_size() == 1)
                {
                    valid &= notification.item_id(0) == coinId;
                }
                notificationIndex = i;
            }
        }

        valid &= destroyIndex < coinIndex
            && coinIndex < operationIndex
            && operationIndex < notificationIndex
            && operation.season_value() == 10
            && operation.tier_unlocked() == 0
            && operation.premium_tiers() == 0
            && operation.mission_id() == 0
            && operation.missions_completed() == 0
            && operation.redeemable_balance() == 0
            && operation.season_pass_time() != 0;

        request.set_item_id(duplicatePassId);
        SendGCProtobuf(gc, k_EMsgGCUseItemRequest, request);
        valid &= HostMessageNotReceived(gc, k_EMsgGCItemCustomizationNotification);
    }

    {
        Inventory persisted{ SteamId };
        valid &= !persisted.GetItem(passId)
            && persisted.GetItem(duplicatePassId)
            && persisted.GetItem(coinId)
            && persisted.GetItem(coinId)->def_index() == 4759;

        CMsgSOCacheSubscribed clientSubscription;
        CMsgSOCacheSubscribed serverSubscription;
        persisted.BuildCacheSubscription(clientSubscription, false);
        persisted.BuildCacheSubscription(serverSubscription, true);
        CSOAccountSeasonalOperation clientOperation;
        CSOAccountSeasonalOperation serverOperation;
        valid &= FindSeasonalOperation(clientSubscription, 10, clientOperation)
            && FindSeasonalOperation(serverSubscription, 10, serverOperation)
            && clientOperation.season_pass_time() != 0
            && clientOperation.SerializeAsString() == serverOperation.SerializeAsString();
    }

    RemoveSeasonalOperationFixtures();
    return valid;
}

static bool WaitForSeasonalOperationUpdate(ClientGC &gc, uint32_t seasonValue,
    uint32_t missionCardId, CSOAccountSeasonalOperation &clientOperation,
    CSOAccountSeasonalOperation &serverOperation)
{
    bool receivedClientUpdate = false;
    bool receivedServerUpdate = false;
    std::vector<EventData> events;
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{ 1 };
    while (std::chrono::steady_clock::now() < deadline)
    {
        gc.GetHostEvents(events);
        for (const EventData &event : events)
        {
            if (event.type != static_cast<int>(HostEvent::Message)
                && event.type != static_cast<int>(HostEvent::NetMessage))
            {
                continue;
            }

            GCMessageRead messageRead{
                0, event.buffer.data(), static_cast<uint32_t>(event.buffer.size())
            };
            if (!messageRead.IsValid() || !messageRead.IsProtobuf()
                || messageRead.TypeUnmasked() != k_ESOMsg_Update)
            {
                continue;
            }

            CMsgSOSingleObject update;
            CSOAccountSeasonalOperation operation;
            if (!messageRead.ReadProtobuf(update)
                || update.type_id() != SOTypeAccountSeasonalOperation
                || !operation.ParseFromString(update.object_data())
                || operation.season_value() != seasonValue
                || operation.mission_id() != missionCardId)
            {
                continue;
            }

            if (event.type == static_cast<int>(HostEvent::Message))
            {
                clientOperation = std::move(operation);
                receivedClientUpdate = true;
            }
            else
            {
                serverOperation = std::move(operation);
                receivedServerUpdate = true;
            }
        }

        if (receivedClientUpdate && receivedServerUpdate)
        {
            return true;
        }

        events.clear();
        std::this_thread::sleep_for(std::chrono::milliseconds{ 1 });
    }

    return false;
}

static bool SeasonalMissionCardSelectionValidatesAndPersists()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    RemoveSeasonalOperationFixtures();
    if (!WriteSeasonalOperationFixtures())
    {
        RemoveSeasonalOperationFixtures();
        return false;
    }

    const uint64_t passId = TournamentFixtureItemId(SteamId, 1);
    bool valid = true;
    {
        ClientGC gc{ SteamId };
        CMsgGCCstrike15_v2_ClientRequestNewMission missionRequest;
        missionRequest.set_campaign_id(10);
        missionRequest.set_mission_id(9051);
        SendGCProtobuf(gc,
            k_EMsgGCCStrike15_v2_ClientRequestNewMission, missionRequest);
        valid &= HostMessageOrNetMessageNotReceived(gc, k_ESOMsg_Update);

        CMsgUseItem passRequest;
        passRequest.set_item_id(passId);
        SendGCProtobuf(gc, k_EMsgGCUseItemRequest, passRequest);
        std::vector<EventData> activationEvents;
        valid &= WaitForHostMessagesUntil(gc,
            k_EMsgGCItemCustomizationNotification, activationEvents);

        missionRequest.set_campaign_id(9);
        SendGCProtobuf(gc,
            k_EMsgGCCStrike15_v2_ClientRequestNewMission, missionRequest);
        valid &= HostMessageOrNetMessageNotReceived(gc, k_ESOMsg_Update);

        missionRequest.set_campaign_id(10);
        missionRequest.set_mission_id(9999);
        SendGCProtobuf(gc,
            k_EMsgGCCStrike15_v2_ClientRequestNewMission, missionRequest);
        valid &= HostMessageOrNetMessageNotReceived(gc, k_ESOMsg_Update);

        missionRequest.set_mission_id(9052);
        SendGCProtobuf(gc,
            k_EMsgGCCStrike15_v2_ClientRequestNewMission, missionRequest);
        CSOAccountSeasonalOperation clientOperation;
        CSOAccountSeasonalOperation serverOperation;
        valid &= WaitForSeasonalOperationUpdate(gc, 10, 9052,
                clientOperation, serverOperation)
            && clientOperation.SerializeAsString() == serverOperation.SerializeAsString();

        SendGCProtobuf(gc,
            k_EMsgGCCStrike15_v2_ClientRequestNewMission, missionRequest);
        valid &= HostMessageOrNetMessageNotReceived(gc, k_ESOMsg_Update);
    }

    {
        Inventory persisted{ SteamId };
        CMsgSOCacheSubscribed clientSubscription;
        CMsgSOCacheSubscribed serverSubscription;
        persisted.BuildCacheSubscription(clientSubscription, false);
        persisted.BuildCacheSubscription(serverSubscription, true);
        CSOAccountSeasonalOperation clientOperation;
        CSOAccountSeasonalOperation serverOperation;
        valid &= FindSeasonalOperation(clientSubscription, 10, clientOperation)
            && FindSeasonalOperation(serverSubscription, 10, serverOperation)
            && clientOperation.mission_id() == 9052
            && clientOperation.SerializeAsString() == serverOperation.SerializeAsString();
    }

    RemoveSeasonalOperationFixtures();
    return valid;
}

static bool RequestEventFavorites(ClientGC &gc, bool allEvents, uint64_t jobId,
    std::string_view expectedFavorites)
{
    CMsgGCCStrike15_v2_GetEventFavorites_Request request;
    request.set_all_events(allEvents);
    if (!SendGCProtobufJob(gc,
        k_EMsgGCCStrike15_v2_GetEventFavorites_Request, request, jobId))
    {
        return false;
    }

    EventData event;
    CMsgGCCStrike15_v2_GetEventFavorites_Response response;
    return WaitForHostMessage(gc,
            k_EMsgGCCStrike15_v2_GetEventFavorites_Response, event)
        && ParseHostJobProtobuf(event, jobId, response)
        && response.all_events() == allEvents
        && response.json_favorites() == expectedFavorites
        && response.json_featured() == "[]";
}

static bool EventFavoritesPersistAndPreserveRequestJobs()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    constexpr const char *InventoryPath = "csgo_gc/inventory.txt";
    TestFilesystem::RemoveFile(InventoryPath);
    if (!TestFilesystem::MakeDirectory("csgo_gc"))
    {
        return false;
    }

    bool valid = true;
    {
        ClientGC gc{ SteamId };
        CMsgGCCStrike15_v2_SetEventFavorite favorite;
        favorite.set_eventid(21);
        favorite.set_is_favorite(true);
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_SetEventFavorite, favorite);

        favorite.set_eventid(7);
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_SetEventFavorite, favorite);

        valid &= RequestEventFavorites(gc, true, 7001, "[7,21]");
    }

    {
        ClientGC gc{ SteamId };
        valid &= RequestEventFavorites(gc, false, 7002, "[7,21]");

        CMsgGCCStrike15_v2_SetEventFavorite favorite;
        favorite.set_eventid(7);
        favorite.set_is_favorite(false);
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_SetEventFavorite, favorite);
        valid &= RequestEventFavorites(gc, true, 7003, "[21]");
    }

    {
        Inventory persisted{ SteamId };
        valid &= persisted.EventFavorites() == std::set<uint64_t>{ 21 };
    }

    TestFilesystem::RemoveFile(InventoryPath);
    TestFilesystem::RemoveDirectory("csgo_gc");
    return valid;
}

static bool OfflineGCRequestsReceiveMinimalResponses()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    ClientGC gc{ SteamId };

    const uint32_t printCountBefore = Platform::g_printCount.load(std::memory_order_relaxed);
    bool valid = true;

    CMsgGCCStrike15_v2_MatchmakingStart matchmakingStart;
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchmakingStart, matchmakingStart);

    CMsgGCCStrike15_v2_MatchmakingStop matchmakingStop;
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchmakingStop, matchmakingStop);

    CMsgGCCStrike15_v2_Party_Register partyRegister;
    partyRegister.set_ver(2);
    partyRegister.set_launcher(1);
    partyRegister.set_game_type(6);
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_Party_Register, partyRegister);

    EventData partyRegisterEvent;
    CMsgGCCStrike15_v2_Party_Register partyRegisterResponse;
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_Party_Register, partyRegisterEvent)
        && ParseHostProtobuf(partyRegisterEvent, partyRegisterResponse)
        && partyRegisterResponse.id() != 0
        && partyRegisterResponse.ver() == 2
        && partyRegisterResponse.apr() == 1
        && partyRegisterResponse.ark()
            == static_cast<uint32_t>(GetConfig().m_competitiveRank) * 10
        && partyRegisterResponse.grp() == 3
        && partyRegisterResponse.slots() == 5
        && partyRegisterResponse.launcher() == 1
        && partyRegisterResponse.game_type() == 6;

    CMsgGCCStrike15_v2_MatchListRequestCurrentLiveGames emptyRequest;
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_Party_Unregister, emptyRequest);

    CMsgGCCStrike15_v2_Party_Search partySearch;
    partySearch.set_game_type(1234);
    constexpr uint64_t PartySearchJobId = 8101;
    valid &= SendGCProtobufJob(gc, k_EMsgGCCStrike15_v2_Party_Search,
        partySearch, PartySearchJobId);

    EventData event;
    CMsgGCCStrike15_v2_Party_SearchResults partySearchResponse;
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_Party_Search, event)
        && ParseHostJobProtobuf(event, PartySearchJobId, partySearchResponse)
        && partySearchResponse.entries_size() == 0;

    CMsgGCCStrike15_v2_Account_RequestCoPlays coPlays;
    auto *firstPlayer = coPlays.add_players();
    firstPlayer->set_accountid(123);
    firstPlayer->set_rtcoplay(456);
    auto *secondPlayer = coPlays.add_players();
    secondPlayer->set_accountid(789);
    constexpr uint64_t CoPlaysJobId = 8102;
    valid &= SendGCProtobufJob(gc, k_EMsgGCCStrike15_v2_Account_RequestCoPlays,
        coPlays, CoPlaysJobId);

    event = {};
    CMsgGCCStrike15_v2_Account_RequestCoPlays coPlaysResponse;
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_Account_RequestCoPlays, event)
        && ParseHostJobProtobuf(event, CoPlaysJobId, coPlaysResponse)
        && coPlaysResponse.players_size() == 2
        && coPlaysResponse.players(0).accountid() == 123
        && coPlaysResponse.players(0).rtcoplay() == 456
        && !coPlaysResponse.players(0).online()
        && coPlaysResponse.players(1).accountid() == 789
        && !coPlaysResponse.players(1).has_rtcoplay()
        && !coPlaysResponse.players(1).online()
        && coPlaysResponse.servertime() != 0;

    CMsgGCCStrike15_v2_AccountPrivacySettings privacySettings;
    constexpr uint64_t PrivacySettingsJobId = 8103;
    valid &= SendGCProtobufJob(gc, k_EMsgGCCStrike15_v2_AccountPrivacySettings,
        privacySettings, PrivacySettingsJobId);

    event = {};
    CMsgGCCStrike15_v2_AccountPrivacySettings privacySettingsResponse;
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_AccountPrivacySettings, event)
        && ParseHostJobProtobuf(event, PrivacySettingsJobId, privacySettingsResponse)
        && privacySettingsResponse.settings_size() == 0;

    auto *privacySetting = privacySettings.add_settings();
    privacySetting->set_setting_type(1);
    privacySetting->set_setting_value(3);
    constexpr uint64_t PrivacySettingsUpdateJobId = 8104;
    valid &= SendGCProtobufJob(gc, k_EMsgGCCStrike15_v2_AccountPrivacySettings,
        privacySettings, PrivacySettingsUpdateJobId);

    event = {};
    privacySettingsResponse.Clear();
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_AccountPrivacySettings, event)
        && ParseHostJobProtobuf(event, PrivacySettingsUpdateJobId, privacySettingsResponse)
        && privacySettingsResponse.settings_size() == 1
        && privacySettingsResponse.settings(0).setting_type() == 1
        && privacySettingsResponse.settings(0).setting_value() == 3;

    auto checkEmptyMatchList = [&gc, &event](uint32_t requestType,
        const void *requestData, uint32_t requestSize, uint64_t jobId,
        uint32_t responseAccountId)
    {
        if (!SendGCProtobufJobData(gc, requestType, requestData, requestSize, jobId))
        {
            return false;
        }

        event = {};
        CMsgGCCStrike15_v2_MatchList matchList;
        return WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_MatchList, event)
            && ParseHostJobProtobuf(event, jobId, matchList)
            && matchList.msgrequestid() == requestType
            && matchList.accountid() == responseAccountId
            && matchList.servertime() != 0
            && matchList.matches_size() == 0;
    };

    valid &= checkEmptyMatchList(k_EMsgGCCStrike15_v2_MatchListRequestCurrentLiveGames,
        nullptr, 0, 8105, static_cast<uint32_t>(SteamId));

    CMsgGCCStrike15_v2_MatchListRequestRecentUserGames recentGames;
    recentGames.set_accountid(static_cast<uint32_t>(SteamId));
    std::string recentGamesData;
    valid &= recentGames.SerializeToString(&recentGamesData)
        && checkEmptyMatchList(k_EMsgGCCStrike15_v2_MatchListRequestRecentUserGames,
            recentGamesData.data(), static_cast<uint32_t>(recentGamesData.size()), 8109,
            static_cast<uint32_t>(SteamId));

    CMsgGCCStrike15_v2_MatchListRequestTournamentGames tournamentGames;
    tournamentGames.set_eventid(22);
    std::string tournamentGamesData;
    valid &= tournamentGames.SerializeToString(&tournamentGamesData)
        && checkEmptyMatchList(k_EMsgGCCStrike15_v2_MatchListRequestTournamentGames,
            tournamentGamesData.data(), static_cast<uint32_t>(tournamentGamesData.size()), 8106, 22);

    constexpr uint32_t LegacyCutoff = 1695859200; // 2023-09-28 00:00 UTC
    struct ArchivedEvent { int id; int matchCount; bool hasBracket; };
    for (const ArchivedEvent test : { ArchivedEvent{ 1, 44, false },
             ArchivedEvent{ 3, 37, false }, ArchivedEvent{ 20, 117, true },
             ArchivedEvent{ 21, 118, true } })
    {
        const int eventId = test.id;
        tournamentGames.set_eventid(eventId);
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchListRequestTournamentGames, tournamentGames);
        event = {};
        CMsgGCCStrike15_v2_MatchList response;
        valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_MatchList, event)
            && ParseHostProtobuf(event, response)
            && response.msgrequestid() == k_EMsgGCCStrike15_v2_MatchListRequestTournamentGames
            && response.accountid() == static_cast<uint32_t>(eventId)
            && response.servertime() != 0
            && response.streams().empty()
            && response.matches_size() == test.matchCount;
        if (test.hasBracket)
        {
            valid &= response.tournamentinfo().tournament_event().event_id() == eventId
                && response.tournamentinfo().sections_size() == 5
                && response.tournamentinfo().tournament_teams_size() == 24;
        }
        for (const auto &match : response.matches())
        {
            valid &= match.matchid() != 0 && match.matchtime() > 0 && match.matchtime() < LegacyCutoff;
        }
    }

    CMsgGCCStrike15_v2_Predictions predictionRequest;
    predictionRequest.set_event_id(21);
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchListRequestTournamentPredictions, predictionRequest);
    event = {};
    CMsgGCCStrike15_v2_Predictions predictionResponse;
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_MatchListRequestTournamentPredictions, event)
        && ParseHostProtobuf(event, predictionResponse)
        && predictionResponse.event_id() == 21
        && predictionResponse.group_match_team_picks().empty();

    constexpr uint64_t TournamentPredictionsJobId = 8107;
    valid &= SendGCProtobufJobData(gc, k_EMsgGCCStrike15_v2_MatchListRequestTournamentPredictions,
            nullptr, 0, TournamentPredictionsJobId);

    event = {};
    CMsgGCCStrike15_v2_Predictions tournamentPredictions;
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_MatchListRequestTournamentPredictions, event)
        && ParseHostJobProtobuf(event, TournamentPredictionsJobId, tournamentPredictions)
        && !tournamentPredictions.has_event_id()
        && tournamentPredictions.group_match_team_picks_size() == 0;

    constexpr uint8_t TruncatedTournamentGamesRequest[] = { 0x80 };
    valid &= SendGCProtobufJobData(gc,
            k_EMsgGCCStrike15_v2_MatchListRequestTournamentGames,
            TruncatedTournamentGamesRequest,
            sizeof(TruncatedTournamentGamesRequest),
            8108)
        && HostMessageNotReceived(gc, k_EMsgGCCStrike15_v2_MatchList);

    return valid
        && Platform::g_printCount.load(std::memory_order_relaxed) == printCountBefore;
}

static bool JoinServerAddressHasNoTrailingWhitespace()
{
    ClientGC gc{ 76561197960265729ull };
    struct AddressCase { uint32_t ip; uint32_t port; const char *expected; };
    for (const AddressCase &test : {
        AddressCase{ 0, 0, "0.0.0.0:0" },
        AddressCase{ 0x7f000001, 27015, "127.0.0.1:27015" },
        AddressCase{ 0xffffffff, 65535, "255.255.255.255:65535" } })
    {
        CMsgGCCStrike15_v2_ClientRequestJoinServerData request;
        request.set_server_ip(test.ip);
        request.set_server_port(test.port);
        request.set_version(1234);
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_ClientRequestJoinServerData, request);
        EventData event;
        CMsgGCCStrike15_v2_ClientRequestJoinServerData response;
        if (!WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_ClientRequestJoinServerData, event)
            || !ParseHostProtobuf(event, response) || !response.has_res()
            || response.res().server_address() != test.expected
            || response.res().direct_udp_ip() != test.ip
            || response.res().direct_udp_port() != test.port
            || response.res().serverid() != request.version())
        {
            return false;
        }
    }
    return true;
}

static bool SouvenirOpeningPublishesOnlyValidObjects()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    constexpr uint64_t PackageId = (uint64_t{ 7 } << 32) | (SteamId & 0xffffffffull);
    if (!WriteRehashFixtures())
    {
        RemoveCustomizationFixtures();
        return false;
    }
    bool valid = true;
    {
        ClientGC gc{ SteamId };
        CMsgGCCStrike15_v2_ClientRequestSouvenir request;
        request.set_itemid(PackageId);
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_ClientRequestSouvenir, request);
        std::vector<EventData> events;
        valid &= WaitForHostMessagesUntil(gc, k_EMsgGCItemCustomizationNotification, events);
        size_t destroyed = 0;
        size_t created = 0;
        uint64_t createdId = 0;
        for (const EventData &event : events)
        {
            const uint32_t type = static_cast<uint32_t>(event.id) & ~ProtobufMask;
            if (type == k_ESOMsg_Destroy || type == k_ESOMsg_Create)
            {
                CMsgSOSingleObject object;
                CSOEconItem item;
                const bool parsed = ParseHostProtobuf(event, object) && ParseItemObject(object, item);
                valid &= parsed && object.has_object_data() && item.has_id();
                if (type == k_ESOMsg_Destroy)
                {
                    ++destroyed;
                    valid &= parsed && item.id() == PackageId && !created;
                }
                else
                {
                    ++created;
                    createdId = item.id();
                    valid &= parsed && item.quality() == ItemSchema::QualityTournament;
                }
            }
            else if (type == k_EMsgGCItemCustomizationNotification)
            {
                CMsgGCItemCustomizationNotification notification;
                valid &= ParseHostProtobuf(event, notification) && created == 1
                    && notification.item_id_size() == 1 && notification.item_id(0) == createdId;
            }
        }
        valid &= created == 1 && destroyed == (GetConfig().m_destroyUsedItems ? 1u : 0u);
        valid &= HostMessageOrNetMessageNotReceived(gc, k_ESOMsg_Destroy,
            std::chrono::milliseconds{ 100 });
    }
    {
        Inventory persisted{ SteamId };
        valid &= bool(persisted.GetItem(PackageId)) == !GetConfig().m_destroyUsedItems;
    }
    RemoveCustomizationFixtures();
    return valid;
}

// P0 matchmaking probe: the RCON injectors must put exactly the named fields on
// the wire (Q-04 field subtraction depends on "not named" meaning "not sent"),
// and the schema-less decoder must render what the proto would.
static bool MatchmakingProbeInjectsOnlyNamedFields()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    constexpr uint32_t AccountId = static_cast<uint32_t>(SteamId & 0xffffffffull);
    bool valid = true;

    uint32_t ip = 0;
    valid &= MMProbe::ParseIPv4("203.0.113.20", ip) && ip == 0xcb007114u;
    valid &= !MMProbe::ParseIPv4("192.168.1", ip) && !MMProbe::ParseIPv4("1.2.3.256", ip)
        && !MMProbe::ParseIPv4("1.2.3.4.5", ip) && !MMProbe::ParseIPv4("", ip);
    valid &= MMProbe::IsMatchmakingMessage(9107) && MMProbe::IsMatchmakingMessage(9104 | ProtobufMask)
        && !MMProbe::IsMatchmakingMessage(9099) && !MMProbe::IsMatchmakingMessage(9200);

    CMsgGCCStrike15_v2_MatchmakingGC2ClientReserve rejected;
    valid &= MMProbe::BuildReserve({ "bogus=1" }, AccountId, rejected).rfind("ERR", 0) == 0;
    valid &= MMProbe::BuildReserve({ "port=70000" }, AccountId, rejected).rfind("ERR", 0) == 0;
    valid &= MMProbe::BuildReserve({ "noequals" }, AccountId, rejected).rfind("ERR", 0) == 0;
    // A value that does not fit the uint32 account fields must not be truncated.
    valid &= MMProbe::BuildReserve({ "accounts=4294967297" }, AccountId, rejected).rfind("ERR", 0) == 0
        && MMProbe::BuildReserve({ "accounts=self,4294967296" }, AccountId, rejected).rfind("ERR", 0) == 0
        && MMProbe::BuildReserve({ "party_ids=4294967297" }, AccountId, rejected).rfind("ERR", 0) == 0
        && MMProbe::BuildReserve({ "accounts=self,99" }, AccountId, rejected).empty()
        && rejected.reservation().account_ids_size() == 2;
    CMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate oversizedUpdate;
    valid &= MMProbe::BuildUpdate({ "waiting=4294967297" }, AccountId, oversizedUpdate).rfind("ERR", 0) == 0;

    ClientGC gc{ SteamId };

    // address only: no reservation submessage at all
    valid &= gc.RunRconCommand("mm_reserve server_address=127.0.0.1:27015").rfind("OK sent 9107", 0) == 0;
    EventData event;
    CMsgGCCStrike15_v2_MatchmakingGC2ClientReserve reserve;
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientReserve, event)
        && ParseHostProtobuf(event, reserve)
        && reserve.server_address() == "127.0.0.1:27015"
        && !reserve.has_reservation() && !reserve.has_serverid() && !reserve.has_reservationid()
        && !reserve.has_direct_udp_ip() && !reserve.has_map();

    // full set, including "self" and hex ids copied from a capture
    valid &= gc.RunRconCommand("mm_reserve ip=10.0.0.5 port=27015 serverid=0x1122334455667788 "
        "reservationid=42 map=de_dust2 accounts=self,99 game_type=520 match_id=7 server_version=13881")
        .rfind("OK sent 9107", 0) == 0;
    event = {};
    reserve.Clear();
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientReserve, event)
        && ParseHostProtobuf(event, reserve)
        && reserve.direct_udp_ip() == 0x0a000005u && reserve.direct_udp_port() == 27015
        && reserve.serverid() == 0x1122334455667788ull && reserve.reservationid() == 42
        && reserve.map() == "de_dust2" && !reserve.has_server_address()
        && reserve.reservation().account_ids_size() == 2
        && reserve.reservation().account_ids(0) == AccountId
        && reserve.reservation().account_ids(1) == 99
        && reserve.reservation().game_type() == 520
        && reserve.reservation().match_id() == 7
        && reserve.reservation().server_version() == 13881;

    valid &= gc.RunRconCommand("mm_update matchmaking=2 waiting=self error=probe").rfind("OK sent 9104", 0) == 0;
    event = {};
    CMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate update;
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate, event)
        && ParseHostProtobuf(event, update)
        && update.matchmaking() == 2 && update.error() == "probe"
        && update.waiting_account_id_sessions_size() == 1
        && update.waiting_account_id_sessions(0) == AccountId
        && update.ongoingmatch_account_id_sessions_size() == 0;

    valid &= gc.RunRconCommand("mm_abandon account_id=self penalty_seconds=60").rfind("OK sent 9112", 0) == 0;
    event = {};
    CMsgGCCStrike15_v2_MatchmakingGC2ClientAbandon abandon;
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientAbandon, event)
        && ParseHostProtobuf(event, abandon)
        && abandon.account_id() == AccountId && abandon.penalty_seconds() == 60
        && !abandon.has_penalty_reason();

    valid &= gc.RunRconCommand("mm_reserve bogus=1").rfind("ERR unknown key", 0) == 0
        && HostMessageNotReceived(gc, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientReserve);

    // decoder: framed message renders header, nested reservation and strings
    CMsgGCCStrike15_v2_MatchmakingGC2ClientReserve sample;
    sample.set_server_address("127.0.0.1:27015");
    sample.mutable_reservation()->add_account_ids(AccountId);
    sample.mutable_reservation()->set_match_id(0x100000000ull);
    GCMessageWrite framed{ k_EMsgGCCStrike15_v2_MatchmakingGC2ClientReserve, sample };
    std::string text = MMProbe::FormatMessage(false, false, framed.TypeMasked(), framed.Data(), framed.Size());
    valid &= text.find("client gc->game 9107 k_EMsgGCCStrike15_v2_MatchmakingGC2ClientReserve") == 0
        && text.find("7: \"127.0.0.1:27015\"") != std::string::npos
        && text.find("5: {") != std::string::npos
        && text.find("1: " + std::to_string(AccountId)) != std::string::npos
        && text.find("3: 4294967296 (0x100000000)") != std::string::npos
        && text.find("  hex: ") != std::string::npos;

    // decoder: truncated body is reported, not crashed on
    constexpr uint8_t Truncated[] = { 0x0a, 0x10, 0x41 };
    std::string partial;
    valid &= !MMProbe::DecodeProtobuf(Truncated, sizeof(Truncated), 0, partial);

    return valid;
}

static bool MatchmakingOngoingProbePreservesHelloAndClears()
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    constexpr uint32_t AccountId = static_cast<uint32_t>(SteamId);
    ClientGC gc{ SteamId };
    const std::string command = "mm_ongoing ip=203.0.113.121 port=27016 "
        "server_address=203.0.113.121:27016 serverid=1001 "
        "reservationid=0x1122334455667788 match_id=0x0a0b0c0d "
        "accounts=self map=de_dust2 game_type=4104 server_version=13881";

    auto refreshHello = [&](CMsgGCCStrike15_v2_MatchmakingGC2ClientHello &hello) {
        CMsgClientHello request;
        SendGCProtobuf(gc, k_EMsgGCClientHello, request);
        // This command runs behind OnClientHello on the GC worker, so both the
        // welcome and standalone Hello have been queued before we drain them.
        if (gc.RunRconCommand("ping") != "OK pong")
        {
            return false;
        }
        std::vector<EventData> events;
        gc.GetHostEvents(events);
        CMsgGCCStrike15_v2_MatchmakingGC2ClientHello embedded;
        bool sawWelcome = false, sawHello = false;
        for (const EventData &event : events)
        {
            if (event.type != static_cast<int>(HostEvent::Message)) continue;
            const uint32_t type = static_cast<uint32_t>(event.id) & ~ProtobufMask;
            if (type == k_EMsgGCCStrike15_v2_MatchmakingGC2ClientHello)
            {
                sawHello = ParseHostProtobuf(event, hello);
            }
            else if (type == k_EMsgGCClientWelcome)
            {
                CMsgClientWelcome welcome;
                sawWelcome = ParseHostProtobuf(event, welcome)
                    && embedded.ParseFromString(welcome.game_data2());
            }
        }
        return sawWelcome && sawHello && embedded.SerializeAsString() == hello.SerializeAsString();
    };
    auto receiveHello = [&](CMsgGCCStrike15_v2_MatchmakingGC2ClientHello &hello) {
        EventData event;
        return WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientHello, event)
            && ParseHostProtobuf(event, hello);
    };
    auto noProbeMessage = [&] {
        std::vector<EventData> events;
        gc.GetHostEvents(events);
        for (const EventData &event : events)
        {
            if (event.type != static_cast<int>(HostEvent::Message)
                && event.type != static_cast<int>(HostEvent::NetMessage)) continue;
            const uint32_t type = static_cast<uint32_t>(event.id) & ~ProtobufMask;
            if (type == k_EMsgGCCStrike15_v2_MatchmakingGC2ClientHello
                || type == k_EMsgGCCStrike15_v2_MatchmakingGC2ClientReserve
                || type == k_EMsgGCCStrike15_v2_MatchmakingGC2ClientAbandon) return false;
        }
        return true;
    };

    CMsgGCCStrike15_v2_MatchmakingGC2ClientHello baseline;
    if (!refreshHello(baseline)) return false;
    bool valid = !baseline.has_ongoingmatch() && baseline.account_id() == AccountId
        && baseline.has_global_stats() && baseline.has_ranking() && baseline.has_commendation()
        && baseline.has_player_level() && baseline.has_player_cur_xp();
    const std::string profile = baseline.SerializeAsString();

    valid &= gc.RunRconCommand(command).rfind("OK sent 9110 ongoing=1", 0) == 0;
    CMsgGCCStrike15_v2_MatchmakingGC2ClientHello injected;
    if (!receiveHello(injected) || !injected.has_ongoingmatch()) return false;
    const auto &reserve = injected.ongoingmatch();
    valid &= reserve.direct_udp_ip() == 0xcb007179u && reserve.direct_udp_port() == 27016
        && reserve.server_address() == "203.0.113.121:27016"
        && reserve.serverid() == 1001ull
        && reserve.reservationid() == 0x1122334455667788ull && reserve.map() == "de_dust2"
        && reserve.reservation().account_ids_size() == 1
        && reserve.reservation().account_ids(0) == AccountId
        && reserve.reservation().match_id() == 0x0a0b0c0dull
        && reserve.reservation().game_type() == 4104
        && reserve.reservation().server_version() == 13881;
    const std::string ongoing = reserve.SerializeAsString();
    injected.clear_ongoingmatch();
    valid &= injected.SerializeAsString() == profile;

    // Reject invalid/incomplete input without sending or replacing the active probe.
    for (const std::string &invalid : std::vector<std::string>{
        "mm_ongoing", "mm_ongoing clear=0", "mm_ongoing clear=1 accounts=self",
        "mm_ongoing ip=203.0.113.121 port=27016 match_id=1 accounts=self",
        "mm_ongoing ip=203.0.113.121 port=27016 reservationid=1 accounts=self",
        "mm_ongoing ip=203.0.113.121 port=27016 reservationid=1 match_id=1",
        "mm_ongoing reservationid=1 match_id=1 accounts=self",
        command + " reservationid=0", command + " match_id=0", command + " port=0",
        command + " port=70000", command + " ip=0.0.0.0", command + " ip=224.0.0.1",
        command + " ip=255.255.255.255", command + " server_address=203.0.113.121:27015",
        "mm_ongoing ip=203.0.113.121 port=27016 reservationid=1 match_id=1 accounts=0",
        "mm_ongoing ip=203.0.113.121 port=27016 reservationid=1 match_id=1 accounts=99",
        "mm_ongoing ip=203.0.113.121 port=27016 reservationid=1 match_id=1 accounts=self,99",
        "mm_ongoing ip=203.0.113.121 port=27016 reservationid=1 match_id=1 accounts=4294967297",
        command + " stage=2", "mm_abandon bogus=1" })
    {
        valid &= gc.RunRconCommand(invalid).rfind("ERR", 0) == 0 && noProbeMessage();
    }
    CMsgGCCStrike15_v2_MatchmakingGC2ClientHello refreshed;
    valid &= refreshHello(refreshed) && refreshed.has_ongoingmatch()
        && refreshed.ongoingmatch().SerializeAsString() == ongoing;
    refreshed.clear_ongoingmatch();
    valid &= refreshed.SerializeAsString() == profile;

    valid &= gc.RunRconCommand("mm_ongoing clear=1").rfind("OK sent 9110 ongoing=0", 0) == 0
        && receiveHello(refreshed) && !refreshed.has_ongoingmatch()
        && refreshed.SerializeAsString() == profile;
    valid &= refreshHello(refreshed) && !refreshed.has_ongoingmatch()
        && refreshed.SerializeAsString() == profile;

    // Both numeric local-account input and ip/port without server_address work.
    valid &= gc.RunRconCommand("mm_ongoing ip=127.0.0.1 port=27016 reservationid=42 "
        "match_id=7 accounts=" + std::to_string(AccountId)).rfind("OK sent 9110 ongoing=1", 0) == 0
        && receiveHello(refreshed) && refreshed.has_ongoingmatch()
        && !refreshed.ongoingmatch().has_server_address();
    valid &= gc.RunRconCommand("mm_abandon account_id=self").rfind("OK sent 9112", 0) == 0;
    EventData event;
    CMsgGCCStrike15_v2_MatchmakingGC2ClientAbandon abandon;
    valid &= WaitForHostMessage(gc, k_EMsgGCCStrike15_v2_MatchmakingGC2ClientAbandon, event)
        && ParseHostProtobuf(event, abandon) && abandon.account_id() == AccountId;
    valid &= refreshHello(refreshed) && !refreshed.has_ongoingmatch()
        && refreshed.SerializeAsString() == profile;

    // A foreign account's abandon must not clear local state or emit 9112.
    valid &= gc.RunRconCommand("mm_ongoing ip=127.0.0.1 port=27016 reservationid=42 "
        "match_id=7 accounts=self").rfind("OK sent 9110 ongoing=1", 0) == 0
        && receiveHello(refreshed) && refreshed.has_ongoingmatch();
    valid &= gc.RunRconCommand("mm_abandon account_id=99").rfind("ERR", 0) == 0;
    valid &= refreshHello(refreshed) && refreshed.has_ongoingmatch();
    valid &= gc.RunRconCommand("mm_abandon account_id=self").rfind("OK sent 9112", 0) == 0
        && refreshHello(refreshed) && !refreshed.has_ongoingmatch();
    return valid;
}

static bool GCMMClientLifecycle(bool expectedEnabled)
{
    constexpr uint64_t SteamId = 76561197960265729ull;
    constexpr uint32_t AccountId = static_cast<uint32_t>(SteamId);
    ClientGC gc{ SteamId };
    // Fail loudly if the CTest registration and the loaded config disagree;
    // otherwise the disabled branch would mask an unloaded enabled config.
    if (GetConfig().m_gcmmEnabled != expectedEnabled)
    {
        std::printf("GCMMClientLifecycle: config enabled=%d, expected=%d\n",
            GetConfig().m_gcmmEnabled ? 1 : 0, expectedEnabled ? 1 : 0);
        return false;
    }
    RconServer endpoint;
    int serverCalls = 0;
    endpoint.SetServerCommandHandler([&](std::string_view) -> std::optional<std::string> {
        ++serverCalls;
        return "OK server-role";
    });
    bool routing = RconServerTestAccess::Execute(endpoint, "gcmm_status") == "OK server-role";
    endpoint.RegisterClient(&gc);
    for (const char *command : {"gcmm_status", "gcmm_claim", "gcmm_drop", "gcmm_reserve", "gcmm_commit", "gcmm_cancel"})
        routing &= RconServerTestAccess::Execute(endpoint, command) == gc.RunRconCommand(command);
    routing &= serverCalls == 1;
    endpoint.UnregisterClient(&gc);
    routing &= RconServerTestAccess::Execute(endpoint, "gcmm_status") == "OK server-role" && serverCalls == 2;
    auto status = [&] { return gc.RunRconCommand("gcmm_status"); };
    auto contains = [](const std::string &text, const char *value) { return text.find(value) != std::string::npos; };
    auto drain = [&] { std::vector<EventData> events; gc.GetHostEvents(events); return events; };
    auto start = [&] {
        CMsgGCCStrike15_v2_MatchmakingStart request;
        request.add_account_ids(AccountId);
        request.add_account_ids(99);
        request.set_game_type(462552584);
        request.set_client_version(13881);
        SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchmakingStart, request);
        return status(); // Runs behind the native message on the GC worker.
    };
    const std::string reserve = "gcmm_reserve search_id=1 reservationid=0x1122334455667788 "
        "match_id=0xa0b0c0d accounts=" + std::to_string(AccountId)
        + ",99 ip=203.0.113.121 port=27016 serverid=1001 map=de_dust2 game_type=4104";
    const std::string commit = "gcmm_commit search_id=1 reservationid=0x1122334455667788 match_id=0xa0b0c0d";
    bool valid = routing && contains(status(), "\"protocol\":\"gcmm/1\"")
        && contains(status(), "\"phase\":\"idle\"")
        && gc.RunRconCommand("gcmm_status extra=1").rfind("ERR invalid_argument", 0) == 0;
    if (!GetConfig().m_gcmmEnabled)
    {
        valid &= contains(start(), "\"search_id\":\"0\"") && contains(status(), "\"enabled\":false");
        for (const auto &command : {reserve, commit, std::string{"gcmm_cancel search_id=1"},
            std::string{"gcmm_claim search_id=1 nonce=1 lease=2"}, std::string{"gcmm_drop search_id=1 nonce=1 lease=2"}})
            valid &= gc.RunRconCommand(command).rfind("ERR disabled", 0) == 0;
        return valid && drain().empty();
    }
    valid &= contains(start(), "\"search_id\":\"1\"") && contains(status(), "\"phase\":\"searching\"")
        && contains(status(), "\"client_version\":13881");
    for (const auto &invalid : std::vector<std::string>{
        reserve + " stage=2", reserve + " port=27016", reserve + " unexpected=1",
        "gcmm_reserve search_id=1", "gcmm_cancel", "gcmm_cancel search_id=0",
        "gcmm_cancel search_id=18446744073709551616", "gcmm_cancel search_id=2",
        commit, "gcmm_commit search_id=1 reservationid=0 match_id=1"})
        valid &= gc.RunRconCommand(invalid).rfind("ERR", 0) == 0 && drain().empty();
    auto replace = [](std::string command, const std::string &from, const std::string &to) {
        command.replace(command.find(from), from.size(), to); return command;
    };
    for (const auto &invalid : std::vector<std::string>{
        replace(reserve, ",99", ""), replace(reserve, "accounts=" + std::to_string(AccountId), "accounts=98"),
        replace(reserve, ",99", ",99,99"), replace(reserve, "203.0.113.121", "224.1.1.1"),
        replace(reserve, "port=27016", "port=0"), replace(reserve, "game_type=4104", "game_type=0"),
        replace(reserve, "de_dust2", "de_dust2;quit"), reserve + " server_version=1",
        reserve + " server_address=203.0.113.121:27015"})
        valid &= gc.RunRconCommand(invalid).rfind("ERR", 0) == 0 && drain().empty();
    valid &= contains(gc.RunRconCommand(reserve), "\"phase\":\"reserved\"");
    const auto prepared = drain();
    valid &= prepared.size() == 3;
    CMsgGCCStrike15_v2_MatchmakingGC2ClientReserve offer;
    if (prepared.size() == 3)
    {
        CMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate joined, confirmed;
        valid &= (prepared[0].id & ~ProtobufMask) == k_EMsgGCCStrike15_v2_MatchmakingGC2ClientUpdate
            && ParseHostProtobuf(prepared[0], joined) && joined.matchmaking() == 1
            && ParseHostProtobuf(prepared[1], confirmed) && confirmed.matchmaking() == 4
            && (prepared[2].id & ~ProtobufMask) == k_EMsgGCCStrike15_v2_MatchmakingGC2ClientReserve
            && ParseHostProtobuf(prepared[2], offer) && offer.reservation().account_ids_size() == 2
            && offer.reservation().server_version() == 13881;
    }
    valid &= contains(gc.RunRconCommand(reserve), "\"phase\":\"reserved\"") && drain().empty();
    valid &= gc.RunRconCommand(replace(reserve, "0xa0b0c0d", "7")).rfind("ERR conflict", 0) == 0
        && gc.RunRconCommand(replace(commit, "0xa0b0c0d", "7")).rfind("ERR stale_reservation", 0) == 0
        && drain().empty();
    valid &= contains(gc.RunRconCommand(commit), "\"phase\":\"committed\"");
    auto committed = drain();
    CMsgGCCStrike15_v2_MatchmakingGC2ClientHello hello;
    valid &= committed.size() == 1 && ParseHostProtobuf(committed.front(), hello)
        && hello.has_ongoingmatch() && hello.ongoingmatch().SerializeAsString() == offer.SerializeAsString()
        && hello.has_ranking() && hello.has_player_level() && hello.account_id() == AccountId;
    const std::string fullHello = hello.SerializeAsString();
    valid &= contains(gc.RunRconCommand(commit), "\"phase\":\"committed\"") && drain().empty();
    CMsgGCCStrike15_v2_MatchmakingStop stop;
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchmakingStop, stop);
    valid &= contains(status(), "\"phase\":\"committed\"") && drain().empty();
    CMsgClientHello refresh;
    SendGCProtobuf(gc, k_EMsgGCClientHello, refresh);
    gc.RunRconCommand("ping");
    bool sawRefresh = false;
    for (const auto &event : drain())
        if ((event.id & ~ProtobufMask) == k_EMsgGCCStrike15_v2_MatchmakingGC2ClientHello)
            sawRefresh = ParseHostProtobuf(event, hello) && hello.SerializeAsString() == fullHello;
    valid &= sawRefresh;
    valid &= contains(gc.RunRconCommand("gcmm_cancel search_id=1"), "\"phase\":\"idle\"");
    auto cancelled = drain();
    valid &= cancelled.size() == 2 && ParseHostProtobuf(cancelled.back(), hello) && !hello.has_ongoingmatch();
    valid &= contains(gc.RunRconCommand("gcmm_cancel search_id=1"), "\"phase\":\"idle\"") && drain().empty();
    valid &= contains(start(), "\"search_id\":\"2\"")
        && gc.RunRconCommand(reserve).rfind("ERR stale_search", 0) == 0 && drain().empty();
    valid &= contains(gc.RunRconCommand(replace(reserve, "search_id=1", "search_id=2")), "\"phase\":\"reserved\"");
    drain();
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchmakingStop, stop);
    valid &= contains(status(), "\"phase\":\"idle\"")
        && gc.RunRconCommand(replace(commit, "search_id=1", "search_id=2")).rfind("ERR stale_reservation", 0) == 0;
    // Malformed, duplicate and foreign rosters cannot create a new search owner.
    CMsgGCCStrike15_v2_MatchmakingStart bad;
    bad.add_account_ids(99);
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchmakingStart, bad);
    bad.add_account_ids(AccountId); bad.add_account_ids(AccountId);
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchmakingStart, bad);
    valid &= contains(status(), "\"search_id\":\"2\"") && drain().empty();
    valid &= contains(start(), "\"search_id\":\"3\"");
    gc.RunRconCommand(replace(reserve, "search_id=1", "search_id=3"));
    drain();
    valid &= contains(gc.RunRconCommand(replace(commit, "search_id=1", "search_id=3")), "\"phase\":\"committed\"");
    drain();
    stop.set_abandon(1);
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchmakingStop, stop);
    valid &= contains(status(), "\"phase\":\"idle\"") && contains(status(), "\"reservation\":null");
    auto abandoned = drain();
    valid &= abandoned.size() == 1 && ParseHostProtobuf(abandoned.front(), hello) && !hello.has_ongoingmatch();
    SendGCProtobuf(gc, k_EMsgGCClientHello, refresh);
    gc.RunRconCommand("ping");
    bool sawAbandonedRefresh = false;
    for (const auto &event : drain())
        if ((event.id & ~ProtobufMask) == k_EMsgGCCStrike15_v2_MatchmakingGC2ClientHello)
            sawAbandonedRefresh = ParseHostProtobuf(event, hello) && !hello.has_ongoingmatch();
    valid &= sawAbandonedRefresh;
    CMsgGCCStrike15_v2_MatchmakingStart largest;
    largest.set_game_type(462552584); largest.set_client_version(13881);
    std::string roster = std::to_string(AccountId);
    largest.add_account_ids(AccountId);
    for (uint32_t index = 0; index < 63; ++index)
    {
        const uint32_t account = 4000000000u + index;
        largest.add_account_ids(account);
        roster += ',' + std::to_string(account);
    }
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchmakingStart, largest);
    valid &= contains(status(), "\"search_id\":\"4\"");
    std::string maximum = replace(reserve, "search_id=1", "search_id=4");
    maximum = replace(maximum, "accounts=" + std::to_string(AccountId) + ",99", "accounts=" + roster);
    maximum = replace(maximum, "de_dust2", std::string(128, 'x'));
    const std::string maximumReply = gc.RunRconCommand(maximum);
    valid &= contains(maximumReply, "\"phase\":\"reserved\"") && maximumReply.size() <= 4086
        && maximumReply.back() == '}';
    drain();
    return valid;
}

static void StartSoloSearch(ClientGC &gc)
{
    CMsgGCCStrike15_v2_MatchmakingStart request;
    request.add_account_ids(1);
    request.set_game_type(462552584);
    request.set_client_version(13881);
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchmakingStart, request);
}

static bool GCMMClientClaims()
{
    ClientGC gc{ 76561197960265729ull };
    auto run = [&](std::string command) { return gc.RunRconCommand(std::move(command)); };
    auto drain = [&] { std::vector<EventData> events; gc.GetHostEvents(events); return events; };
    auto phase = [](const std::string &reply, std::string_view expected) {
        return reply.starts_with("OK ") && reply.find("\"phase\":\"" + std::string{expected} + "\"") != std::string::npos;
    };
    auto owner = [&](int search) {
        const auto status = run("gcmm_status");
        const std::string key = "\"nonce\":\"";
        const auto pos = status.find(key);
        if (pos == std::string::npos) return std::string{};
        const auto begin = pos + key.size();
        return " search_id=" + std::to_string(search) + " nonce=" + status.substr(begin, status.find('"', begin) - begin);
    };
    const std::string ids = " reservationid=0x123 match_id=0x456";
    const std::string payload = ids + " accounts=1 ip=203.0.113.1 port=27015 serverid=1001 map=de_dust2 game_type=4104";
    StartSoloSearch(gc);
    const std::string first = owner(1);
    if (first.empty() || first.ends_with("nonce=0")) return false;
    for (const auto &suffix : {"", " lease=0", " lease=1 lease=2", " lease=1 ttl_ms=0", " lease=1 ttl_ms=110001"})
        if (!run("gcmm_claim" + first + suffix).starts_with("ERR")) return false;
    // Two simultaneous offers reach the worker. Only the winner can mutate;
    // neither a losing peer nor a legacy controller may clear this claim.
    auto a = std::async(std::launch::async, run, "gcmm_claim" + first + " lease=11");
    auto b = std::async(std::launch::async, run, "gcmm_claim" + first + " lease=22");
    const bool aWon = phase(a.get(), "claimed");
    if (aWon == phase(b.get(), "claimed")) return false;
    const auto winner = first + (aWon ? " lease=11" : " lease=22");
    const auto loser = first + (aWon ? " lease=22" : " lease=11");
    if (!phase(run("gcmm_claim" + winner), "claimed")
        || !run("gcmm_drop" + loser).starts_with("ERR stale_lease")
        || !run("gcmm_reserve" + loser + payload).starts_with("ERR stale_lease")
        || !run("gcmm_cancel search_id=1").starts_with("ERR stale_lease")
        || !run("gcmm_reserve search_id=1" + payload).starts_with("ERR stale_lease")
        || !phase(run("gcmm_drop" + winner), "searching") || !drain().empty()) return false;
    const auto next = owner(1) + " lease=33";
    if (!run("gcmm_claim" + winner).starts_with("ERR stale_lease")
        || !phase(run("gcmm_claim" + next + " ttl_ms=300"), "claimed")
        || !phase(run("gcmm_claim" + next), "claimed")) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds{400});
    if (!phase(run("gcmm_status"), "searching") || !run("gcmm_reserve" + next + payload).starts_with("ERR")
        || !drain().empty()) return false;
    const auto held = owner(1) + " lease=44";
    if (!phase(run("gcmm_claim" + held), "claimed")
        || !phase(run("gcmm_reserve" + held + payload), "reserved") || drain().size() != 3
        || !run("gcmm_drop" + held).starts_with("ERR")
        || !run("gcmm_commit" + next + ids).starts_with("ERR stale_lease")
        || !run("gcmm_commit search_id=1" + ids).starts_with("ERR stale_lease")
        || !run("gcmm_cancel" + next).starts_with("ERR stale_lease") || !drain().empty()
        || !phase(run("gcmm_commit" + held + ids), "committed") || drain().size() != 1
        || !phase(run("gcmm_commit" + held + ids), "committed") || !drain().empty()) return false;
    CMsgGCCStrike15_v2_MatchmakingStop stop;
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchmakingStop, stop);
    if (!phase(run("gcmm_status"), "committed") || !run("gcmm_cancel search_id=1").starts_with("ERR")
        || !phase(run("gcmm_cancel" + held), "idle") || drain().size() != 2) return false;
    StartSoloSearch(gc);
    const auto stopped = owner(2) + " lease=55";
    if (!phase(run("gcmm_claim" + stopped), "claimed")) return false;
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_MatchmakingStop, stop);
    if (!phase(run("gcmm_status"), "idle") || !run("gcmm_reserve" + stopped + payload).starts_with("ERR")) return false;
    StartSoloSearch(gc);
    const auto expired = owner(3) + " lease=66";
    if (!phase(run("gcmm_claim" + expired + " ttl_ms=500"), "claimed")
        || !phase(run("gcmm_reserve" + expired + payload), "reserved") || drain().size() != 3) return false;
    // No RCON traffic or game messages to wake the worker: the timer itself
    // must dismiss the native offer if its local controller disappears.
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds{3};
    size_t events = 0;
    while (events < 2 && std::chrono::steady_clock::now() < end)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds{20});
        events += drain().size();
    }
    return events == 2 && phase(run("gcmm_status"), "idle") && run("gcmm_commit" + expired + ids).starts_with("ERR");
}

#include "inventory_sync_tests.h"

bool OverwatchAssignmentIsSentOnHelloAndPoll();
bool NonPrimeStatusFreezesReportedElevatedState();

int main(int argc, char **argv)
{
    if (argc == 2)
    {
        const std::string_view mode{ argv[1] };
        // Optional Python integration fixture. A private working directory and
        // a temporary authenticated loopback endpoint, never a game install.
        if (mode == "--gcmm-loopback")
        {
            const auto &config = GetConfig();
            if (!config.m_gcmmEnabled || !config.m_rconEnabled || config.m_rconBindAddress != "127.0.0.1"
                || config.m_rconPassword.empty()) return 2;
            ClientGC gc{ 76561197960265729ull };
            StartSoloSearch(gc);
            RconServer server;
            server.RegisterClient(&gc);
            std::getchar(); // Parent closes stdin after verifying the handoff.
            server.UnregisterClient(&gc);
            server.Stop();
            std::vector<EventData> events;
            gc.GetHostEvents(events);
            CMsgGCCStrike15_v2_MatchmakingGC2ClientHello hello;
            return events.size() == 4
                && (events[2].id & ~ProtobufMask) == k_EMsgGCCStrike15_v2_MatchmakingGC2ClientReserve
                && ParseHostProtobuf(events[3], hello) && hello.has_ongoingmatch() ? 0 : 1;
        }
        if (mode == "--overwatch")
        {
            const bool valid = OverwatchAssignmentIsSentOnHelloAndPoll();
            std::printf("OverwatchAssignmentIsSentOnHelloAndPoll: %s\n", valid ? "PASS" : "FAIL");
            return valid ? 0 : 1;
        }
        if (mode == "--non-prime")
        {
            const bool valid = NonPrimeStatusFreezesReportedElevatedState();
            std::printf("NonPrimeStatusFreezesReportedElevatedState: %s\n", valid ? "PASS" : "FAIL");
            return valid ? 0 : 1;
        }
    }
    if (argc > 2 && std::string_view{ argv[1] } == "--gcmm")
    {
        const std::string_view mode{ argv[2] };
        if (mode != "enabled" && mode != "disabled")
        {
            std::printf("usage: gc_message_tests --gcmm enabled|disabled\n");
            return 2;
        }
        const bool valid = GCMMClientLifecycle(mode == "enabled");
        std::printf("GCMMClientLifecycle(%s): %s\n", argv[2], valid ? "PASS" : "FAIL");
        if (!valid || mode == "disabled") return valid ? 0 : 1;
        const bool claims = GCMMClientClaims();
        std::printf("GCMMClientClaims: %s\n", claims ? "PASS" : "FAIL");
        return claims ? 0 : 1;
    }
    if (argc > 1 && std::string_view{ argv[1] } == "--souvenir-output")
    {
        const bool valid = SouvenirOpeningPublishesOnlyValidObjects();
        std::printf("SouvenirOpeningPublishesOnlyValidObjects: %s\n", valid ? "PASS" : "FAIL");
        return valid ? 0 : 1;
    }
    struct TestCase
    {
        const char *name;
        bool (*run)();
    };

    const TestCase tests[]{
        { "SyncCodecRejectsMalformedFrames", SyncTests::CodecRejectsMalformedFrames },
        { "SyncConnectExtensionPreservesLegacyPrefix", SyncTests::ConnectExtensionPreservesLegacyPrefix },
        { "SyncInvalidSnapshotsDoNotStopHandshake", SyncTests::InvalidSnapshotsDoNotStopHandshake },
        { "SyncVersionedOrderingAndDeduplication", SyncTests::VersionedSyncPreservesOrderingAndDeduplicates },
        { "SyncMixedVersionsKeepLegacyWireFormat", SyncTests::MixedVersionsKeepLegacyWireFormat },
        { "SyncLegacyDeltasWaitForSnapshotCommit", SyncTests::LegacyDeltasWaitForSnapshotCommit },
        { "SyncMusicKitStateUsesCommitOrder", SyncTests::MusicKitStateUsesTheBoundSessionAndCommitOrder },
        { "SyncMusicKitStateIsRepublishedAfterTransportFailure", SyncTests::MusicKitStateIsRepublishedAfterTransportFailure },
        { "SyncSnapshotChecksEmptySectionTypes", SyncTests::SyncSnapshotChecksEmptySectionTypes },
        { "SyncSessionGenerationsRejectStaleWork", SyncTests::SessionGenerationsRejectStaleWork },
        { "SyncResyncBoundsPendingWork", SyncTests::ResyncRebuildsSnapshotAndBoundsPendingWork },
        { "SyncSnapshotsRejectSanitization", SyncTests::VersionedSnapshotsRejectSanitizationAndPartialBatches },
        { "SyncAuthAndStatusesStayBoundToPeer", SyncTests::AuthAndStatusesStayBoundToTheCurrentPeer },
        { "SyncLateFirstBatchSurvivesFailure", SyncTests::LateFirstBatchSurvivesTransportFailure },
        { "SyncFirstBatchCommitSurvivesFailure", SyncTests::FirstBatchCommitSurvivesTransportFailure },
        { "SyncFailedAckUsesScheduledRecovery", SyncTests::FailedAckUsesScheduledRecovery },
        { "SyncBusyAckKeepsBlockedTrafficRecoverable", SyncTests::BusyAckKeepsBlockedTrafficRecoverable },
        { "SyncTransportReconnectPreservesCache", SyncTests::TransportReconnectPreservesCacheBaseline },
        { "SyncServerReconnectPreservesClientBackoff", SyncTests::ServerReconnectPreservesClientBackoff },
        { "SyncClientOrdinaryRetries", SyncTests::ClientOrdinaryRetries },
        { "SyncClientRetriesSpreadAcrossSameServer", SyncTests::ClientRetriesSpreadAcrossSameServer },
        { "SyncTenClientsRecoverAndCommitOnce", SyncTests::TenClientsRecoverAndCommitOnce },
        { "SyncClientBoundsRepeatedSessionFailures", SyncTests::ClientBoundsRepeatedSessionFailures },
        { "SyncTransportRecoveryProbesAreBounded", SyncTests::TransportRecoveryProbesAreBounded },
        { "SyncMissedStatusDoesNotSurviveFailedProbe", SyncTests::MissedStatusDoesNotSurviveFailedProbe },
        { "SyncCacheResetRequiresFullBaseline", SyncTests::CacheResetRequiresNewFullBaseline },
        { "SyncNativeRefreshTargetsOnlyOwner", SyncTests::NativeRefreshTargetsOnlyItsOwner },
        { "ConnectExtensionNegotiatesTransports", SyncTests::ConnectExtensionNegotiatesTransports },
        { "UpgradeDialsOnlyAfterPeerOffer", SyncTests::UpgradeNegotiation::Run },
        { "UpgradeClientAnswersWithProbeOnly", SyncTests::UpgradeNegotiation::ClientAnswersWithProbeOnly },
        { "UpgradeClientAcceptsMessagesSession", SyncTests::UpgradeNegotiation::AcceptsMessagesSessionInUpgrade },
        { "UpgradeReoffersAfterSocketClose", SyncTests::UpgradeNegotiation::ReupgradesAfterSocketClose },
        { "UpgradeInterruptUsesMessagesImmediately", SyncTests::UpgradeNegotiation::InterruptSwitchesStatusToMessages },
        { "UpgradeFailedDialReleasesOfferSlot", SyncTests::UpgradeNegotiation::FailedUpgradeDialReleasesOfferSlot },
        { "UpgradeConcurrentHostWorkerConsistent", SyncTests::UpgradeNegotiation::ConcurrentHostAndWorkerStayConsistent },
        { "ControlFramesOutrankPayloads", SyncTests::UpgradeNegotiation::ControlFramesOutrankPayloads },
        { "RefusedSendRetained", SyncTests::UpgradeNegotiation::RefusedSendRetained },
        { "StaleDialClosureIgnored", SyncTests::UpgradeNegotiation::StaleDialClosureIgnored },
        { "CancelAuthBlocksSendsUntilApplied", SyncTests::UpgradeNegotiation::CancelAuthBlocksSendsUntilApplied },
        { "CancelGateSurvivesOlderBatch", SyncTests::UpgradeNegotiation::CancelGateSurvivesOlderBatch },
        { "CancelDuringHandshakeBlocksAfterPublish", SyncTests::UpgradeNegotiation::CancelDuringHandshakeBlocksAfterPublish },
        { "UnrelatedTicketCancelKeepsTraffic", SyncTests::UpgradeNegotiation::UnrelatedTicketCancelPreservesActiveTraffic },
        { "CancelledEventReleasesBacklogSlot", SyncTests::UpgradeNegotiation::CancelledEventReleasesBacklogSlot },
        { "SocketsModeNeverFallsBackToMessages", SyncTests::SocketsModeNeverFallsBackToMessages },
        { "SocketsRetainedCacheRetriesLostHandshake", SyncTests::SocketRecovery::Run },
        { "SocketsTraceDistinguishesJoinSlots", SyncTests::SocketRecovery::AdmissionTrace },
        { "SocketsFreshRedialRetiresOnlyProvisional", SyncTests::SocketRecovery::FreshRedialRetiresProvisional },
        { "SyncTraceDistinguishesPaintedLoadouts", SyncTests::SocketRecovery::PaintedSnapshot },
        { "SocketsRedialControlsOnlyAffectSelectedAttempt", SyncTests::SocketRecovery::RedialControls },
        { "SocketsDeltaFaultsPreserveCommitOrder", SyncTests::SocketRecovery::DeltaFaults },
        { "SocketsLostAckTiming", SyncTests::SocketRecovery::LostAckTiming },
        { "SocketsPollGroupBoundaries", SyncTests::SocketRecovery::PollGroupBoundaries },
        { "SocketsConcurrentJoins", SyncTests::SocketRecovery::ConcurrentJoins },
        { "SocketsPackQueuedDeltasWithinFifoBoundaries", SyncTests::SocketRecovery::PackQueuedDeltas },
        { "SocketsLateDeltaStatusDoesNotReleasePendingWork", SyncTests::SocketRecovery::LateDeltaStatus },
        { "WorkerRoutesSnapshotWithoutHostPump", SyncTests::WorkerRoutesSnapshotWithoutHostPump },
        { "MalformedMessageLengthsAreRejected", MalformedMessageLengthsAreRejected },
        { "ProtobufHeaderAcceptsOptionalRoutingFields", ProtobufHeaderAcceptsOptionalRoutingFields },
        { "ItemAcknowledgementPreservesAttributeBits", ItemAcknowledgementPreservesAttributeBits },
        { "InventoryInsertionsSurviveRehash", InventoryInsertionsSurviveRehash },
        { "JoinServerAddressHasNoTrailingWhitespace", JoinServerAddressHasNoTrailingWhitespace },
        { "SouvenirOpeningPublishesOnlyValidObjects", SouvenirOpeningPublishesOnlyValidObjects },
        { "ExtendedCraftResponseSerialization", ExtendedCraftResponseSerialization },
        { "TruncatedCraftRequestGetsInvalidResponse", TruncatedCraftRequestGetsInvalidResponse },
        { "BasicStructHeaderSerializationIsUnchanged", BasicStructHeaderSerializationIsUnchanged },
        { "NetworkingClientRefreshesInterfacesAndSkipsIdlePolling",
            NetworkingClientRefreshesInterfacesAndSkipsIdlePolling },
        { "NetworkingServerPreservesHostEventSteamId",
            NetworkingServerPreservesHostEventSteamId },
        { "NetworkingServerRefreshesTicketOnDuplicateConnect",
            NetworkingServerRefreshesTicketOnDuplicateConnect },
        { "NetworkingServerRetriesConnectUntilSocacheArrives",
            NetworkingServerRetriesConnectUntilSocacheArrives },
        { "NetworkingServerRetriesHandshakeOnSessionRequest",
            NetworkingServerRetriesHandshakeOnSessionRequest },
        { "NetworkingServerRetriesHandshakeAfterSessionFailure",
            NetworkingServerRetriesHandshakeAfterSessionFailure },
        { "NetworkingServerKeepsProbingAfterFastBurst",
            NetworkingServerKeepsProbingAfterFastBurst },
        { "NetworkingServerRetriesHandshakeOnSessionRequestAfterBurst",
            NetworkingServerRetriesHandshakeOnSessionRequestAfterBurst },
        { "NetworkingServerBatchesReceivesOnlyWhileConnected", NetworkingServerBatchesReceivesOnlyWhileConnected },
        { "NetworkingServerBoundsRepeatedSessionFailures", NetworkingServerBoundsRepeatedSessionFailures },
        { "RetryCreditsRequireStableSync", RetryCreditsRequireStableSync },
        { "RetryJitterAndIdleCap", RetryJitterAndIdleCap },
        { "HostPumpGuardIsInertWithoutProbe", HostPumpGuardIsInertWithoutProbe },
        { "TidalBudgetReservesAndLending", TidalBudgetReservesAndLending },
        { "OrdinaryQueueBoundsPendingWork", OrdinaryQueueBoundsPendingWork },
        { "SilentPeersLeaveRoomForNewLogins", SilentPeersLeaveRoomForNewLogins },
        { "NetworkingServerSpreadsSimultaneousFailures", NetworkingServerSpreadsSimultaneousFailures },
        { "NetworkingServerDefersOrdinaryThroughFailedProbes", NetworkingServerDefersOrdinaryThroughFailedProbes },
        { "NetworkingServerBoundsMixedLoginStorms", NetworkingServerBoundsMixedLoginStorms },
        { "ServerSteamTraceRecordsAndThrottlesSlowCalls", ServerSteamTraceRecordsAndThrottlesSlowCalls },
        { "NetworkingServerRetriesOrdinaryBeforeClosingSession",
            NetworkingServerRetriesOrdinaryBeforeClosingSession },
        { "NetworkingServerForgetsClientOnDisconnect",
            NetworkingServerForgetsClientOnDisconnect },
        { "PlayerProfileRequestsReturnMinimalProfiles",
            PlayerProfileRequestsReturnMinimalProfiles },
        { "InventoryPersistenceProtectsFiles", InventoryPersistenceProtectsFiles },
        { "InventoryPersistenceOrderIsCanonical", InventoryPersistenceOrderIsCanonical },
        { "StatsSubscriptionDuplicatesKeepNewest", StatsSubscriptionDuplicatesKeepNewest },
        { "LoadoutStateTransitionsPreserveClassesAndSwapSlots",
            LoadoutStateTransitionsPreserveClassesAndSwapSlots },
        { "GameServerInventoryUpdatesOnlyIncludeEquipment",
            GameServerInventoryUpdatesOnlyIncludeEquipment },
        { "SOCacheVersionNegotiationAndRefresh", SOCacheVersionNegotiationAndRefresh },
        { "CasketContentsAreLoadedOnDemand", CasketContentsAreLoadedOnDemand },
        { "BaseItemCustomizationsPreserveRemainingState",
            BaseItemCustomizationsPreserveRemainingState },
        { "MegaBundlesCreateAllEventPacks", MegaBundlesCreateAllEventPacks },
        { "StatTrakSwapToolTwoPackCreatesTwoTools", StatTrakSwapToolTwoPackCreatesTwoTools },
        { "UnusualStatTrakKnivesCanSwapCounters", UnusualStatTrakKnivesCanSwapCounters },
        { "StorePurchasesFinalizeTransactionally", StorePurchasesFinalizeTransactionally },
        { "LegacyStorePriceSheetMatchesClientSchema",
            LegacyStorePriceSheetMatchesClientSchema },
        { "StatsSubscriptionPurchasesRejectDuplicates",
            StatsSubscriptionPurchasesRejectDuplicates },
        { "ServiceMedalsFollowBuildYearAndPersistPrestige",
            ServiceMedalsFollowBuildYearAndPersistPrestige },
        { "ViewerPassActivationCreatesAndPersistsJournal",
            ViewerPassActivationCreatesAndPersistsJournal },
        { "ViewerPassTokenPacksUpdatePersistedJournal",
            ViewerPassTokenPacksUpdatePersistedJournal },
        { "TournamentJournalAcceptsCrossEventGraffiti",
            TournamentJournalAcceptsCrossEventGraffiti },
        { "SouvenirTokenInitializesMissingPurchasedCount",
            SouvenirTokenInitializesMissingPurchasedCount },
        { "SeasonPassActivationCreatesAndPersistsOperationState",
            SeasonPassActivationCreatesAndPersistsOperationState },
        { "SeasonalMissionCardSelectionValidatesAndPersists",
            SeasonalMissionCardSelectionValidatesAndPersists },
        { "EventFavoritesPersistAndPreserveRequestJobs",
            EventFavoritesPersistAndPreserveRequestJobs },
        { "OfflineGCRequestsReceiveMinimalResponses",
            OfflineGCRequestsReceiveMinimalResponses },
        { "MatchmakingProbeInjectsOnlyNamedFields",
            MatchmakingProbeInjectsOnlyNamedFields },
        { "MatchmakingOngoingProbePreservesHelloAndClears",
            MatchmakingOngoingProbePreservesHelloAndClears },
    };

    bool allPassed = true;
    for (const TestCase &test : tests)
    {
        const bool passed = test.run();
        std::printf("%s: %s\n", test.name, passed ? "PASS" : "FAIL");
        allPassed &= passed;
    }

    return allPassed ? 0 : 1;
}
