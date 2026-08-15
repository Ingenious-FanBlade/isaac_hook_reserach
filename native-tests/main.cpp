#include "isaac_sync/dispatcher.hpp"
#include "isaac_sync/frame_store.hpp"
#include "isaac_sync/hook_publication.hpp"
#include "isaac_sync/ipc.hpp"
#include "isaac_sync/protocol.hpp"
#include "isaac_sync/runtime_hooks.hpp"
#include "isaac_sync/runtime_lua.hpp"
#include "isaac_sync/runtime_roster.hpp"
#include "isaac_sync/runtime_steam.hpp"
#include "isaac_sync/runtime_target.hpp"
#include "isaac_sync/session.hpp"
#include "isaac_sync/steam_transport.hpp"

#include <Windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iostream>
#include <memory>
#include <limits>
#include <string>
#include <vector>

using namespace isaac_sync;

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

CustomFrameOpV2 IntOperation(std::uint16_t port, std::uint16_t opcode,
                             std::int32_t payload) {
    const auto operation = MakeInt32Operation(port, opcode, payload);
    CHECK(IsCanonicalOperation(operation));
    return operation;
}

CustomFrameOpV2 FloatOperation(std::uint16_t port, std::uint16_t opcode, double payload) {
    CustomFrameOpV2 operation{};
    CHECK(MakeFloat64Operation(port, opcode, payload, operation));
    return operation;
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
        config.build_hash = HashText("release-build");
        config.manifest_hash = HashText("release-manifest");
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
    const CustomFrameOpV2 no_op{};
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
                               const CustomFrameOpV2&, std::uint32_t) override {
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

struct MockLuaNumberState {
    bool number = true;
    bool integer = false;
    std::int64_t integer_value = 0;
    double number_value = 0.0;
    bool pushed_integer = false;
    bool pushed_number = false;
    std::int64_t pushed_integer_value = 0;
    double pushed_number_value = 0.0;
};

int __cdecl MockLuaType(void* state, int) {
    return static_cast<MockLuaNumberState*>(state)->number ? 3 : 0;
}

int __cdecl MockLuaIsInteger(void* state, int) {
    return static_cast<MockLuaNumberState*>(state)->integer ? 1 : 0;
}

std::int64_t __cdecl MockLuaToInteger(void* state, int, int* valid) {
    *valid = 1;
    return static_cast<MockLuaNumberState*>(state)->integer_value;
}

double __cdecl MockLuaToNumber(void* state, int, int* valid) {
    *valid = 1;
    return static_cast<MockLuaNumberState*>(state)->number_value;
}

void __cdecl MockLuaPushInteger(void* state, std::int64_t value) {
    auto* mock = static_cast<MockLuaNumberState*>(state);
    mock->pushed_integer = true;
    mock->pushed_integer_value = value;
}

void __cdecl MockLuaPushNumber(void* state, double value) {
    auto* mock = static_cast<MockLuaNumberState*>(state);
    mock->pushed_number = true;
    mock->pushed_number_value = value;
}

struct MockCanonicalLuaState {
    int top = 3;
    bool stack_available = true;
    bool main_thread_value = true;
    void* canonical_root = nullptr;
    std::uint32_t settop_calls = 0;
};

int __cdecl MockCanonicalCheckStack(void* state, int) {
    return static_cast<MockCanonicalLuaState*>(state)->stack_available ? 1 : 0;
}

int __cdecl MockCanonicalGetTop(void* state) {
    return static_cast<MockCanonicalLuaState*>(state)->top;
}

void __cdecl MockCanonicalSetTop(void* state, int top) {
    auto* mock = static_cast<MockCanonicalLuaState*>(state);
    mock->top = top;
    ++mock->settop_calls;
}

int __cdecl MockCanonicalRawGetI(void* state, int, std::int64_t) {
    auto* mock = static_cast<MockCanonicalLuaState*>(state);
    ++mock->top;
    return mock->main_thread_value ? 8 : 0;
}

int __cdecl MockCanonicalType(void* state, int) {
    return static_cast<MockCanonicalLuaState*>(state)->main_thread_value ? 8 : 0;
}

void* __cdecl MockCanonicalToThread(void* state, int) {
    return static_cast<MockCanonicalLuaState*>(state)->canonical_root;
}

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

    std::array<std::uint8_t, 8> owned_call{{0xE8, 0, 0, 0, 0, 0xCC, 0xCC, 0xCC}};
    runtime::CallPatch owned_patch{};
    original = nullptr;
    CHECK(runtime::InstallRelativeCallPatch(owned_call.data(), expected.data(), expected.size(),
                                            owned_call.data() + 7, owned_patch, &original));
    *reinterpret_cast<std::int32_t*>(owned_call.data() + 1) ^= 1;
    CHECK(!runtime::RestoreRelativeCallPatch(owned_patch));
    *reinterpret_cast<std::int32_t*>(owned_call.data() + 1) =
        owned_patch.replacement_displacement;
    CHECK(runtime::RestoreRelativeCallPatch(owned_patch));

    std::array<std::uint8_t, 6> iat_call{{0xFF, 0x15, 0, 0, 0, 0}};
    void* imported_function = reinterpret_cast<void*>(&PublicationOriginal);
    void** iat_slot = &imported_function;
    static_assert(sizeof(iat_slot) == 4);
    std::memcpy(iat_call.data() + 2, &iat_slot, sizeof(iat_slot));
    CHECK(runtime::ValidateIatCallsite(iat_call.data(), iat_slot));
    iat_call[1] = 0x14;
    CHECK(!runtime::ValidateIatCallsite(iat_call.data(), iat_slot));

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

void TestLuaNumericAdapter() {
    runtime::ManifestInvalidLatch manifest_invalid;
    CHECK(!manifest_invalid.IsInvalid());
    manifest_invalid.Invalidate();
    CHECK(manifest_invalid.IsInvalid());
    // Session reset deliberately does not touch the Lua-state-scoped latch.
    CHECK(manifest_invalid.IsInvalid());
    CHECK(manifest_invalid.Clear());
    CHECK(!manifest_invalid.IsInvalid() && !manifest_invalid.Clear());

    runtime::LuaAdapter adapter{};
    adapter.type = &MockLuaType;
    adapter.isinteger = &MockLuaIsInteger;
    adapter.tointegerx = &MockLuaToInteger;
    adapter.tonumberx = &MockLuaToNumber;
    adapter.pushinteger = &MockLuaPushInteger;
    adapter.pushnumber = &MockLuaPushNumber;
    MockLuaNumberState state{};
    CustomFrameOpV2 operation{};

    state.integer = true;
    state.integer_value = INT32_MIN;
    CHECK(runtime::ReadLuaNumericPayload(adapter, &state, 1, 0x1201, 1, operation) ==
          runtime::LuaNumericResult::Success);
    CHECK(operation.payload_kind == static_cast<std::uint8_t>(PayloadKind::Int32));
    CHECK(runtime::PushLuaNumericPayload(adapter, &state, operation));
    CHECK(state.pushed_integer && state.pushed_integer_value == INT32_MIN);

    state = {};
    state.integer = true;
    state.integer_value = static_cast<std::int64_t>(INT32_MAX) + 1;
    CHECK(runtime::ReadLuaNumericPayload(adapter, &state, 1, 0x1201, 1, operation) ==
          runtime::LuaNumericResult::IntegerRange);

    state = {};
    state.number_value = 1.0;
    CHECK(runtime::ReadLuaNumericPayload(adapter, &state, 1, 0x1201, 2, operation) ==
          runtime::LuaNumericResult::Success);
    CHECK(operation.payload_kind == static_cast<std::uint8_t>(PayloadKind::Float64));
    CHECK(runtime::PushLuaNumericPayload(adapter, &state, operation));
    CHECK(state.pushed_number && state.pushed_number_value == 1.0 && !state.pushed_integer);

    state = {};
    state.number_value = -0.0;
    CHECK(runtime::ReadLuaNumericPayload(adapter, &state, 1, 0x1201, 2, operation) ==
          runtime::LuaNumericResult::Success);
    CHECK(operation.payload_bits == 0);

    state.number_value = std::numeric_limits<double>::quiet_NaN();
    CHECK(runtime::ReadLuaNumericPayload(adapter, &state, 1, 0x1201, 2, operation) ==
          runtime::LuaNumericResult::FloatNotFinite);
    state.number_value = std::numeric_limits<double>::infinity();
    CHECK(runtime::ReadLuaNumericPayload(adapter, &state, 1, 0x1201, 2, operation) ==
          runtime::LuaNumericResult::FloatNotFinite);

    LocalFrameSealer sealer;
    sealer.Reset(100);
    CHECK(sealer.PendingCount() == 0 && sealer.NextUnsealedFrame() == 100);
    CHECK(!sealer.Contains(102));
    // LuaSend validates numeric payload before computing or occupying a target.
    state.number_value = std::numeric_limits<double>::quiet_NaN();
    CHECK(runtime::ReadLuaNumericPayload(adapter, &state, 1, 0x1201, 2, operation) ==
          runtime::LuaNumericResult::FloatNotFinite);
    CHECK(sealer.PendingCount() == 0 && sealer.NextUnsealedFrame() == 100 &&
          !sealer.Contains(102));
    state.number_value = 1.5;
    CHECK(runtime::ReadLuaNumericPayload(adapter, &state, 1, 0x1201, 2, operation) ==
          runtime::LuaNumericResult::Success);
    CHECK(sealer.Queue(102, operation, 100) == FrameStoreResult::Inserted);
    CHECK(sealer.PendingCount() == 1 && sealer.NextUnsealedFrame() == 100);
    SealedFrameBatch pending{};
    CHECK(sealer.PrepareBatch(102, pending) == FrameStoreResult::Inserted);
    CHECK(pending.count == 3 &&
          std::memcmp(&pending.records[2], &operation, sizeof(operation)) == 0);

    state.number = false;
    CHECK(runtime::ReadLuaNumericPayload(adapter, &state, 1, 0x1201, 2, operation) ==
          runtime::LuaNumericResult::NotNumber);
}

void TestLuaCanonicalRootAndLifecycle() {
    runtime::LuaAdapter adapter{};
    adapter.checkstack = &MockCanonicalCheckStack;
    adapter.gettop = &MockCanonicalGetTop;
    adapter.settop = &MockCanonicalSetTop;
    adapter.rawgeti = &MockCanonicalRawGetI;
    adapter.type = &MockCanonicalType;
    adapter.tothread = &MockCanonicalToThread;

    int root_storage = 0;
    MockCanonicalLuaState root_state{};
    root_state.canonical_root = &root_storage;
    MockCanonicalLuaState coroutine_state{};
    coroutine_state.canonical_root = &root_storage;
    void* root = nullptr;
    CHECK(runtime::ResolveCanonicalLuaRoot(adapter, &root_state, root) ==
          runtime::CanonicalLuaRootResult::Success);
    CHECK(root == &root_storage && root_state.top == 3 && root_state.settop_calls == 1);
    root = nullptr;
    CHECK(runtime::ResolveCanonicalLuaRoot(adapter, &coroutine_state, root) ==
          runtime::CanonicalLuaRootResult::Success);
    CHECK(root == &root_storage && coroutine_state.top == 3);

    coroutine_state.stack_available = false;
    CHECK(runtime::ResolveCanonicalLuaRoot(adapter, &coroutine_state, root) ==
          runtime::CanonicalLuaRootResult::StackUnavailable);
    CHECK(root == nullptr && coroutine_state.top == 3);
    coroutine_state.stack_available = true;
    coroutine_state.main_thread_value = false;
    CHECK(runtime::ResolveCanonicalLuaRoot(adapter, &coroutine_state, root) ==
          runtime::CanonicalLuaRootResult::MainThreadMissing);
    CHECK(root == nullptr && coroutine_state.top == 3);

    runtime::LuaLifecycleTracker lifecycle;
    int other_root_storage = 0;
    auto decision = lifecycle.PrepareBinding(&root_storage);
    CHECK(decision.disposition == runtime::LuaBindingDisposition::Bind &&
          decision.generation == 1);
    CHECK(lifecycle.CommitBinding(&root_storage, decision.generation));
    CHECK(lifecycle.IsBoundCall(&root_storage, 1));
    CHECK(lifecycle.PrepareBinding(&root_storage).disposition ==
          runtime::LuaBindingDisposition::AlreadyBound);
    CHECK(lifecycle.PrepareBinding(&other_root_storage).disposition ==
          runtime::LuaBindingDisposition::DifferentRoot);
    CHECK(lifecycle.LatchUnexpectedRoot(&other_root_storage));
    CHECK(!lifecycle.LatchUnexpectedRoot(&other_root_storage));
    CHECK(!lifecycle.IsBoundCall(&root_storage, 1));
    CHECK(!lifecycle.ReopenGate(&root_storage, 1));

    runtime::LuaLifecycleSnapshot closing{};
    CHECK(lifecycle.BeginClose(&root_storage, closing) ==
          runtime::LuaCloseDisposition::BoundOwner);
    CHECK(closing.generation == 1 && closing.root == &root_storage);
    runtime::LuaLifecycleSnapshot reentrant{};
    CHECK(lifecycle.BeginClose(&root_storage, reentrant) ==
          runtime::LuaCloseDisposition::BoundReentrant);
    CHECK(lifecycle.PrepareBinding(&other_root_storage).disposition ==
          runtime::LuaBindingDisposition::Closing);
    CHECK(lifecycle.UnregisterClosingRoot(&root_storage, 1));
    CHECK(lifecycle.CompleteClose(&root_storage, 1));
    CHECK(lifecycle.Snapshot().phase == runtime::LuaLifecyclePhase::Unbound);

    decision = lifecycle.PrepareBinding(&root_storage);
    CHECK(decision.generation == 2);
    // An abandoned transaction must not consume a generation.
    CHECK(lifecycle.PrepareBinding(&root_storage).generation == 2);
    CHECK(lifecycle.CommitBinding(&root_storage, 2));
    lifecycle.CloseGate();
    CHECK(lifecycle.ReopenGate(&root_storage, 2));
    CHECK(lifecycle.CompleteShutdownCleanup(&root_storage, 2));

    runtime::LuaLifecycleTracker exhausted(UINT64_MAX);
    CHECK(exhausted.PrepareBinding(&root_storage).disposition ==
          runtime::LuaBindingDisposition::GenerationExhausted);
    runtime::LuaLifecycleSnapshot auxiliary{};
    CHECK(exhausted.BeginClose(nullptr, auxiliary) ==
          runtime::LuaCloseDisposition::NullState);
    CHECK(exhausted.BeginClose(&root_storage, auxiliary) ==
          runtime::LuaCloseDisposition::Auxiliary);
}

void TestManifestStartGate() {
    runtime::ManifestStartGate gate;
    CHECK(gate.CanRegister());
    CHECK(!gate.StartRequested() && !gate.Frozen());
    CHECK(gate.RequestStart(0) ==
          runtime::ManifestStartRequestResult::EmptyManifest);
    CHECK(!gate.StartRequested());

    std::string error;
    std::uint16_t alpha_port = 0;
    std::uint16_t beta_port = 0;
    CHECK(DerivePort("com.example.alpha", alpha_port, error));
    CHECK(DerivePort("com.example.beta", beta_port, error));
    std::vector<ManifestEntry> entries{{"com.example.alpha", 1, alpha_port}};
    Hash256 first_hash{};
    CHECK(ComputeManifestHash(entries, first_hash, error));

    CHECK(gate.RequestStart(entries.size()) ==
          runtime::ManifestStartRequestResult::Requested);
    CHECK(gate.StartRequested() && !gate.Frozen() && gate.CanRegister());
    CHECK(gate.RequestStart(entries.size()) ==
          runtime::ManifestStartRequestResult::AlreadyRequested);

    // A later Mod in the same Lua callback can extend the pending manifest.
    entries.push_back({"com.example.beta", 2, beta_port});
    Hash256 combined_hash{};
    CHECK(ComputeManifestHash(entries, combined_hash, error));
    CHECK(combined_hash != first_hash);

    // A failed callback keeps registration open.  The next successful boundary
    // freezes exactly once and rejects all later registrations.
    CHECK(!gate.TryFreezeAfterCallback(false));
    CHECK(gate.CanRegister() && !gate.Frozen());
    CHECK(gate.TryFreezeAfterCallback(true));
    CHECK(gate.Frozen() && !gate.CanRegister());
    CHECK(!gate.TryFreezeAfterCallback(true));
    CHECK(gate.RequestStart(entries.size()) ==
          runtime::ManifestStartRequestResult::AlreadyFrozen);

    gate.Reset();
    CHECK(gate.CanRegister() && !gate.StartRequested() && !gate.Frozen());
    CHECK(gate.RequestStart(1) == runtime::ManifestStartRequestResult::Requested);
    gate.CancelStartRequest();
    CHECK(!gate.StartRequested() && gate.CanRegister() && !gate.Frozen());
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

    std::uint16_t port = 0;
    CHECK(DerivePort("dev.isaacsync.typed-payload-smoke", port, error));
    CHECK(port == 43000);
    CHECK(DerivePort("dev.isaacsync.collision.59", port, error) && port == 54215);
    CHECK(DerivePort("dev.isaacsync.collision.63", port, error) && port == 54215);
    CHECK(DerivePort("a", port, error) && port == 24576);
    CHECK(DerivePort(std::string("\xE4\xBD\xA0\xE5\xA5\xBD", 6), port, error) &&
          port == 26841);
    CHECK(DerivePort(std::string(96, 'x'), port, error) && port == 56708);
    CHECK(!DerivePort("", port, error));
    CHECK(!DerivePort(std::string(97, 'x'), port, error));
    CHECK(!DerivePort(std::string("embedded\0nul", 12), port, error));
    CHECK(!DerivePort(std::string("\xC0\xAF", 2), port, error));
    const std::vector<ManifestEntry> collision_first{{
        "dev.isaacsync.collision.59", 1, 54215}};
    CHECK(ClassifyManifestRegistration(collision_first,
                                       "dev.isaacsync.collision.59", 54215) ==
          ManifestRegistrationCheck::DuplicateSyncId);
    CHECK(ClassifyManifestRegistration(collision_first,
                                       "dev.isaacsync.collision.63", 54215) ==
          ManifestRegistrationCheck::DerivedPortCollision);
    const std::vector<ManifestEntry> collision_second{{
        "dev.isaacsync.collision.63", 9, 54215}};
    CHECK(ClassifyManifestRegistration(collision_second,
                                       "dev.isaacsync.collision.59", 54215) ==
          ManifestRegistrationCheck::DerivedPortCollision);

    const std::array<std::uint64_t, 3> ids{{10, 20, 30}};
    const std::array<std::uint16_t, 3> identity_slots{{0, 1, 2}};
    Hash256 roster_hash{};
    CHECK(ComputeRosterHash(ids.data(), identity_slots.data(), 3, roster_hash));
    static constexpr std::uint8_t expected_roster[32] = {
        0x65,0x6F,0xC5,0x0A,0xB2,0xF8,0x62,0x5A,0x48,0x52,0xC2,0xCC,0xB4,0x5D,0x71,0xE3,
        0xD8,0x45,0x73,0xC5,0xAC,0x59,0x2A,0x25,0x1C,0x32,0x29,0x56,0xB4,0x2E,0x10,0x35,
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

void TestProtocolV5AndLegacyGoldenVectors() {
    const SessionId session = TestSession();
    const CustomFrameOpV2 operation = IntOperation(0x1201, 0x3456, -1234567);
    PacketBuffer packet{};
    CHECK(EncodePacket(MessageKind::FrameBatch, session, 0x1122334455667788ull,
                       0x0102030405060708ull, &operation, sizeof(operation), 0, packet));
    SidecarHeaderV1 header{};
    std::memcpy(&header, packet.bytes.data(), sizeof(header));
    CHECK(header.protocol_version == 5 && header.crc32 == 0x8DDD1A6Bu);
    static_assert(kMaximumWirePacketSize == 312 && sizeof(HelloPayloadV1) == 108);

    PacketBuffer v2 = packet;
    const std::uint16_t version2 = 2;
    const std::uint32_t crc2 = 0xDD36614Eu;
    std::memcpy(v2.bytes.data() + offsetof(SidecarHeaderV1, protocol_version), &version2, 2);
    std::memcpy(v2.bytes.data() + offsetof(SidecarHeaderV1, crc32), &crc2, 4);
    PacketBuffer v3 = packet;
    const std::uint16_t version3 = 3;
    const std::uint32_t crc3 = 0xC0A37299u;
    std::memcpy(v3.bytes.data() + offsetof(SidecarHeaderV1, protocol_version), &version3, 2);
    std::memcpy(v3.bytes.data() + offsetof(SidecarHeaderV1, crc32), &crc3, 4);
    PacketBuffer v1 = packet;
    const std::uint16_t version1 = 1;
    const std::uint32_t crc1 = 0xFB895537u;
    std::memcpy(v1.bytes.data() + offsetof(SidecarHeaderV1, protocol_version), &version1, 2);
    std::memcpy(v1.bytes.data() + offsetof(SidecarHeaderV1, crc32), &crc1, 4);
    PacketBuffer v4 = packet;
    const std::uint16_t version4 = 4;
    const std::uint32_t crc4 = 0x904809BCu;
    std::memcpy(v4.bytes.data() + offsetof(SidecarHeaderV1, protocol_version), &version4, 2);
    std::memcpy(v4.bytes.data() + offsetof(SidecarHeaderV1, crc32), &crc4, 4);
    PacketExpectations expected{&session, 0x1122334455667788ull,
                                0x0102030405060708ull, false};
    DecodedPacket decoded{};
    CHECK(DecodePacket(v1.bytes.data(), v1.size, expected, decoded) == PacketError::Version);
    CHECK(DecodePacket(v2.bytes.data(), v2.size, expected, decoded) == PacketError::Version);
    CHECK(DecodePacket(v3.bytes.data(), v3.size, expected, decoded) == PacketError::Version);
    CHECK(DecodePacket(v4.bytes.data(), v4.size, expected, decoded) == PacketError::Version);
    CHECK(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::None);

    std::array<CustomFrameOpV2, kMaxBatchRecords> records{};
    CHECK(EncodeFrameBatch(session, 10, 1, 500, records.data(), 16, false, packet));
    CHECK(packet.size == kMaximumWirePacketSize);
    expected = {&session, 10, 1, false};
    CHECK(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::None);
    DecodedFrameBatch batch{};
    CHECK(DecodeFrameBatch(decoded, batch) == FrameBatchError::None);
    CHECK(batch.first_frame == 500 && batch.count == 16);

    records[0] = IntOperation(0x1201, 1, 7);
    CHECK(EncodeFrameBatch(session, 10, 2, 600, records.data(), 1, true, packet));
    expected.next_sequence = 2;
    CHECK(DecodePacket(packet.bytes.data(), packet.size, expected, decoded) == PacketError::None);
    CHECK(decoded.header.flags == kPacketFlagSenderCommitted);
    CHECK(!EncodePacket(MessageKind::Hello, session, 10, 3, nullptr, 0,
                        kPacketFlagSenderCommitted, packet));
}

void TestTypedPayloadCanonicalizationAndDecoder() {
    for (const std::int32_t value : {INT32_MIN, -1, 0, 1, INT32_MAX}) {
        const CustomFrameOpV2 operation = IntOperation(0x1201, 7, value);
        CHECK(operation.payload_kind == static_cast<std::uint8_t>(PayloadKind::Int32));
        CHECK((operation.payload_bits >> 32) == 0);
        std::int32_t decoded = 0;
        CHECK(DecodeInt32Payload(operation, decoded) && decoded == value);
    }
    CHECK(IntOperation(0x1201, 7, -1).payload_bits == 0x00000000FFFFFFFFull);

    const std::array<double, 10> floats{{
        0.0,
        0.5,
        -0.5,
        std::numeric_limits<double>::denorm_min(),
        -std::numeric_limits<double>::denorm_min(),
        std::numeric_limits<double>::min(),
        -std::numeric_limits<double>::min(),
        std::numeric_limits<double>::max(),
        -std::numeric_limits<double>::max(),
        1234567.25,
    }};
    for (const double value : floats) {
        const CustomFrameOpV2 operation = FloatOperation(0x1201, 8, value);
        double decoded = 0.0;
        CHECK(DecodeFloat64Payload(operation, decoded));
        CHECK(std::memcmp(&decoded, &value, sizeof(value)) == 0);
    }
    CustomFrameOpV2 normalized{};
    CHECK(MakeFloat64Operation(0x1201, 8, -0.0, normalized));
    CHECK(normalized.payload_bits == 0);
    CHECK(!MakeFloat64Operation(0x1201, 8,
                                std::numeric_limits<double>::infinity(), normalized));
    CHECK(!MakeFloat64Operation(0x1201, 8,
                                -std::numeric_limits<double>::infinity(), normalized));
    CHECK(!MakeFloat64Operation(0x1201, 8,
                                std::numeric_limits<double>::quiet_NaN(), normalized));

    const auto decode_raw = [](const std::array<CustomFrameOpV2, kMaxBatchRecords>& records,
                               std::uint16_t count, std::uint16_t record_size,
                               DecodedFrameBatch& output) {
        std::array<std::uint8_t, sizeof(FrameBatchPrefixV1) +
            sizeof(CustomFrameOpV2) * kMaxBatchRecords> payload{};
        const FrameBatchPrefixV1 prefix{700, count, record_size};
        std::memcpy(payload.data(), &prefix, sizeof(prefix));
        std::memcpy(payload.data() + sizeof(prefix), records.data(),
                    static_cast<std::size_t>(count) * sizeof(CustomFrameOpV2));
        DecodedPacket packet{};
        packet.header.kind = static_cast<std::uint8_t>(MessageKind::FrameBatch);
        packet.payload = payload.data();
        packet.payload_size = static_cast<std::uint16_t>(
            sizeof(prefix) + static_cast<std::size_t>(count) * sizeof(CustomFrameOpV2));
        return DecodeFrameBatch(packet, output);
    };

    std::array<CustomFrameOpV2, kMaxBatchRecords> records{};
    records[0] = FloatOperation(0x1201, 1, 1.5);
    DecodedFrameBatch output{};
    CHECK(decode_raw(records, 1, sizeof(CustomFrameOpV2), output) == FrameBatchError::None);
    CHECK(output.records[0].payload_bits == records[0].payload_bits);
    CHECK(decode_raw(records, 1, 8, output) == FrameBatchError::RecordSize);

    const auto expect_payload_failure = [&](CustomFrameOpV2 invalid) {
        records.fill({});
        records[kMaxBatchRecords - 1] = invalid;
        output = {};
        CHECK(decode_raw(records, kMaxBatchRecords, sizeof(CustomFrameOpV2), output) ==
              FrameBatchError::Payload);
        CHECK(output.count == 0 && output.first_frame == 0);
    };
    CustomFrameOpV2 invalid{};
    invalid.opcode = 1;
    expect_payload_failure(invalid);
    invalid = IntOperation(0x1201, 1, 1);
    invalid.reserved[1] = 1;
    expect_payload_failure(invalid);
    invalid = IntOperation(0x1201, 1, -1);
    invalid.payload_bits |= 1ull << 32;
    expect_payload_failure(invalid);
    invalid = FloatOperation(0x1201, 1, 1.0);
    invalid.payload_kind = 3;
    expect_payload_failure(invalid);
    invalid = FloatOperation(0x1201, 1, 1.0);
    invalid.payload_bits = 0x7FF0000000000000ull;
    expect_payload_failure(invalid);
    invalid.payload_bits = 0xFFF0000000000000ull;
    expect_payload_failure(invalid);
    invalid.payload_bits = 0x7FF8000000000001ull;
    expect_payload_failure(invalid);
    invalid.payload_bits = 0x8000000000000000ull;
    expect_payload_failure(invalid);

    PacketBuffer packet{};
    const SessionId session = TestSession();
    CHECK(!EncodeFrameBatch(session, 10, 1, 700, &invalid, 1, true, packet));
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
    std::array<CustomFrameOpV2, 2> invalid{};
    invalid[1].opcode = 1;
    CHECK(store.InsertBatchAtomic(100, invalid.data(), 2, 100) ==
          FrameStoreResult::InvalidOperation);
    CHECK(store.StateOf(100) == FrameSlotState::Empty);

    std::array<CustomFrameOpV2, 2> valid{{{}, IntOperation(0x1201, 1, -7)}};
    CHECK(store.InsertBatchAtomic(100, valid.data(), 2, 100) == FrameStoreResult::Inserted);
    CHECK(store.Contains(100) && store.Contains(101));
    CHECK(store.InsertBatchAtomic(100, valid.data(), 2, 100) == FrameStoreResult::Duplicate);
    CHECK(store.CanConsume(100));

    store.Reset(150, FrameSlotState::ReceivedRemote);
    const CustomFrameOpV2 float_one = FloatOperation(0x1201, 2, 1.0);
    CHECK(store.Insert(150, float_one, 150) == FrameStoreResult::Inserted);
    CHECK(store.Insert(150, float_one, 150) == FrameStoreResult::Duplicate);
    const CustomFrameOpV2 next_float =
        FloatOperation(0x1201, 2, std::nextafter(1.0, 2.0));
    CHECK(next_float.payload_bits != float_one.payload_bits);
    CHECK(store.Insert(150, next_float, 150) == FrameStoreResult::Conflict);

    LocalFrameSealer sealer;
    sealer.Reset(200);
    CHECK(sealer.Queue(202, IntOperation(0x1201, 3, 9), 200) ==
          FrameStoreResult::Inserted);
    SealedFrameBatch batch{};
    CHECK(sealer.PrepareBatch(203, batch) == FrameStoreResult::Inserted);
    CHECK(batch.count == 4 && IsNoOp(batch.records[0]) && !IsNoOp(batch.records[2]));
    CHECK(sealer.CommitBatch(batch) == FrameStoreResult::Inserted);
    CHECK(sealer.Contains(200) && sealer.Contains(203));
}

void TestLocalFrameSealerFifoQueue() {
    LocalFrameSealer sealer;
    sealer.Reset(100);
    std::uint32_t target = 0;
    CustomFrameOpV2 invalid{};
    invalid.opcode = 1;
    CHECK(sealer.QueueNext(112, invalid, 100, target) ==
          FrameStoreResult::InvalidOperation);
    CHECK(target == UINT32_MAX && sealer.PendingCount() == 0);

    const std::array<CustomFrameOpV2, 3> mod_operations{{
        IntOperation(0x1201, 1, 11),
        FloatOperation(0x2202, 2, 22.5),
        IntOperation(0x3303, 3, 33),
    }};
    for (std::uint32_t index = 0; index < mod_operations.size(); ++index) {
        CHECK(sealer.QueueNext(112, mod_operations[index], 100, target) ==
              FrameStoreResult::Inserted);
        CHECK(target == 112 + index);
    }
    CHECK(sealer.PendingCount() == mod_operations.size());
    SealedFrameBatch mod_batch{};
    CHECK(sealer.PrepareBatch(114, mod_batch) == FrameStoreResult::Inserted);
    CHECK(mod_batch.first_frame == 100 && mod_batch.count == 15);
    for (std::uint32_t index = 0; index < mod_operations.size(); ++index) {
        CHECK(std::memcmp(&mod_batch.records[12 + index], &mod_operations[index],
                          sizeof(CustomFrameOpV2)) == 0);
    }

    sealer.Reset(200);
    for (std::uint32_t index = 0; index < 20; ++index) {
        const CustomFrameOpV2 operation = IntOperation(
            index % 2 == 0 ? 0x1201 : 0x2202,
            static_cast<std::uint16_t>(index), static_cast<std::int32_t>(index));
        CHECK(sealer.QueueNext(200, operation, 200, target) ==
              FrameStoreResult::Inserted);
        CHECK(target == 200 + index);
    }
    SealedFrameBatch first_batch{};
    CHECK(sealer.PrepareBatch(219, first_batch) == FrameStoreResult::Inserted);
    CHECK(first_batch.first_frame == 200 && first_batch.count == kMaxBatchRecords);
    CHECK(sealer.CommitBatch(first_batch) == FrameStoreResult::Inserted);
    CHECK(sealer.NextUnsealedFrame() == 216 && sealer.PendingCount() == 4);
    const CustomFrameOpV2 appended = FloatOperation(0x3303, 20, 20.5);
    CHECK(sealer.QueueNext(213, appended, 201, target) == FrameStoreResult::Inserted);
    CHECK(target == 220 && sealer.PendingCount() == 5);
    SealedFrameBatch second_batch{};
    CHECK(sealer.PrepareBatch(220, second_batch) == FrameStoreResult::Inserted);
    CHECK(second_batch.first_frame == 216 && second_batch.count == 5);
    CHECK(std::memcmp(&second_batch.records[4], &appended, sizeof(appended)) == 0);

    constexpr std::uint32_t capacity_online_frame = 1000;
    constexpr std::uint32_t capacity_earliest_frame =
        capacity_online_frame + kLeadFrames;
    constexpr std::uint32_t capacity_count = kMaxFutureWindow - kLeadFrames + 1u;
    sealer.Reset(capacity_online_frame);
    const CustomFrameOpV2 repeated = IntOperation(0x1201, 1, 1);
    for (std::uint32_t index = 0; index < capacity_count; ++index) {
        CHECK(sealer.QueueNext(capacity_earliest_frame, repeated,
                               capacity_online_frame, target) ==
              FrameStoreResult::Inserted);
        CHECK(target == capacity_earliest_frame + index);
    }
    CHECK(sealer.PendingCount() == capacity_count);
    CHECK(sealer.QueueNext(capacity_earliest_frame, repeated,
                           capacity_online_frame, target) == FrameStoreResult::Window);
    CHECK(target == capacity_online_frame + kMaxFutureWindow + 1u);
    CHECK(sealer.PendingCount() == capacity_count);
    CHECK(sealer.QueueNext(capacity_earliest_frame, repeated,
                           capacity_online_frame + 1u, target) ==
          FrameStoreResult::Inserted);
    CHECK(target == capacity_online_frame + kMaxFutureWindow + 1u);

    const std::uint32_t last_online_frame = UINT32_MAX - kLeadFrames;
    sealer.Reset(last_online_frame);
    std::uint32_t earliest = UINT32_MAX;
    CHECK(ComputeSendTarget(last_online_frame, kLeadFrames,
                            sealer.NextUnsealedFrame(), sealer.Exhausted(), earliest) ==
          FrameStoreResult::Inserted);
    CHECK(earliest == UINT32_MAX);
    CHECK(sealer.QueueNext(earliest, repeated, last_online_frame, target) ==
          FrameStoreResult::Inserted);
    CHECK(target == UINT32_MAX);
    CHECK(sealer.QueueNext(earliest, repeated, last_online_frame, target) ==
          FrameStoreResult::Overflow);
    CHECK(target == UINT32_MAX && sealer.PendingCount() == 1);
    CHECK(ComputeSendTarget(last_online_frame + 1u, kLeadFrames,
                            sealer.NextUnsealedFrame(), sealer.Exhausted(), earliest) ==
          FrameStoreResult::Overflow);
}

void TestDispatcherForAllPeerCounts() {
    for (std::uint16_t count = 2; count <= 4; ++count) {
        std::array<CustomFrameOpV2, kMaximumPeerCount> operations{};
        for (std::uint16_t slot = 0; slot < count; ++slot)
            operations[slot] = slot % 2 == 0
                ? IntOperation(0x1201, static_cast<std::uint16_t>(slot), slot)
                : FloatOperation(0x1201, static_cast<std::uint16_t>(slot), slot + 0.5);
        MockHandlerInvoker invoker;
        MockOriginalDispatch original;
        const auto result = ExecuteDeterministicDispatch(
            77, operations, count, invoker, original, nullptr, 9);
        CHECK(result.error == ErrorCode::None && result.attempted_invocations == count &&
              result.successful_invocations == count);
        CHECK(result.original_result == 10 && original.calls == 1);
        for (std::uint16_t slot = 0; slot < count; ++slot) CHECK(invoker.slots[slot] == slot);
    }

    std::array<CustomFrameOpV2, kMaximumPeerCount> operations{};
    operations[0] = IntOperation(0x1201, 1, 1);
    operations[1] = FloatOperation(0x1201, 1, 2.5);
    operations[2] = IntOperation(0x1201, 1, 3);
    MockHandlerInvoker invoker;
    invoker.failing_slot = 1;
    MockOriginalDispatch original;
    const auto result = ExecuteDeterministicDispatch(
        80, operations, 3, invoker, original, nullptr, 0);
    CHECK(result.error == ErrorCode::DispatchLuaFailure);
    CHECK(result.attempted_invocations == 2 && result.successful_invocations == 1);
    CHECK(invoker.slots.size() == 2 && original.calls == 1);

    operations.fill({});
    MockHandlerInvoker no_op_invoker;
    MockOriginalDispatch no_op_original;
    const auto no_op_result = ExecuteDeterministicDispatch(
        81, operations, 3, no_op_invoker, no_op_original, nullptr, 4);
    CHECK(no_op_result.error == ErrorCode::None &&
          no_op_result.attempted_invocations == 0 &&
          no_op_result.successful_invocations == 0);
    CHECK(no_op_invoker.slots.empty() && no_op_original.calls == 1);
}

void TestGroupHandshakeAndCommittedTraffic() {
    for (std::uint16_t count = 2; count <= 4; ++count) {
        MemoryNetwork network;
        Endpoints endpoints = MakeEndpoints(network, count);
        StartWarmup(network, endpoints);
        CompleteActivation(network, endpoints);
        const CustomFrameOpV2 operation = FloatOperation(0x1201, 1, 44.5);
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
        endpoints[0]->config.capabilities &= ~kCapabilityTypedNumericPayload;
        CHECK(!endpoints[0]->engine.Start(endpoints[0]->config, TestSession(), 1));
        CHECK(endpoints[0]->engine.State() == RuntimeState::FailedPreActive);
    }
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
        const CustomFrameOpV2 operation = IntOperation(0x1201, 1, 1);
        CHECK(endpoints[1]->engine.SendFrameBatchTo(2, 300, &operation, 1, false));
        CHECK(!Pump(network, endpoints));
        CHECK(endpoints[2]->engine.State() == RuntimeState::FailedPreActive);
    }
    {
        MemoryNetwork network;
        Endpoints endpoints = MakeEndpoints(network, 4);
        StartWarmup(network, endpoints);
        CompleteActivation(network, endpoints);
        const CustomFrameOpV2 operation = FloatOperation(0x1201, 1, 5.5);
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

void TestLifecycleControlPackets() {
    {
        MemoryNetwork network;
        auto endpoints = MakeEndpoints(network, 2);
        StartWarmup(network, endpoints);
        CompleteActivation(network, endpoints);
        CHECK(network.pending.empty());
        CHECK(endpoints[0]->engine.AbortForLifecycleReset());
        CHECK(endpoints[0]->engine.AbortForLifecycleReset());
        CHECK(network.pending.size() == 1);
        const auto& packet = network.pending.front().packet;
        CHECK(packet.size >= sizeof(SidecarHeaderV1));
        const auto* header = reinterpret_cast<const SidecarHeaderV1*>(packet.bytes.data());
        CHECK(header->kind == static_cast<std::uint8_t>(MessageKind::Abort));
    }
    {
        MemoryNetwork network;
        auto endpoints = MakeEndpoints(network, 2);
        StartWarmup(network, endpoints);
        CHECK(network.pending.empty());
        CHECK(endpoints[0]->engine.EndGracefully());
        CHECK(endpoints[0]->engine.EndGracefully());
        CHECK(network.pending.size() == 1);
        const auto& packet = network.pending.front().packet;
        const auto* header = reinterpret_cast<const SidecarHeaderV1*>(packet.bytes.data());
        CHECK(header->kind == static_cast<std::uint8_t>(MessageKind::Goodbye));
    }
    {
        MemoryNetwork network;
        Endpoint dormant(network, 0, 2);
        CHECK(dormant.engine.AbortForLifecycleReset());
        CHECK(dormant.engine.EndGracefully());
        CHECK(network.pending.empty());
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

void TestIpcV5Contract() {
    static_assert(kIpcMagic == 0x30315349u && kIpcAbiVersion == 5);
    static_assert(kIpcEventCapacity == 8192);
    static_assert(sizeof(IpcEventV5) == 240);
    static_assert(offsetof(IpcEventV5, operation_frame) == 80);
    static_assert(offsetof(IpcEventV5, recipient_slot) == 88);
    static_assert(offsetof(IpcEventV5, payload_kind) == 96);
    static_assert(offsetof(IpcEventV5, payload_bits) == 104);
    static_assert(offsetof(IpcEventV5, message) == 112);
    static_assert(offsetof(SharedControlBlockV5, send_accepted) == 784);
    static_assert(offsetof(SharedControlBlockV5, peer_count) == 864);
    static_assert(offsetof(SharedControlBlockV5, fanout_retry_count) == 1096);
    static_assert(offsetof(SharedControlBlockV5, last_dispatch_payload_kind) == 1104);
    static_assert(offsetof(SharedControlBlockV5, last_dispatch_payload_bits) == 1112);
    static_assert(offsetof(SharedControlBlockV5, events) == 1120);
    static_assert(sizeof(SharedControlBlockV5) == 1967200);
    static_assert(static_cast<LONG>(ErrorCode::ManifestDerivedPortCollision) == 315);
    static_assert(static_cast<LONG>(ErrorCode::FramePayloadInvalid) == 316);
    static_assert(static_cast<std::uint32_t>(IpcEventType::SyncOriginalDispatchCompleted) == 53);
    static_assert(static_cast<std::uint32_t>(IpcEventType::LuaStateCreated) == 23);
    static_assert(static_cast<std::uint32_t>(IpcEventType::LuaStateClosing) == 24);
    static_assert(static_cast<std::uint32_t>(IpcEventType::LuaStateRetired) == 25);
    const IpcEventV5 event{};
    CHECK(event.payload_kind == 0 && event.reserved_typed_payload == 0 &&
          event.payload_bits == 0);
    wchar_t mapping[64]{};
    BuildIpcMappingName(1234, mapping);
    CHECK(std::wstring(mapping) ==
          L"Local\\IsaacSync." ISAAC_SYNC_WIDEN(ISAAC_SYNC_PRODUCT_VERSION) L".1234");
    CHECK(std::string(runtime::kImplementationRevision) ==
          "typed-payload-derived-port-v5-lua-generation-r2");
    CHECK(HashText(runtime::kImplementationRevision) !=
          HashText("typed-payload-derived-port-v5-r1"));
}

} // namespace

int main() {
    TestPublicationAndRuntimeModules();
    TestLuaNumericAdapter();
    TestLuaCanonicalRootAndLifecycle();
    TestManifestStartGate();
    TestHashesManifestRosterAndTokens();
    TestProtocolV5AndLegacyGoldenVectors();
    TestTypedPayloadCanonicalizationAndDecoder();
    TestRosterCanonicalizationAndStability();
    TestFrameStoreAtomicBatchAndSealer();
    TestLocalFrameSealerFifoQueue();
    TestDispatcherForAllPeerCounts();
    TestGroupHandshakeAndCommittedTraffic();
    TestGroupMismatchEarlyRecordAndFanoutRetry();
    TestLifecycleControlPackets();
    TestMeshTransportAndTombstone();
    TestIpcV5Contract();
    std::cout << "Isaac Sync " << kProductVersion << " native tests passed\n"
              << "  protocol=" << kProtocolVersion << ", maxPeers=" << kMaximumPeerCount << "\n"
              << "  SidecarHeaderV1=" << sizeof(SidecarHeaderV1) << " bytes\n"
              << "  CustomFrameOpV2=" << sizeof(CustomFrameOpV2) << " bytes\n"
              << "  IpcEventV5=" << sizeof(IpcEventV5) << " bytes\n"
              << "  SharedControlBlockV5=" << sizeof(SharedControlBlockV5) << " bytes\n";
    return 0;
}
