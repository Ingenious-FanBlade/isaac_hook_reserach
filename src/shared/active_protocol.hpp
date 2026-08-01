#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace isaac_probe {

constexpr std::uint16_t kActiveProtocolVersion = 1;
constexpr std::uint32_t kDefaultActivePingCount = 512;
constexpr std::uint32_t kMaxActivePingCount = 4096;
constexpr std::uint32_t kActivePacketSize = 60;
constexpr std::uint8_t kActiveMagic[4] = {'I', 'S', 'C', 'P'};

enum class ActivePacketKind : std::uint8_t {
    Hello = 1,
    HelloAck = 2,
    Ping = 3,
    Pong = 4,
    Fin = 5,
    FinAck = 6,
};

#pragma pack(push, 1)
struct ActivePacket {
    std::uint8_t magic[4];
    std::uint16_t protocol_version;
    std::uint8_t kind;
    std::uint8_t packet_size;
    std::uint8_t session_id[16];
    std::uint64_t sender_instance_id;
    std::uint64_t tx_sequence;
    std::uint64_t correlation;
    std::uint32_t target_ping_count;
    std::uint32_t sender_online_frame;
    std::uint32_t crc32;
};
#pragma pack(pop)

static_assert(sizeof(ActivePacket) == kActivePacketSize, "active packet ABI must be 60 bytes");
static_assert(offsetof(ActivePacket, crc32) == 56, "active packet CRC coverage changed");

inline std::uint32_t Crc32Bytes(const void* data, std::size_t size) {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    std::uint32_t crc = 0xFFFFFFFFu;
    for (std::size_t i = 0; i < size; ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
        }
    }
    return ~crc;
}

inline ActivePacket BuildActivePacket(ActivePacketKind kind, const std::uint8_t* session_id,
                                      std::uint64_t sender_instance_id,
                                      std::uint64_t tx_sequence, std::uint64_t correlation,
                                      std::uint32_t target_ping_count,
                                      std::uint32_t sender_online_frame) {
    ActivePacket packet{};
    std::memcpy(packet.magic, kActiveMagic, sizeof(packet.magic));
    packet.protocol_version = kActiveProtocolVersion;
    packet.kind = static_cast<std::uint8_t>(kind);
    packet.packet_size = static_cast<std::uint8_t>(sizeof(packet));
    std::memcpy(packet.session_id, session_id, sizeof(packet.session_id));
    packet.sender_instance_id = sender_instance_id;
    packet.tx_sequence = tx_sequence;
    packet.correlation = correlation;
    packet.target_ping_count = target_ping_count;
    packet.sender_online_frame = sender_online_frame;
    packet.crc32 = Crc32Bytes(&packet, offsetof(ActivePacket, crc32));
    return packet;
}

inline bool IsKnownActivePacketKind(std::uint8_t value) {
    return value >= static_cast<std::uint8_t>(ActivePacketKind::Hello) &&
           value <= static_cast<std::uint8_t>(ActivePacketKind::FinAck);
}

inline bool ValidateActivePacket(const ActivePacket& packet,
                                 const std::uint8_t* session_id,
                                 std::uint32_t target_ping_count) {
    return std::memcmp(packet.magic, kActiveMagic, sizeof(packet.magic)) == 0 &&
           packet.protocol_version == kActiveProtocolVersion &&
           packet.packet_size == sizeof(packet) && IsKnownActivePacketKind(packet.kind) &&
           std::memcmp(packet.session_id, session_id, sizeof(packet.session_id)) == 0 &&
           packet.target_ping_count == target_ping_count &&
           packet.crc32 == Crc32Bytes(&packet, offsetof(ActivePacket, crc32));
}

} // namespace isaac_probe
