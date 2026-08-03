#ifdef NDEBUG
#undef NDEBUG
#endif

#include "isaac_sync/handshake.hpp"
#include "isaac_sync/ipc.hpp"
#include "isaac_sync/protocol.hpp"

#include <cassert>
#include <cstring>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

using namespace isaac_sync::v1;

namespace {

struct MemoryTransport final : IHandshakeTransport {
    std::vector<PacketBuffer> packets;
    bool fail = false;

    bool Send(const PacketBuffer& packet) override {
        if (fail) return false;
        packets.push_back(packet);
        return true;
    }
};

Hash256 HashText(const char* text) {
    Hash256 hash{};
    assert(Sha256(text, std::strlen(text), hash));
    return hash;
}

void TestCrcAndSha() {
    static constexpr char crc_text[] = "123456789";
    assert(Crc32(crc_text, sizeof(crc_text) - 1) == 0xCBF43926u);

    const Hash256 hash = HashText("abc");
    static constexpr std::uint8_t expected[32] = {
        0xBA, 0x78, 0x16, 0xBF, 0x8F, 0x01, 0xCF, 0xEA,
        0x41, 0x41, 0x40, 0xDE, 0x5D, 0xAE, 0x22, 0x23,
        0xB0, 0x03, 0x61, 0xA3, 0x96, 0x17, 0x7A, 0x9C,
        0xB4, 0x10, 0xFF, 0x61, 0xF2, 0x00, 0x15, 0xAD,
    };
    assert(std::memcmp(hash.data(), expected, sizeof(expected)) == 0);
}

void TestManifestAndRoster() {
    const std::vector<ManifestEntry> first{
        {"com.example.zeta", 3, 0x1202},
        {"com.example.alpha", 1, 0x1201},
    };
    const std::vector<ManifestEntry> second{
        {"com.example.alpha", 1, 0x1201},
        {"com.example.zeta", 3, 0x1202},
    };
    Hash256 first_hash{};
    Hash256 second_hash{};
    std::string error;
    assert(ComputeManifestHash(first, first_hash, error));
    assert(ComputeManifestHash(second, second_hash, error));
    assert(first_hash == second_hash);
    static constexpr std::uint8_t expected_manifest_hash[32] = {
        0xFE, 0xD5, 0x9C, 0x65, 0x8F, 0x25, 0x43, 0x75,
        0xAA, 0x5C, 0x2D, 0xEA, 0xD7, 0xEF, 0xEC, 0xF8,
        0x5F, 0xF7, 0x2B, 0x92, 0xB7, 0x4F, 0x6C, 0x56,
        0x48, 0xBD, 0x0D, 0xB0, 0x6F, 0x2F, 0x5C, 0x84,
    };
    assert(std::memcmp(first_hash.data(), expected_manifest_hash,
                       sizeof(expected_manifest_hash)) == 0);

    auto duplicate = first;
    duplicate.push_back({"com.example.other", 1, 0x1201});
    assert(!ComputeManifestHash(duplicate, second_hash, error));
    assert(!error.empty());

    Hash256 roster_a{};
    Hash256 roster_b{};
    assert(ComputeRosterHash(10, 20, roster_a));
    assert(ComputeRosterHash(20, 10, roster_b));
    assert(roster_a == roster_b);
    static constexpr std::uint8_t expected_roster_hash[32] = {
        0x7C, 0x90, 0x7C, 0x5A, 0x7C, 0xA7, 0xE4, 0xB8,
        0x5B, 0x10, 0x50, 0xC1, 0x65, 0x77, 0x19, 0x54,
        0x21, 0xF8, 0x54, 0xE3, 0x55, 0x99, 0x0A, 0x47,
        0x0C, 0x92, 0xD1, 0xE3, 0x1A, 0xD8, 0x57, 0x71,
    };
    assert(std::memcmp(roster_a.data(), expected_roster_hash,
                       sizeof(expected_roster_hash)) == 0);
    assert(!ComputeRosterHash(10, 10, roster_b));
}

void TestPacketCodec() {
    SessionId session{};
    for (std::size_t i = 0; i < session.size(); ++i) session[i] = static_cast<std::uint8_t>(i + 1);
    CustomFrameOpV1 operation{0x1201, 0x3456, -1234567};
    PacketBuffer packet;
    assert(EncodePacket(MessageKind::FrameBatch, session, 0x1122334455667788ull,
                        0x0102030405060708ull, &operation, sizeof(operation), packet));
    assert(packet.size == sizeof(SidecarHeaderV1) + sizeof(operation));
    assert(packet.bytes[0] == 'I' && packet.bytes[1] == 'S' && packet.bytes[2] == 'C' &&
           packet.bytes[3] == 'S');
    assert(packet.bytes[4] == 1 && packet.bytes[5] == 0);
    assert(packet.bytes[24] == 0x88 && packet.bytes[31] == 0x11);
    assert(packet.bytes[32] == 0x08 && packet.bytes[39] == 0x01);
    std::uint32_t packet_crc = 0;
    std::memcpy(&packet_crc, packet.bytes.data() + offsetof(SidecarHeaderV1, crc32),
                sizeof(packet_crc));
    assert(packet_crc == 0x5A3BAD8Cu);

    PacketExpectations expected{&session, 0x1122334455667788ull,
                                0x0102030405060708ull, false};
    DecodedPacket decoded{};
    assert(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::None);
    assert(decoded.payload_size == sizeof(operation));
    CustomFrameOpV1 decoded_operation{};
    std::memcpy(&decoded_operation, decoded.payload, sizeof(decoded_operation));
    assert(decoded_operation.port == operation.port && decoded_operation.opcode == operation.opcode &&
           decoded_operation.payload == operation.payload);

    PacketBuffer damaged = packet;
    damaged.bytes[0] ^= 1;
    assert(DecodePacket(damaged.bytes.data(), damaged.size, expected, decoded) == PacketError::Magic);
    damaged = packet;
    damaged.bytes[4] = 2;
    assert(DecodePacket(damaged.bytes.data(), damaged.size, expected, decoded) == PacketError::Version);
    damaged = packet;
    damaged.bytes[6] = 0xFF;
    assert(DecodePacket(damaged.bytes.data(), damaged.size, expected, decoded) == PacketError::Kind);
    damaged = packet;
    damaged.bytes[42] = 1;
    assert(DecodePacket(damaged.bytes.data(), damaged.size, expected, decoded) == PacketError::Flags);
    damaged = packet;
    damaged.bytes[44] ^= 1;
    assert(DecodePacket(damaged.bytes.data(), damaged.size, expected, decoded) == PacketError::Crc);
    assert(DecodePacket(packet.bytes.data(), packet.size - 1, expected, decoded) ==
           PacketError::PayloadSize);

    SessionId wrong_session = session;
    wrong_session[0] ^= 1;
    expected.session = &wrong_session;
    assert(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::Session);
    expected.session = &session;
    expected.sender_steam_id++;
    assert(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::Sender);
    expected.sender_steam_id--;
    expected.next_sequence++;
    assert(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::Sequence);
}

HandshakeConfig MakeConfig(std::uint64_t local, std::uint64_t remote, std::uint32_t frame) {
    HandshakeConfig config{};
    config.local_steam_id = local;
    config.remote_steam_id = remote;
    config.local_online_frame = frame;
    config.build_hash = HashText("build");
    assert(ComputeRosterHash(local, remote, config.roster_hash));
    config.manifest_hash = HashText("manifest");
    return config;
}

void Deliver(MemoryTransport& source, std::size_t index, SessionHandshake& destination,
             std::uint32_t local_frame) {
    assert(index < source.packets.size());
    const auto& packet = source.packets[index];
    assert(destination.Receive(packet.bytes.data(), packet.size, local_frame));
}

void TestHandshake() {
    MemoryTransport from_a;
    MemoryTransport from_b;
    SessionHandshake a(from_a);
    SessionHandshake b(from_b);
    assert(a.State() == RuntimeState::Dormant && a.SentPackets() == 0);
    assert(b.State() == RuntimeState::Dormant && b.SentPackets() == 0);

    SessionId session{};
    for (std::size_t i = 0; i < session.size(); ++i) session[i] = static_cast<std::uint8_t>(0xA0 + i);
    SessionId unbound{};
    assert(b.Start(MakeConfig(20, 10, 120), unbound));
    assert(b.State() == RuntimeState::Discovering && from_b.packets.empty());
    assert(a.Start(MakeConfig(10, 20, 100), session));
    assert(a.IsCoordinator() && a.State() == RuntimeState::Hello && from_a.packets.size() == 1);

    Deliver(from_a, 0, b, 120);
    assert(b.State() == RuntimeState::Hello && from_b.packets.size() == 1);
    Deliver(from_b, 0, a, 100);
    assert(a.State() == RuntimeState::Warmup && a.ActivationFrame() == 180 &&
           from_a.packets.size() == 2);
    Deliver(from_a, 1, b, 120);
    assert(b.State() == RuntimeState::Warmup && b.ActivationFrame() == 180);
    assert(b.MarkActivationFrameReady(true, true));
    assert(b.Committed() && from_b.packets.size() == 2);
    assert(a.MarkActivationFrameReady(true, true));
    assert(!a.Committed());
    Deliver(from_b, 1, a, 130);
    assert(a.Committed());
    assert(a.SentPackets() == 2 && a.ReceivedPackets() == 2);
    assert(b.SentPackets() == 2 && b.ReceivedPackets() == 2);
}

void TestHandshakeFailures() {
    MemoryTransport from_a;
    MemoryTransport from_b;
    SessionHandshake a(from_a);
    SessionHandshake b(from_b);
    SessionId session{};
    session[0] = 1;
    SessionId unbound{};
    HandshakeConfig config_a = MakeConfig(10, 20, 100);
    HandshakeConfig config_b = MakeConfig(20, 10, 100);
    config_b.manifest_hash[0] ^= 1;
    assert(b.Start(config_b, unbound));
    assert(a.Start(config_a, session));
    const auto& hello = from_a.packets.front();
    assert(!b.Receive(hello.bytes.data(), hello.size, 100));
    assert(b.State() == RuntimeState::FailedPreActive &&
           b.Error() == ErrorCode::HandshakeMismatch);
    b.Reset();
    assert(b.State() == RuntimeState::Dormant && b.SentPackets() == 0);

    MemoryTransport failing_transport;
    failing_transport.fail = true;
    SessionHandshake failing(failing_transport);
    assert(!failing.Start(config_a, session));
    assert(failing.Error() == ErrorCode::TransportFailure);
}

} // namespace

int main() {
    TestCrcAndSha();
    TestManifestAndRoster();
    TestPacketCodec();
    TestHandshake();
    TestHandshakeFailures();
    std::cout << "Isaac Sync V1 native tests passed\n"
              << "  SidecarHeaderV1=" << sizeof(SidecarHeaderV1) << " bytes\n"
              << "  HelloPayloadV1=" << sizeof(HelloPayloadV1) << " bytes\n"
              << "  ActivatePayloadV1=" << sizeof(ActivatePayloadV1) << " bytes\n"
              << "  SharedControlBlockV1=" << sizeof(SharedControlBlockV1) << " bytes\n";
    return 0;
}
