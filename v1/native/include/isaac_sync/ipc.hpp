#pragma once

#include <Windows.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace isaac_sync::v1 {

constexpr std::uint32_t kIpcMagic = 0x31565349u; // ISV1
constexpr std::uint32_t kIpcAbiVersion = 1;
constexpr std::uint32_t kIpcEventCapacity = 1024;
constexpr wchar_t kIpcMappingPrefix[] = L"Local\\IsaacSyncV1.";

enum class RuntimeState : LONG {
    Empty = 0,
    Initializing = 1,
    Dormant = 2,
    Discovering = 3,
    Hello = 4,
    Warmup = 5,
    Active = 6,
    Stopping = 7,
    Stopped = 8,
    FailedPreActive = 9,
    FailedFatal = 10,
    Unloading = 11,
    Unloaded = 12,
};

enum class CompatibilityState : LONG {
    Unknown = 0,
    Checking = 1,
    Ready = 2,
    WaitingForSteam = 3,
    WaitingForRoster = 4,
    Unsupported = 5,
};

enum class ErrorCode : LONG {
    None = 0,
    MappingMissing = 1,
    AbiMismatch = 2,
    TargetImageMismatch = 3,
    UnsupportedArchitecture = 4,
    BuildFingerprintFailed = 5,
    CallsiteMismatch = 6,
    BackendMismatch = 7,
    SteamContextMismatch = 8,
    SteamVtableOwnerMismatch = 9,
    SteamExportsMissing = 10,
    RosterUnavailable = 11,
    RosterShape = 12,
    LocalIdentityMismatch = 13,
    ThirdPartyHook = 14,
    HookInstallFailed = 15,
    ShutdownUnsafe = 16,
    PacketSize = 100,
    PacketHeader = 101,
    PacketSession = 102,
    PacketSender = 103,
    PacketSequence = 104,
    PacketCrc = 105,
    HandshakeMismatch = 106,
    HandshakeState = 107,
    HandshakeActivationFrame = 108,
    TransportFailure = 109,
};

enum class BackendKind : std::uint32_t {
    Unknown = 0,
    Steam = 2,
    Eos = 3,
};

enum class IpcEventType : std::uint32_t {
    RuntimeStateChanged = 1,
    CompatibilityChanged = 2,
    HookInstalled = 3,
    HookRestored = 4,
    SteamContext = 5,
    Roster = 6,
    Error = 7,
    Shutdown = 8,
};

#pragma pack(push, 8)

struct alignas(8) IpcEventV1 {
    volatile LONG64 sequence;
    LONG64 qpc;
    std::uint32_t type;
    std::uint32_t state;
    std::uint32_t error;
    std::uint32_t online_frame;
    std::uint64_t value0;
    std::uint64_t value1;
    char message[128];
};

struct alignas(8) SharedControlBlockV1 {
    std::uint32_t magic;
    std::uint32_t abi_version;
    std::uint32_t struct_size;
    std::uint32_t process_id;
    volatile LONG runtime_state;
    volatile LONG compatibility_state;
    volatile LONG error_code;
    std::uint32_t backend;
    volatile LONG online_frame;
    std::uint32_t flags;
    volatile LONG64 write_sequence;
    volatile LONG64 overwritten_events;
    volatile LONG64 channel_fd_calls;
    std::uint64_t local_peer_token;
    std::uint64_t remote_peer_token;
    std::uint32_t module_base;
    std::uint32_t main_thread_id;
    std::uint8_t build_hash[32];
    char status[192];
    char error_detail[256];
    IpcEventV1 events[kIpcEventCapacity];
};

#pragma pack(pop)

inline void BuildIpcMappingName(DWORD process_id, wchar_t (&buffer)[64]) {
    _snwprintf_s(buffer, sizeof(buffer) / sizeof(buffer[0]), _TRUNCATE, L"%s%lu", kIpcMappingPrefix,
                 static_cast<unsigned long>(process_id));
}

static_assert(sizeof(void*) == 4, "Isaac Sync native code must be built for Win32");
static_assert(sizeof(IpcEventV1) == 176, "IPC event ABI changed");
static_assert(offsetof(SharedControlBlockV1, write_sequence) == 40, "IPC header ABI changed");
static_assert(offsetof(SharedControlBlockV1, events) == 568, "IPC event offset changed");
static_assert(sizeof(SharedControlBlockV1) == 180792, "IPC mapping size changed");

} // namespace isaac_sync::v1
