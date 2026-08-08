#include "isaac_sync/dispatcher.hpp"
#include "isaac_sync/frame_store.hpp"
#include "isaac_sync/hook_publication.hpp"
#include "isaac_sync/ipc.hpp"
#include "isaac_sync/protocol.hpp"
#include "isaac_sync/runtime_hooks.hpp"
#include "isaac_sync/runtime_lua.hpp"
#include "isaac_sync/runtime_roster.hpp"
#include "isaac_sync/runtime_steam.hpp"
#include "isaac_sync/session.hpp"
#include "isaac_sync/steam_transport.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

using namespace isaac_sync::v2;

namespace {

[[noreturn]] void CheckFailed(const char* expression, int line) {
    std::cerr << "CHECK failed at line " << line << ": " << expression << "\n";
    std::abort();
}

#define CHECK(expression) do { if (!(expression)) CheckFailed(#expression, __LINE__); } while (0)

Hash256 HashText(const char* text) {
    Hash256 result{};
    CHECK(Sha256(text, std::strlen(text), result));
    return result;
}

struct Envelope {
    std::uint16_t sender = 0;
    std::uint16_t recipient = 0;
    PacketBuffer packet{};
};

struct MemoryNetwork {
    std::deque<Envelope> pending;
};

struct MemoryGroupTransport final : IGroupTransport {
    MemoryNetwork* network = nullptr;
    std::uint16_t local_slot = 0;
    std::uint32_t fail_once_mask = 0;

    MemoryGroupTransport(MemoryNetwork* owner, std::uint16_t slot)
        : network(owner), local_slot(slot) {}

    bool Send(std::uint16_t recipient_slot, const PacketBuffer& packet) override {
        const std::uint32_t bit = 1u << recipient_slot;
        if ((fail_once_mask & bit) != 0) {
            fail_once_mask &= ~bit;
            return false;
        }
        network->pending.push_back({local_slot, recipient_slot, packet});
        return true;
    }
};

struct MemoryGroupCallbacks final : IGroupCallbacks {
    std::array<std::uint64_t, kMaximumPeerCount> batches_by_sender{};
    std::array<std::uint64_t, kMaximumPeerCount> non_empty_by_sender{};
    bool last_sender_committed = false;

    ErrorCode OnFrameBatch(std::uint16_t sender_slot, bool sender_committed,
                           const DecodedFrameBatch& batch, std::uint32_t) override {
        if (sender_slot >= kMaximumPeerCount) return ErrorCode::PacketSender;
        ++batches_by_sender[sender_slot];
        last_sender_committed = sender_committed;
        for (std::uint16_t index = 0; index < batch.count; ++index) {
            if (!IsNoOp(batch.records[index])) ++non_empty_by_sender[sender_slot];
        }
        return ErrorCode::None;
    }
};

struct Endpoint {
    MemoryGroupTransport transport;
    MemoryGroupCallbacks callbacks;
    GroupSessionProtocolEngine engine;
    GroupSessionConfig config{};

    Endpoint(MemoryNetwork& network, std::uint16_t slot, std::uint16_t count)
        : transport(&network, slot), engine(transport, callbacks) {
        config.peer_count = count;
        config.local_slot = slot;
        config.local_online_frame = 100 + slot;
        for (std::uint16_t index = 0; index < count; ++index) {
            config.steam_ids[index] = 1000 + index * 10;
            config.player_slots_in_game_order[index] = index;
        }
        CHECK(ComputeRosterHash(config.steam_ids.data(),
                                config.player_slots_in_game_order.data(),
                                count, config.roster_hash));
        config.build_hash = HashText("m5-fixed-build");
        config.manifest_hash = HashText("m5-fixed-manifest");
    }
};

SessionId TestSession() {
    SessionId session{};
    for (std::size_t index = 0; index < session.size(); ++index)
        session[index] = static_cast<std::uint8_t>(index + 1);
    return session;
}

using Endpoints = std::vector<std::unique_ptr<Endpoint>>;

Endpoints MakeEndpoints(MemoryNetwork& network, std::uint16_t count) {
    Endpoints endpoints;
    for (std::uint16_t slot = 0; slot < count; ++slot)
        endpoints.push_back(std::make_unique<Endpoint>(network, slot, count));
    return endpoints;
}

bool Pump(MemoryNetwork& network, Endpoints& endpoints, std::uint64_t now_ms = 10) {
    while (!network.pending.empty()) {
        const Envelope envelope = network.pending.front();
        network.pending.pop_front();
        Endpoint& destination = *endpoints[envelope.recipient];
        const std::uint64_t sender_id = destination.config.steam_ids[envelope.sender];
        if (!destination.engine.Receive(envelope.packet.bytes.data(), envelope.packet.size,
                                        envelope.sender, sender_id,
                                        destination.config.local_online_frame, now_ms))
            return false;
    }
    return true;
}

void StartWarmup(MemoryNetwork& network, Endpoints& endpoints) {
    SessionId empty{};
    for (std::size_t slot = 1; slot < endpoints.size(); ++slot)
        CHECK(endpoints[slot]->engine.Start(endpoints[slot]->config, empty, 1));
    CHECK(endpoints[0]->engine.Start(endpoints[0]->config, TestSession(), 1));
    CHECK(Pump(network, endpoints));
    for (const auto& endpoint : endpoints)
        CHECK(endpoint->engine.State() == RuntimeState::Warmup);
}

void CompleteActivation(MemoryNetwork& network, Endpoints& endpoints) {
    const std::uint32_t activation = endpoints[0]->engine.ActivationFrame();
    const CustomFrameOpV1 no_op{};
    for (std::uint16_t sender = 0; sender < endpoints.size(); ++sender) {
        CHECK(endpoints[sender]->engine.ActivationFrame() == activation);
        for (std::uint16_t recipient = 0; recipient < endpoints.size(); ++recipient) {
            if (recipient != sender)
                CHECK(endpoints[sender]->engine.SendFrameBatchTo(
                    recipient, activation, &no_op, 1, false));
        }
    }
    CHECK(Pump(network, endpoints));
    for (auto& endpoint : endpoints) CHECK(endpoint->engine.SetActivationRecordsReady(true));
    CHECK(Pump(network, endpoints));

    std::array<std::array<std::uint64_t, kMaximumPeerCount>, kMaximumPeerCount>
        sequences_after_commit{};
    for (std::uint16_t sender = 0; sender < endpoints.size(); ++sender) {
        for (std::uint16_t recipient = 0; recipient < endpoints.size(); ++recipient) {
            sequences_after_commit[sender][recipient] =
                endpoints[sender]->engine.NextSendSequence(recipient);
        }
    }
    for (int tick = 0; tick < 16; ++tick) {
        for (auto& endpoint : endpoints)
            CHECK(endpoint->engine.SetActivationRecordsReady(true));
    }
    CHECK(network.pending.empty());
    for (std::uint16_t sender = 0; sender < endpoints.size(); ++sender) {
        for (std::uint16_t recipient = 0; recipient < endpoints.size(); ++recipient) {
            CHECK(endpoints[sender]->engine.NextSendSequence(recipient) ==
                  sequences_after_commit[sender][recipient]);
        }
    }

    for (auto& endpoint : endpoints) {
        CHECK(endpoint->engine.Committed());
        CHECK(endpoint->engine.ActivateIfReady(activation));
        CHECK(endpoint->engine.State() == RuntimeState::Active);
    }
}

struct MockHandlerInvoker final : IHandlerInvoker {
    std::vector<std::uint32_t> slots;
    std::uint32_t failing_slot = UINT32_MAX;

    HandlerInvokeResult Invoke(std::uint32_t sender_slot,
                               const CustomFrameOpV1&, std::uint32_t) override {
        slots.push_back(sender_slot);
        return sender_slot == failing_slot ? HandlerInvokeResult::PcallFailure
                                           : HandlerInvokeResult::Success;
    }
};

struct MockOriginalDispatch final : IOriginalDispatch {
    std::uint32_t calls = 0;
    std::uint32_t Call(void*, std::uint32_t argument) override {
        ++calls;
        return argument + 1;
    }
};

struct MockSteamApi final : ISteamNetworking006Api {
    struct Incoming { std::uint64_t remote = 0; PacketBuffer packet{}; };
    std::deque<Incoming> incoming;
    std::vector<std::uint64_t> sent_remotes;
    bool fail_send = false;

    bool Send(std::uint64_t remote, const void*, std::uint32_t, int mode, int channel) override {
        CHECK(mode == kSteamReliableSendMode && channel == kCustomChannel);
        if (fail_send) return false;
        sent_remotes.push_back(remote);
        return true;
    }
    bool Available(std::uint32_t* size, int channel) override {
        CHECK(channel == kCustomChannel);
        if (incoming.empty()) return false;
        *size = incoming.front().packet.size;
        return true;
    }
    bool Read(void* buffer, std::uint32_t capacity, std::uint32_t* size,
              std::uint64_t* remote, int channel) override {
        CHECK(channel == kCustomChannel);
        if (incoming.empty() || capacity < incoming.front().packet.size) return false;
        const Incoming value = incoming.front();
        incoming.pop_front();
        std::memcpy(buffer, value.packet.bytes.data(), value.packet.size);
        *size = value.packet.size;
        *remote = value.remote;
        return true;
    }
};

struct CountingSteamConsumer final : ISteamPacketConsumer {
    std::uint32_t packets = 0;
    bool Consume(const std::uint8_t*, std::uint32_t, std::uint64_t) override {
        ++packets;
        return true;
    }
};

int PublicationOriginal(int value) { return value + 7; }
int (*g_publication_original)(int) = nullptr;
int PublicationWrapper(int value) { return g_publication_original(value); }

// The real target returns bool in AL only.  These x86 stubs deliberately leave
// the upper EAX bytes dirty so the test fails if the hook ABI regresses to a
// 32-bit integer return type.
extern "C" __declspec(naked) std::uint32_t DirtyFalseFrameUpdate() {
    __asm {
        mov eax, 0A5A5A500h
        ret
    }
}

extern "C" __declspec(naked) std::uint32_t DirtyTrueFrameUpdate() {
    __asm {
        mov eax, 0A5A5A501h
        ret
    }
}

void TestPublicationAndRuntimeModules() {
    int (*slot)(int) = &PublicationOriginal;
    PublishOriginalBeforeIatReplacement(
        g_publication_original, reinterpret_cast<void*>(&PublicationOriginal),
        reinterpret_cast<void* volatile*>(&slot), reinterpret_cast<void*>(&PublicationWrapper));
    CHECK(slot(5) == 12);
    slot = &PublicationOriginal;

    std::array<std::uint8_t, 8> call{{0xE8, 0, 0, 0, 0, 0xCC, 0xCC, 0xCC}};
    const std::array<std::uint8_t, 5> expected{{0xE8, 0, 0, 0, 0}};
    runtime::CallPatch patch{};
    void* original = nullptr;
    CHECK(runtime::InstallRelativeCallPatch(call.data(), expected.data(), expected.size(),
                                            call.data() + 7, patch, &original));
    CHECK(original == call.data() + 5);
    CHECK(runtime::RestoreRelativeCallPatch(patch));

    const auto dirty_false = reinterpret_cast<runtime::FrameUpdateFn>(&DirtyFalseFrameUpdate);
    const auto dirty_true = reinterpret_cast<runtime::FrameUpdateFn>(&DirtyTrueFrameUpdate);
    CHECK(!dirty_false(nullptr));
    CHECK(dirty_true(nullptr));
    CHECK(runtime::ClassifyFrameDispatchTransition(false, false) ==
          runtime::FrameDispatchTransition::BaseStalled);
    CHECK(runtime::ClassifyFrameDispatchTransition(true, true) ==
          runtime::FrameDispatchTransition::BaseAdvanced);
    CHECK(runtime::ClassifyFrameDispatchTransition(false, true) ==
          runtime::FrameDispatchTransition::DispatchDuringStall);
    CHECK(runtime::ClassifyFrameDispatchTransition(true, false) ==
          runtime::FrameDispatchTransition::DispatchMissing);

    runtime::SteamNetworking006Context context{};
    CHECK(!runtime::ValidateSteamNetworking006(context));
    CHECK(runtime::CaptureSteamNetworking006(nullptr, context) ==
          runtime::SteamContextCaptureResult::Invalid);
    runtime::LuaAdapter adapter{};
    CHECK(!adapter.IsResolved());
}

void TestHashesManifestRosterAndTokens() {
    static constexpr char crc_text[] = "123456789";
    CHECK(Crc32(crc_text, sizeof(crc_text) - 1) == 0xCBF43926u);
    const Hash256 sha = HashText("abc");
    static constexpr std::uint8_t expected_sha[32] = {
        0xBA,0x78,0x16,0xBF,0x8F,0x01,0xCF,0xEA,0x41,0x41,0x40,0xDE,0x5D,0xAE,0x22,0x23,
        0xB0,0x03,0x61,0xA3,0x96,0x17,0x7A,0x9C,0xB4,0x10,0xFF,0x61,0xF2,0x00,0x15,0xAD,
    };
    CHECK(std::memcmp(sha.data(), expected_sha, sizeof(expected_sha)) == 0);

    const std::vector<ManifestEntry> first{
        {"com.example.zeta", 3, 0x1202}, {"com.example.alpha", 1, 0x1201}};
    const std::vector<ManifestEntry> second{
        {"com.example.alpha", 1, 0x1201}, {"com.example.zeta", 3, 0x1202}};
    Hash256 first_hash{};
    Hash256 second_hash{};
    std::string error;
    CHECK(ComputeManifestHash(first, first_hash, error));
    CHECK(ComputeManifestHash(second, second_hash, error));
    CHECK(first_hash == second_hash);

    const std::array<std::uint64_t, 3> ids{{10, 20, 30}};
    const std::array<std::uint16_t, 3> identity_slots{{0, 1, 2}};
    Hash256 roster_hash{};
    CHECK(ComputeRosterHash(ids.data(), identity_slots.data(), 3, roster_hash));
    static constexpr std::uint8_t expected_roster[32] = {
        0x7A,0x85,0x0C,0xDD,0x18,0x43,0x40,0x68,0xBF,0x2C,0xE7,0xD3,0x64,0xF5,0xE5,0x45,
        0x33,0xC5,0xEA,0x2D,0xF3,0xD4,0x69,0xE5,0x8A,0x0A,0xD5,0x8E,0xB9,0xB7,0x7E,0x5D,
    };
    CHECK(std::memcmp(roster_hash.data(), expected_roster, sizeof(expected_roster)) == 0);
    const std::array<std::uint16_t, 3> reversed_slots{{1, 0, 2}};
    Hash256 reversed_hash{};
    CHECK(ComputeRosterHash(ids.data(), reversed_slots.data(), 3, reversed_hash));
    CHECK(reversed_hash != roster_hash);
    const std::array<std::uint16_t, 3> duplicate_slots{{0, 0, 2}};
    CHECK(!ComputeRosterHash(ids.data(), duplicate_slots.data(), 3, reversed_hash));
    CHECK(!ComputeRosterHash(ids.data(), identity_slots.data(), 1, roster_hash));

    std::uint64_t token_a = 0;
    std::uint64_t token_b = 0;
    CHECK(ComputePeerToken(TestSession(), 20, token_a));
    SessionId other = TestSession();
    ++other[0];
    CHECK(ComputePeerToken(other, 20, token_b));
    CHECK(token_a != 0 && token_a != token_b);
}

void TestProtocolV4AndLegacyGoldenVectors() {
    const SessionId session = TestSession();
    const CustomFrameOpV1 operation{0x1201, 0x3456, -1234567};
    PacketBuffer packet{};
    CHECK(EncodePacket(MessageKind::FrameBatch, session, 0x1122334455667788ull,
                       0x0102030405060708ull, &operation, sizeof(operation), 0, packet));
    SidecarHeaderV1 header{};
    std::memcpy(&header, packet.bytes.data(), sizeof(header));
    CHECK(header.protocol_version == 4 && header.crc32 == 0x914DF220u);
    static_assert(kMaximumWirePacketSize == 184 && sizeof(HelloPayloadV1) == 108);

    PacketBuffer v2 = packet;
    const std::uint16_t version2 = 2;
    const std::uint32_t crc2 = 0x1CE998E8u;
    std::memcpy(v2.bytes.data() + offsetof(SidecarHeaderV1, protocol_version), &version2, 2);
    std::memcpy(v2.bytes.data() + offsetof(SidecarHeaderV1, crc32), &crc2, 4);
    PacketBuffer v3 = packet;
    const std::uint16_t version3 = 3;
    const std::uint32_t crc3 = 0x21587434u;
    std::memcpy(v3.bytes.data() + offsetof(SidecarHeaderV1, protocol_version), &version3, 2);
    std::memcpy(v3.bytes.data() + offsetof(SidecarHeaderV1, crc32), &crc3, 4);
    PacketBuffer v1 = packet;
    const std::uint16_t version1 = 1;
    const std::uint32_t crc1 = 0x5A3BAD8Cu;
    std::memcpy(v1.bytes.data() + offsetof(SidecarHeaderV1, protocol_version), &version1, 2);
    std::memcpy(v1.bytes.data() + offsetof(SidecarHeaderV1, crc32), &crc1, 4);
    PacketExpectations expected{&session, 0x1122334455667788ull,
                                0x0102030405060708ull, false};
    DecodedPacket decoded{};
    CHECK(DecodePacket(v1.bytes.data(), v1.size, expected, decoded) == PacketError::Version);
    CHECK(DecodePacket(v2.bytes.data(), v2.size, expected, decoded) == PacketError::Version);
    CHECK(DecodePacket(v3.bytes.data(), v3.size, expected, decoded) == PacketError::Version);
    CHECK(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::None);

    std::array<CustomFrameOpV1, kMaxBatchRecords> records{};
    CHECK(EncodeFrameBatch(session, 10, 1, 500, records.data(), 16, false, packet));
    CHECK(packet.size == kMaximumWirePacketSize);
    expected = {&session, 10, 1, false};
    CHECK(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::None);
    DecodedFrameBatch batch{};
    CHECK(DecodeFrameBatch(decoded, batch) == FrameBatchError::None);
    CHECK(batch.first_frame == 500 && batch.count == 16);

    records[0] = {0x1201, 1, 7};
    CHECK(EncodeFrameBatch(session, 10, 2, 600, records.data(), 1, true, packet));
    expected.next_sequence = 2;
    CHECK(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::None);
    CHECK(decoded.header.flags == kPacketFlagSenderCommitted);
    CHECK(!EncodePacket(MessageKind::Hello, session, 10, 3, nullptr, 0,
                        kPacketFlagSenderCommitted, packet));
}

void TestRosterCanonicalizationAndStability() {
    const std::array<std::uint64_t, 4> canonical_ids{{10, 20, 30, 40}};
    const std::array<std::uint32_t, 5> expected_permutations{{0, 0, 2, 6, 24}};
    for (std::size_t count = 2; count <= 4; ++count) {
        std::array<std::uint16_t, 4> order{{0, 1, 2, 3}};
        std::uint32_t permutation_count = 0;
        do {
            std::array<std::uint64_t, 4> raw_ids{};
            for (std::size_t player_index = 0; player_index < count; ++player_index)
                raw_ids[player_index] = canonical_ids[order[player_index]];
            runtime::GroupRoster roster{};
            CHECK(runtime::CanonicalizeGroupRoster(raw_ids.data(), count, canonical_ids[0],
                                                    roster) == runtime::RosterReadResult::Ready);
            CHECK(roster.peer_count == count && roster.local_slot == 0);
            for (std::size_t player_index = 0; player_index < count; ++player_index) {
                const std::uint16_t expected_slot = order[player_index];
                CHECK(roster.player_slots_in_game_order[player_index] == expected_slot);
                CHECK(roster.player_index_by_slot[expected_slot] == player_index);
            }
            for (std::uint16_t slot = 0; slot < count; ++slot) {
                std::uint16_t player_index = UINT16_MAX;
                CHECK(runtime::QueryPlayerIndexForSlot(roster, slot, player_index) ==
                      runtime::PlayerIndexQueryResult::Ready);
                CHECK(player_index == roster.player_index_by_slot[slot]);
            }
            ++permutation_count;
        } while (std::next_permutation(order.begin(), order.begin() + count));
        CHECK(permutation_count == expected_permutations[count]);
    }

    const std::array<std::uint64_t, 2> reversed_two{{20, 10}};
    runtime::GroupRoster reversed_roster{};
    CHECK(runtime::CanonicalizeGroupRoster(reversed_two.data(), 2, 10, reversed_roster) ==
          runtime::RosterReadResult::Ready);
    CHECK(reversed_roster.player_slots_in_game_order[0] == 1 &&
          reversed_roster.player_slots_in_game_order[1] == 0 &&
          reversed_roster.player_index_by_slot[0] == 1 &&
          reversed_roster.player_index_by_slot[1] == 0);

    const std::array<std::uint64_t, 5> too_many{{1,2,3,4,5}};
    runtime::GroupRoster roster{};
    CHECK(runtime::CanonicalizeGroupRoster(too_many.data(), 1, 1, roster) ==
          runtime::RosterReadResult::FewerThanTwo);
    CHECK(runtime::CanonicalizeGroupRoster(too_many.data(), 5, 1, roster) ==
          runtime::RosterReadResult::TooMany);
    const std::array<std::uint64_t, 3> duplicate{{1,2,2}};
    CHECK(runtime::CanonicalizeGroupRoster(duplicate.data(), 3, 1, roster) ==
          runtime::RosterReadResult::Invalid);
    const std::array<std::uint64_t, 3> missing{{1,2,3}};
    CHECK(runtime::CanonicalizeGroupRoster(missing.data(), 3, 9, roster) ==
          runtime::RosterReadResult::LocalMismatch);

    const std::array<std::uint64_t, 3> zero{{1,0,3}};
    CHECK(runtime::CanonicalizeGroupRoster(zero.data(), 3, 1, roster) ==
          runtime::RosterReadResult::Invalid);

    CHECK(runtime::CanonicalizeGroupRoster(missing.data(), 3, 2, roster) ==
          runtime::RosterReadResult::Ready);
    runtime::GroupRosterStabilityTracker tracker;
    CHECK(tracker.Observe(roster, false) == runtime::RosterStabilityResult::Waiting);
    CHECK(tracker.Observe(roster, false) == runtime::RosterStabilityResult::Frozen);
    const std::array<std::uint64_t, 3> changed_order{{2,1,3}};
    runtime::GroupRoster changed{};
    CHECK(runtime::CanonicalizeGroupRoster(changed_order.data(), 3, 2, changed) ==
          runtime::RosterReadResult::Ready);
    CHECK(changed.steam_ids == roster.steam_ids && changed.roster_hash != roster.roster_hash);
    CHECK(tracker.Observe(changed, true) == runtime::RosterStabilityResult::Waiting);
    CHECK(tracker.Observe(changed, true) == runtime::RosterStabilityResult::Changed);
    tracker.Reset();
    std::uint16_t player_index = UINT16_MAX;
    CHECK(runtime::QueryPlayerIndexForSlot({}, 0, player_index) ==
          runtime::PlayerIndexQueryResult::Unavailable);
    CHECK(runtime::QueryPlayerIndexForSlot(roster, -1, player_index) ==
          runtime::PlayerIndexQueryResult::OutOfRange);
    CHECK(runtime::QueryPlayerIndexForSlot(roster, 3, player_index) ==
          runtime::PlayerIndexQueryResult::OutOfRange);
}

void TestFrameStoreAtomicBatchAndSealer() {
    FrameStore store;
    store.Reset(100, FrameSlotState::ReceivedRemote);
    std::array<CustomFrameOpV1, 2> invalid{{{}, {0, 1, 0}}};
    CHECK(store.InsertBatchAtomic(100, invalid.data(), 2, 100) ==
          FrameStoreResult::InvalidOperation);
    CHECK(store.StateOf(100) == FrameSlotState::Empty);

    std::array<CustomFrameOpV1, 2> valid{{{}, {0x1201, 1, -7}}};
    CHECK(store.InsertBatchAtomic(100, valid.data(), 2, 100) == FrameStoreResult::Inserted);
    CHECK(store.Contains(100) && store.Contains(101));
    CHECK(store.InsertBatchAtomic(100, valid.data(), 2, 100) == FrameStoreResult::Duplicate);
    CHECK(store.CanConsume(100));

    LocalFrameSealer sealer;
    sealer.Reset(200);
    CHECK(sealer.Queue(202, {0x1201, 3, 9}, 200) == FrameStoreResult::Inserted);
    SealedFrameBatch batch{};
    CHECK(sealer.PrepareBatch(203, batch) == FrameStoreResult::Inserted);
    CHECK(batch.count == 4 && IsNoOp(batch.records[0]) && !IsNoOp(batch.records[2]));
    CHECK(sealer.CommitBatch(batch) == FrameStoreResult::Inserted);
    CHECK(sealer.Contains(200) && sealer.Contains(203));
}

void TestDispatcherForAllPeerCounts() {
    for (std::uint16_t count = 2; count <= 4; ++count) {
        std::array<CustomFrameOpV1, kMaximumPeerCount> operations{};
        for (std::uint16_t slot = 0; slot < count; ++slot)
            operations[slot] = {0x1201, static_cast<std::uint16_t>(slot), slot};
        MockHandlerInvoker invoker;
        MockOriginalDispatch original;
        const auto result = ExecuteDeterministicDispatch(
            77, operations, count, invoker, original, nullptr, 9);
        CHECK(result.error == ErrorCode::None && result.successful_invocations == count);
        CHECK(result.original_result == 10 && original.calls == 1);
        for (std::uint16_t slot = 0; slot < count; ++slot) CHECK(invoker.slots[slot] == slot);
    }

    std::array<CustomFrameOpV1, kMaximumPeerCount> operations{};
    operations[0] = {0x1201, 1, 1};
    operations[1] = {0x1201, 1, 2};
    operations[2] = {0x1201, 1, 3};
    MockHandlerInvoker invoker;
    invoker.failing_slot = 1;
    MockOriginalDispatch original;
    const auto result = ExecuteDeterministicDispatch(
        80, operations, 3, invoker, original, nullptr, 0);
    CHECK(result.error == ErrorCode::DispatchLuaFailure);
    CHECK(invoker.slots.size() == 2 && original.calls == 1);
}

void TestGroupHandshakeAndCommittedTraffic() {
    for (std::uint16_t count = 2; count <= 4; ++count) {
        MemoryNetwork network;
        Endpoints endpoints = MakeEndpoints(network, count);
        StartWarmup(network, endpoints);
        CompleteActivation(network, endpoints);
        const CustomFrameOpV1 operation{0x1201, 1, 44};
        for (std::uint16_t recipient = 1; recipient < count; ++recipient)
            CHECK(endpoints[0]->engine.SendFrameBatchTo(recipient, 500, &operation, 1, true));
        CHECK(Pump(network, endpoints));
        for (std::uint16_t recipient = 1; recipient < count; ++recipient) {
            CHECK(endpoints[recipient]->callbacks.non_empty_by_sender[0] == 1);
            CHECK(endpoints[recipient]->callbacks.last_sender_committed);
        }
        for (std::uint16_t left = 0; left < count; ++left) {
            for (std::uint16_t right = 0; right < count; ++right) {
                if (left == right) continue;
                CHECK(endpoints[left]->engine.NextSendSequence(right) ==
                      endpoints[right]->engine.NextReceiveSequence(left));
            }
        }
    }
}

void TestGroupMismatchEarlyRecordAndFanoutRetry() {
    {
        MemoryNetwork network;
        Endpoints endpoints = MakeEndpoints(network, 2);
        endpoints[1]->config.manifest_hash = HashText("different");
        SessionId empty{};
        CHECK(endpoints[1]->engine.Start(endpoints[1]->config, empty, 1));
        CHECK(endpoints[0]->engine.Start(endpoints[0]->config, TestSession(), 1));
        CHECK(!Pump(network, endpoints));
        CHECK(endpoints[1]->engine.State() == RuntimeState::FailedPreActive);
    }
    {
        MemoryNetwork network;
        Endpoints endpoints = MakeEndpoints(network, 2);
        endpoints[1]->config.player_slots_in_game_order[0] = 1;
        endpoints[1]->config.player_slots_in_game_order[1] = 0;
        CHECK(ComputeRosterHash(
            endpoints[1]->config.steam_ids.data(),
            endpoints[1]->config.player_slots_in_game_order.data(), 2,
            endpoints[1]->config.roster_hash));
        SessionId empty{};
        CHECK(endpoints[1]->engine.Start(endpoints[1]->config, empty, 1));
        CHECK(endpoints[0]->engine.Start(endpoints[0]->config, TestSession(), 1));
        CHECK(!Pump(network, endpoints));
        CHECK(endpoints[1]->engine.State() == RuntimeState::FailedPreActive);
    }
    {
        MemoryNetwork network;
        Endpoints endpoints = MakeEndpoints(network, 3);
        StartWarmup(network, endpoints);
        const CustomFrameOpV1 operation{0x1201, 1, 1};
        CHECK(endpoints[1]->engine.SendFrameBatchTo(2, 300, &operation, 1, false));
        CHECK(!Pump(network, endpoints));
        CHECK(endpoints[2]->engine.State() == RuntimeState::FailedPreActive);
    }
    {
        MemoryNetwork network;
        Endpoints endpoints = MakeEndpoints(network, 4);
        StartWarmup(network, endpoints);
        CompleteActivation(network, endpoints);
        const CustomFrameOpV1 operation{0x1201, 1, 5};
        const std::uint64_t sequence_before = endpoints[0]->engine.NextSendSequence(2);
        endpoints[0]->transport.fail_once_mask = 1u << 2;
        CHECK(endpoints[0]->engine.SendFrameBatchTo(1, 700, &operation, 1, true));
        CHECK(!endpoints[0]->engine.SendFrameBatchTo(2, 700, &operation, 1, true));
        CHECK(endpoints[0]->engine.SendFrameBatchTo(3, 700, &operation, 1, true));
        CHECK(endpoints[0]->engine.NextSendSequence(2) == sequence_before);
        CHECK(endpoints[0]->engine.SendFrameBatchTo(2, 700, &operation, 1, true));
        CHECK(endpoints[0]->engine.NextSendSequence(2) == sequence_before + 1);
        CHECK(Pump(network, endpoints));
    }
}

void TestMeshTransportAndTombstone() {
    const SessionId session = TestSession();
    std::array<std::uint64_t, kMaximumPeerCount> ids{{10,20,30,0}};
    MockSteamApi api;
    SteamSidecarMeshTransport transport(api, ids, 3, 1);
    PacketBuffer packet{};
    CHECK(EncodePacket(MessageKind::Goodbye, session, 20, 1, nullptr, 0, 0, packet));
    CHECK(transport.Send(2, packet));
    CHECK(api.sent_remotes.size() == 1 && api.sent_remotes[0] == 30);
    CHECK(!transport.Send(1, packet));

    CountingSteamConsumer consumer;
    api.incoming.push_back({10, packet});
    CHECK(transport.Drain(consumer) == SteamDrainResult::None && consumer.packets == 1);
    api.incoming.push_back({99, packet});
    CHECK(transport.Drain(consumer) == SteamDrainResult::WrongPeer);
    std::array<std::uint64_t, kMaximumPeerCount> retired_ids{{10,20,99,0}};
    transport.SetRetiredRoster(retired_ids, 3, 1);
    api.incoming.push_back({99, packet});
    CHECK(transport.Drain(consumer) == SteamDrainResult::None && consumer.packets == 2);

    RetiredGroupSessionPacketFilter filter;
    std::array<std::uint64_t, kMaximumPeerCount> sequences{{0,0,5,0}};
    filter.Retire(session, ids, 3, 1, sequences);
    CHECK(EncodePacket(MessageKind::Goodbye, session, 30, 5, nullptr, 0, 0, packet));
    DecodedPacket decoded{};
    std::uint16_t sender_slot = UINT16_MAX;
    CHECK(filter.Consume(packet.bytes.data(), packet.size, 30, decoded, sender_slot) ==
          RetiredPacketResult::Discarded);
    CHECK(sender_slot == 2 && filter.NextReceiveSequence(2) == 6);
    CHECK(filter.Consume(packet.bytes.data(), packet.size, 30, decoded, sender_slot) ==
          RetiredPacketResult::Invalid);
}

void TestIpcV4Contract() {
    static_assert(kIpcMagic == 0x464D5349u && kIpcAbiVersion == 4);
    static_assert(kIpcEventCapacity == 8192);
    static_assert(sizeof(IpcEventV4) == 232);
    static_assert(offsetof(IpcEventV4, recipient_slot) == 88);
    static_assert(offsetof(SharedControlBlockV4, send_accepted) == 784);
    static_assert(offsetof(SharedControlBlockV4, peer_count) == 864);
    static_assert(offsetof(SharedControlBlockV4, events) == 1104);
    static_assert(sizeof(SharedControlBlockV4) == 1901648);
    wchar_t mapping[64]{};
    BuildIpcMappingName(1234, mapping);
    CHECK(std::wstring(mapping) == L"Local\\IsaacSyncV2.M5Fixed.1234");
}

} // namespace

int main() {
    TestPublicationAndRuntimeModules();
    TestHashesManifestRosterAndTokens();
    TestProtocolV4AndLegacyGoldenVectors();
    TestRosterCanonicalizationAndStability();
    TestFrameStoreAtomicBatchAndSealer();
    TestDispatcherForAllPeerCounts();
    TestGroupHandshakeAndCommittedTraffic();
    TestGroupMismatchEarlyRecordAndFanoutRetry();
    TestMeshTransportAndTombstone();
    TestIpcV4Contract();
    std::cout << "Isaac Sync V2/M5-fixed native tests passed\n"
              << "  protocol=" << kProtocolVersion << ", maxPeers=" << kMaximumPeerCount << "\n"
              << "  SidecarHeaderV1=" << sizeof(SidecarHeaderV1) << " bytes\n"
              << "  IpcEventV4=" << sizeof(IpcEventV4) << " bytes\n"
              << "  SharedControlBlockV4=" << sizeof(SharedControlBlockV4) << " bytes\n";
    return 0;
}
