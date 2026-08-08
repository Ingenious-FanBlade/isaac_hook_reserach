#include "probe_shared.hpp"

#include <TlHelp32.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <vector>

using namespace isaac_probe;

namespace {

constexpr std::uint32_t kFrameCallRva = 0x50B8E5;
constexpr std::uint32_t kDispatchCallRva = 0x5110AB;
constexpr std::uint32_t kIdentityCallRva = 0x50B754;
constexpr std::uint32_t kManagerPointerRva = 0x87169C;
constexpr std::uint32_t kManagerSyncOffset = 0x4B3D8;
constexpr std::uint32_t kDeviceInputStateOffset = 0x380;
constexpr std::uint32_t kDeviceInputStateSize = 0x20;
constexpr std::uint32_t kSteamNetworkingContextRva = 0x85C51C;
constexpr std::uint32_t kSteamNetworkingContextInitRva = 0x676090;
constexpr std::uint32_t kNetworkBackendObjectRva = 0x879A58;
constexpr std::uint32_t kSteamBackendVtableRva = 0x7A2440;
constexpr std::uint32_t kEosBackendVtableRva = 0x7A2530;
constexpr std::uint32_t kActiveBaselineFrames = 60;
constexpr std::uint32_t kActiveBaselinePackets = 30;
constexpr std::uint32_t kActivePostFrames = 60;
constexpr std::uint32_t kActivePostPackets = 30;
constexpr std::uint32_t kMaximumMappingPeers = 4;
constexpr std::uint32_t kInvalidObservation = 0xFFFFFFFFu;

constexpr std::array<std::uint8_t, 5> kFrameCallBytes{{0xE8, 0x96, 0x50, 0x00, 0x00}};
constexpr std::array<std::uint8_t, 5> kDispatchCallBytes{{0xE8, 0x90, 0xC5, 0xFF, 0xFF}};
constexpr std::array<std::uint8_t, 5> kIdentityCallBytes{{0xE8, 0x97, 0xF4, 0xFF, 0xFF}};
constexpr std::array<std::uint8_t, 15> kDispatchFeature{{
    0x6A, 0x00, 0x8B, 0xCF, 0xE8, 0x90, 0xC5, 0xFF, 0xFF,
    0x8B, 0x8F, 0xB0, 0x18, 0x00, 0x00,
}};

struct EosSocketId {
    std::int32_t api_version;
    char socket_name[33];
};

struct EosSendPacketOptionsV3 {
    std::int32_t api_version;
    void* local_user_id;
    void* remote_user_id;
    const EosSocketId* socket_id;
    std::uint8_t channel;
    std::uint8_t padding[3];
    std::uint32_t data_length_bytes;
    const void* data;
    std::int32_t reliability;
    std::int32_t allow_delayed_delivery;
};

struct EosGetNextOptionsV2 {
    std::int32_t api_version;
    void* local_user_id;
    const std::uint8_t* requested_channel;
};

struct EosReceiveOptionsV2 {
    std::int32_t api_version;
    void* local_user_id;
    std::uint32_t max_data_size_bytes;
    const std::uint8_t* requested_channel;
};

struct EosLobbyMemberOptions {
    std::int32_t api_version;
    std::uint32_t member_index;
};

static_assert(sizeof(EosSendPacketOptionsV3) == 36, "unexpected EOS send options layout");
static_assert(sizeof(EosGetNextOptionsV2) == 12, "unexpected EOS get-next options layout");
static_assert(sizeof(EosReceiveOptionsV2) == 16, "unexpected EOS receive options layout");

// The target routine returns bool in x86 AL; the upper EAX bytes are undefined.
using FrameUpdateFn = bool(__thiscall*)(void*);
using DispatchFn = std::uint32_t(__thiscall*)(void*, std::uint32_t);
using IdentityMatchFn = void*(__thiscall*)(void*, const std::uint32_t*);
using EosSendFn = std::int32_t(__stdcall*)(void*, const EosSendPacketOptionsV3*);
using EosGetNextFn = std::int32_t(__stdcall*)(void*, const EosGetNextOptionsV2*, std::uint32_t*);
using EosReceiveFn = std::int32_t(__stdcall*)(void*, const EosReceiveOptionsV2*, void**, EosSocketId*,
                                              std::uint8_t*, void*, std::uint32_t*);
using EosLobbyMemberFn = void*(__stdcall*)(void*, const EosLobbyMemberOptions*);
using EosLobbyMemberCountFn = std::uint32_t(__stdcall*)(void*, const void*);
using EosPuidToStringFn = std::int32_t(__stdcall*)(void*, char*, std::int32_t*);
using LuaPcallkFn = int(__cdecl*)(void*, int, int, int, std::intptr_t, void*);
using LuaCFunction = int(__cdecl*)(void*);
using LuaPushCClosureFn = void(__cdecl*)(void*, LuaCFunction, int);
using LuaPushNilFn = void(__cdecl*)(void*);
using LuaSetGlobalFn = void(__cdecl*)(void*, const char*);
using LuaToIntegerXFn = std::int64_t(__cdecl*)(void*, int, int*);
using SteamContextInitFn = void*(__cdecl*)(void*);
using SteamSendFn = bool(__thiscall*)(void*, std::uint64_t, const void*, std::uint32_t, int, int);
using SteamPacketAvailableFn = bool(__thiscall*)(void*, std::uint32_t*, int);
using SteamReceiveFn = bool(__thiscall*)(void*, void*, std::uint32_t, std::uint32_t*,
                                        std::uint64_t*, int);
using SteamGetHUserFn = std::int32_t(__cdecl*)();
using SteamFindUserInterfaceFn = void*(__cdecl*)(std::int32_t, const char*);
using SteamGetIdFn = std::uint64_t(__cdecl*)(void*);

struct MappingRosterObservation {
    std::array<std::uint64_t, kMaximumMappingPeers> steam_ids{};
    std::array<std::uint32_t, kMaximumMappingPeers> canonical_slots{};
    std::uint32_t peer_count = 0;
    std::uint32_t local_slot = kInvalidObservation;
    std::uint32_t roster_token = 0;
};

struct CallPatch {
    std::uint32_t rva;
    const std::uint8_t* expected;
    std::size_t expected_size;
    void* replacement;
    std::int32_t original_displacement;
    bool installed;
};

struct IatPatch {
    void** slot;
    void* original;
    void* replacement;
    bool installed;
};

struct VtablePatch {
    void** slot;
    void* original;
    void* replacement;
    bool installed;
};

struct RecentReceive {
    LONG64 event_sequence;
    std::uint32_t crc32;
    std::uint32_t channel;
    std::uint32_t length;
    char peer[80];
};

HMODULE g_module = nullptr;
HMODULE g_main_module = nullptr;
std::uint8_t* g_main_base = nullptr;
HANDLE g_mapping = nullptr;
SharedProbeBuffer* g_shared = nullptr;
FrameUpdateFn g_frame_update = nullptr;
DispatchFn g_dispatch = nullptr;
IdentityMatchFn g_identity_match = nullptr;
EosSendFn g_eos_send = nullptr;
EosGetNextFn g_eos_get_next = nullptr;
EosReceiveFn g_eos_receive = nullptr;
EosLobbyMemberFn g_lobby_member = nullptr;
EosLobbyMemberCountFn g_lobby_member_count = nullptr;
EosPuidToStringFn g_puid_to_string = nullptr;
LuaPcallkFn g_lua_pcallk = nullptr;
LuaPushCClosureFn g_lua_pushcclosure = nullptr;
LuaPushNilFn g_lua_pushnil = nullptr;
LuaSetGlobalFn g_lua_setglobal = nullptr;
LuaToIntegerXFn g_lua_tointegerx = nullptr;
SteamContextInitFn g_steam_context_init = nullptr;
SteamSendFn g_steam_send = nullptr;
SteamPacketAvailableFn g_steam_packet_available = nullptr;
SteamReceiveFn g_steam_receive = nullptr;
void* g_steam_interface = nullptr;
volatile LONG g_unloading = 0;
volatile LONG g_shutdown_started = 0;
volatile LONG g_active_hooks = 0;
volatile LONG g_steam_vtable_state = 0;
volatile LONG g_lua_marker_uninstall_requested = 0;
void* g_lua_marker_state = nullptr;
DWORD g_lua_pcall_sequence_tls = TLS_OUT_OF_INDEXES;
RecentReceive g_recent_receive{};
SRWLOCK g_recent_receive_lock = SRWLOCK_INIT;
SRWLOCK g_steam_vtable_lock = SRWLOCK_INIT;
SRWLOCK g_lua_marker_lock = SRWLOCK_INIT;
alignas(8) volatile LONG64 g_active_peer = 0;
volatile LONG g_active_peer_conflict = 0;
std::uint64_t g_active_remote_instance = 0;
std::uint64_t g_active_tx_sequence = 0;
std::uint64_t g_active_rx_sequence = 0;
bool g_active_sent_hello = false;
bool g_active_received_hello = false;
bool g_active_received_hello_ack = false;
bool g_active_sent_fin = false;
bool g_active_received_fin = false;
bool g_active_sent_fin_ack = false;
bool g_active_received_fin_ack = false;
std::uint64_t g_mapping_local_steam_id = 0;
void* g_lifecycle_manager = nullptr;
void* g_lifecycle_lua_state = nullptr;
std::uint32_t g_lifecycle_manager_generation = 0;
std::uint32_t g_lifecycle_lua_generation = 0;
std::uint32_t g_lifecycle_last_frame = kInvalidObservation;
std::uint32_t g_lifecycle_backend = kInvalidObservation;

void EnterHook() { InterlockedIncrement(&g_active_hooks); }
void LeaveHook() { InterlockedDecrement(&g_active_hooks); }

extern "C" bool __fastcall FrameUpdateHook(void* self, void* unused);
extern "C" std::uint32_t __fastcall DispatchHook(void* self, void* unused, std::uint32_t argument);
extern "C" void* __fastcall IdentityMatchHook(void* self, void* unused, const std::uint32_t* key);
std::int32_t __stdcall EosSendHook(void* handle, const EosSendPacketOptionsV3* options);
std::int32_t __stdcall EosGetNextHook(void* handle, const EosGetNextOptionsV2* options,
                                     std::uint32_t* out_size);
std::int32_t __stdcall EosReceiveHook(void* handle, const EosReceiveOptionsV2* options,
                                     void** out_peer, EosSocketId* out_socket, std::uint8_t* out_channel,
                                     void* out_data, std::uint32_t* out_written);
void* __stdcall LobbyMemberHook(void* details, const EosLobbyMemberOptions* options);
std::uint32_t __stdcall LobbyMemberCountHook(void* details, const void* options);
int __cdecl LuaPcallkHook(void* state, int nargs, int nresults, int errfunc,
                         std::intptr_t context, void* continuation);
int __cdecl LuaSimulationMarker(void* state);
void* __cdecl SteamContextInitHook(void* init_data);
extern "C" bool __fastcall SteamSendHook(void* self, void* unused, std::uint64_t remote,
                                         const void* data, std::uint32_t length,
                                         int send_type, int channel);
extern "C" bool __fastcall SteamPacketAvailableHook(void* self, void* unused,
                                                    std::uint32_t* out_size, int channel);
extern "C" bool __fastcall SteamReceiveHook(void* self, void* unused, void* data,
                                            std::uint32_t capacity, std::uint32_t* out_size,
                                            std::uint64_t* out_remote, int channel);
void FailActive(ActiveFailure failure, const char* status);
void MaybePassActive();
void PublishLifecycleObservation(void* sync_manager, void* lua_state,
                                 std::uint32_t source, std::uint32_t call_result = 0);
void PublishMappingObservations(void* sync_manager, std::uint32_t phase);

CallPatch g_call_patches[] = {
    {kFrameCallRva, kFrameCallBytes.data(), kFrameCallBytes.size(),
     reinterpret_cast<void*>(&FrameUpdateHook), 0, false},
    {kDispatchCallRva, kDispatchCallBytes.data(), kDispatchCallBytes.size(),
     reinterpret_cast<void*>(&DispatchHook), 0, false},
    {kIdentityCallRva, kIdentityCallBytes.data(), kIdentityCallBytes.size(),
     reinterpret_cast<void*>(&IdentityMatchHook), 0, false},
};

IatPatch g_iat_patches[7]{};
VtablePatch g_steam_vtable_patches[3]{};

std::uint32_t Crc32(const void* data, std::size_t size) {
    return Crc32Bytes(data, size);
}

std::uint32_t CurrentOnlineFrame() {
    if (!g_main_base) return 0xFFFFFFFFu;
    __try {
        auto manager = *reinterpret_cast<std::uint8_t**>(g_main_base + kManagerPointerRva);
        if (!manager) return 0xFFFFFFFFu;
        return *reinterpret_cast<std::uint32_t*>(manager + kManagerSyncOffset + 0x0C);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0xFFFFFFFFu;
    }
}

std::uint32_t AddressRva(const void* address) {
    const auto value = reinterpret_cast<std::uintptr_t>(address);
    const auto base = reinterpret_cast<std::uintptr_t>(g_main_base);
    if (value < base) return 0;
    const auto delta = value - base;
    return delta <= 0xFFFFFFFFu ? static_cast<std::uint32_t>(delta) : 0;
}

void CopyText(char* destination, std::size_t destination_size, const char* source) {
    if (!destination || destination_size == 0) return;
    destination[0] = '\0';
    if (!source) return;
    strncpy_s(destination, destination_size, source, _TRUNCATE);
}

void PuidToText(void* puid, char (&destination)[80]) {
    destination[0] = '\0';
    if (!puid || !g_puid_to_string) return;
    std::int32_t length = static_cast<std::int32_t>(sizeof(destination));
    __try {
        if (g_puid_to_string(puid, destination, &length) != 0) destination[0] = '\0';
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        destination[0] = '\0';
    }
}

void SteamIdToText(std::uint64_t steam_id, char (&destination)[80]) {
    _snprintf_s(destination, sizeof(destination), _TRUNCATE, "steam:%llu",
                static_cast<unsigned long long>(steam_id));
}

ProbeEvent* BeginEvent(EventType type, std::uint32_t rva = 0) {
    if (!g_shared || InterlockedCompareExchange(&g_unloading, 0, 0) != 0) return nullptr;
    const LONG64 sequence = InterlockedIncrement64(&g_shared->write_sequence);
    auto& event = g_shared->events[static_cast<std::size_t>((sequence - 1) % g_shared->capacity)];
    const LONG64 previous_sequence = event.sequence;
    if (previous_sequence > 0 && sequence - previous_sequence >= g_shared->capacity) {
        InterlockedIncrement64(&g_shared->overwritten_events);
    }
    InterlockedExchange64(&event.sequence, -sequence);
    std::memset(reinterpret_cast<void*>(reinterpret_cast<std::uint8_t*>(&event) + sizeof(event.sequence)),
                0, sizeof(event) - sizeof(event.sequence));
    LARGE_INTEGER qpc{};
    QueryPerformanceCounter(&qpc);
    event.qpc = qpc.QuadPart;
    event.type = static_cast<std::uint32_t>(type);
    event.thread_id = GetCurrentThreadId();
    event.rva = rva;
    event.online_frame = CurrentOnlineFrame();
    event.channel = 0xFFFFFFFFu;
    event.reliability = 0xFFFFFFFFu;
    event.related_channel = 0xFFFFFFFFu;
    return &event;
}

void CommitEvent(ProbeEvent* event) {
    if (!event || !g_shared) return;
    const LONG64 sequence = -event->sequence;
    if (sequence <= 0) return;
    MemoryBarrier();
    InterlockedExchange64(&event->sequence, sequence);
}

void PublishSimple(EventType type, std::uint32_t rva = 0, std::uint32_t result = 0) {
    auto* event = BeginEvent(type, rva);
    if (!event) return;
    event->result = result;
    CommitEvent(event);
}

DWORD FindWindowThreadId() {
    struct Context {
        DWORD process_id;
        DWORD thread_id;
    } context{GetCurrentProcessId(), 0};
    EnumWindows([](HWND window, LPARAM parameter) -> BOOL {
        auto* value = reinterpret_cast<Context*>(parameter);
        DWORD process_id = 0;
        const DWORD thread_id = GetWindowThreadProcessId(window, &process_id);
        if (process_id != value->process_id || GetWindow(window, GW_OWNER) != nullptr) return TRUE;
        value->thread_id = thread_id;
        return FALSE;
    }, reinterpret_cast<LPARAM>(&context));
    return context.thread_id;
}

DWORD FindOldestThreadId() {
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return 0;
    DWORD oldest_thread_id = 0;
    ULONGLONG oldest_creation = ~0ull;
    THREADENTRY32 entry{sizeof(entry)};
    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID != GetCurrentProcessId()) continue;
            HANDLE thread = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ThreadID);
            if (!thread) continue;
            FILETIME creation{}, exit{}, kernel{}, user{};
            if (GetThreadTimes(thread, &creation, &exit, &kernel, &user)) {
                const ULONGLONG value = (static_cast<ULONGLONG>(creation.dwHighDateTime) << 32) |
                                        creation.dwLowDateTime;
                if (value < oldest_creation) {
                    oldest_creation = value;
                    oldest_thread_id = entry.th32ThreadID;
                }
            }
            CloseHandle(thread);
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return oldest_thread_id;
}

void PublishProbeStarted() {
    auto* event = BeginEvent(EventType::ProbeStarted);
    if (!event) return;
    event->value0 = FindWindowThreadId();
    event->value1 = FindOldestThreadId();
    CommitEvent(event);
}

void SetStatus(ProbeState state, const char* text) {
    if (!g_shared) return;
    CopyText(g_shared->status, sizeof(g_shared->status), text);
    InterlockedExchange(&g_shared->state, static_cast<LONG>(state));
}

bool IsMappingMode() {
    return g_shared && g_shared->mode == static_cast<std::uint32_t>(ProbeMode::Mapping);
}

bool ValidateCallSites() {
    const std::size_t patch_count = IsMappingMode() ? 1u : std::size(g_call_patches);
    for (std::size_t index = 0; index < patch_count; ++index) {
        const auto& patch = g_call_patches[index];
        const auto* address = g_main_base + patch.rva;
        if (std::memcmp(address, patch.expected, patch.expected_size) != 0) return false;
    }
    if (!IsMappingMode() &&
        std::memcmp(g_main_base + kDispatchCallRva - 4, kDispatchFeature.data(),
                    kDispatchFeature.size()) != 0) return false;
    return true;
}

bool ValidateActiveSteamBackend() {
    if (!g_main_base) return false;
    __try {
        void* object = *reinterpret_cast<void**>(g_main_base + kNetworkBackendObjectRva);
        void** vtable = object ? *reinterpret_cast<void***>(object) : nullptr;
        return vtable == reinterpret_cast<void**>(g_main_base + kSteamBackendVtableRva);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

std::vector<HANDLE> SuspendOtherThreads() {
    std::vector<HANDLE> threads;
    HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snapshot == INVALID_HANDLE_VALUE) return threads;
    THREADENTRY32 entry{sizeof(entry)};
    if (Thread32First(snapshot, &entry)) {
        do {
            if (entry.th32OwnerProcessID != GetCurrentProcessId() ||
                entry.th32ThreadID == GetCurrentThreadId()) continue;
            HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
            if (!thread) continue;
            if (SuspendThread(thread) == static_cast<DWORD>(-1)) {
                CloseHandle(thread);
                continue;
            }
            threads.push_back(thread);
        } while (Thread32Next(snapshot, &entry));
    }
    CloseHandle(snapshot);
    return threads;
}

void ResumeThreads(std::vector<HANDLE>& threads) {
    for (HANDLE thread : threads) {
        ResumeThread(thread);
        CloseHandle(thread);
    }
    threads.clear();
}

void* DecodeCallTarget(std::uint8_t* call) {
    const auto displacement = *reinterpret_cast<std::int32_t*>(call + 1);
    return call + 5 + displacement;
}

bool InstallCallPatches() {
    if (!ValidateCallSites()) return false;
    g_frame_update = reinterpret_cast<FrameUpdateFn>(DecodeCallTarget(g_main_base + kFrameCallRva));
    if (!IsMappingMode()) {
        g_dispatch = reinterpret_cast<DispatchFn>(DecodeCallTarget(g_main_base + kDispatchCallRva));
        g_identity_match = reinterpret_cast<IdentityMatchFn>(DecodeCallTarget(g_main_base + kIdentityCallRva));
    }

    auto threads = SuspendOtherThreads();
    bool success = true;
    const std::size_t patch_count = IsMappingMode() ? 1u : std::size(g_call_patches);
    for (std::size_t index = 0; index < patch_count; ++index) {
        auto& patch = g_call_patches[index];
        auto* call = g_main_base + patch.rva;
        patch.original_displacement = *reinterpret_cast<std::int32_t*>(call + 1);
        DWORD old_protection = 0;
        if (!VirtualProtect(call + 1, sizeof(std::int32_t), PAGE_EXECUTE_READWRITE, &old_protection)) {
            success = false;
            break;
        }
        const auto next = reinterpret_cast<std::intptr_t>(call + 5);
        const auto target = reinterpret_cast<std::intptr_t>(patch.replacement);
        *reinterpret_cast<std::int32_t*>(call + 1) = static_cast<std::int32_t>(target - next);
        DWORD ignored = 0;
        VirtualProtect(call + 1, sizeof(std::int32_t), old_protection, &ignored);
        FlushInstructionCache(GetCurrentProcess(), call, 5);
        patch.installed = true;
    }
    ResumeThreads(threads);
    return success;
}

void RestoreCallPatches() {
    auto threads = SuspendOtherThreads();
    for (auto& patch : g_call_patches) {
        if (!patch.installed) continue;
        auto* call = g_main_base + patch.rva;
        DWORD old_protection = 0;
        if (VirtualProtect(call + 1, sizeof(std::int32_t), PAGE_EXECUTE_READWRITE, &old_protection)) {
            *reinterpret_cast<std::int32_t*>(call + 1) = patch.original_displacement;
            DWORD ignored = 0;
            VirtualProtect(call + 1, sizeof(std::int32_t), old_protection, &ignored);
            FlushInstructionCache(GetCurrentProcess(), call, 5);
        }
        patch.installed = false;
    }
    ResumeThreads(threads);
}

void** FindIatSlot(HMODULE module, const char* substring) {
    auto* base = reinterpret_cast<std::uint8_t*>(module);
    auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return nullptr;
    const auto directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!directory.VirtualAddress) return nullptr;
    auto* descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + directory.VirtualAddress);
    for (; descriptor->Name; ++descriptor) {
        auto* original = descriptor->OriginalFirstThunk
            ? reinterpret_cast<IMAGE_THUNK_DATA32*>(base + descriptor->OriginalFirstThunk)
            : reinterpret_cast<IMAGE_THUNK_DATA32*>(base + descriptor->FirstThunk);
        auto* thunk = reinterpret_cast<IMAGE_THUNK_DATA32*>(base + descriptor->FirstThunk);
        for (; original->u1.AddressOfData; ++original, ++thunk) {
            if (IMAGE_SNAP_BY_ORDINAL32(original->u1.Ordinal)) continue;
            auto* import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + original->u1.AddressOfData);
            const char* name = reinterpret_cast<const char*>(import->Name);
            if (std::strstr(name, substring)) return reinterpret_cast<void**>(&thunk->u1.Function);
        }
    }
    return nullptr;
}

bool InstallIatPatch(std::size_t index, const char* name, void* replacement, void** original_out) {
    auto* slot = FindIatSlot(g_main_module, name);
    if (!slot) return false;
    DWORD old_protection = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_protection)) return false;
    void* original = InterlockedExchangePointer(slot, replacement);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), old_protection, &ignored);
    g_iat_patches[index] = {slot, original, replacement, true};
    *original_out = original;
    return true;
}

void RestoreIatPatches() {
    for (auto& patch : g_iat_patches) {
        if (!patch.installed || !patch.slot) continue;
        DWORD old_protection = 0;
        if (VirtualProtect(patch.slot, sizeof(void*), PAGE_READWRITE, &old_protection)) {
            if (*patch.slot == patch.replacement) InterlockedExchangePointer(patch.slot, patch.original);
            DWORD ignored = 0;
            VirtualProtect(patch.slot, sizeof(void*), old_protection, &ignored);
        }
        patch.installed = false;
    }
}

bool InstallIatPatches() {
    if (IsMappingMode()) {
        return InstallIatPatch(5, "lua_pcallk", reinterpret_cast<void*>(&LuaPcallkHook),
                               reinterpret_cast<void**>(&g_lua_pcallk));
    }
    bool success = true;
    success &= InstallIatPatch(0, "EOS_P2P_SendPacket", reinterpret_cast<void*>(&EosSendHook),
                               reinterpret_cast<void**>(&g_eos_send));
    success &= InstallIatPatch(1, "EOS_P2P_GetNextReceivedPacketSize",
                               reinterpret_cast<void*>(&EosGetNextHook),
                               reinterpret_cast<void**>(&g_eos_get_next));
    success &= InstallIatPatch(2, "EOS_P2P_ReceivePacket", reinterpret_cast<void*>(&EosReceiveHook),
                               reinterpret_cast<void**>(&g_eos_receive));
    success &= InstallIatPatch(3, "EOS_LobbyDetails_GetMemberByIndex",
                               reinterpret_cast<void*>(&LobbyMemberHook),
                               reinterpret_cast<void**>(&g_lobby_member));
    success &= InstallIatPatch(4, "EOS_LobbyDetails_GetMemberCount",
                               reinterpret_cast<void*>(&LobbyMemberCountHook),
                               reinterpret_cast<void**>(&g_lobby_member_count));
    success &= InstallIatPatch(5, "lua_pcallk", reinterpret_cast<void*>(&LuaPcallkHook),
                               reinterpret_cast<void**>(&g_lua_pcallk));
    success &= InstallIatPatch(6, "SteamInternal_ContextInit",
                               reinterpret_cast<void*>(&SteamContextInitHook),
                               reinterpret_cast<void**>(&g_steam_context_init));
    return success;
}

bool IsExecutableAddress(void* address) {
    if (!address) return false;
    MEMORY_BASIC_INFORMATION info{};
    if (!VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT) return false;
    const DWORD protection = info.Protect & 0xFFu;
    return protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ ||
           protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
}

bool ResolveSteamVtable(void* context, void** interface_out, void*** vtable_out) {
    __try {
        void* interface_pointer = context ? *reinterpret_cast<void**>(context) : nullptr;
        void** vtable = interface_pointer ? *reinterpret_cast<void***>(interface_pointer) : nullptr;
        if (!vtable || !IsExecutableAddress(vtable[0]) || !IsExecutableAddress(vtable[1]) ||
            !IsExecutableAddress(vtable[2])) return false;
        *interface_out = interface_pointer;
        *vtable_out = vtable;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool IsActiveMode() {
    return g_shared && g_shared->mode == static_cast<std::uint32_t>(ProbeMode::Active);
}

bool IsAddressOwnedByModule(void* address, const wchar_t* expected_name) {
    HMODULE owner = nullptr;
    if (!address || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCWSTR>(address), &owner)) {
        return false;
    }
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(owner, path, static_cast<DWORD>(std::size(path)));
    if (!length || length >= std::size(path)) return false;
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return _wcsicmp(name, expected_name) == 0;
}

bool InstallSteamVtablePatches(void* context) {
    if (!context || InterlockedCompareExchange(&g_unloading, 0, 0) != 0) return false;
    AcquireSRWLockExclusive(&g_steam_vtable_lock);
    const LONG previous = InterlockedCompareExchange(&g_steam_vtable_state, 0, 0);
    if (previous != 0) {
        ReleaseSRWLockExclusive(&g_steam_vtable_lock);
        return previous == 2;
    }
    InterlockedExchange(&g_steam_vtable_state, 1);

    void* interface_pointer = nullptr;
    void** vtable = nullptr;
    if (!ResolveSteamVtable(context, &interface_pointer, &vtable)) {
        if (IsActiveMode()) FailActive(ActiveFailure::InterfaceUnavailable,
                                       "SteamNetworking006 interface could not be resolved");
        InterlockedExchange(&g_steam_vtable_state, -1);
        ReleaseSRWLockExclusive(&g_steam_vtable_lock);
        return false;
    }

    if (IsActiveMode() &&
        (!IsAddressOwnedByModule(vtable[0], L"steamclient.dll") ||
         !IsAddressOwnedByModule(vtable[1], L"steamclient.dll") ||
         !IsAddressOwnedByModule(vtable[2], L"steamclient.dll"))) {
        FailActive(ActiveFailure::VtableOwnerMismatch,
                   "SteamNetworking006 vtable is not owned by steamclient.dll");
        InterlockedExchange(&g_steam_vtable_state, -1);
        ReleaseSRWLockExclusive(&g_steam_vtable_lock);
        return false;
    }

    auto threads = SuspendOtherThreads();
    DWORD old_protection = 0;
    if (!VirtualProtect(vtable, sizeof(void*) * 3, PAGE_READWRITE, &old_protection)) {
        ResumeThreads(threads);
        InterlockedExchange(&g_steam_vtable_state, -1);
        ReleaseSRWLockExclusive(&g_steam_vtable_lock);
        return false;
    }

    g_steam_send = reinterpret_cast<SteamSendFn>(vtable[0]);
    g_steam_packet_available = reinterpret_cast<SteamPacketAvailableFn>(vtable[1]);
    g_steam_receive = reinterpret_cast<SteamReceiveFn>(vtable[2]);
    g_steam_interface = interface_pointer;
    g_steam_vtable_patches[0] = {&vtable[0], vtable[0], reinterpret_cast<void*>(&SteamSendHook), true};
    g_steam_vtable_patches[1] = {&vtable[1], vtable[1],
                                 reinterpret_cast<void*>(&SteamPacketAvailableHook), true};
    g_steam_vtable_patches[2] = {&vtable[2], vtable[2], reinterpret_cast<void*>(&SteamReceiveHook), true};
    InterlockedExchangePointer(&vtable[0], reinterpret_cast<void*>(&SteamSendHook));
    InterlockedExchangePointer(&vtable[1], reinterpret_cast<void*>(&SteamPacketAvailableHook));
    InterlockedExchangePointer(&vtable[2], reinterpret_cast<void*>(&SteamReceiveHook));
    DWORD ignored = 0;
    VirtualProtect(vtable, sizeof(void*) * 3, old_protection, &ignored);
    ResumeThreads(threads);
    InterlockedExchange(&g_steam_vtable_state, 2);
    ReleaseSRWLockExclusive(&g_steam_vtable_lock);

    auto* event = BeginEvent(EventType::SteamInterface, kSteamNetworkingContextRva);
    if (event) {
        event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(context));
        event->pointer1 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(interface_pointer));
        event->pointer2 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(vtable));
        CommitEvent(event);
    }
    return true;
}

void RestoreSteamVtablePatches() {
    AcquireSRWLockExclusive(&g_steam_vtable_lock);
    if (InterlockedCompareExchange(&g_steam_vtable_state, 0, 0) != 2) {
        ReleaseSRWLockExclusive(&g_steam_vtable_lock);
        return;
    }
    auto threads = SuspendOtherThreads();
    for (auto& patch : g_steam_vtable_patches) {
        if (!patch.installed || !patch.slot) continue;
        DWORD old_protection = 0;
        if (VirtualProtect(patch.slot, sizeof(void*), PAGE_READWRITE, &old_protection)) {
            if (*patch.slot == patch.replacement) {
                InterlockedExchangePointer(patch.slot, patch.original);
            }
            DWORD ignored = 0;
            VirtualProtect(patch.slot, sizeof(void*), old_protection, &ignored);
        }
        patch.installed = false;
    }
    ResumeThreads(threads);
    InterlockedExchange(&g_steam_vtable_state, 0);
    g_steam_interface = nullptr;
    ReleaseSRWLockExclusive(&g_steam_vtable_lock);
}

void ResolveEosHelpers() {
    HMODULE eos = GetModuleHandleW(L"EOSSDK-Win32-Shipping.dll");
    if (!eos) return;
    g_puid_to_string = reinterpret_cast<EosPuidToStringFn>(
        GetProcAddress(eos, "_EOS_ProductUserId_ToString@12"));
    if (!g_puid_to_string) {
        g_puid_to_string = reinterpret_cast<EosPuidToStringFn>(
            GetProcAddress(eos, "EOS_ProductUserId_ToString"));
    }
}

bool ResolveLuaHelpers() {
    HMODULE lua = GetModuleHandleW(L"Lua5.3.3r.dll");
    if (!lua) return false;
    g_lua_pushcclosure = reinterpret_cast<LuaPushCClosureFn>(
        GetProcAddress(lua, "lua_pushcclosure"));
    g_lua_pushnil = reinterpret_cast<LuaPushNilFn>(GetProcAddress(lua, "lua_pushnil"));
    g_lua_setglobal = reinterpret_cast<LuaSetGlobalFn>(GetProcAddress(lua, "lua_setglobal"));
    g_lua_tointegerx = reinterpret_cast<LuaToIntegerXFn>(
        GetProcAddress(lua, "lua_tointegerx"));
    return g_lua_pushcclosure && g_lua_pushnil && g_lua_setglobal && g_lua_tointegerx;
}

bool EnsureLuaMarkerRegistered(void* state) {
    if (!state || InterlockedCompareExchange(&g_lua_marker_uninstall_requested, 0, 0) != 0) {
        return false;
    }
    AcquireSRWLockExclusive(&g_lua_marker_lock);
    if (g_lua_marker_state == state) {
        ReleaseSRWLockExclusive(&g_lua_marker_lock);
        return true;
    }
    // Only register in the first active game Lua state. This keeps unload cleanup deterministic.
    if (g_lua_marker_state != nullptr) {
        ReleaseSRWLockExclusive(&g_lua_marker_lock);
        return false;
    }
    bool success = false;
    __try {
        g_lua_pushcclosure(state, &LuaSimulationMarker, 0);
        g_lua_setglobal(state, "IsaacSyncProbeMark");
        g_lua_marker_state = state;
        success = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        success = false;
    }
    ReleaseSRWLockExclusive(&g_lua_marker_lock);
    if (success) {
        auto* event = BeginEvent(EventType::LuaMarkerRegistered);
        if (event) {
            if (!IsMappingMode()) {
                event->pointer0 =
                    static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(state));
            }
            CommitEvent(event);
        }
    }
    return success;
}

bool UnregisterLuaMarker(void* state) {
    if (!state) return false;
    AcquireSRWLockExclusive(&g_lua_marker_lock);
    if (g_lua_marker_state != state) {
        ReleaseSRWLockExclusive(&g_lua_marker_lock);
        return false;
    }
    bool success = false;
    __try {
        g_lua_pushnil(state);
        g_lua_setglobal(state, "IsaacSyncProbeMark");
        g_lua_marker_state = nullptr;
        success = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        success = false;
    }
    ReleaseSRWLockExclusive(&g_lua_marker_lock);
    if (success) {
        auto* event = BeginEvent(EventType::LuaMarkerUnregistered);
        if (event) {
            if (!IsMappingMode()) {
                event->pointer0 =
                    static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(state));
            }
            CommitEvent(event);
        }
    }
    return success;
}

bool HasRegisteredLuaMarker() {
    AcquireSRWLockShared(&g_lua_marker_lock);
    const bool registered = g_lua_marker_state != nullptr;
    ReleaseSRWLockShared(&g_lua_marker_lock);
    return registered;
}

void FillPacketEvent(ProbeEvent* event, const EosSocketId* socket_id, const void* data,
                     std::uint32_t length) {
    if (!event) return;
    event->data_length = length;
    __try {
        if (socket_id) CopyText(event->socket_name, sizeof(event->socket_name), socket_id->socket_name);
        if (data && length) {
            event->crc32 = Crc32(data, length);
            const auto prefix_size = (std::min)(static_cast<std::size_t>(length), sizeof(event->prefix));
            std::memcpy(event->prefix, data, prefix_size);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        event->result = 0xFFFFFFFFu;
    }
}

void RecordRecentReceive(const ProbeEvent& event) {
    AcquireSRWLockExclusive(&g_recent_receive_lock);
    g_recent_receive.event_sequence = event.sequence;
    g_recent_receive.crc32 = event.crc32;
    g_recent_receive.channel = event.channel;
    g_recent_receive.length = event.data_length;
    CopyText(g_recent_receive.peer, sizeof(g_recent_receive.peer), event.peer_b);
    ReleaseSRWLockExclusive(&g_recent_receive_lock);
}

bool CopyRecentReceive(RecentReceive& copy) {
    AcquireSRWLockShared(&g_recent_receive_lock);
    copy.event_sequence = g_recent_receive.event_sequence;
    copy.crc32 = g_recent_receive.crc32;
    copy.channel = g_recent_receive.channel;
    copy.length = g_recent_receive.length;
    CopyText(copy.peer, sizeof(copy.peer), g_recent_receive.peer);
    ReleaseSRWLockShared(&g_recent_receive_lock);
    return copy.event_sequence > 0;
}

ActivePhase CurrentActivePhase() {
    if (!g_shared) return ActivePhase::Disabled;
    return static_cast<ActivePhase>(InterlockedCompareExchange(&g_shared->active.phase, 0, 0));
}

void SetActiveStatus(ActivePhase phase, const char* status) {
    if (!g_shared) return;
    CopyText(g_shared->active.status, sizeof(g_shared->active.status), status);
    InterlockedExchange(&g_shared->active.phase, static_cast<LONG>(phase));
}

void PublishActiveSummary(std::uint32_t result) {
    auto* event = BeginEvent(EventType::ActiveSummary, kFrameCallRva);
    if (!event || !g_shared) return;
    event->result = result;
    event->value0 = static_cast<std::uint32_t>(g_shared->active.pings_sent);
    event->value1 = static_cast<std::uint32_t>(g_shared->active.pings_received);
    event->value2 = static_cast<std::uint32_t>(g_shared->active.pongs_sent);
    event->value3 = static_cast<std::uint32_t>(g_shared->active.pongs_received);
    event->related_sequence = g_shared->active.last_rx_sequence;
    CommitEvent(event);
}

void FailActive(ActiveFailure failure, const char* status) {
    if (!IsActiveMode() || !g_shared) return;
    if (InterlockedCompareExchange(&g_shared->active.failure, static_cast<LONG>(failure),
                                   static_cast<LONG>(ActiveFailure::None)) !=
        static_cast<LONG>(ActiveFailure::None)) {
        return;
    }
    InterlockedExchange(&g_shared->active.command, static_cast<LONG>(ActiveCommand::Disarmed));
    InterlockedIncrement(&g_shared->active.sidecar_rejects);
    SetActiveStatus(ActivePhase::Failed, status);
    auto* event = BeginEvent(EventType::SidecarReject, kFrameCallRva);
    if (event) {
        event->result = static_cast<std::uint32_t>(failure);
        event->channel = kCustomChannel;
        event->reliability = 2;
        CommitEvent(event);
    }
    PublishActiveSummary(static_cast<std::uint32_t>(failure));
}

void PublishActivePacketEvent(EventType type, const ActivePacket& packet,
                              std::uint64_t remote, bool result) {
    auto* event = BeginEvent(type, kFrameCallRva);
    if (!event) return;
    event->result = result ? 1u : 0u;
    event->channel = kCustomChannel;
    event->reliability = 2;
    event->data_length = sizeof(packet);
    event->crc32 = packet.crc32;
    event->related_sequence = static_cast<LONG64>(packet.tx_sequence);
    event->value0 = packet.kind;
    event->value1 = static_cast<std::uint32_t>(packet.correlation);
    event->value2 = static_cast<std::uint32_t>(packet.correlation >> 32);
    event->value3 = packet.target_ping_count;
    event->pointer0 = packet.sender_online_frame;
    SteamIdToText(remote, event->peer_b);
    std::memcpy(event->prefix, &packet, sizeof(event->prefix));
    CommitEvent(event);
}

void ObserveActivePeer(std::uint64_t remote) {
    if (!IsActiveMode() || !remote || !g_shared) return;
    const LONG64 candidate = static_cast<LONG64>(remote);
    LONG64 current = InterlockedCompareExchange64(&g_active_peer, 0, 0);
    if (!current) {
        current = InterlockedCompareExchange64(&g_active_peer, candidate, 0);
        if (!current) current = candidate;
    }
    if (current != candidate) {
        InterlockedExchange(&g_active_peer_conflict, 1);
        FailActive(ActiveFailure::PeerConflict,
                   "more than one Steam peer was observed on original channel 0");
        return;
    }
    g_shared->active.remote_peer_low = static_cast<std::uint32_t>(remote);
    g_shared->active.remote_peer_high = static_cast<std::uint32_t>(remote >> 32);
}

void MaybeMarkActiveReady() {
    if (!IsActiveMode() || !g_shared || CurrentActivePhase() != ActivePhase::Discovering) return;
    if (!g_steam_interface || InterlockedCompareExchange(&g_steam_vtable_state, 0, 0) != 2 ||
        InterlockedCompareExchange64(&g_active_peer, 0, 0) == 0 ||
        InterlockedCompareExchange(&g_active_peer_conflict, 0, 0) != 0) {
        return;
    }
    auto& active = g_shared->active;
    if (active.baseline_success_frames < static_cast<LONG>(kActiveBaselineFrames) ||
        active.baseline_channel0_sends < static_cast<LONG>(kActiveBaselinePackets) ||
        active.baseline_channel0_receives < static_cast<LONG>(kActiveBaselinePackets) ||
        active.original_nonzero_channels != 0 || active.original_send_failures != 0) {
        return;
    }
    SetActiveStatus(ActivePhase::ReadyDisarmed,
                    "READY-DISARMED: one Steam peer found; channel 0 baseline passed");
    auto* event = BeginEvent(EventType::ActiveReady, kFrameCallRva);
    if (event) {
        event->value0 = active.remote_peer_low;
        event->value1 = active.remote_peer_high;
        event->value2 = active.baseline_success_frames;
        event->value3 = active.baseline_channel0_sends;
        CommitEvent(event);
    }
}

void RecordOriginalChannel0(bool send, bool success) {
    if (!IsActiveMode() || !g_shared) return;
    auto& active = g_shared->active;
    const ActivePhase phase = CurrentActivePhase();
    if (phase == ActivePhase::Disabled || phase == ActivePhase::Passed ||
        phase == ActivePhase::Failed) return;
    if (!success) {
        if (send) {
            InterlockedIncrement(&active.original_send_failures);
            FailActive(ActiveFailure::OriginalSendFailure,
                       "an original Steam channel 0 send failed during active validation");
        }
        return;
    }
    if (phase == ActivePhase::Discovering) {
        InterlockedIncrement(send ? &active.baseline_channel0_sends
                                  : &active.baseline_channel0_receives);
        MaybeMarkActiveReady();
    } else if (phase == ActivePhase::Handshaking || phase == ActivePhase::Running ||
               phase == ActivePhase::Finishing) {
        InterlockedIncrement(send ? &active.active_channel0_sends
                                  : &active.active_channel0_receives);
    } else if (phase == ActivePhase::PostObserve) {
        InterlockedIncrement(send ? &active.post_channel0_sends
                                  : &active.post_channel0_receives);
        MaybePassActive();
    }
}

bool OriginalPayloadHasSidecarMagic(const void* data, std::uint32_t length) {
    if (!data || length < sizeof(kActiveMagic)) return false;
    __try {
        return std::memcmp(data, kActiveMagic, sizeof(kActiveMagic)) == 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

void ResetActiveExchange() {
    g_active_remote_instance = 0;
    g_active_tx_sequence = 0;
    g_active_rx_sequence = 0;
    g_active_sent_hello = false;
    g_active_received_hello = false;
    g_active_received_hello_ack = false;
    g_active_sent_fin = false;
    g_active_received_fin = false;
    g_active_sent_fin_ack = false;
    g_active_received_fin_ack = false;
    auto& active = g_shared->active;
    InterlockedExchange(&active.pings_sent, 0);
    InterlockedExchange(&active.pings_received, 0);
    InterlockedExchange(&active.pongs_sent, 0);
    InterlockedExchange(&active.pongs_received, 0);
    InterlockedExchange(&active.active_success_frames, 0);
    InterlockedExchange(&active.active_channel0_sends, 0);
    InterlockedExchange(&active.active_channel0_receives, 0);
    InterlockedExchange(&active.post_success_frames, 0);
    InterlockedExchange(&active.post_channel0_sends, 0);
    InterlockedExchange(&active.post_channel0_receives, 0);
    InterlockedExchange64(&active.last_tx_sequence, 0);
    InterlockedExchange64(&active.last_rx_sequence, 0);
}

bool SendActivePacket(ActivePacketKind kind, std::uint64_t correlation) {
    if (!g_shared || !g_steam_interface || !g_steam_send) {
        FailActive(ActiveFailure::InterfaceUnavailable,
                   "SteamNetworking006 is unavailable for sidecar send");
        return false;
    }
    const std::uint64_t sequence = ++g_active_tx_sequence;
    ActivePacket packet = BuildActivePacket(kind, g_shared->active.session_id,
                                            g_shared->active.instance_id, sequence, correlation,
                                            g_shared->active.target_ping_count,
                                            CurrentOnlineFrame());
    const std::uint64_t peer = static_cast<std::uint64_t>(
        InterlockedCompareExchange64(&g_active_peer, 0, 0));
    const bool result = g_steam_send(g_steam_interface, peer, &packet, sizeof(packet), 2,
                                     static_cast<int>(kCustomChannel));
    InterlockedExchange64(&g_shared->active.last_tx_sequence, static_cast<LONG64>(sequence));
    PublishActivePacketEvent(EventType::SidecarSend, packet, peer, result);
    if (!result) {
        InterlockedIncrement(&g_shared->active.sidecar_send_failures);
        FailActive(ActiveFailure::SidecarSendFailure,
                   "Steam rejected a channel 0xFD sidecar send");
        return false;
    }
    switch (kind) {
    case ActivePacketKind::Hello: g_active_sent_hello = true; break;
    case ActivePacketKind::Ping: InterlockedIncrement(&g_shared->active.pings_sent); break;
    case ActivePacketKind::Pong: InterlockedIncrement(&g_shared->active.pongs_sent); break;
    case ActivePacketKind::Fin: g_active_sent_fin = true; break;
    case ActivePacketKind::FinAck: g_active_sent_fin_ack = true; break;
    default: break;
    }
    return true;
}

void MaybeFinishActiveExchange();

void HandleActivePacket(const ActivePacket& packet, std::uint64_t remote) {
    if (!g_shared || CurrentActivePhase() == ActivePhase::Failed) return;
    if (remote != static_cast<std::uint64_t>(InterlockedCompareExchange64(&g_active_peer, 0, 0))) {
        FailActive(ActiveFailure::PacketPeer, "channel 0xFD packet came from an unexpected Steam peer");
        return;
    }
    if (!ValidateActivePacket(packet, g_shared->active.session_id,
                              g_shared->active.target_ping_count)) {
        FailActive(ActiveFailure::PacketHeader,
                   "channel 0xFD packet failed magic/version/session/CRC validation");
        return;
    }
    if (packet.tx_sequence != g_active_rx_sequence + 1) {
        FailActive(ActiveFailure::PacketSequence,
                   "channel 0xFD txSequence was duplicated, missing, or out of order");
        return;
    }
    if (g_active_remote_instance == 0) {
        if (static_cast<ActivePacketKind>(packet.kind) != ActivePacketKind::Hello ||
            packet.tx_sequence != 1 || packet.sender_instance_id == 0 ||
            packet.sender_instance_id == g_shared->active.instance_id) {
            FailActive(ActiveFailure::PacketInstance,
                       "first channel 0xFD packet did not identify a distinct remote instance");
            return;
        }
        g_active_remote_instance = packet.sender_instance_id;
    } else if (packet.sender_instance_id != g_active_remote_instance) {
        FailActive(ActiveFailure::PacketInstance,
                   "channel 0xFD sender instance changed during the session");
        return;
    }

    g_active_rx_sequence = packet.tx_sequence;
    InterlockedExchange64(&g_shared->active.last_rx_sequence,
                          static_cast<LONG64>(packet.tx_sequence));
    PublishActivePacketEvent(EventType::SidecarReceive, packet, remote, true);

    const auto kind = static_cast<ActivePacketKind>(packet.kind);
    const ActivePhase phase = CurrentActivePhase();
    switch (kind) {
    case ActivePacketKind::Hello:
        if (phase != ActivePhase::Handshaking || g_active_received_hello || packet.correlation != 0) {
            FailActive(ActiveFailure::PacketState, "HELLO arrived outside the handshake state");
            return;
        }
        g_active_received_hello = true;
        if (!SendActivePacket(ActivePacketKind::HelloAck, packet.sender_instance_id)) return;
        break;
    case ActivePacketKind::HelloAck:
        if (phase != ActivePhase::Handshaking || !g_active_sent_hello ||
            packet.correlation != g_shared->active.instance_id || g_active_received_hello_ack) {
            FailActive(ActiveFailure::PacketCorrelation, "HELLO_ACK correlation was invalid");
            return;
        }
        g_active_received_hello_ack = true;
        break;
    case ActivePacketKind::Ping: {
        if (phase != ActivePhase::Running && phase != ActivePhase::Finishing) {
            FailActive(ActiveFailure::PacketState, "PING arrived before handshake completion");
            return;
        }
        const std::uint64_t expected = static_cast<std::uint64_t>(g_shared->active.pings_received) + 1;
        if (packet.correlation != expected || expected > g_shared->active.target_ping_count) {
            FailActive(ActiveFailure::PacketCorrelation, "PING nonce was duplicated or non-contiguous");
            return;
        }
        InterlockedIncrement(&g_shared->active.pings_received);
        if (!SendActivePacket(ActivePacketKind::Pong, packet.correlation)) return;
        break;
    }
    case ActivePacketKind::Pong: {
        if (phase != ActivePhase::Running && phase != ActivePhase::Finishing) {
            FailActive(ActiveFailure::PacketState, "PONG arrived before handshake completion");
            return;
        }
        const std::uint64_t expected = static_cast<std::uint64_t>(g_shared->active.pongs_received) + 1;
        if (packet.correlation != expected || expected > static_cast<std::uint64_t>(g_shared->active.pings_sent)) {
            FailActive(ActiveFailure::PacketCorrelation, "PONG did not match an outstanding PING");
            return;
        }
        InterlockedIncrement(&g_shared->active.pongs_received);
        break;
    }
    case ActivePacketKind::Fin:
        if ((phase != ActivePhase::Running && phase != ActivePhase::Finishing) ||
            packet.correlation != g_shared->active.target_ping_count || g_active_received_fin) {
            FailActive(ActiveFailure::PacketState, "FIN arrived before all expected traffic");
            return;
        }
        if (g_shared->active.pings_received != static_cast<LONG>(g_shared->active.target_ping_count) ||
            g_shared->active.pongs_sent != static_cast<LONG>(g_shared->active.target_ping_count)) {
            FailActive(ActiveFailure::PacketState, "FIN arrived before all remote PINGs were answered");
            return;
        }
        g_active_received_fin = true;
        if (!SendActivePacket(ActivePacketKind::FinAck, packet.correlation)) return;
        break;
    case ActivePacketKind::FinAck:
        if (phase != ActivePhase::Finishing || !g_active_sent_fin ||
            packet.correlation != g_shared->active.target_ping_count || g_active_received_fin_ack) {
            FailActive(ActiveFailure::PacketState, "FIN_ACK arrived outside the finishing state");
            return;
        }
        g_active_received_fin_ack = true;
        break;
    default:
        FailActive(ActiveFailure::PacketHeader, "unknown channel 0xFD packet kind");
        return;
    }

    if (CurrentActivePhase() == ActivePhase::Handshaking && g_active_received_hello &&
        g_active_received_hello_ack) {
        SetActiveStatus(ActivePhase::Running, "ACTIVE: handshake complete; exchanging PING/PONG");
    }
    MaybeFinishActiveExchange();
}

void DrainActivePackets() {
    if (!g_shared || !g_steam_interface || !g_steam_packet_available || !g_steam_receive) return;
    for (std::uint32_t index = 0; index < 64; ++index) {
        const ActivePhase phase = CurrentActivePhase();
        if (phase != ActivePhase::Handshaking && phase != ActivePhase::Running &&
            phase != ActivePhase::Finishing) return;
        std::uint32_t available_size = 0;
        if (!g_steam_packet_available(g_steam_interface, &available_size,
                                      static_cast<int>(kCustomChannel))) {
            return;
        }
        if (available_size > 4096) {
            FailActive(ActiveFailure::PacketSize, "channel 0xFD packet exceeds the bounded receive buffer");
            return;
        }
        std::uint8_t buffer[4096]{};
        std::uint32_t received_size = 0;
        std::uint64_t remote = 0;
        if (!g_steam_receive(g_steam_interface, buffer, sizeof(buffer), &received_size, &remote,
                             static_cast<int>(kCustomChannel))) {
            FailActive(ActiveFailure::SidecarReadFailure, "Steam failed to read an available channel 0xFD packet");
            return;
        }
        if (available_size != sizeof(ActivePacket) || received_size != sizeof(ActivePacket)) {
            FailActive(ActiveFailure::PacketSize, "channel 0xFD packet was not exactly 60 bytes");
            return;
        }
        ActivePacket packet{};
        std::memcpy(&packet, buffer, sizeof(packet));
        HandleActivePacket(packet, remote);
    }
}

void MaybeFinishActiveExchange() {
    if (!g_shared) return;
    const LONG target = static_cast<LONG>(g_shared->active.target_ping_count);
    ActivePhase phase = CurrentActivePhase();
    if ((phase == ActivePhase::Running || phase == ActivePhase::Finishing) &&
        g_shared->active.pings_sent == target && g_shared->active.pings_received == target &&
        g_shared->active.pongs_sent == target && g_shared->active.pongs_received == target &&
        !g_active_sent_fin) {
        SetActiveStatus(ActivePhase::Finishing, "ACTIVE: PING/PONG complete; finishing handshake");
        if (!SendActivePacket(ActivePacketKind::Fin, g_shared->active.target_ping_count)) return;
        phase = CurrentActivePhase();
    }
    if (phase == ActivePhase::Finishing && g_active_sent_fin && g_active_received_fin &&
        g_active_sent_fin_ack && g_active_received_fin_ack) {
        InterlockedExchange(&g_shared->active.command, static_cast<LONG>(ActiveCommand::Disarmed));
        SetActiveStatus(ActivePhase::PostObserve,
                        "DISARMED: FIN/ACK complete; observing original channel 0");
        PublishSimple(EventType::ActiveDisarmed, kFrameCallRva);
    }
}

void MaybePassActive() {
    if (!g_shared || CurrentActivePhase() != ActivePhase::PostObserve) return;
    auto& active = g_shared->active;
    if (active.post_success_frames < static_cast<LONG>(kActivePostFrames) ||
        active.post_channel0_sends < static_cast<LONG>(kActivePostPackets) ||
        active.post_channel0_receives < static_cast<LONG>(kActivePostPackets)) {
        return;
    }
    SetActiveStatus(ActivePhase::Passed,
                    "PASS: sidecar exchange and post-test channel 0 observation completed");
    PublishActiveSummary(0);
}

void ActiveBeforeFrame() {
    if (!IsActiveMode() || !g_shared) return;
    const auto command = static_cast<ActiveCommand>(
        InterlockedCompareExchange(&g_shared->active.command, 0, 0));
    ActivePhase phase = CurrentActivePhase();
    if ((command == ActiveCommand::Stop || command == ActiveCommand::Timeout) &&
        phase != ActivePhase::Passed && phase != ActivePhase::Failed) {
        FailActive(command == ActiveCommand::Timeout ? ActiveFailure::ControllerTimeout
                                                     : ActiveFailure::ManualStop,
                   command == ActiveCommand::Timeout ? "active controller timed out"
                                                     : "active test was manually disarmed");
        return;
    }
    if (command == ActiveCommand::Arm && phase == ActivePhase::ReadyDisarmed) {
        ResetActiveExchange();
        SetActiveStatus(ActivePhase::Handshaking, "ARMED: exchanging channel 0xFD HELLO");
        PublishSimple(EventType::ActiveArmed, kFrameCallRva);
        if (!SendActivePacket(ActivePacketKind::Hello, 0)) return;
        phase = CurrentActivePhase();
    } else if (command == ActiveCommand::Arm && phase == ActivePhase::Discovering) {
        FailActive(ActiveFailure::PacketState, "arm command arrived before READY-DISARMED");
        return;
    }
    if (phase == ActivePhase::Handshaking || phase == ActivePhase::Running ||
        phase == ActivePhase::Finishing) {
        DrainActivePackets();
    }
}

void ActiveAfterFrame(bool result) {
    if (!IsActiveMode() || !g_shared) return;
    ActivePhase phase = CurrentActivePhase();
    if (result) {
        if (phase == ActivePhase::Discovering) {
            InterlockedIncrement(&g_shared->active.baseline_success_frames);
            MaybeMarkActiveReady();
        } else if (phase == ActivePhase::Handshaking || phase == ActivePhase::Running ||
                   phase == ActivePhase::Finishing) {
            InterlockedIncrement(&g_shared->active.active_success_frames);
        } else if (phase == ActivePhase::PostObserve) {
            InterlockedIncrement(&g_shared->active.post_success_frames);
        }
    }
    phase = CurrentActivePhase();
    if (result && phase == ActivePhase::Running &&
        g_shared->active.pings_sent < static_cast<LONG>(g_shared->active.target_ping_count)) {
        const std::uint64_t nonce = static_cast<std::uint64_t>(g_shared->active.pings_sent) + 1;
        SendActivePacket(ActivePacketKind::Ping, nonce);
    }
    MaybeFinishActiveExchange();
    MaybePassActive();
}

void* __cdecl SteamContextInitHook(void* init_data) {
    EnterHook();
    void* context = g_steam_context_init(init_data);
    if (InterlockedCompareExchange(&g_unloading, 0, 0) == 0 &&
        init_data == g_main_base + kSteamNetworkingContextRva) {
        bool descriptor_matches = false;
        __try {
            descriptor_matches = *reinterpret_cast<void**>(init_data) ==
                                 g_main_base + kSteamNetworkingContextInitRva;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            descriptor_matches = false;
        }
        if (descriptor_matches) InstallSteamVtablePatches(context);
    }
    LeaveHook();
    return context;
}

extern "C" bool __fastcall SteamSendHook(void* self, void*, std::uint64_t remote,
                                         const void* data, std::uint32_t length,
                                         int send_type, int channel) {
    EnterHook();
    auto* event = BeginEvent(EventType::SteamSend, AddressRva(_ReturnAddress()));
    if (event) {
        event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(self));
        event->channel = static_cast<std::uint32_t>(channel);
        event->reliability = static_cast<std::uint32_t>(send_type);
        event->value0 = static_cast<std::uint32_t>(remote);
        event->value1 = static_cast<std::uint32_t>(remote >> 32);
        SteamIdToText(remote, event->peer_b);
        FillPacketEvent(event, nullptr, data, length);
    }
    const bool result = g_steam_send(self, remote, data, length, send_type, channel);
    if (event) {
        event->result = result ? 1u : 0u;
        CommitEvent(event);
    }
    if (IsActiveMode()) {
        if (channel != 0) {
            InterlockedIncrement(&g_shared->active.original_nonzero_channels);
            FailActive(ActiveFailure::OriginalChannelConflict,
                       "an original/third-party Steam send used a nonzero channel");
        } else {
            if (result) ObserveActivePeer(remote);
            if (OriginalPayloadHasSidecarMagic(data, length)) {
                FailActive(ActiveFailure::OriginalChannelConflict,
                           "sidecar magic appeared in original Steam channel 0 payload");
            }
            RecordOriginalChannel0(true, result);
        }
    }
    LeaveHook();
    return result;
}

extern "C" bool __fastcall SteamPacketAvailableHook(void* self, void*,
                                                    std::uint32_t* out_size, int channel) {
    EnterHook();
    const bool result = g_steam_packet_available(self, out_size, channel);
    auto* event = BeginEvent(EventType::SteamPacketAvailable, AddressRva(_ReturnAddress()));
    if (event) {
        event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(self));
        event->channel = static_cast<std::uint32_t>(channel);
        event->result = result ? 1u : 0u;
        __try {
            event->data_length = out_size ? *out_size : 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            event->data_length = 0xFFFFFFFFu;
        }
        CommitEvent(event);
    }
    if (IsActiveMode() && channel != 0) {
        InterlockedIncrement(&g_shared->active.original_nonzero_channels);
        FailActive(ActiveFailure::OriginalChannelConflict,
                   "the original Steam receive loop polled a nonzero channel");
    }
    LeaveHook();
    return result;
}

extern "C" bool __fastcall SteamReceiveHook(void* self, void*, void* data,
                                            std::uint32_t capacity, std::uint32_t* out_size,
                                            std::uint64_t* out_remote, int channel) {
    EnterHook();
    const bool result = g_steam_receive(self, data, capacity, out_size, out_remote, channel);
    auto* event = BeginEvent(EventType::SteamReceive, AddressRva(_ReturnAddress()));
    if (event) {
        event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(self));
        event->pointer1 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(data));
        event->channel = static_cast<std::uint32_t>(channel);
        event->result = result ? 1u : 0u;
        event->value2 = capacity;
        __try {
            const std::uint32_t length = out_size ? *out_size : 0;
            if (out_remote) {
                event->value0 = static_cast<std::uint32_t>(*out_remote);
                event->value1 = static_cast<std::uint32_t>(*out_remote >> 32);
                SteamIdToText(*out_remote, event->peer_b);
            }
            FillPacketEvent(event, nullptr, data, length);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            event->data_length = 0xFFFFFFFFu;
        }
        CommitEvent(event);
        if (result) RecordRecentReceive(*event);
    }
    if (IsActiveMode()) {
        if (channel != 0) {
            InterlockedIncrement(&g_shared->active.original_nonzero_channels);
            FailActive(ActiveFailure::OriginalChannelConflict,
                       "the original Steam receive loop read a nonzero channel");
        } else {
            std::uint64_t remote = 0;
            std::uint32_t length = 0;
            __try {
                if (result && out_remote) remote = *out_remote;
                if (result && out_size) length = *out_size;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                remote = 0;
                length = 0;
            }
            if (result) ObserveActivePeer(remote);
            if (result && OriginalPayloadHasSidecarMagic(data, length)) {
                FailActive(ActiveFailure::OriginalChannelConflict,
                           "sidecar magic appeared in original Steam channel 0 receive");
            }
            RecordOriginalChannel0(false, result);
        }
    }
    LeaveHook();
    return result;
}

std::uint32_t ReadBackendKind() {
    __try {
        void* object = *reinterpret_cast<void**>(g_main_base + kNetworkBackendObjectRva);
        if (!object) return 0;
        void** vtable = *reinterpret_cast<void***>(object);
        if (vtable == reinterpret_cast<void**>(g_main_base + kSteamBackendVtableRva)) return 2;
        if (vtable == reinterpret_cast<void**>(g_main_base + kEosBackendVtableRva)) return 3;
        return 4;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return kInvalidObservation;
    }
}

void* ReadGlobalSyncManager() {
    __try {
        auto* manager = *reinterpret_cast<std::uint8_t**>(g_main_base + kManagerPointerRva);
        return manager ? manager + kManagerSyncOffset : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

std::uint32_t ReadObservedFrame(void* sync_manager) {
    if (!sync_manager) return kInvalidObservation;
    __try {
        return *reinterpret_cast<std::uint32_t*>(
            static_cast<std::uint8_t*>(sync_manager) + 0x0C);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return kInvalidObservation;
    }
}

std::uint32_t ReadObservedDeviceCount(void* sync_manager) {
    if (!sync_manager) return kInvalidObservation;
    __try {
        auto** first = *reinterpret_cast<void***>(sync_manager);
        auto** last = *reinterpret_cast<void***>(static_cast<std::uint8_t*>(sync_manager) + 4);
        auto** capacity = *reinterpret_cast<void***>(static_cast<std::uint8_t*>(sync_manager) + 8);
        if (!first && !last) return 0;
        if (!first || !last || last < first || !capacity || capacity < last || last - first > 32) {
            return kInvalidObservation;
        }
        return static_cast<std::uint32_t>(last - first);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return kInvalidObservation;
    }
}

bool ResolveMappingLocalSteamId() {
    if (g_mapping_local_steam_id) return true;
    HMODULE steam_api = GetModuleHandleW(L"steam_api.dll");
    if (!steam_api) return false;
    const auto get_h_user = reinterpret_cast<SteamGetHUserFn>(
        GetProcAddress(steam_api, "SteamAPI_GetHSteamUser"));
    const auto find_interface = reinterpret_cast<SteamFindUserInterfaceFn>(
        GetProcAddress(steam_api, "SteamInternal_FindOrCreateUserInterface"));
    const auto get_id = reinterpret_cast<SteamGetIdFn>(
        GetProcAddress(steam_api, "SteamAPI_ISteamUser_GetSteamID"));
    if (!get_h_user || !find_interface || !get_id) return false;
    const std::int32_t user = get_h_user();
    if (!user) return false;
    static constexpr const char* versions[] = {
        "SteamUser023", "SteamUser022", "SteamUser021", "SteamUser020", "SteamUser019",
    };
    for (const char* version : versions) {
        void* interface_pointer = find_interface(user, version);
        if (!interface_pointer) continue;
        const std::uint64_t value = get_id(interface_pointer);
        if (value) {
            g_mapping_local_steam_id = value;
            return true;
        }
    }
    return false;
}

enum class MappingRosterReadResult : std::uint32_t {
    Ready = 0,
    Waiting = 1,
    Shape = 2,
    Identity = 3,
    Duplicate = 4,
    LocalIdentity = 5,
};

MappingRosterReadResult ReadMappingRoster(void* sync_manager,
                                          MappingRosterObservation& observation) {
    observation = {};
    observation.local_slot = kInvalidObservation;
    if (!sync_manager) return MappingRosterReadResult::Waiting;
    __try {
        auto** first = *reinterpret_cast<void***>(sync_manager);
        auto** last = *reinterpret_cast<void***>(static_cast<std::uint8_t*>(sync_manager) + 4);
        auto** capacity = *reinterpret_cast<void***>(static_cast<std::uint8_t*>(sync_manager) + 8);
        if (!first || !last || last < first || !capacity || capacity < last) {
            return MappingRosterReadResult::Waiting;
        }
        const std::ptrdiff_t count = last - first;
        if (count < 1 || count > static_cast<std::ptrdiff_t>(kMaximumMappingPeers)) {
            return MappingRosterReadResult::Shape;
        }
        observation.peer_count = static_cast<std::uint32_t>(count);
        for (std::ptrdiff_t index = 0; index < count; ++index) {
            auto* device = static_cast<std::uint8_t*>(first[index]);
            auto* identity = device ? *reinterpret_cast<std::uint8_t**>(device + 0x374) : nullptr;
            if (!identity) return MappingRosterReadResult::Waiting;
            const std::uint64_t id = *reinterpret_cast<std::uint64_t*>(identity + 8);
            if (!id) return MappingRosterReadResult::Identity;
            observation.steam_ids[static_cast<std::size_t>(index)] = id;
        }
        auto sorted = observation.steam_ids;
        std::sort(sorted.begin(), sorted.begin() + count);
        for (std::ptrdiff_t index = 1; index < count; ++index) {
            if (sorted[static_cast<std::size_t>(index)] ==
                sorted[static_cast<std::size_t>(index - 1)]) {
                return MappingRosterReadResult::Duplicate;
            }
        }
        for (std::ptrdiff_t index = 0; index < count; ++index) {
            const auto found = std::lower_bound(sorted.begin(), sorted.begin() + count,
                                                observation.steam_ids[static_cast<std::size_t>(index)]);
            observation.canonical_slots[static_cast<std::size_t>(index)] =
                static_cast<std::uint32_t>(found - sorted.begin());
        }
        std::array<std::uint8_t, 2 + kMaximumMappingPeers * sizeof(std::uint64_t)> encoded{};
        const std::uint16_t encoded_count = static_cast<std::uint16_t>(count);
        std::memcpy(encoded.data(), &encoded_count, sizeof(encoded_count));
        std::memcpy(encoded.data() + sizeof(encoded_count), sorted.data(),
                    static_cast<std::size_t>(count) * sizeof(std::uint64_t));
        observation.roster_token = Crc32(encoded.data(), sizeof(encoded_count) +
            static_cast<std::size_t>(count) * sizeof(std::uint64_t));

        if (!ResolveMappingLocalSteamId()) return MappingRosterReadResult::LocalIdentity;
        std::uint32_t local_matches = 0;
        for (std::ptrdiff_t index = 0; index < count; ++index) {
            if (observation.steam_ids[static_cast<std::size_t>(index)] ==
                g_mapping_local_steam_id) {
                observation.local_slot =
                    observation.canonical_slots[static_cast<std::size_t>(index)];
                ++local_matches;
            }
        }
        return local_matches == 1 ? MappingRosterReadResult::Ready
                                  : MappingRosterReadResult::LocalIdentity;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return MappingRosterReadResult::Waiting;
    }
}

void PublishLifecycleObservation(void* sync_manager, void* lua_state,
                                 std::uint32_t source, std::uint32_t call_result) {
    if (!IsMappingMode()) return;
    void* const global_manager = ReadGlobalSyncManager();
    void* const observed_manager = sync_manager ? sync_manager : global_manager;
    std::uint32_t flags = 0;
    if (observed_manager) flags |= 1u << 0;
    if (observed_manager != g_lifecycle_manager) {
        g_lifecycle_manager = observed_manager;
        ++g_lifecycle_manager_generation;
        g_lifecycle_last_frame = kInvalidObservation;
        flags |= 1u << 1;
    }
    if (lua_state && lua_state != g_lifecycle_lua_state) {
        g_lifecycle_lua_state = lua_state;
        ++g_lifecycle_lua_generation;
        flags |= 1u << 5;
    }
    const std::uint32_t frame = ReadObservedFrame(observed_manager);
    if (frame != kInvalidObservation) {
        flags |= 1u << 2;
        if (g_lifecycle_last_frame != kInvalidObservation && frame < g_lifecycle_last_frame) {
            flags |= 1u << 3;
        }
        g_lifecycle_last_frame = frame;
    }
    const std::uint32_t backend = ReadBackendKind();
    if (backend != g_lifecycle_backend) {
        g_lifecycle_backend = backend;
        flags |= 1u << 4;
    }
    if (sync_manager && global_manager && sync_manager == global_manager) flags |= 1u << 6;

    auto* event = BeginEvent(EventType::LifecycleSignal);
    if (!event) return;
    event->online_frame = frame;
    event->result = flags;
    event->related_channel = source;
    event->related_length = g_shared
        ? static_cast<std::uint32_t>(InterlockedCompareExchange(&g_shared->diagnostic_stage, 0, 0))
        : 0;
    event->related_crc32 = call_result;
    event->value0 = backend;
    event->value1 = g_lifecycle_manager_generation;
    event->value2 = ReadObservedDeviceCount(observed_manager);
    event->value3 = g_lifecycle_lua_generation;
    CommitEvent(event);
}

void PublishMappingObservations(void* sync_manager, std::uint32_t phase) {
    if (!IsMappingMode()) return;
    MappingRosterObservation observation{};
    const MappingRosterReadResult status = ReadMappingRoster(sync_manager, observation);
    const std::uint32_t stage = g_shared
        ? static_cast<std::uint32_t>(InterlockedCompareExchange(&g_shared->diagnostic_stage, 0, 0))
        : 0;
    auto* roster_event = BeginEvent(EventType::MappingRoster);
    if (roster_event) {
        roster_event->result = static_cast<std::uint32_t>(status);
        roster_event->related_length = stage;
        roster_event->crc32 = observation.roster_token;
        roster_event->value0 = observation.peer_count;
        roster_event->value1 = observation.local_slot;
        roster_event->value2 = g_lifecycle_manager_generation;
        roster_event->value3 = phase;
        CommitEvent(roster_event);
    }
    if (status != MappingRosterReadResult::Ready &&
        status != MappingRosterReadResult::LocalIdentity) return;
    __try {
        auto** first = *reinterpret_cast<void***>(sync_manager);
        for (std::uint32_t index = 0; index < observation.peer_count; ++index) {
            auto* device = static_cast<std::uint8_t*>(first[index]);
            if (!device) continue;
            std::array<std::uint8_t, kDeviceInputStateSize> input{};
            std::memcpy(input.data(), device + kDeviceInputStateOffset, input.size());
            auto* event = BeginEvent(EventType::MappingDevice);
            if (!event) continue;
            event->result = phase;
            event->related_length = stage;
            event->crc32 = Crc32(input.data(), input.size());
            event->value0 = index;
            event->value1 = observation.canonical_slots[index];
            event->value2 = observation.local_slot == observation.canonical_slots[index] ? 1u : 0u;
            event->value3 = g_lifecycle_manager_generation;
            CommitEvent(event);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        auto* event = BeginEvent(EventType::MappingRoster);
        if (event) {
            event->result = static_cast<std::uint32_t>(MappingRosterReadResult::Waiting);
            event->related_length = stage;
            event->value2 = g_lifecycle_manager_generation;
            event->value3 = phase;
            CommitEvent(event);
        }
    }
}

void PublishDeviceSnapshots(void* sync_manager, std::uint32_t phase, std::uint32_t rva) {
    __try {
        auto begin = sync_manager ? *reinterpret_cast<void***>(sync_manager) : nullptr;
        auto end = sync_manager
            ? *reinterpret_cast<void***>(static_cast<std::uint8_t*>(sync_manager) + 4) : nullptr;
        if (!begin || !end || end < begin || end - begin > 32) return;
        std::uint32_t index = 0;
        for (auto current = begin; current != end; ++current, ++index) {
            auto* event = BeginEvent(EventType::DeviceInputSnapshot, rva);
            if (!event) continue;
            void* device = *current;
            event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(sync_manager));
            event->pointer1 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(device));
            event->value0 = index;
            event->value1 = phase;
            if (device) {
                FillPacketEvent(event, nullptr,
                                static_cast<std::uint8_t*>(device) + kDeviceInputStateOffset,
                                kDeviceInputStateSize);
            }
            CommitEvent(event);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        PublishSimple(EventType::HookFailure, rva, 0xD001u);
    }
}

extern "C" bool __fastcall FrameUpdateHook(void* self, void*) {
    EnterHook();
    if (IsMappingMode()) {
        PublishLifecycleObservation(self, nullptr, 1);
        PublishMappingObservations(self, 0);
        const bool mapping_result = g_frame_update(self);
        PublishMappingObservations(self, 1);
        PublishLifecycleObservation(self, nullptr, 2, mapping_result ? 1u : 0u);
        LeaveHook();
        return mapping_result;
    }
    ActiveBeforeFrame();
    auto* enter = BeginEvent(EventType::FrameUpdateEnter, kFrameCallRva);
    if (enter) {
        enter->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(self));
        __try {
            enter->value0 = self ? *reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(self) + 0x0C)
                                 : 0xFFFFFFFFu;
            auto begin = self ? *reinterpret_cast<void***>(self) : nullptr;
            auto end = self ? *reinterpret_cast<void***>(static_cast<std::uint8_t*>(self) + 4) : nullptr;
            enter->value1 = (begin && end && end >= begin && end - begin < 256)
                ? static_cast<std::uint32_t>(end - begin) : 0xFFFFFFFFu;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            enter->value0 = enter->value1 = 0xFFFFFFFFu;
        }
        CommitEvent(enter);
    }
    PublishDeviceSnapshots(self, 0, kFrameCallRva);
    const bool result = g_frame_update(self);
    auto* exit = BeginEvent(EventType::FrameUpdateExit, kFrameCallRva);
    if (exit) {
        exit->result = result ? 1u : 0u;
        exit->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(self));
        __try {
            exit->value0 = self ? *reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(self) + 0x0C)
                                : 0xFFFFFFFFu;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            exit->value0 = 0xFFFFFFFFu;
        }
        CommitEvent(exit);
    }
    PublishDeviceSnapshots(self, 2, kFrameCallRva);
    ActiveAfterFrame(result);
    LeaveHook();
    return result;
}

extern "C" std::uint32_t __fastcall DispatchHook(void* self, void*, std::uint32_t argument) {
    EnterHook();
    auto* pre = BeginEvent(EventType::DispatchCandidatePre, kDispatchCallRva);
    if (pre) {
        pre->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(self));
        pre->value0 = argument;
        __try {
            pre->value1 = self ? *reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(self) + 0x0C)
                               : 0xFFFFFFFFu;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            pre->value1 = 0xFFFFFFFFu;
        }
        CommitEvent(pre);
    }
    PublishDeviceSnapshots(self, 1, kDispatchCallRva);
    const auto result = g_dispatch(self, argument);
    auto* post = BeginEvent(EventType::DispatchCandidatePost, kDispatchCallRva);
    if (post) {
        post->result = result;
        post->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(self));
        __try {
            post->value0 = self ? *reinterpret_cast<std::uint32_t*>(static_cast<std::uint8_t*>(self) + 0x0C)
                                : 0xFFFFFFFFu;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            post->value0 = 0xFFFFFFFFu;
        }
        CommitEvent(post);
    }
    LeaveHook();
    return result;
}

extern "C" void* __fastcall IdentityMatchHook(void* self, void*, const std::uint32_t* key) {
    EnterHook();
    std::uint32_t key0 = 0;
    std::uint32_t key1 = 0;
    __try {
        if (key) {
            key0 = key[0];
            key1 = key[1];
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        key0 = key1 = 0xFFFFFFFFu;
    }
    void* device = g_identity_match(self, key);
    auto* event = BeginEvent(EventType::IdentityMatch, kIdentityCallRva);
    if (event) {
        event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(self));
        event->pointer1 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(device));
        event->value0 = key0;
        event->value1 = key1;
        event->value2 = 0xFFFFFFFFu;
        __try {
            auto begin = self ? *reinterpret_cast<void***>(self) : nullptr;
            auto end = self ? *reinterpret_cast<void***>(static_cast<std::uint8_t*>(self) + 4) : nullptr;
            if (begin && end && end >= begin && end - begin < 256) {
                for (auto current = begin; current != end; ++current) {
                    if (*current == device) {
                        event->value2 = static_cast<std::uint32_t>(current - begin);
                        break;
                    }
                }
            }
            if (device) {
                auto* identity = *reinterpret_cast<std::uint8_t**>(static_cast<std::uint8_t*>(device) + 0x374);
                event->pointer2 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(identity));
                if (identity) {
                    event->value3 = *reinterpret_cast<std::uint32_t*>(identity + 8);
                    event->result = *reinterpret_cast<std::uint32_t*>(identity + 12);
                }
            }
            RecentReceive recent{};
            if (CopyRecentReceive(recent)) {
                event->related_sequence = recent.event_sequence;
                event->related_crc32 = recent.crc32;
                event->related_channel = recent.channel;
                event->related_length = recent.length;
                CopyText(event->peer_a, sizeof(event->peer_a), recent.peer);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            event->value2 = 0xFFFFFFFEu;
        }
        CommitEvent(event);
    }
    LeaveHook();
    return device;
}

std::int32_t __stdcall EosSendHook(void* handle, const EosSendPacketOptionsV3* options) {
    EnterHook();
    auto* event = BeginEvent(EventType::EosSend, AddressRva(_ReturnAddress()));
    if (event) {
        event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(handle));
        __try {
            if (options) {
                event->channel = options->channel;
                event->reliability = static_cast<std::uint32_t>(options->reliability);
                event->value0 = static_cast<std::uint32_t>(options->api_version);
                event->value1 = static_cast<std::uint32_t>(options->allow_delayed_delivery);
                event->pointer1 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(options->local_user_id));
                event->pointer2 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(options->remote_user_id));
                PuidToText(options->local_user_id, event->peer_a);
                PuidToText(options->remote_user_id, event->peer_b);
                FillPacketEvent(event, options->socket_id, options->data, options->data_length_bytes);
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            event->result = 0xFFFFFFFFu;
        }
    }
    const auto result = g_eos_send(handle, options);
    if (event) {
        event->result = static_cast<std::uint32_t>(result);
        CommitEvent(event);
    }
    LeaveHook();
    return result;
}

std::int32_t __stdcall EosGetNextHook(void* handle, const EosGetNextOptionsV2* options,
                                     std::uint32_t* out_size) {
    EnterHook();
    auto* event = BeginEvent(EventType::EosGetNext, AddressRva(_ReturnAddress()));
    if (event) {
        event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(handle));
        __try {
            if (options) {
                event->value0 = static_cast<std::uint32_t>(options->api_version);
                event->pointer1 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(options->local_user_id));
                PuidToText(options->local_user_id, event->peer_a);
                event->channel = options->requested_channel ? *options->requested_channel : 0xFFFFFFFFu;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            event->channel = 0xFFFFFFFEu;
        }
    }
    const auto result = g_eos_get_next(handle, options, out_size);
    if (event) {
        event->result = static_cast<std::uint32_t>(result);
        __try { event->data_length = out_size ? *out_size : 0; }
        __except (EXCEPTION_EXECUTE_HANDLER) { event->data_length = 0xFFFFFFFFu; }
        CommitEvent(event);
    }
    LeaveHook();
    return result;
}

std::int32_t __stdcall EosReceiveHook(void* handle, const EosReceiveOptionsV2* options,
                                     void** out_peer, EosSocketId* out_socket, std::uint8_t* out_channel,
                                     void* out_data, std::uint32_t* out_written) {
    EnterHook();
    auto* event = BeginEvent(EventType::EosReceive, AddressRva(_ReturnAddress()));
    if (event) {
        event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(handle));
        __try {
            if (options) {
                event->value0 = static_cast<std::uint32_t>(options->api_version);
                event->value1 = options->max_data_size_bytes;
                event->pointer1 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(options->local_user_id));
                PuidToText(options->local_user_id, event->peer_a);
                event->channel = options->requested_channel ? *options->requested_channel : 0xFFFFFFFFu;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            event->channel = 0xFFFFFFFEu;
        }
    }
    const auto result = g_eos_receive(handle, options, out_peer, out_socket, out_channel, out_data, out_written);
    if (event) {
        event->result = static_cast<std::uint32_t>(result);
        __try {
            if (out_peer) {
                event->pointer2 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(*out_peer));
                PuidToText(*out_peer, event->peer_b);
            }
            if (out_channel) event->channel = *out_channel;
            const auto length = out_written ? *out_written : 0;
            FillPacketEvent(event, out_socket, out_data, length);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            event->data_length = 0xFFFFFFFFu;
        }
        CommitEvent(event);
        if (result == 0) RecordRecentReceive(*event);
    }
    LeaveHook();
    return result;
}

void* __stdcall LobbyMemberHook(void* details, const EosLobbyMemberOptions* options) {
    EnterHook();
    void* member = g_lobby_member(details, options);
    auto* event = BeginEvent(EventType::LobbyMember, AddressRva(_ReturnAddress()));
    if (event) {
        event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(details));
        event->pointer1 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(member));
        __try {
            if (options) {
                event->value0 = static_cast<std::uint32_t>(options->api_version);
                event->value1 = options->member_index;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            event->value1 = 0xFFFFFFFFu;
        }
        PuidToText(member, event->peer_a);
        CommitEvent(event);
    }
    LeaveHook();
    return member;
}

std::uint32_t __stdcall LobbyMemberCountHook(void* details, const void* options) {
    EnterHook();
    const auto count = g_lobby_member_count(details, options);
    auto* event = BeginEvent(EventType::LobbyMemberCount, AddressRva(_ReturnAddress()));
    if (event) {
        event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(details));
        event->value0 = count;
        CommitEvent(event);
    }
    LeaveHook();
    return count;
}

int __cdecl LuaPcallkHook(void* state, int nargs, int nresults, int errfunc,
                         std::intptr_t context, void* continuation) {
    EnterHook();
    if (InterlockedCompareExchange(&g_lua_marker_uninstall_requested, 0, 0) != 0) {
        UnregisterLuaMarker(state);
    } else {
        EnsureLuaMarkerRegistered(state);
    }
    if (IsMappingMode()) {
        PublishLifecycleObservation(nullptr, state, 3);
        const int mapping_result =
            g_lua_pcallk(state, nargs, nresults, errfunc, context, continuation);
        LeaveHook();
        return mapping_result;
    }
    auto* event = BeginEvent(EventType::LuaPcall, AddressRva(_ReturnAddress()));
    LONG64 pcall_sequence = 0;
    if (event) {
        event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(state));
        event->value0 = static_cast<std::uint32_t>(nargs);
        event->value1 = static_cast<std::uint32_t>(nresults);
        event->value2 = static_cast<std::uint32_t>(errfunc);
        event->value3 = static_cast<std::uint32_t>(context);
        CommitEvent(event);
        pcall_sequence = event->sequence;
    }
    void* previous_sequence = nullptr;
    if (g_lua_pcall_sequence_tls != TLS_OUT_OF_INDEXES) {
        previous_sequence = TlsGetValue(g_lua_pcall_sequence_tls);
        TlsSetValue(g_lua_pcall_sequence_tls,
                    reinterpret_cast<void*>(static_cast<std::uintptr_t>(pcall_sequence)));
    }
    const int result = g_lua_pcallk(state, nargs, nresults, errfunc, context, continuation);
    if (g_lua_pcall_sequence_tls != TLS_OUT_OF_INDEXES) {
        TlsSetValue(g_lua_pcall_sequence_tls, previous_sequence);
    }
    LeaveHook();
    return result;
}

int __cdecl LuaSimulationMarker(void* state) {
    EnterHook();
    if (IsMappingMode()) {
        auto* event = BeginEvent(EventType::MappingLuaPlayer);
        if (event) {
            event->online_frame = ReadObservedFrame(ReadGlobalSyncManager());
            event->related_length = g_shared
                ? static_cast<std::uint32_t>(InterlockedCompareExchange(
                      &g_shared->diagnostic_stage, 0, 0))
                : 0;
            event->value3 = g_lifecycle_lua_generation;
            __try {
                int valid = 0;
                const std::uint32_t kind = static_cast<std::uint32_t>(
                    g_lua_tointegerx(state, 1, &valid));
                if (!valid || kind < 1 || kind > 3) event->result |= 1u << 31;
                event->result |= kind;
                valid = 0;
                event->value0 = static_cast<std::uint32_t>(
                    g_lua_tointegerx(state, 2, &valid));
                if (!valid) event->result |= 1u << 30;
                valid = 0;
                event->value1 = static_cast<std::uint32_t>(
                    g_lua_tointegerx(state, 3, &valid));
                if (!valid) event->result |= 1u << 29;
                valid = 0;
                event->value2 = static_cast<std::uint32_t>(
                    g_lua_tointegerx(state, 4, &valid));
                if (!valid) event->result |= 1u << 28;
            } __except (EXCEPTION_EXECUTE_HANDLER) {
                event->result = 0xFFFFFFFFu;
            }
            CommitEvent(event);
        }
        LeaveHook();
        return 0;
    }
    auto* event = BeginEvent(EventType::LuaSimulationMarker);
    if (event) {
        event->pointer0 = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(state));
        if (g_lua_pcall_sequence_tls != TLS_OUT_OF_INDEXES) {
            event->related_sequence = static_cast<LONG64>(reinterpret_cast<std::uintptr_t>(
                TlsGetValue(g_lua_pcall_sequence_tls)));
        }
        __try {
            int is_number = 0;
            event->value0 = static_cast<std::uint32_t>(g_lua_tointegerx(state, 1, &is_number));
            if (!is_number) event->result |= 1u;
            is_number = 0;
            event->value1 = static_cast<std::uint32_t>(g_lua_tointegerx(state, 2, &is_number));
            if (!is_number) event->result |= 2u;
            is_number = 0;
            event->value2 = static_cast<std::uint32_t>(g_lua_tointegerx(state, 3, &is_number));
            if (!is_number) event->result |= 4u;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            event->result = 0xFFFFFFFFu;
        }
        CommitEvent(event);
    }
    LeaveHook();
    return 0;
}

bool OpenSharedBuffer() {
    wchar_t name[64]{};
    BuildMappingName(GetCurrentProcessId(), name);
    g_mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!g_mapping) return false;
    g_shared = static_cast<SharedProbeBuffer*>(MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0,
                                                             sizeof(SharedProbeBuffer)));
    if (!g_shared) {
        CloseHandle(g_mapping);
        g_mapping = nullptr;
        return false;
    }
    if (g_shared->magic != kSharedMagic || g_shared->version != kSharedVersion ||
        g_shared->event_size != sizeof(ProbeEvent) || g_shared->capacity != kEventCapacity) {
        UnmapViewOfFile(g_shared);
        CloseHandle(g_mapping);
        g_shared = nullptr;
        g_mapping = nullptr;
        return false;
    }
    return true;
}

DWORD WINAPI InitializeProbe(void*) {
    if (!OpenSharedBuffer()) return 1;
    SetStatus(ProbeState::Initializing, "validating target and imports");
    g_main_module = GetModuleHandleW(nullptr);
    g_main_base = reinterpret_cast<std::uint8_t*>(g_main_module);
    g_shared->module_base = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(g_main_base));
    if (g_shared->mode != static_cast<std::uint32_t>(ProbeMode::Passive) &&
        g_shared->mode != static_cast<std::uint32_t>(ProbeMode::Active) &&
        g_shared->mode != static_cast<std::uint32_t>(ProbeMode::Mapping)) {
        SetStatus(ProbeState::ActiveUnavailable, "unknown probe mode");
        return 2;
    }
    if (IsMappingMode() && GetModuleHandleW(L"IsaacSyncV2.Native.dll")) {
        SetStatus(ProbeState::ActiveUnavailable,
                  "mapping diagnostics refuses to coexist with IsaacSyncV2.Native.dll");
        return 2;
    }
    if (IsActiveMode()) {
        bool nonzero_session = false;
        for (const auto byte : g_shared->active.session_id) nonzero_session |= byte != 0;
        if (!nonzero_session || g_shared->active.instance_id == 0 ||
            g_shared->active.target_ping_count == 0 ||
            g_shared->active.target_ping_count > kMaxActivePingCount) {
            SetStatus(ProbeState::ActiveUnavailable,
                      "active mode requires a session, instance ID, and bounded ping count");
            return 2;
        }
        if (!ValidateActiveSteamBackend()) {
            InterlockedExchange(&g_shared->active.failure,
                                static_cast<LONG>(ActiveFailure::BackendMismatch));
            SetActiveStatus(ActivePhase::Failed,
                            "active mode is restricted to Steam backend 2 (EOS backend 3 refused)");
            SetStatus(ProbeState::ActiveUnavailable,
                      "active mode is restricted to Steam backend 2 (EOS backend 3 refused)");
            return 2;
        }
        SetActiveStatus(ActivePhase::Discovering,
                        "DISCOVERING: passive channel 0 baseline; sidecar is disarmed");
    }
    if (!ValidateCallSites()) {
        PublishSimple(EventType::VersionMismatch);
        SetStatus(ProbeState::VersionMismatch, "current isaac-ng.exe does not match required call-site features");
        return 3;
    }
    if (!IsMappingMode()) {
        ResolveEosHelpers();
        if (!g_puid_to_string) {
            PublishSimple(EventType::HookFailure);
            SetStatus(ProbeState::HookFailure, "EOS_ProductUserId_ToString export was not found");
            return 4;
        }
    }
    if (!ResolveLuaHelpers()) {
        PublishSimple(EventType::HookFailure);
        SetStatus(ProbeState::HookFailure, "required Lua 5.3 marker exports were not found");
        return 5;
    }
    if (!IsMappingMode()) {
        g_lua_pcall_sequence_tls = TlsAlloc();
        if (g_lua_pcall_sequence_tls == TLS_OUT_OF_INDEXES) {
            PublishSimple(EventType::HookFailure);
            SetStatus(ProbeState::HookFailure, "failed to allocate Lua pcall correlation TLS");
            return 6;
        }
    }
    if (!InstallIatPatches()) {
        RestoreSteamVtablePatches();
        RestoreIatPatches();
        if (g_lua_pcall_sequence_tls != TLS_OUT_OF_INDEXES) TlsFree(g_lua_pcall_sequence_tls);
        g_lua_pcall_sequence_tls = TLS_OUT_OF_INDEXES;
        PublishSimple(EventType::HookFailure);
        SetStatus(ProbeState::HookFailure, "one or more EOS/Steam/Lua IAT entries were not found");
        return 7;
    }
    if (!InstallCallPatches()) {
        RestoreCallPatches();
        RestoreIatPatches();
        RestoreSteamVtablePatches();
        if (g_lua_pcall_sequence_tls != TLS_OUT_OF_INDEXES) TlsFree(g_lua_pcall_sequence_tls);
        g_lua_pcall_sequence_tls = TLS_OUT_OF_INDEXES;
        PublishSimple(EventType::HookFailure);
        SetStatus(ProbeState::HookFailure, "failed to redirect one or more verified call sites");
        return 8;
    }
    SetStatus(ProbeState::Running,
              IsActiveMode() ? "active probe discovering one Steam peer (DISARMED)"
              : IsMappingMode() ? "M5-fixed mapping/lifecycle diagnostics running"
                                : "passive probe running");
    PublishProbeStarted();
    return 0;
}

void CloseSharedBuffer() {
    if (g_shared) {
        UnmapViewOfFile(g_shared);
        g_shared = nullptr;
    }
    if (g_mapping) {
        CloseHandle(g_mapping);
        g_mapping = nullptr;
    }
}

} // namespace

extern "C" __declspec(dllexport) DWORD WINAPI ProbeShutdown(void*) {
    if (InterlockedExchange(&g_shutdown_started, 1) != 0) return 0;
    if (IsActiveMode() && g_shared) {
        const ActivePhase phase = CurrentActivePhase();
        const ActiveCommand command = static_cast<ActiveCommand>(
            InterlockedCompareExchange(&g_shared->active.command, 0, 0));
        if (phase == ActivePhase::Handshaking || phase == ActivePhase::Running ||
            phase == ActivePhase::Finishing || command == ActiveCommand::Arm) {
            SetStatus(ProbeState::HookFailure,
                      "active channel 0xFD work is not drained; disarm and wait before unloading");
            InterlockedExchange(&g_shutdown_started, 0);
            return 1;
        }
    }
    if (g_shared) SetStatus(ProbeState::Unloading, "removing Lua marker on the game thread");
    InterlockedExchange(&g_lua_marker_uninstall_requested, 1);
    const ULONGLONG marker_deadline = GetTickCount64() + 3000;
    while (HasRegisteredLuaMarker() && GetTickCount64() < marker_deadline) Sleep(1);
    if (HasRegisteredLuaMarker()) {
        if (g_shared) {
            SetStatus(ProbeState::HookFailure,
                      "Lua marker is still registered; probe remains loaded to avoid a stale callback");
        }
        InterlockedExchange(&g_lua_marker_uninstall_requested, 0);
        InterlockedExchange(&g_shutdown_started, 0);
        return 1;
    }
    InterlockedExchange(&g_unloading, 1);
    if (g_shared) SetStatus(ProbeState::Unloading, "restoring call, IAT, and Steam vtable entries");
    RestoreCallPatches();
    RestoreIatPatches();
    RestoreSteamVtablePatches();
    const ULONGLONG drain_deadline = GetTickCount64() + 5000;
    ULONGLONG zero_since = 0;
    while (GetTickCount64() < drain_deadline) {
        if (InterlockedCompareExchange(&g_active_hooks, 0, 0) == 0) {
            if (!zero_since) zero_since = GetTickCount64();
            if (GetTickCount64() - zero_since >= 100) break;
        } else {
            zero_since = 0;
        }
        Sleep(1);
    }
    if (!zero_since || GetTickCount64() - zero_since < 100) {
        SetStatus(ProbeState::HookFailure, "hooks restored, but an in-flight hook did not drain");
        InterlockedExchange(&g_unloading, 0);
        InterlockedExchange(&g_lua_marker_uninstall_requested, 0);
        InterlockedExchange(&g_shutdown_started, 0);
        return 1;
    }
    if (g_lua_pcall_sequence_tls != TLS_OUT_OF_INDEXES) {
        TlsFree(g_lua_pcall_sequence_tls);
        g_lua_pcall_sequence_tls = TLS_OUT_OF_INDEXES;
    }
    InterlockedExchange(&g_unloading, 0);
    PublishSimple(EventType::ProbeStopped);
    InterlockedExchange(&g_unloading, 1);
    if (g_shared) SetStatus(ProbeState::Unloaded, "probe unloaded and target bytes restored");
    CloseSharedBuffer();
    FreeLibraryAndExitThread(g_module, 0);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
        HANDLE thread = CreateThread(nullptr, 0, &InitializeProbe, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    return TRUE;
}
