#pragma once

#include "active_protocol.hpp"

#include <Windows.h>
#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace isaac_probe {

constexpr std::uint32_t kSharedMagic = 0x50535949u; // IYSP
constexpr std::uint32_t kSharedVersion = 6;
constexpr std::uint32_t kEventCapacity = 4096;
constexpr std::uint32_t kCustomChannel = 0xFD;
constexpr wchar_t kMappingPrefix[] = L"Local\\IsaacSyncProbe.";

enum class ProbeMode : std::uint32_t {
    Passive = 0,
    Active = 1,
    Mapping = 2,
};

enum class DiagnosticStage : LONG {
    Unspecified = 0,
    SinglePlayer = 1,
    OnlineLobbySolo = 2,
    OnlineRosterStable = 3,
    TemporaryDisconnect = 4,
    Recovered = 5,
    ReturnMenu = 6,
    NewOnlineGame = 7,
};

enum class ProbeState : LONG {
    Empty = 0,
    Initializing = 1,
    Running = 2,
    VersionMismatch = 3,
    HookFailure = 4,
    ActiveUnavailable = 5,
    Unloading = 6,
    Unloaded = 7,
};

enum class ActiveCommand : LONG {
    Disarmed = 0,
    Arm = 1,
    Stop = 2,
    Timeout = 3,
};

enum class ActivePhase : LONG {
    Disabled = 0,
    Discovering = 1,
    ReadyDisarmed = 2,
    Handshaking = 3,
    Running = 4,
    Finishing = 5,
    PostObserve = 6,
    Passed = 7,
    Failed = 8,
};

enum class ActiveFailure : LONG {
    None = 0,
    BackendMismatch = 1,
    InterfaceUnavailable = 2,
    VtableOwnerMismatch = 3,
    PeerConflict = 4,
    OriginalChannelConflict = 5,
    OriginalSendFailure = 6,
    SidecarSendFailure = 7,
    SidecarReadFailure = 8,
    PacketSize = 9,
    PacketHeader = 10,
    PacketPeer = 11,
    PacketInstance = 12,
    PacketSequence = 13,
    PacketState = 14,
    PacketCorrelation = 15,
    ManualStop = 16,
    ControllerTimeout = 17,
};

enum class EventType : std::uint32_t {
    ProbeStarted = 1,
    ProbeStopped = 2,
    VersionMismatch = 3,
    HookFailure = 4,
    FrameUpdateEnter = 10,
    FrameUpdateExit = 11,
    DispatchCandidatePre = 12,
    DispatchCandidatePost = 13,
    IdentityMatch = 14,
    LuaPcall = 15,
    DeviceInputSnapshot = 16,
    LuaMarkerRegistered = 17,
    LuaSimulationMarker = 18,
    LuaMarkerUnregistered = 19,
    EosSend = 20,
    EosGetNext = 21,
    EosReceive = 22,
    LobbyMember = 23,
    LobbyMemberCount = 24,
    SteamInterface = 25,
    SteamSend = 26,
    SteamPacketAvailable = 27,
    SteamReceive = 28,
    ActiveReady = 30,
    ActiveArmed = 31,
    SidecarSend = 32,
    SidecarReceive = 33,
    SidecarReject = 34,
    ActiveSummary = 35,
    ActiveDisarmed = 36,
    MappingRoster = 40,
    MappingDevice = 41,
    MappingLuaPlayer = 42,
    LifecycleSignal = 43,
};

#pragma pack(push, 8)

struct alignas(8) ProbeEvent {
    volatile LONG64 sequence;
    LONG64 qpc;
    LONG64 related_sequence;
    std::uint32_t type;
    std::uint32_t thread_id;
    std::uint32_t rva;
    std::uint32_t online_frame;
    std::uint32_t result;
    std::uint32_t channel;
    std::uint32_t reliability;
    std::uint32_t data_length;
    std::uint32_t crc32;
    std::uint32_t related_crc32;
    std::uint32_t related_channel;
    std::uint32_t related_length;
    std::uint32_t value0;
    std::uint32_t value1;
    std::uint32_t value2;
    std::uint32_t value3;
    std::uint32_t pointer0;
    std::uint32_t pointer1;
    std::uint32_t pointer2;
    std::uint8_t prefix[32];
    char peer_a[80];
    char peer_b[80];
    char socket_name[40];
};

struct alignas(8) ActiveSharedState {
    std::uint8_t session_id[16];
    std::uint64_t instance_id;
    std::uint32_t target_ping_count;
    volatile LONG command;
    volatile LONG phase;
    volatile LONG failure;
    std::uint32_t remote_peer_low;
    std::uint32_t remote_peer_high;
    volatile LONG baseline_success_frames;
    volatile LONG baseline_channel0_sends;
    volatile LONG baseline_channel0_receives;
    volatile LONG active_success_frames;
    volatile LONG active_channel0_sends;
    volatile LONG active_channel0_receives;
    volatile LONG post_success_frames;
    volatile LONG post_channel0_sends;
    volatile LONG post_channel0_receives;
    volatile LONG original_nonzero_channels;
    volatile LONG original_send_failures;
    volatile LONG sidecar_send_failures;
    volatile LONG sidecar_rejects;
    volatile LONG pings_sent;
    volatile LONG pings_received;
    volatile LONG pongs_sent;
    volatile LONG pongs_received;
    volatile LONG64 last_tx_sequence;
    volatile LONG64 last_rx_sequence;
    char status[160];
};

struct alignas(8) SharedProbeBuffer {
    std::uint32_t magic;
    std::uint32_t version;
    std::uint32_t event_size;
    std::uint32_t capacity;
    std::uint32_t process_id;
    std::uint32_t mode;
    std::uint32_t module_base;
    volatile LONG diagnostic_stage;
    volatile LONG state;
    volatile LONG64 write_sequence;
    volatile LONG64 overwritten_events;
    char status[160];
    char active_peer[80];
    ActiveSharedState active;
    ProbeEvent events[kEventCapacity];
};

#pragma pack(pop)

inline void BuildMappingName(DWORD process_id, wchar_t (&buffer)[64]) {
    _snwprintf_s(buffer, sizeof(buffer) / sizeof(buffer[0]), _TRUNCATE, L"%s%lu", kMappingPrefix,
                 static_cast<unsigned long>(process_id));
}

inline const char* EventTypeName(EventType type) {
    switch (type) {
    case EventType::ProbeStarted: return "probe_started";
    case EventType::ProbeStopped: return "probe_stopped";
    case EventType::VersionMismatch: return "version_mismatch";
    case EventType::HookFailure: return "hook_failure";
    case EventType::FrameUpdateEnter: return "frame_update_enter";
    case EventType::FrameUpdateExit: return "frame_update_exit";
    case EventType::DispatchCandidatePre: return "dispatch_candidate_pre";
    case EventType::DispatchCandidatePost: return "dispatch_candidate_post";
    case EventType::IdentityMatch: return "identity_match";
    case EventType::LuaPcall: return "lua_pcallk";
    case EventType::DeviceInputSnapshot: return "device_input_snapshot";
    case EventType::LuaMarkerRegistered: return "lua_marker_registered";
    case EventType::LuaSimulationMarker: return "lua_simulation_marker";
    case EventType::LuaMarkerUnregistered: return "lua_marker_unregistered";
    case EventType::EosSend: return "eos_send";
    case EventType::EosGetNext: return "eos_get_next";
    case EventType::EosReceive: return "eos_receive";
    case EventType::LobbyMember: return "lobby_member";
    case EventType::LobbyMemberCount: return "lobby_member_count";
    case EventType::SteamInterface: return "steam_interface";
    case EventType::SteamSend: return "steam_send";
    case EventType::SteamPacketAvailable: return "steam_packet_available";
    case EventType::SteamReceive: return "steam_receive";
    case EventType::ActiveReady: return "active_ready";
    case EventType::ActiveArmed: return "active_armed";
    case EventType::SidecarSend: return "sidecar_send";
    case EventType::SidecarReceive: return "sidecar_receive";
    case EventType::SidecarReject: return "sidecar_reject";
    case EventType::ActiveSummary: return "active_summary";
    case EventType::ActiveDisarmed: return "active_disarmed";
    case EventType::MappingRoster: return "mapping_roster";
    case EventType::MappingDevice: return "mapping_device";
    case EventType::MappingLuaPlayer: return "mapping_lua_player";
    case EventType::LifecycleSignal: return "lifecycle_signal";
    default: return "unknown";
    }
}

inline const char* DiagnosticStageName(DiagnosticStage stage) {
    switch (stage) {
    case DiagnosticStage::Unspecified: return "unspecified";
    case DiagnosticStage::SinglePlayer: return "single_player";
    case DiagnosticStage::OnlineLobbySolo: return "online_lobby_solo";
    case DiagnosticStage::OnlineRosterStable: return "online_roster_stable";
    case DiagnosticStage::TemporaryDisconnect: return "temporary_disconnect";
    case DiagnosticStage::Recovered: return "recovered";
    case DiagnosticStage::ReturnMenu: return "return_menu";
    case DiagnosticStage::NewOnlineGame: return "new_online_game";
    default: return "unknown";
    }
}

static_assert(sizeof(void*) == 4, "probe components must be built for x86");
static_assert(offsetof(SharedProbeBuffer, events) % 8 == 0, "events must be aligned");

} // namespace isaac_probe
