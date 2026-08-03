#include "isaac_sync/steam_transport.hpp"

#include <array>

namespace isaac_sync::v2 {

bool SteamSidecarTransport::Send(const PacketBuffer& packet) {
    return remote_steam_id_ != 0 && packet.size >= sizeof(SidecarHeaderV1) &&
           packet.size <= kPacketBufferSize &&
           api_.Send(remote_steam_id_, packet.bytes.data(), packet.size,
                     kSteamReliableSendMode, kCustomChannel);
}

SteamDrainResult SteamSidecarTransport::Drain(ISteamPacketConsumer& consumer,
                                              std::uint32_t maximum_packets,
                                              std::uint32_t* drained_packets) {
    if (drained_packets) *drained_packets = 0;
    std::array<std::uint8_t, kPacketBufferSize> buffer{};
    for (std::uint32_t drained = 0; drained < maximum_packets; ++drained) {
        std::uint32_t available_size = 0;
        if (!api_.Available(&available_size, kCustomChannel)) return SteamDrainResult::None;
        if (available_size < sizeof(SidecarHeaderV1) || available_size > buffer.size()) {
            return SteamDrainResult::InvalidPacketSize;
        }
        std::uint32_t received_size = 0;
        std::uint64_t remote = 0;
        if (!api_.Read(buffer.data(), static_cast<std::uint32_t>(buffer.size()),
                       &received_size, &remote, kCustomChannel) ||
            received_size != available_size) {
            return SteamDrainResult::ReadFailure;
        }
        if (remote != remote_steam_id_) return SteamDrainResult::WrongPeer;
        if (!consumer.Consume(buffer.data(), received_size, remote)) {
            return SteamDrainResult::ConsumerRejected;
        }
        if (drained_packets) *drained_packets = drained + 1;
    }
    return SteamDrainResult::None;
}

} // namespace isaac_sync::v2
