#pragma once

#include <steam/isteamnetworkingmessages.h>

constexpr int NetMessageSendFlags = k_nSteamNetworkingSend_Reliable;
constexpr int NetMessageChannel = 7;

// Let client sync traffic and scheduled server CONNECT retries restart a
// broken session. First CONNECTs and server statuses use plain Reliable.
constexpr int NetMessageHandshakeSendFlags =
    NetMessageSendFlags | k_nSteamNetworkingSend_AutoRestartBrokenSession;

// NOTE: these are used as gc message types!
// if they overlap with the game's gc messages, we're doomed
enum ENetworkMsg : uint32_t
{
    // sent by the server to client when they connect, data is the auth ticket
    k_EMsgNetworkConnect = (1u << 31) - 1,
    // sent by the client to server to keep round_mvp musickitmvps injectable
    k_EMsgNetworkMusicKitMVPState = (1u << 31) - 2,
    k_EMsgNetworkInventoryBatch = (1u << 31) - 3,
    k_EMsgNetworkInventoryStatus = (1u << 31) - 4,
    k_EMsgNetworkInventoryResync = (1u << 31) - 5,
    // client -> server: the peer can accept a Sockets inventory connection
    k_EMsgNetworkSocketsReady = (1u << 31) - 6,
};
