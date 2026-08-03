#ifdef NDEBUG
#undef NDEBUG
#endif

#include "isaac_sync/frame_store.hpp"
#include "isaac_sync/dispatcher.hpp"
#include "isaac_sync/hook_publication.hpp"
#include "isaac_sync/ipc.hpp"
#include "isaac_sync/protocol.hpp"
#include "isaac_sync/session.hpp"
#include "isaac_sync/steam_transport.hpp"

#include <cassert>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

using namespace isaac_sync::v2;

namespace {

struct MemoryTransport final : ISessionTransport {
    std::vector<PacketBuffer> packets;
    bool fail = false;

    bool Send(const PacketBuffer& packet) override {
        if (fail) return false;
        packets.push_back(packet);
        return true;
    }
};

struct MemoryCallbacks final : ISessionCallbacks {
    std::vector<DecodedFrameBatch> batches;
    ErrorCode failure = ErrorCode::None;

    ErrorCode OnFrameBatch(const DecodedFrameBatch& batch, std::uint32_t) override {
        batches.push_back(batch);
        return failure;
    }
};

struct MockHandlerInvoker final : IHandlerInvoker {
    struct Call { std::uint32_t slot; CustomFrameOpV1 operation; std::uint32_t frame; };
    std::vector<Call> calls;
    HandlerInvokeResult result = HandlerInvokeResult::Success;
    LocalFrameSealer* nested_send_sealer = nullptr;
    std::uint32_t nested_send_online_frame = 0;
    std::uint32_t nested_send_target = UINT32_MAX;
    CustomFrameOpV1 nested_send_operation{};

    HandlerInvokeResult Invoke(std::uint32_t slot, const CustomFrameOpV1& operation,
                               std::uint32_t frame) override {
        calls.push_back({slot, operation, frame});
        if (nested_send_sealer) {
            if (ComputeSendTarget(nested_send_online_frame, kLeadFrames,
                                  nested_send_sealer->NextUnsealedFrame(),
                                  nested_send_sealer->Exhausted(), nested_send_target) !=
                    FrameStoreResult::Inserted ||
                nested_send_sealer->Queue(nested_send_target, nested_send_operation,
                                          nested_send_online_frame) !=
                    FrameStoreResult::Inserted) {
                return HandlerInvokeResult::LuaFailure;
            }
        }
        return result;
    }
};

struct MockOriginalDispatch final : IOriginalDispatch {
    std::uint32_t calls = 0;
    std::uint32_t result = 77;
    std::uint32_t Call(void*, std::uint32_t) override { ++calls; return result; }
};

struct MockSteamApi final : ISteamNetworking006Api {
    struct QueuedPacket { PacketBuffer packet; std::uint64_t peer = 0; };
    std::vector<QueuedPacket> queue;
    std::size_t read_index = 0;
    std::uint64_t sent_peer = 0;
    std::uint32_t sent_size = 0;
    int sent_mode = 0;
    int sent_channel = 0;
    std::uint32_t send_calls = 0;
    std::uint32_t available_calls = 0;
    std::uint32_t read_calls = 0;
    std::uint32_t reported_size_override = UINT32_MAX;
    bool fail_read = false;

    bool Send(std::uint64_t remote, const void*, std::uint32_t size,
              int mode, int channel) override {
        ++send_calls;
        sent_peer = remote;
        sent_size = size;
        sent_mode = mode;
        sent_channel = channel;
        return true;
    }

    bool Available(std::uint32_t* size, int channel) override {
        assert(channel == kCustomChannel);
        ++available_calls;
        if (read_index >= queue.size()) return false;
        *size = reported_size_override == UINT32_MAX
            ? queue[read_index].packet.size : reported_size_override;
        return true;
    }

    bool Read(void* buffer, std::uint32_t capacity, std::uint32_t* size,
              std::uint64_t* remote, int channel) override {
        assert(channel == kCustomChannel);
        ++read_calls;
        if (fail_read || read_index >= queue.size()) return false;
        const auto& item = queue[read_index++];
        assert(capacity >= item.packet.size);
        std::memcpy(buffer, item.packet.bytes.data(), item.packet.size);
        *size = item.packet.size;
        *remote = item.peer;
        return true;
    }
};

struct CountingSteamConsumer final : ISteamPacketConsumer {
    std::uint32_t count = 0;
    bool reject = false;

    bool Consume(const std::uint8_t*, std::uint32_t, std::uint64_t) override {
        ++count;
        return !reject;
    }
};

Hash256 HashText(const char* text) {
    Hash256 hash{};
    assert(Sha256(text, std::strlen(text), hash));
    return hash;
}

int PublicationOriginal(int value) { return value + 7; }

int (*g_publication_original)(int) = nullptr;

int PublicationWrapper(int value) {
    assert(g_publication_original != nullptr);
    return g_publication_original(value);
}

void TestIatPublicationOrder() {
    void* volatile slot = reinterpret_cast<void*>(&PublicationOriginal);
    g_publication_original = nullptr;
    PublishOriginalBeforeIatReplacement(
        g_publication_original, reinterpret_cast<void*>(&PublicationOriginal), &slot,
        reinterpret_cast<void*>(&PublicationWrapper));
    assert(g_publication_original == &PublicationOriginal);
    const auto exposed = reinterpret_cast<int (*)(int)>(slot);
    assert(exposed == &PublicationWrapper);
    assert(exposed(5) == 12);
}

SessionConfig MakeConfig(std::uint64_t local, std::uint64_t remote, std::uint32_t frame) {
    SessionConfig config{};
    config.local_steam_id = local;
    config.remote_steam_id = remote;
    config.local_online_frame = frame;
    config.build_hash = HashText("build");
    config.manifest_hash = HashText("manifest");
    assert(ComputeRosterHash(local, remote, config.roster_hash));
    return config;
}

void Deliver(const MemoryTransport& source, std::size_t index,
             SessionProtocolEngine& destination, std::uint32_t frame,
             std::uint64_t now_ms) {
    assert(index < source.packets.size());
    const auto& packet = source.packets[index];
    assert(destination.Receive(packet.bytes.data(), packet.size, frame, now_ms));
}

void TestCrcShaManifestAndRoster() {
    static constexpr char crc_text[] = "123456789";
    assert(Crc32(crc_text, sizeof(crc_text) - 1) == 0xCBF43926u);
    const Hash256 hash = HashText("abc");
    static constexpr std::uint8_t expected_sha[32] = {
        0xBA, 0x78, 0x16, 0xBF, 0x8F, 0x01, 0xCF, 0xEA,
        0x41, 0x41, 0x40, 0xDE, 0x5D, 0xAE, 0x22, 0x23,
        0xB0, 0x03, 0x61, 0xA3, 0x96, 0x17, 0x7A, 0x9C,
        0xB4, 0x10, 0xFF, 0x61, 0xF2, 0x00, 0x15, 0xAD,
    };
    assert(std::memcmp(hash.data(), expected_sha, sizeof(expected_sha)) == 0);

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
}

void TestPacketAndBatchCodec() {
    SessionId session{};
    for (std::size_t index = 0; index < session.size(); ++index) {
        session[index] = static_cast<std::uint8_t>(index + 1);
    }
    CustomFrameOpV1 operation{0x1201, 0x3456, -1234567};
    PacketBuffer legacy{};
    assert(EncodePacket(MessageKind::FrameBatch, session, 0x1122334455667788ull,
                        0x0102030405060708ull, &operation, sizeof(operation), legacy));
    std::uint32_t crc = 0;
    std::memcpy(&crc, legacy.bytes.data() + offsetof(SidecarHeaderV1, crc32), sizeof(crc));
    assert(kProtocolVersion == 2);
    assert(crc == 0x1CE998E8u);
    PacketBuffer m3_golden = legacy;
    const std::uint16_t m3_version = 1;
    const std::uint32_t m3_crc = 0x5A3BAD8Cu;
    std::memcpy(m3_golden.bytes.data() + offsetof(SidecarHeaderV1, protocol_version),
                &m3_version, sizeof(m3_version));
    std::memcpy(m3_golden.bytes.data() + offsetof(SidecarHeaderV1, crc32),
                &m3_crc, sizeof(m3_crc));

    std::array<CustomFrameOpV1, kMaxBatchRecords> records{};
    PacketBuffer packet{};
    assert(EncodeFrameBatch(session, 10, 1, 500, records.data(), 16, packet));
    assert(packet.size == kMaximumWirePacketSize);
    PacketExpectations expected{&session, 10, 1, false};
    DecodedPacket decoded{};
    const PacketExpectations m3_expected{&session, 0x1122334455667788ull,
                                         0x0102030405060708ull, false};
    assert(DecodePacket(m3_golden.bytes.data(), m3_golden.size, m3_expected, decoded) ==
           PacketError::Version);
    assert(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::None);
    DecodedFrameBatch batch{};
    assert(DecodeFrameBatch(decoded, batch) == FrameBatchError::None);
    assert(batch.first_frame == 500 && batch.count == 16);
    for (std::uint16_t index = 0; index < batch.count; ++index) {
        assert(IsNoOp(batch.records[index]));
    }
    assert(!EncodeFrameBatch(session, 10, 1, 0, records.data(), 0, packet));
    assert(!EncodeFrameBatch(session, 10, 1, 0, records.data(), 17, packet));

    assert(EncodeFrameBatch(session, 10, 1, 77, records.data(), 1, packet));
    assert(packet.size == sizeof(SidecarHeaderV1) + sizeof(FrameBatchPrefixV1) +
                              sizeof(CustomFrameOpV1));
    expected = {&session, 10, 1, false};
    assert(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::None);
    assert(DecodeFrameBatch(decoded, batch) == FrameBatchError::None && batch.count == 1);

    FrameBatchPrefixV1 malformed_prefix{UINT32_MAX, 2, sizeof(CustomFrameOpV1)};
    std::array<std::uint8_t, sizeof(FrameBatchPrefixV1) + 2 * sizeof(CustomFrameOpV1)>
        malformed_payload{};
    std::memcpy(malformed_payload.data(), &malformed_prefix, sizeof(malformed_prefix));
    assert(EncodePacket(MessageKind::FrameBatch, session, 10, 1,
                        malformed_payload.data(), static_cast<std::uint16_t>(malformed_payload.size()),
                        packet));
    assert(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::None);
    assert(DecodeFrameBatch(decoded, batch) == FrameBatchError::Overflow);

    PacketBuffer damaged = legacy;
    damaged.bytes[0] ^= 1;
    expected.sender_steam_id = 0x1122334455667788ull;
    expected.next_sequence = 0x0102030405060708ull;
    assert(DecodePacket(damaged.bytes.data(), damaged.size, expected, decoded) == PacketError::Magic);
    damaged = legacy;
    damaged.bytes[44] ^= 1;
    assert(DecodePacket(damaged.bytes.data(), damaged.size, expected, decoded) == PacketError::Crc);

    expected = {&session, 0x1122334455667788ull, 0x0102030405060708ull, false};
    assert(DecodePacket(legacy.bytes.data(), sizeof(SidecarHeaderV1) - 1,
                        expected, decoded) == PacketError::Size);
    damaged = legacy;
    damaged.bytes[offsetof(SidecarHeaderV1, protocol_version)] ^= 1;
    assert(DecodePacket(damaged.bytes.data(), damaged.size, expected, decoded) == PacketError::Version);
    damaged = legacy;
    damaged.bytes[offsetof(SidecarHeaderV1, kind)] = 0xFF;
    assert(DecodePacket(damaged.bytes.data(), damaged.size, expected, decoded) == PacketError::Kind);
    damaged = legacy;
    damaged.bytes[offsetof(SidecarHeaderV1, flags)] = 1;
    assert(DecodePacket(damaged.bytes.data(), damaged.size, expected, decoded) == PacketError::Flags);
    damaged = legacy;
    damaged.bytes[offsetof(SidecarHeaderV1, payload_size)] ^= 1;
    assert(DecodePacket(damaged.bytes.data(), damaged.size, expected, decoded) == PacketError::PayloadSize);
    SessionId other_session = session;
    other_session[0] ^= 1;
    expected.session = &other_session;
    assert(DecodePacket(legacy.bytes.data(), legacy.size, expected, decoded) == PacketError::Session);
    expected.session = &session;
    expected.sender_steam_id = 99;
    assert(DecodePacket(legacy.bytes.data(), legacy.size, expected, decoded) == PacketError::Sender);
    expected.sender_steam_id = 0x1122334455667788ull;
    expected.next_sequence++;
    assert(DecodePacket(legacy.bytes.data(), legacy.size, expected, decoded) == PacketError::Sequence);
}

void TestFrameStoreAndSealer() {
    FrameStore remote;
    remote.Reset(100, FrameSlotState::ReceivedRemote);
    const CustomFrameOpV1 no_op{};
    std::uint32_t send_target = 0;
    assert(ComputeSendTarget(100, kLeadFrames, 105, false, send_target) ==
           FrameStoreResult::Inserted && send_target == 112);
    assert(ComputeSendTarget(100, kLeadFrames, 120, false, send_target) ==
           FrameStoreResult::Inserted && send_target == 120);
    assert(ComputeSendTarget(UINT32_MAX - kLeadFrames + 1u, kLeadFrames, 0, false,
                             send_target) == FrameStoreResult::Overflow);
    assert(remote.Insert(100, no_op, 100) == FrameStoreResult::Inserted);
    assert(remote.Insert(100, no_op, 100) == FrameStoreResult::Duplicate);
    assert(remote.Contains(100) && remote.Through() == 100);
    assert(remote.Insert(101, CustomFrameOpV1{1, 0, 0}, 100) ==
           FrameStoreResult::Inserted);
    assert(remote.Insert(102, CustomFrameOpV1{0, 1, 0}, 100) ==
           FrameStoreResult::InvalidOperation);
    assert(remote.Insert(1200, no_op, 100) == FrameStoreResult::Window);
    assert(remote.Insert(67, no_op, 100) == FrameStoreResult::Window);
    assert(remote.Insert(1124, no_op, 100) == FrameStoreResult::Inserted);
    assert(remote.Insert(1125, no_op, 100) == FrameStoreResult::Window);
    assert(remote.Consume(100) == FrameStoreResult::Inserted);
    assert(!remote.Contains(100));
    assert(remote.Insert(100, no_op, 100) == FrameStoreResult::StateViolation);

    FrameStore collision;
    collision.Reset(0, FrameSlotState::ReceivedRemote);
    assert(collision.Insert(0, no_op, 0) == FrameStoreResult::Inserted);
    assert(collision.Insert(2048, no_op, 1024) == FrameStoreResult::Capacity);
    assert(collision.Consume(0) == FrameStoreResult::Inserted);
    assert(collision.Insert(2048, no_op, 1024) == FrameStoreResult::Inserted);

    // WARMUP seals records before activation, but those records are never
    // consumed by the ACTIVE gate.  They must be retired or the 2048-entry
    // ring collides with its warmup prefix after one full revolution.
    constexpr std::uint32_t warmup_first = 303;
    constexpr std::uint32_t activation = 363;
    constexpr std::uint32_t active_frames = 3000;
    FrameStore long_remote;
    long_remote.Reset(warmup_first, FrameSlotState::ReceivedRemote);
    for (std::uint32_t frame = warmup_first; frame <= activation + kLeadFrames; ++frame) {
        assert(long_remote.Insert(frame, no_op, warmup_first) == FrameStoreResult::Inserted);
    }
    assert(long_remote.RetireBefore(activation) == activation - warmup_first);
    assert(long_remote.RetireBefore(activation) == 0);
    assert(long_remote.Contains(activation));
    for (std::uint32_t frame = activation; frame < activation + active_frames; ++frame) {
        const std::uint32_t target = frame + kLeadFrames;
        if (target > activation + kLeadFrames) {
            assert(long_remote.Insert(target, no_op, frame) == FrameStoreResult::Inserted);
        }
        assert(long_remote.Contains(frame));
        assert(long_remote.Consume(frame) == FrameStoreResult::Inserted);
    }

    LocalFrameSealer sealer;
    sealer.Reset(100);
    const CustomFrameOpV1 queued{0x1201, 7, -9};
    assert(sealer.Queue(116, queued, 100) == FrameStoreResult::Inserted);
    assert(sealer.Queue(116, queued, 100) == FrameStoreResult::FrameOccupied);
    assert(sealer.PendingCount() == 1 && !sealer.Contains(116));
    SealedFrameBatch first{};
    SealedFrameBatch second{};
    SealedFrameBatch retry{};
    assert(sealer.PrepareBatch(116, first) == FrameStoreResult::Inserted);
    assert(first.first_frame == 100 && first.count == 16);
    assert(sealer.PrepareBatch(116, retry) == FrameStoreResult::Inserted);
    assert(std::memcmp(&first, &retry, sizeof(first)) == 0);
    assert(sealer.NextUnsealedFrame() == 100);
    assert(sealer.CommitBatch(first) == FrameStoreResult::Inserted);
    assert(sealer.PrepareBatch(116, second) == FrameStoreResult::Inserted);
    assert(second.first_frame == 116 && second.count == 1);
    assert(std::memcmp(&second.records[0], &queued, sizeof(queued)) == 0);
    assert(sealer.CommitBatch(second) == FrameStoreResult::Inserted);
    assert(sealer.PendingCount() == 0 && sealer.Contains(116));
    SealedFrameBatch none{};
    assert(sealer.PrepareBatch(116, none) == FrameStoreResult::Missing);
    assert(sealer.SealedThrough() == 116);
    assert(sealer.Consume(100) == FrameStoreResult::Inserted);
    assert(sealer.ConsumedThrough() == 100);

    LocalFrameSealer long_sealer;
    long_sealer.Reset(warmup_first);
    for (;;) {
        SealedFrameBatch batch{};
        const auto result = long_sealer.PrepareBatch(activation + kLeadFrames, batch);
        if (result == FrameStoreResult::Missing) break;
        assert(result == FrameStoreResult::Inserted);
        assert(long_sealer.CommitBatch(batch) == FrameStoreResult::Inserted);
    }
    assert(long_sealer.RetireBefore(activation) == activation - warmup_first);
    assert(long_sealer.Contains(activation));
    for (std::uint32_t frame = activation; frame < activation + active_frames; ++frame) {
        SealedFrameBatch batch{};
        const auto result = long_sealer.PrepareBatch(frame + kLeadFrames, batch);
        if (result != FrameStoreResult::Missing) {
            assert(result == FrameStoreResult::Inserted);
            assert(long_sealer.CommitBatch(batch) == FrameStoreResult::Inserted);
        }
        assert(long_sealer.Contains(frame));
        assert(long_sealer.Consume(frame) == FrameStoreResult::Inserted);
    }

    sealer.Reset(UINT32_MAX - 1u);
    assert(sealer.PrepareBatch(UINT32_MAX, first) == FrameStoreResult::Inserted);
    assert(first.count == 2);
    assert(sealer.CommitBatch(first) == FrameStoreResult::Inserted);
    assert(sealer.Exhausted());

    ReadyStallTracker stall;
    assert(stall.Observe(true, 0) == ReadyStallResult::Ready);
    assert(stall.Observe(false, 100) == ReadyStallResult::Started);
    assert(stall.Retries() == 1 && stall.CurrentDuration(349) == 249);
    assert(stall.Observe(false, 349) == ReadyStallResult::Waiting);
    assert(stall.Observe(true, 350) == ReadyStallResult::Recovered);
    assert(stall.LastDuration() == 250 && !stall.Active());
    assert(stall.Observe(false, 1000) == ReadyStallResult::Started);
    assert(stall.Observe(false, 5999) == ReadyStallResult::Waiting);
    assert(stall.Observe(false, 6000) == ReadyStallResult::TimedOut);
}

void TestDeterministicDispatcher() {
    MockHandlerInvoker invoker;
    MockOriginalDispatch original;
    std::array<CustomFrameOpV1, 2> operations{{
        {0x1201, 1, 10}, {0x1202, 2, -20},
    }};
    DispatchExecutionResult result = ExecuteDeterministicDispatch(
        500, operations, invoker, original, nullptr, 0);
    assert(result.error == ErrorCode::None && result.original_result == 77);
    assert(result.successful_invocations == 2 && original.calls == 1);
    assert(invoker.calls.size() == 2 && invoker.calls[0].slot == 0 &&
           invoker.calls[1].slot == 1 && invoker.calls[0].frame == 500 &&
           invoker.calls[0].operation.port == 0x1201 &&
           invoker.calls[0].operation.opcode == 1 &&
           invoker.calls[0].operation.payload == 10);

    invoker.calls.clear();
    original.calls = 0;
    operations[0] = {};
    invoker.result = HandlerInvokeResult::InvalidRef;
    result = ExecuteDeterministicDispatch(501, operations, invoker, original, nullptr, 0);
    assert(result.error == ErrorCode::DispatchRefInvalid && original.calls == 1);
    assert(invoker.calls.size() == 1 && invoker.calls[0].slot == 1);

    invoker.calls.clear();
    original.calls = 0;
    invoker.result = HandlerInvokeResult::Success;
    operations[1] = {0, 1, 0};
    result = ExecuteDeterministicDispatch(502, operations, invoker, original, nullptr, 0);
    assert(result.error == ErrorCode::FrameUnknownPort && invoker.calls.empty() &&
           original.calls == 1);

    operations = {};
    original.calls = 0;
    result = ExecuteDeterministicDispatch(503, operations, invoker, original, nullptr, 0);
    assert(result.error == ErrorCode::None && result.successful_invocations == 0 &&
           invoker.calls.empty() && original.calls == 1);

    operations[0] = {0x1201, 7, 9};
    for (HandlerInvokeResult failure : {HandlerInvokeResult::StackFailure,
                                        HandlerInvokeResult::PcallFailure,
                                        HandlerInvokeResult::YieldFailure,
                                        HandlerInvokeResult::LuaFailure}) {
        invoker.calls.clear();
        original.calls = 0;
        invoker.result = failure;
        result = ExecuteDeterministicDispatch(504, operations, invoker, original, nullptr, 0);
        assert(result.error == ErrorCode::DispatchLuaFailure &&
               invoker.calls.size() == 1 && original.calls == 1);
    }

    LocalFrameSealer nested_send;
    nested_send.Reset(500);
    assert(nested_send.Initialized());
    invoker.calls.clear();
    original.calls = 0;
    invoker.result = HandlerInvokeResult::Success;
    invoker.nested_send_sealer = &nested_send;
    invoker.nested_send_online_frame = 500;
    invoker.nested_send_operation = {0x1201, 1, 123};
    result = ExecuteDeterministicDispatch(500, operations, invoker, original, nullptr, 0);
    assert(result.error == ErrorCode::None && original.calls == 1 &&
           invoker.nested_send_target == 512 && nested_send.PendingCount() == 1);
}

void TestSteamTransportContract() {
    constexpr std::uint64_t local = 10;
    constexpr std::uint64_t remote = 20;
    SessionId session{};
    session[0] = 1;
    PacketBuffer packet{};
    assert(EncodePacket(MessageKind::Abort, session, local, 1, nullptr, 0, packet));

    MockSteamApi api;
    SteamSidecarTransport transport(api, remote);
    assert(api.send_calls == 0 && api.available_calls == 0 && api.read_calls == 0);
    assert(transport.Send(packet));
    assert(api.send_calls == 1 && api.sent_peer == remote && api.sent_size == packet.size);
    assert(api.sent_mode == kSteamReliableSendMode && api.sent_channel == kCustomChannel);

    for (std::uint32_t index = 0; index < kSteamDrainLimit + 1; ++index)
        api.queue.push_back({packet, remote});
    CountingSteamConsumer consumer;
    std::uint32_t drained = 0;
    assert(transport.Drain(consumer, kSteamDrainLimit, &drained) == SteamDrainResult::None);
    assert(drained == kSteamDrainLimit && consumer.count == kSteamDrainLimit);
    assert(api.available_calls == kSteamDrainLimit && api.read_calls == kSteamDrainLimit);
    assert(transport.Drain(consumer, kSteamDrainLimit, &drained) == SteamDrainResult::None);
    assert(drained == 1 && consumer.count == kSteamDrainLimit + 1);

    MockSteamApi wrong_peer_api;
    wrong_peer_api.queue.push_back({packet, 99});
    SteamSidecarTransport wrong_peer_transport(wrong_peer_api, remote);
    assert(wrong_peer_transport.Drain(consumer) == SteamDrainResult::WrongPeer);

    MockSteamApi size_api;
    size_api.queue.push_back({packet, remote});
    size_api.reported_size_override = 1;
    SteamSidecarTransport size_transport(size_api, remote);
    assert(size_transport.Drain(consumer) == SteamDrainResult::InvalidPacketSize);
    assert(size_api.read_calls == 0);

    MockSteamApi read_api;
    read_api.queue.push_back({packet, remote});
    read_api.fail_read = true;
    SteamSidecarTransport read_transport(read_api, remote);
    assert(read_transport.Drain(consumer) == SteamDrainResult::ReadFailure);

    MockSteamApi rejected_api;
    rejected_api.queue.push_back({packet, remote});
    SteamSidecarTransport rejected_transport(rejected_api, remote);
    CountingSteamConsumer rejecting_consumer;
    rejecting_consumer.reject = true;
    assert(rejected_transport.Drain(rejecting_consumer) == SteamDrainResult::ConsumerRejected);
}

void TestSessionAckEchoAndFrames() {
    MemoryTransport from_a;
    MemoryTransport from_b;
    MemoryCallbacks callbacks_a;
    MemoryCallbacks callbacks_b;
    SessionProtocolEngine a(from_a, callbacks_a);
    SessionProtocolEngine b(from_b, callbacks_b);
    SessionId session{};
    for (std::size_t i = 0; i < session.size(); ++i) session[i] = static_cast<std::uint8_t>(0xA0 + i);
    SessionId unbound{};
    assert(b.Start(MakeConfig(20, 10, 120), unbound, 0));
    assert(a.Start(MakeConfig(10, 20, 100), session, 0));
    assert(a.State() == RuntimeState::Hello && from_a.packets.size() == 1);
    Deliver(from_a, 0, b, 120, 10);
    Deliver(from_b, 0, a, 100, 20);
    assert(a.State() == RuntimeState::Warmup && a.ActivationFrame() == 180);
    Deliver(from_a, 1, b, 120, 30);
    assert(b.State() == RuntimeState::Warmup && b.ActivationFrame() == 180);
    assert(!a.BarrierRequired(179) && a.BarrierRequired(180));
    assert(!b.BarrierRequired(179) && b.BarrierRequired(180));

    assert(b.SetActivationRecordsReady(true, true));
    assert(!b.Committed() && from_b.packets.size() == 2);
    Deliver(from_b, 1, a, 130, 40);
    assert(!a.Committed() && from_a.packets.size() == 2);
    assert(a.SetActivationRecordsReady(true, true));
    assert(a.Committed() && from_a.packets.size() == 3);
    assert(!b.Committed());
    Deliver(from_a, 2, b, 130, 50);
    assert(b.Committed());
    assert(a.BarrierRequired(180) == false && b.BarrierRequired(180) == false);
    assert(a.ActivateIfReady(180) && b.ActivateIfReady(180));

    std::array<CustomFrameOpV1, 2> records{{{}, {0x1201, 0xFFFF, INT32_MIN}}};
    assert(a.SendFrameBatch(180, records.data(), 2));
    Deliver(from_a, 3, b, 180, 60);
    assert(callbacks_b.batches.size() == 1);
    assert(callbacks_b.batches[0].first_frame == 180 && callbacks_b.batches[0].count == 2);
    assert(std::memcmp(&callbacks_b.batches[0].records[1], &records[1],
                       sizeof(records[1])) == 0);
    assert(a.NextSendSequence() == 5 && b.NextReceiveSequence() == 5);
    const std::size_t before_fatal = from_a.packets.size();
    assert(!a.FailExternal(ErrorCode::FrameReadyTimeout, "five second stall"));
    assert(a.State() == RuntimeState::FailedFatal);
    assert(from_a.packets.size() == before_fatal + 1);
    assert(!a.FailExternal(ErrorCode::FrameReadyTimeout, "still failed"));
    assert(from_a.packets.size() == before_fatal + 1);
}

void TestSessionFailuresAndBarrier() {
    MemoryTransport from_a;
    MemoryTransport from_b;
    MemoryCallbacks callbacks_a;
    MemoryCallbacks callbacks_b;
    SessionProtocolEngine a(from_a, callbacks_a);
    SessionProtocolEngine b(from_b, callbacks_b);
    SessionId session{};
    session[0] = 1;
    SessionId unbound{};
    auto config_a = MakeConfig(10, 20, 100);
    auto config_b = MakeConfig(20, 10, 100);
    config_b.manifest_hash[0] ^= 1;
    assert(b.Start(config_b, unbound, 0));
    assert(a.Start(config_a, session, 0));
    assert(!b.Receive(from_a.packets[0].bytes.data(), from_a.packets[0].size, 100, 1));
    assert(b.State() == RuntimeState::FailedPreActive &&
           b.Error() == ErrorCode::HandshakeMismatch);

    MemoryTransport zero_transport;
    MemoryCallbacks zero_callbacks;
    SessionProtocolEngine zero_responder(zero_transport, zero_callbacks);
    assert(zero_responder.Start(MakeConfig(20, 10, 100), unbound, 0));
    const auto zero_config = MakeConfig(10, 20, 100);
    HelloPayloadV1 zero_hello{};
    std::memcpy(zero_hello.build_hash, zero_config.build_hash.data(), 32);
    std::memcpy(zero_hello.roster_hash, zero_config.roster_hash.data(), 32);
    std::memcpy(zero_hello.manifest_hash, zero_config.manifest_hash.data(), 32);
    zero_hello.online_frame = 100;
    zero_hello.lead_frames = kLeadFrames;
    zero_hello.max_batch_records = kMaxBatchRecords;
    PacketBuffer zero_packet{};
    assert(EncodePacket(MessageKind::Hello, unbound, 10, 1,
                        &zero_hello, sizeof(zero_hello), zero_packet));
    assert(!zero_responder.Receive(zero_packet.bytes.data(), zero_packet.size, 100, 1));
    assert(zero_responder.Error() == ErrorCode::PacketSession);

    MemoryTransport timeout_transport;
    MemoryCallbacks timeout_callbacks;
    SessionProtocolEngine timeout(timeout_transport, timeout_callbacks);
    assert(timeout.Start(config_a, session, 0));
    assert(!timeout.Tick(100, kHandshakeTimeoutMs));
    assert(timeout.Error() == ErrorCode::HandshakeTimeout && timeout_transport.packets.size() == 2);
    const std::size_t abort_count = timeout_transport.packets.size();
    assert(timeout.FailExternal(ErrorCode::HandshakeState, "already failed") == false);
    assert(timeout_transport.packets.size() == abort_count);

    MemoryTransport failing_transport;
    MemoryCallbacks failing_callbacks;
    failing_transport.fail = true;
    SessionProtocolEngine failing(failing_transport, failing_callbacks);
    assert(!failing.Start(config_a, session, 0));
    assert(failing.Error() == ErrorCode::TransportFailure);

    MemoryTransport active_transport;
    MemoryCallbacks active_callbacks;
    SessionProtocolEngine active(active_transport, active_callbacks);
    assert(active.Start(config_a, session, 0));
    assert(active.FailExternal(ErrorCode::SteamFunctionsChanged, "owner changed") == false);
    assert(active.State() == RuntimeState::FailedPreActive);
    assert(active_transport.packets.size() == 2);
}

void TestSessionGracefulGoodbye() {
    MemoryTransport from_a;
    MemoryTransport from_b;
    MemoryCallbacks callbacks_a;
    MemoryCallbacks callbacks_b;
    SessionProtocolEngine a(from_a, callbacks_a);
    SessionProtocolEngine b(from_b, callbacks_b);
    SessionId session{};
    session[0] = 0x5A;
    SessionId unbound{};
    assert(b.Start(MakeConfig(20, 10, 120), unbound, 0));
    assert(a.Start(MakeConfig(10, 20, 100), session, 0));
    Deliver(from_a, 0, b, 120, 10);
    Deliver(from_b, 0, a, 100, 20);
    Deliver(from_a, 1, b, 120, 30);
    assert(b.SetActivationRecordsReady(true, true));
    Deliver(from_b, 1, a, 130, 40);
    assert(a.SetActivationRecordsReady(true, true));
    Deliver(from_a, 2, b, 130, 50);
    assert(a.ActivateIfReady(180) && b.ActivateIfReady(180));

    const std::size_t before_goodbye = from_b.packets.size();
    assert(b.EndGracefully());
    assert(b.State() == RuntimeState::Stopping);
    assert(b.Error() == ErrorCode::None);
    assert(from_b.packets.size() == before_goodbye + 1);
    assert(from_b.packets.back().bytes[offsetof(SidecarHeaderV1, kind)] ==
           static_cast<std::uint8_t>(MessageKind::Goodbye));
    Deliver(from_b, before_goodbye, a, 180, 60);
    assert(a.State() == RuntimeState::Stopping);
    assert(a.Error() == ErrorCode::None);

    const std::size_t no_echo = from_a.packets.size();
    assert(a.EndGracefully());
    assert(from_a.packets.size() == no_echo);

    // The same Lua manifest may arm more than one independent Steam session.
    // Reusing the protocol objects must reset both sequence spaces and bind a
    // fresh session ID rather than carrying state across lobbies.
    SessionId second_session{};
    second_session[0] = 0x6B;
    const std::size_t second_a = from_a.packets.size();
    const std::size_t second_b = from_b.packets.size();
    assert(b.Start(MakeConfig(20, 10, 240), unbound, 100));
    assert(a.Start(MakeConfig(10, 20, 220), second_session, 100));
    assert(a.NextSendSequence() == 2 && b.NextReceiveSequence() == 1);
    Deliver(from_a, second_a, b, 240, 110);
    Deliver(from_b, second_b, a, 220, 120);
    assert(a.ActivationFrame() == 300);
    Deliver(from_a, second_a + 1, b, 240, 130);
    assert(b.ActivationFrame() == 300);
    assert(b.SetActivationRecordsReady(true, true));
    Deliver(from_b, second_b + 1, a, 250, 140);
    assert(a.SetActivationRecordsReady(true, true));
    Deliver(from_a, second_a + 2, b, 250, 150);
    assert(a.ActivateIfReady(300) && b.ActivateIfReady(300));
    assert(a.Session() == second_session && b.Session() == second_session);

    RetiredSessionPacketFilter retired;
    retired.Retire(session, 20, 5);
    std::array<CustomFrameOpV1, 1> stale_no_op{};
    PacketBuffer stale{};
    assert(EncodeFrameBatch(session, 20, 5, 400, stale_no_op.data(), 1, stale));
    DecodedPacket retired_packet{};
    assert(retired.Consume(stale.bytes.data(), stale.size, 20, retired_packet) ==
           RetiredPacketResult::Discarded);
    assert(retired_packet.header.message_sequence == 5);
    assert(retired.NextReceiveSequence() == 6);
    assert(retired.Consume(stale.bytes.data(), stale.size, 20, retired_packet) ==
           RetiredPacketResult::Invalid);

    PacketBuffer current{};
    assert(EncodePacket(MessageKind::Hello, second_session, 20, 1,
                        nullptr, 0, current));
    assert(retired.Consume(current.bytes.data(), current.size, 20, retired_packet) ==
           RetiredPacketResult::NotRetired);
    PacketBuffer damaged_stale{};
    assert(EncodePacket(MessageKind::Goodbye, session, 20, 6,
                        nullptr, 0, damaged_stale));
    damaged_stale.bytes[44] ^= 1;
    assert(retired.Consume(damaged_stale.bytes.data(), damaged_stale.size, 20,
                           retired_packet) == RetiredPacketResult::Invalid);
    assert(retired.Consume(stale.bytes.data(), stale.size, 99, retired_packet) ==
           RetiredPacketResult::NotRetired);
    retired.Reset();
    assert(!retired.Active());

    RosterEndTracker roster_end;
    assert(!roster_end.ObserveMissing());
    assert(roster_end.Observations() == 1);
    roster_end.ObserveReady();
    assert(roster_end.Observations() == 0);
    assert(!roster_end.ObserveMissing());
    assert(roster_end.ObserveMissing());
    assert(roster_end.Observations() == kRosterEndConfirmations);
    assert(roster_end.ObserveMissing());
    roster_end.Reset();
    assert(roster_end.Observations() == 0);
}

void TestIpcContract() {
    assert(static_cast<std::uint32_t>(RuntimeState::Dormant) == 2);
    assert(static_cast<std::uint32_t>(RuntimeState::Active) == 6);
    assert(static_cast<LONG>(ErrorCode::HandshakeTimeout) == 110);
    assert(static_cast<LONG>(ErrorCode::FrameReadyTimeout) == 125);
    assert(static_cast<LONG>(ErrorCode::SteamFunctionsChanged) == 300);
    assert(static_cast<LONG>(ErrorCode::LuaSendInactive) == 301);
    assert(static_cast<LONG>(ErrorCode::DispatchRefInvalid) == 309);
    assert(offsetof(SharedControlBlockV3, channel_fd_calls) == 56);
    assert(offsetof(SharedControlBlockV3, local_peer_token) == 160);
    assert(offsetof(SharedControlBlockV3, test_command_sequence) == 232);
    assert(offsetof(SharedControlBlockV3, build_hash) == 256);
    assert(offsetof(SharedControlBlockV3, status) == 336);
    assert(offsetof(SharedControlBlockV3, send_accepted) == 784);
    assert(offsetof(SharedControlBlockV3, events) == 864);
}

} // namespace

int main() {
    TestIatPublicationOrder();
    TestCrcShaManifestAndRoster();
    TestPacketAndBatchCodec();
    TestFrameStoreAndSealer();
    TestDeterministicDispatcher();
    TestSteamTransportContract();
    TestSessionAckEchoAndFrames();
    TestSessionFailuresAndBarrier();
    TestSessionGracefulGoodbye();
    TestIpcContract();
    std::cout << "Isaac Sync V2/M4 native tests passed\n"
              << "  SidecarHeaderV1=" << sizeof(SidecarHeaderV1) << " bytes\n"
              << "  maximumPacket=" << kMaximumWirePacketSize << " bytes\n"
              << "  FrameSlotV2=" << sizeof(FrameSlotV2) << " bytes\n"
              << "  IpcEventV3=" << sizeof(IpcEventV3) << " bytes\n"
              << "  SharedControlBlockV3=" << sizeof(SharedControlBlockV3) << " bytes\n";
    return 0;
}
