#include "stdafx.h"
#include "gc_client.h"
#include "gc_message.h"

template<typename T>
static void SendGCProtobuf(ClientGC &gc, uint32_t type, const T &message)
{
    GCMessageWrite messageWrite{ type, message };
    gc.PostToGC(GCEvent::Message, messageWrite.TypeMasked(), messageWrite.Data(), messageWrite.Size());
}

static bool ReadAssignment(ClientGC &gc,
    CMsgGCCStrike15_v2_PlayerOverwatchCaseAssignment &assignment)
{
    // A command queued after the message is a barrier for the same GC worker.
    if (gc.RunRconCommand("ping") != "OK pong")
    {
        return false;
    }

    std::vector<EventData> events;
    gc.GetHostEvents(events);
    for (const EventData &event : events)
    {
        if (event.type != static_cast<int>(HostEvent::Message)
            || (event.id & ~ProtobufMask) != k_EMsgGCCStrike15_v2_PlayerOverwatchCaseAssignment)
        {
            continue;
        }

        GCMessageRead messageRead{ static_cast<uint32_t>(event.id), event.buffer.data(),
            static_cast<uint32_t>(event.buffer.size()) };
        return messageRead.IsValid() && messageRead.ReadProtobuf(assignment);
    }
    return false;
}

bool OverwatchAssignmentIsSentOnHelloAndPoll()
{
    constexpr uint64_t SteamId = 76561197960265729ull;

    if (!GetConfig().m_overwatchEnabled)
    {
        return false;
    }

    ClientGC gc{ SteamId };

    CMsgClientHello hello;
    SendGCProtobuf(gc, k_EMsgGCClientHello, hello);

    CMsgGCCStrike15_v2_PlayerOverwatchCaseAssignment assignment;
    bool valid = ReadAssignment(gc, assignment)
        && assignment.caseid() != 0
        && assignment.suspectid() != 0
        && assignment.fractionid() != 0
        && assignment.numrounds() != 0
        && assignment.fractionrounds() != 0
        && assignment.reason() == 1;

    CMsgGCCStrike15_v2_PlayerOverwatchCaseUpdate poll;
    poll.set_reason(0);
    SendGCProtobuf(gc, k_EMsgGCCStrike15_v2_PlayerOverwatchCaseUpdate, poll);

    assignment.Clear();
    valid &= ReadAssignment(gc, assignment)
        && assignment.caseid() != 0
        && assignment.reason() == 1;

    return valid;
}
