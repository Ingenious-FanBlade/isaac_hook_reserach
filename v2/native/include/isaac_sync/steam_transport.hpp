#pragma once

#include "session.hpp"

#include <cstddef>
#include <cstdint>

namespace isaac_sync::v2 {

constexpr int kSteamReliableSendMode = 2;
constexpr std::uint32_t kSteamDrainLimit = 64;

class ISteamNetworking006Api {
public:
    virtual ~ISteamNetworking006Api() = default;
    virtual bool Send(std::uint64_t remote_steam_id, const void* data,
                      std::uint32_t size, int send_mode, int channel) = 0;
    virtual bool Available(std::uint32_t* size, int channel) = 0;
    virtual bool Read(void* buffer, std::uint32_t capacity, std::uint32_t* size,
                      std::uint64_t* remote_steam_id, int channel) = 0;
};

class ISteamPacketConsumer {
public:
    virtual ~ISteamPacketConsumer() = default;
    virtual bool Consume(const std::uint8_t* packet, std::uint32_t size,
                         std::uint64_t remote_steam_id) = 0;
};

enum class SteamDrainResult {
    None,
    InvalidPacketSize,
    ReadFailure,
    WrongPeer,
    ConsumerRejected,
};

class SteamSidecarTransport final : public ISessionTransport {
public:
    SteamSidecarTransport(ISteamNetworking006Api& api, std::uint64_t remote_steam_id)
        : api_(api), remote_steam_id_(remote_steam_id) {}

    bool Send(const PacketBuffer& packet) override;
    SteamDrainResult Drain(ISteamPacketConsumer& consumer,
                           std::uint32_t maximum_packets = kSteamDrainLimit,
                           std::uint32_t* drained_packets = nullptr);

private:
    ISteamNetworking006Api& api_;
    std::uint64_t remote_steam_id_ = 0;
};

} // namespace isaac_sync::v2
