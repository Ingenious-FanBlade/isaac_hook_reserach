#include "isaac_sync/frame_store.hpp"
#include "isaac_sync/dispatcher.hpp"
#include "isaac_sync/hook_publication.hpp"
#include "isaac_sync/ipc.hpp"
#include "isaac_sync/protocol.hpp"
#include "isaac_sync/session.hpp"
#include "isaac_sync/steam_transport.hpp"

#include <TlHelp32.h>
#include <bcrypt.h>
#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <vector>

#pragma comment(lib, "bcrypt.lib")

using namespace isaac_sync::v2;

namespace
{

    constexpr std::uint32_t kFrameCallRva = 0x50B8E5;
    constexpr std::uint32_t kDispatchCallRva = 0x5110AB;
    constexpr std::uint32_t kLuaRegistrationRva = 0x466960;
    constexpr std::uint32_t kLuaSimulationPcallReturnRva = 0x4729D1;
    constexpr std::uint32_t kManagerPointerRva = 0x87169C;
    constexpr std::uint32_t kSteamNetworkingContextRva = 0x85C51C;
    constexpr std::uint32_t kSteamNetworkingContextInitRva = 0x676090;
    constexpr std::uint32_t kNetworkBackendObjectRva = 0x879A58;
    constexpr std::uint32_t kSteamBackendVtableRva = 0x7A2440;
    constexpr std::uint32_t kEosBackendVtableRva = 0x7A2530;
    constexpr std::uint64_t kLuaCleanupTimeoutMs = 5000;
    constexpr std::uint32_t kSmokeVersion = 1;
    constexpr std::uint16_t kSmokePort = 0x1201;
    constexpr char kSmokeSyncId[] = "dev.isaacsync.v2.m4-smoke";

    constexpr std::array<std::uint8_t, 5> kFrameCallBytes{{0xE8, 0x96, 0x50, 0x00, 0x00}};
    constexpr std::array<std::uint8_t, 5> kDispatchCallBytes{{0xE8, 0x90, 0xC5, 0xFF, 0xFF}};
    constexpr std::array<std::uint8_t, 15> kDispatchFeature{{
        0x6A,
        0x00,
        0x8B,
        0xCF,
        0xE8,
        0x90,
        0xC5,
        0xFF,
        0xFF,
        0x8B,
        0x8F,
        0xB0,
        0x18,
        0x00,
        0x00,
    }};
    constexpr std::array<int, 25> kLuaRegistrationFeature{{
        0x55,
        0x8B,
        0xEC,
        0x6A,
        0xFF,
        0x68,
        -1,
        -1,
        -1,
        -1,
        0x64,
        0xA1,
        -1,
        -1,
        -1,
        -1,
        0x50,
        0x81,
        0xEC,
        0x44,
        0x01,
        0x00,
        0x00,
        0x53,
        -1,
    }};

    using FrameUpdateFn = std::uint32_t(__thiscall *)(void *);
    using DispatchFn = std::uint32_t(__thiscall *)(void *, std::uint32_t);
    using SteamContextInitFn = void *(__cdecl *)(void *);
    using SteamGetHUserFn = std::int32_t(__cdecl *)();
    using SteamFindUserInterfaceFn = void *(__cdecl *)(std::int32_t, const char *);
    using SteamGetIdFn = std::uint64_t(__cdecl *)(void *);
    using SteamSendFn = bool(__thiscall *)(void *, std::uint64_t, const void *, std::uint32_t, int, int);
    using SteamPacketAvailableFn = bool(__thiscall *)(void *, std::uint32_t *, int);
    using SteamReceiveFn = bool(__thiscall *)(void *, void *, std::uint32_t, std::uint32_t *,
                                              std::uint64_t *, int);
    using LuaPcallkFn = int(__cdecl *)(void *, int, int, int, std::intptr_t, void *);
    using LuaCFunction = int(__cdecl *)(void *);
    using LuaCheckStackFn = int(__cdecl *)(void *, int);
    using LuaGetTopFn = int(__cdecl *)(void *);
    using LuaSetTopFn = void(__cdecl *)(void *, int);
    using LuaTypeFn = int(__cdecl *)(void *, int);
    using LuaCreateTableFn = void(__cdecl *)(void *, int, int);
    using LuaPushCClosureFn = void(__cdecl *)(void *, LuaCFunction, int);
    using LuaRawGetFn = int(__cdecl *)(void *, int);
    using LuaRawGetIFn = int(__cdecl *)(void *, int, std::int64_t);
    using LuaRawSetFn = void(__cdecl *)(void *, int);
    using LuaPushNilFn = void(__cdecl *)(void *);
    using LuaPushBooleanFn = void(__cdecl *)(void *, int);
    using LuaPushIntegerFn = void(__cdecl *)(void *, std::int64_t);
    using LuaPushStringFn = const char *(__cdecl *)(void *, const char *);
    using LuaToStringFn = const char *(__cdecl *)(void *, int, std::size_t *);
    using LuaToIntegerFn = std::int64_t(__cdecl *)(void *, int, int *);
    using LuaIsIntegerFn = int(__cdecl *)(void *, int);
    using LuaPushValueFn = void(__cdecl *)(void *, int);
    using LuaRefFn = int(__cdecl *)(void *, int);
    using LuaUnrefFn = void(__cdecl *)(void *, int, int);

    constexpr int kLuaTypeString = 4;
    constexpr int kLuaTypeTable = 5;
    constexpr int kLuaTypeFunction = 6;
    constexpr int kLuaRegistryIndex = -1001000;
    constexpr std::int64_t kLuaRegistryGlobals = 2;
    constexpr std::size_t kManifestCapacity = 64;

    struct CallPatch
    {
        std::uint8_t *call = nullptr;
        std::int32_t original_displacement = 0;
        std::int32_t replacement_displacement = 0;
        bool installed = false;
    };

    struct IatPatch
    {
        void **slot = nullptr;
        void *original = nullptr;
        void *replacement = nullptr;
        bool installed = false;
    };

    struct LuaManifestEntry
    {
        char sync_id[97]{};
        std::uint32_t version = 0;
        std::uint16_t port = 0;
        int handler_ref = -2;
    };

    HMODULE g_module = nullptr;
    HMODULE g_main_module = nullptr;
    std::uint8_t *g_main_base = nullptr;
    HANDLE g_mapping = nullptr;
    SharedControlBlockV3 *g_shared = nullptr;
    FrameUpdateFn g_frame_update = nullptr;
    DispatchFn g_dispatch = nullptr;
    SteamContextInitFn g_steam_context_init = nullptr;
    SteamSendFn g_steam_send = nullptr;
    SteamPacketAvailableFn g_steam_available = nullptr;
    SteamReceiveFn g_steam_receive = nullptr;
    void *g_steam_interface = nullptr;
    void **g_steam_vtable = nullptr;
    std::array<void *, 3> g_steam_functions{};
    std::uint64_t g_local_steam_id = 0;
    std::uint64_t g_remote_steam_id = 0;
    std::uint32_t g_local_slot = UINT32_MAX;
    void *g_session_manager = nullptr;
    std::uint32_t g_last_observed_frame = 0;
    Hash256 g_build_hash{};
    CallPatch g_frame_patch{};
    CallPatch g_dispatch_patch{};
    IatPatch g_steam_context_patch{};
    IatPatch g_lua_pcall_patch{};
    volatile LONG g_unloading = 0;
    volatile LONG g_shutdown_started = 0;
    volatile LONG g_active_hooks = 0;
    volatile LONG g_steam_context_state = 0;
    SRWLOCK g_steam_context_lock = SRWLOCK_INIT;

    LuaPcallkFn g_lua_pcallk = nullptr;
    LuaCheckStackFn g_lua_checkstack = nullptr;
    LuaGetTopFn g_lua_gettop = nullptr;
    LuaSetTopFn g_lua_settop = nullptr;
    LuaTypeFn g_lua_type = nullptr;
    LuaCreateTableFn g_lua_createtable = nullptr;
    LuaPushCClosureFn g_lua_pushcclosure = nullptr;
    LuaRawGetFn g_lua_rawget = nullptr;
    LuaRawGetIFn g_lua_rawgeti = nullptr;
    LuaRawSetFn g_lua_rawset = nullptr;
    LuaPushNilFn g_lua_pushnil = nullptr;
    LuaPushBooleanFn g_lua_pushboolean = nullptr;
    LuaPushIntegerFn g_lua_pushinteger = nullptr;
    LuaPushStringFn g_lua_pushstring = nullptr;
    LuaToStringFn g_lua_tolstring = nullptr;
    LuaToIntegerFn g_lua_tointegerx = nullptr;
    LuaIsIntegerFn g_lua_isinteger = nullptr;
    LuaPushValueFn g_lua_pushvalue = nullptr;
    LuaRefFn g_lua_ref = nullptr;
    LuaUnrefFn g_lua_unref = nullptr;
    void *g_lua_state = nullptr;
    std::array<LuaManifestEntry, kManifestCapacity> g_manifest{};
    std::uint32_t g_manifest_count = 0;
    Hash256 g_manifest_hash{};
    volatile LONG g_manifest_frozen = 0;
    volatile LONG g_start_requested = 0;
    volatile LONG g_lua_cleanup_pending = 0;
    volatile LONG g_lua_cleanup_complete = 0;
    volatile LONG g_manifest_reset_pending = 0;

    LocalFrameSealer g_local_sealer{};
    FrameStore g_remote_store{};
    bool g_frame_stores_initialized = false;
    bool g_warmup_prefix_retired = false;
    RosterEndTracker g_roster_end_tracker{};
    RetiredSessionPacketFilter g_retired_session_filter{};
    ReadyStallTracker g_stall_tracker{};
    std::uint64_t g_test_delay_until_ms = 0;

    class RuntimeSteamApi;
    class RuntimeCallbacks;
    std::unique_ptr<RuntimeSteamApi> g_runtime_steam_api;
    std::unique_ptr<SteamSidecarTransport> g_runtime_transport;
    std::unique_ptr<RuntimeCallbacks> g_runtime_callbacks;
    std::unique_ptr<SessionProtocolEngine> g_session;

    extern "C" std::uint32_t __fastcall FrameUpdateHook(void *self, void *unused);
    extern "C" std::uint32_t __fastcall DispatchHook(void *self, void *unused,
                                                     std::uint32_t argument);
    void *__cdecl SteamContextInitHook(void *init_data);
    int __cdecl LuaPcallkHook(void *state, int nargs, int nresults, int errfunc,
                              std::intptr_t context, void *continuation);
    int __cdecl LuaRegister(void *state);
    int __cdecl LuaStart(void *state);
    int __cdecl LuaIsActive(void *state);
    int __cdecl LuaGetLocalSlot(void *state);
    int __cdecl LuaSend(void *state);
    bool EnsureFrameStores(std::uint32_t frame);

    void EnterHook() { InterlockedIncrement(&g_active_hooks); }
    void LeaveHook() { InterlockedDecrement(&g_active_hooks); }

    std::uint64_t MonotonicMs()
    {
        LARGE_INTEGER counter{};
        LARGE_INTEGER frequency{};
        QueryPerformanceCounter(&counter);
        QueryPerformanceFrequency(&frequency);
        if (frequency.QuadPart <= 0)
            return GetTickCount64();
        const auto whole_seconds = counter.QuadPart / frequency.QuadPart;
        const auto remainder = counter.QuadPart % frequency.QuadPart;
        return static_cast<std::uint64_t>(whole_seconds) * 1000u +
               static_cast<std::uint64_t>((remainder * 1000) / frequency.QuadPart);
    }

    void CopyText(char *destination, std::size_t capacity, const char *text)
    {
        if (!destination || !capacity)
            return;
        strncpy_s(destination, capacity, text ? text : "", _TRUNCATE);
    }

    std::uint64_t SessionToken(const SessionId &session)
    {
        std::uint64_t value = 0;
        std::memcpy(&value, session.data(), sizeof(value));
        return value;
    }

    IpcEventV3 *BeginEvent(IpcEventType type)
    {
        if (!g_shared || InterlockedCompareExchange(&g_unloading, 0, 0) != 0)
            return nullptr;
        const LONG64 sequence = InterlockedIncrement64(&g_shared->write_sequence);
        auto &event = g_shared->events[static_cast<std::size_t>((sequence - 1) % kIpcEventCapacity)];
        const LONG64 previous = InterlockedCompareExchange64(&event.sequence, 0, 0);
        if (previous > 0 && sequence - previous >= kIpcEventCapacity)
        {
            InterlockedIncrement64(&g_shared->overwritten_events);
        }
        InterlockedExchange64(&event.sequence, -sequence);
        std::memset(reinterpret_cast<std::uint8_t *>(&event) + sizeof(event.sequence), 0,
                    sizeof(event) - sizeof(event.sequence));
        LARGE_INTEGER qpc{};
        QueryPerformanceCounter(&qpc);
        event.qpc = qpc.QuadPart;
        event.type = static_cast<std::uint32_t>(type);
        event.state = static_cast<std::uint32_t>(
            InterlockedCompareExchange(&g_shared->runtime_state, 0, 0));
        event.error = static_cast<std::uint32_t>(
            InterlockedCompareExchange(&g_shared->error_code, 0, 0));
        event.online_frame = static_cast<std::uint32_t>(
            InterlockedCompareExchange(&g_shared->online_frame, 0, 0));
        return &event;
    }

    void CommitEvent(IpcEventV3 *event)
    {
        if (!event)
            return;
        const LONG64 sequence = -event->sequence;
        if (sequence <= 0)
            return;
        MemoryBarrier();
        InterlockedExchange64(&event->sequence, sequence);
    }

    void PublishEvent(IpcEventType type, const char *text = nullptr,
                      std::uint64_t value0 = 0, std::uint64_t value1 = 0,
                      std::uint64_t message_sequence = 0, std::uint64_t session_token = 0,
                      std::uint64_t peer_token = 0, std::uint32_t crc32 = 0,
                      std::uint16_t kind = 0, std::uint16_t count = 0,
                      std::uint32_t operation_frame = 0, std::uint32_t sender_slot = 0,
                      std::uint16_t port = 0, std::uint16_t opcode = 0,
                      std::int32_t payload = 0)
    {
        auto *event = BeginEvent(type);
        if (!event)
            return;
        event->message_sequence = message_sequence;
        event->session_token = session_token;
        event->peer_token = peer_token;
        event->value0 = value0;
        event->value1 = value1;
        event->crc32 = crc32;
        event->kind = kind;
        event->count = count;
        event->operation_frame = operation_frame;
        event->sender_slot = sender_slot;
        event->port = port;
        event->opcode = opcode;
        event->payload = payload;
        CopyText(event->message, sizeof(event->message), text);
        CommitEvent(event);
    }

    void SetRuntimeState(RuntimeState state, const char *status)
    {
        if (!g_shared)
            return;
        const auto previous = static_cast<RuntimeState>(
            InterlockedCompareExchange(&g_shared->runtime_state, 0, 0));
        CopyText(g_shared->status, sizeof(g_shared->status), status);
        InterlockedExchange(&g_shared->runtime_state, static_cast<LONG>(state));
        if (previous != state)
        {
            PublishEvent(IpcEventType::RuntimeStateChanged, status,
                         static_cast<std::uint32_t>(previous), static_cast<std::uint32_t>(state));
        }
    }

    void SetCompatibility(CompatibilityState state, ErrorCode error, const char *status,
                          const char *detail = nullptr)
    {
        if (!g_shared)
            return;
        const char *safe_status = status ? status : "";
        const char *safe_detail = detail ? detail : "";
        const bool changed = InterlockedCompareExchange(&g_shared->compatibility_state, 0, 0) !=
                                 static_cast<LONG>(state) ||
                             InterlockedCompareExchange(&g_shared->error_code, 0, 0) !=
                                 static_cast<LONG>(error) ||
                             std::strcmp(g_shared->status, safe_status) != 0 ||
                             std::strcmp(g_shared->error_detail, safe_detail) != 0;
        CopyText(g_shared->status, sizeof(g_shared->status), safe_status);
        CopyText(g_shared->error_detail, sizeof(g_shared->error_detail), safe_detail);
        InterlockedExchange(&g_shared->error_code, static_cast<LONG>(error));
        InterlockedExchange(&g_shared->compatibility_state, static_cast<LONG>(state));
        if (changed)
        {
            PublishEvent(state == CompatibilityState::Unsupported ? IpcEventType::Error
                                                                  : IpcEventType::CompatibilityChanged,
                         detail ? detail : status);
        }
    }

    void FailRuntime(ErrorCode error, const char *detail, bool fatal)
    {
        if (!g_shared)
            return;
        if (g_session)
        {
            const RuntimeState session_state = g_session->State();
            if (session_state == RuntimeState::Discovering || session_state == RuntimeState::Hello ||
                session_state == RuntimeState::Warmup || session_state == RuntimeState::Active)
            {
                g_session->FailExternal(error, detail);
            }
            fatal = fatal || g_session->State() == RuntimeState::FailedFatal;
        }
        InterlockedExchange(&g_shared->error_code, static_cast<LONG>(error));
        CopyText(g_shared->error_detail, sizeof(g_shared->error_detail), detail);
        SetRuntimeState(fatal ? RuntimeState::FailedFatal : RuntimeState::FailedPreActive,
                        fatal ? "FAILED_FATAL：同步扩展已停止 frame 推进"
                              : "FAILED_PRE_ACTIVE：sidecar 已关闭，原版继续");
        PublishEvent(IpcEventType::SyncFailure, detail,
                     static_cast<std::uint32_t>(error), fatal ? 1u : 0u);
    }

    bool OpenSharedControlBlock()
    {
        wchar_t name[64]{};
        BuildIpcMappingName(GetCurrentProcessId(), name);
        g_mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
        if (!g_mapping)
            return false;
        g_shared = static_cast<SharedControlBlockV3 *>(MapViewOfFile(
            g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedControlBlockV3)));
        if (!g_shared || g_shared->magic != kIpcMagic || g_shared->abi_version != kIpcAbiVersion ||
            g_shared->struct_size != sizeof(SharedControlBlockV3) ||
            g_shared->process_id != GetCurrentProcessId())
        {
            if (g_shared)
                UnmapViewOfFile(g_shared);
            CloseHandle(g_mapping);
            g_shared = nullptr;
            g_mapping = nullptr;
            return false;
        }
        return true;
    }

    void CloseSharedControlBlock()
    {
        if (g_shared)
        {
            UnmapViewOfFile(g_shared);
            g_shared = nullptr;
        }
        if (g_mapping)
        {
            CloseHandle(g_mapping);
            g_mapping = nullptr;
        }
    }

    bool IsTargetImage()
    {
        wchar_t path[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(nullptr, path, _countof(path));
        if (!length || length >= _countof(path))
            return false;
        const wchar_t *filename = wcsrchr(path, L'\\');
        filename = filename ? filename + 1 : path;
        return _wcsicmp(filename, L"isaac-ng.exe") == 0;
    }

    bool MatchPattern(const std::uint8_t *address, const int *pattern, std::size_t count)
    {
        for (std::size_t index = 0; index < count; ++index)
        {
            if (pattern[index] >= 0 &&
                address[index] != static_cast<std::uint8_t>(pattern[index]))
                return false;
        }
        return true;
    }

    bool IsImageRangeValid(std::uint32_t rva, std::size_t size)
    {
        __try
        {
            const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(g_main_base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE)
                return false;
            const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS32 *>(g_main_base + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE ||
                nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC)
                return false;
            const std::size_t image_size = nt->OptionalHeader.SizeOfImage;
            return rva <= image_size && size <= image_size - rva;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool ValidateCriticalSites()
    {
        if (!IsImageRangeValid(kFrameCallRva, kFrameCallBytes.size()) || kDispatchCallRva < 4 ||
            !IsImageRangeValid(kDispatchCallRva - 4, kDispatchFeature.size()) ||
            !IsImageRangeValid(kLuaRegistrationRva, kLuaRegistrationFeature.size()) ||
            !IsImageRangeValid(kManagerPointerRva, sizeof(void *)) ||
            !IsImageRangeValid(kSteamNetworkingContextRva, sizeof(void *)) ||
            !IsImageRangeValid(kNetworkBackendObjectRva, sizeof(void *)))
            return false;
        bool descriptor_matches = false;
        __try
        {
            descriptor_matches = *reinterpret_cast<void **>(g_main_base + kSteamNetworkingContextRva) ==
                                 g_main_base + kSteamNetworkingContextInitRva;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            descriptor_matches = false;
        }
        return descriptor_matches &&
               std::memcmp(g_main_base + kFrameCallRva, kFrameCallBytes.data(), kFrameCallBytes.size()) == 0 &&
               std::memcmp(g_main_base + kDispatchCallRva - 4, kDispatchFeature.data(),
                           kDispatchFeature.size()) == 0 &&
               MatchPattern(g_main_base + kLuaRegistrationRva, kLuaRegistrationFeature.data(),
                            kLuaRegistrationFeature.size());
    }

    void AppendU16(std::vector<std::uint8_t> &bytes, std::uint16_t value)
    {
        bytes.push_back(static_cast<std::uint8_t>(value));
        bytes.push_back(static_cast<std::uint8_t>(value >> 8));
    }

    void AppendU32(std::vector<std::uint8_t> &bytes, std::uint32_t value)
    {
        for (unsigned shift = 0; shift < 32; shift += 8)
        {
            bytes.push_back(static_cast<std::uint8_t>(value >> shift));
        }
    }

    bool ComputeBuildFingerprint(Hash256 &output)
    {
        wchar_t path[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(nullptr, path, _countof(path));
        if (!length || length >= _countof(path))
            return false;
        std::ifstream input(std::filesystem::path(path), std::ios::binary);
        if (!input)
            return false;
        std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(input)),
                                        std::istreambuf_iterator<char>());
        if (image.size() < sizeof(IMAGE_DOS_HEADER))
            return false;
        const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(image.data());
        if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
            static_cast<std::size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS32) > image.size())
        {
            return false;
        }
        const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS32 *>(image.data() + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE ||
            nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC)
            return false;
        const auto *sections = IMAGE_FIRST_SECTION(nt);
        const std::size_t section_offset =
            reinterpret_cast<const std::uint8_t *>(sections) - image.data();
        if (nt->FileHeader.NumberOfSections == 0 || nt->FileHeader.NumberOfSections > 96 ||
            section_offset > image.size() ||
            static_cast<std::size_t>(nt->FileHeader.NumberOfSections) * sizeof(IMAGE_SECTION_HEADER) >
                image.size() - section_offset)
            return false;
        const std::uint8_t *text = nullptr;
        std::uint32_t text_size = 0;
        for (unsigned index = 0; index < nt->FileHeader.NumberOfSections; ++index)
        {
            char name[9]{};
            std::memcpy(name, sections[index].Name, 8);
            if (std::strcmp(name, ".text") != 0)
                continue;
            const std::size_t offset = sections[index].PointerToRawData;
            text_size = sections[index].SizeOfRawData;
            if (offset + text_size > image.size())
                return false;
            text = image.data() + offset;
            break;
        }
        if (!text || !text_size)
            return false;
        std::vector<std::uint8_t> bytes;
        AppendU32(bytes, nt->FileHeader.TimeDateStamp);
        AppendU32(bytes, nt->OptionalHeader.SizeOfImage);
        bytes.insert(bytes.end(), text, text + text_size);
        AppendU16(bytes, kProtocolVersion);
        AppendU16(bytes, static_cast<std::uint16_t>(kIpcAbiVersion));
        bytes.push_back(kCustomChannel);
        AppendU16(bytes, kLeadFrames);
        AppendU16(bytes, kMaxBatchRecords);
        constexpr char product[] = "IsaacSyncV2-M4";
        bytes.insert(bytes.end(), product, product + sizeof(product) - 1);
        constexpr std::uint32_t critical_rvas[] = {
            kFrameCallRva,
            kDispatchCallRva,
            kLuaRegistrationRva,
            kManagerPointerRva,
            kSteamNetworkingContextRva,
            kSteamNetworkingContextInitRva,
            kNetworkBackendObjectRva,
            kSteamBackendVtableRva,
        };
        for (const auto rva : critical_rvas)
            AppendU32(bytes, rva);
        return Sha256(bytes.data(), bytes.size(), output);
    }

    std::vector<HANDLE> SuspendOtherThreads()
    {
        std::vector<HANDLE> threads;
        HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snapshot == INVALID_HANDLE_VALUE)
            return threads;
        THREADENTRY32 entry{sizeof(entry)};
        if (Thread32First(snapshot, &entry))
        {
            do
            {
                if (entry.th32OwnerProcessID != GetCurrentProcessId() ||
                    entry.th32ThreadID == GetCurrentThreadId())
                    continue;
                HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID);
                if (!thread)
                    continue;
                if (SuspendThread(thread) == static_cast<DWORD>(-1))
                {
                    CloseHandle(thread);
                    continue;
                }
                threads.push_back(thread);
            } while (Thread32Next(snapshot, &entry));
        }
        CloseHandle(snapshot);
        return threads;
    }

    void ResumeThreads(std::vector<HANDLE> &threads)
    {
        for (HANDLE thread : threads)
        {
            ResumeThread(thread);
            CloseHandle(thread);
        }
        threads.clear();
    }

    void *DecodeCallTarget(std::uint8_t *call)
    {
        const auto displacement = *reinterpret_cast<std::int32_t *>(call + 1);
        return call + 5 + displacement;
    }

    bool InstallFramePatch()
    {
        auto *call = g_main_base + kFrameCallRva;
        if (std::memcmp(call, kFrameCallBytes.data(), kFrameCallBytes.size()) != 0)
            return false;
        g_frame_update = reinterpret_cast<FrameUpdateFn>(DecodeCallTarget(call));
        g_frame_patch.call = call;
        g_frame_patch.original_displacement = *reinterpret_cast<std::int32_t *>(call + 1);
        const auto next = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(call + 5));
        const auto target = static_cast<std::int64_t>(
            reinterpret_cast<std::uintptr_t>(&FrameUpdateHook));
        const std::int64_t displacement = target - next;
        if (displacement < (std::numeric_limits<std::int32_t>::min)() ||
            displacement > (std::numeric_limits<std::int32_t>::max)())
            return false;
        g_frame_patch.replacement_displacement = static_cast<std::int32_t>(displacement);
        auto threads = SuspendOtherThreads();
        DWORD old_protection = 0;
        const bool writable = VirtualProtect(call + 1, sizeof(std::int32_t), PAGE_EXECUTE_READWRITE,
                                             &old_protection) != FALSE;
        if (writable)
        {
            *reinterpret_cast<std::int32_t *>(call + 1) = g_frame_patch.replacement_displacement;
            DWORD ignored = 0;
            VirtualProtect(call + 1, sizeof(std::int32_t), old_protection, &ignored);
            FlushInstructionCache(GetCurrentProcess(), call, 5);
            g_frame_patch.installed = true;
        }
        ResumeThreads(threads);
        return writable;
    }

    bool InstallDispatchPatch()
    {
        auto *call = g_main_base + kDispatchCallRva;
        if (std::memcmp(g_main_base + kDispatchCallRva - 4, kDispatchFeature.data(),
                        kDispatchFeature.size()) != 0 ||
            std::memcmp(call, kDispatchCallBytes.data(), kDispatchCallBytes.size()) != 0)
        {
            return false;
        }
        g_dispatch = reinterpret_cast<DispatchFn>(DecodeCallTarget(call));
        g_dispatch_patch.call = call;
        g_dispatch_patch.original_displacement = *reinterpret_cast<std::int32_t *>(call + 1);
        const auto next = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(call + 5));
        const auto target = static_cast<std::int64_t>(
            reinterpret_cast<std::uintptr_t>(&DispatchHook));
        const std::int64_t displacement = target - next;
        if (displacement < (std::numeric_limits<std::int32_t>::min)() ||
            displacement > (std::numeric_limits<std::int32_t>::max)())
            return false;
        g_dispatch_patch.replacement_displacement = static_cast<std::int32_t>(displacement);
        auto threads = SuspendOtherThreads();
        DWORD old_protection = 0;
        const bool writable = VirtualProtect(call + 1, sizeof(std::int32_t), PAGE_EXECUTE_READWRITE,
                                             &old_protection) != FALSE;
        if (writable)
        {
            *reinterpret_cast<std::int32_t *>(call + 1) = g_dispatch_patch.replacement_displacement;
            DWORD ignored = 0;
            VirtualProtect(call + 1, sizeof(std::int32_t), old_protection, &ignored);
            FlushInstructionCache(GetCurrentProcess(), call, 5);
            g_dispatch_patch.installed = true;
        }
        ResumeThreads(threads);
        return writable;
    }

    bool RestoreFramePatch()
    {
        if (!g_frame_patch.installed || !g_frame_patch.call)
            return true;
        auto threads = SuspendOtherThreads();
        auto *displacement = reinterpret_cast<std::int32_t *>(g_frame_patch.call + 1);
        if (*displacement != g_frame_patch.replacement_displacement)
        {
            g_frame_patch.installed = false;
            ResumeThreads(threads);
            return true;
        }
        DWORD old_protection = 0;
        bool restored = false;
        if (VirtualProtect(displacement, sizeof(*displacement), PAGE_EXECUTE_READWRITE,
                           &old_protection))
        {
            *displacement = g_frame_patch.original_displacement;
            DWORD ignored = 0;
            VirtualProtect(displacement, sizeof(*displacement), old_protection, &ignored);
            FlushInstructionCache(GetCurrentProcess(), g_frame_patch.call, 5);
            restored = *displacement == g_frame_patch.original_displacement;
        }
        if (restored)
            g_frame_patch.installed = false;
        ResumeThreads(threads);
        return restored;
    }

    bool RestoreDispatchPatch()
    {
        if (!g_dispatch_patch.installed || !g_dispatch_patch.call)
            return true;
        auto threads = SuspendOtherThreads();
        auto *displacement = reinterpret_cast<std::int32_t *>(g_dispatch_patch.call + 1);
        if (*displacement != g_dispatch_patch.replacement_displacement)
        {
            g_dispatch_patch.installed = false;
            ResumeThreads(threads);
            return true;
        }
        DWORD old_protection = 0;
        bool restored = false;
        if (VirtualProtect(displacement, sizeof(*displacement), PAGE_EXECUTE_READWRITE,
                           &old_protection))
        {
            *displacement = g_dispatch_patch.original_displacement;
            DWORD ignored = 0;
            VirtualProtect(displacement, sizeof(*displacement), old_protection, &ignored);
            FlushInstructionCache(GetCurrentProcess(), g_dispatch_patch.call, 5);
            restored = *displacement == g_dispatch_patch.original_displacement;
        }
        if (restored)
            g_dispatch_patch.installed = false;
        ResumeThreads(threads);
        return restored;
    }

    void **FindIatSlot(HMODULE module, const char *import_name)
    {
        auto *base = reinterpret_cast<std::uint8_t *>(module);
        const auto *dos = reinterpret_cast<IMAGE_DOS_HEADER *>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
            return nullptr;
        const auto *nt = reinterpret_cast<IMAGE_NT_HEADERS32 *>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE)
            return nullptr;
        const auto directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!directory.VirtualAddress)
            return nullptr;
        auto *descriptor = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR *>(base + directory.VirtualAddress);
        for (; descriptor->Name; ++descriptor)
        {
            auto *original = descriptor->OriginalFirstThunk
                                 ? reinterpret_cast<IMAGE_THUNK_DATA32 *>(base + descriptor->OriginalFirstThunk)
                                 : reinterpret_cast<IMAGE_THUNK_DATA32 *>(base + descriptor->FirstThunk);
            auto *thunk = reinterpret_cast<IMAGE_THUNK_DATA32 *>(base + descriptor->FirstThunk);
            for (; original->u1.AddressOfData; ++original, ++thunk)
            {
                if (IMAGE_SNAP_BY_ORDINAL32(original->u1.Ordinal))
                    continue;
                const auto *entry =
                    reinterpret_cast<IMAGE_IMPORT_BY_NAME *>(base + original->u1.AddressOfData);
                if (std::strcmp(reinterpret_cast<const char *>(entry->Name), import_name) == 0)
                {
                    return reinterpret_cast<void **>(&thunk->u1.Function);
                }
            }
        }
        return nullptr;
    }

    template <typename Function>
    bool InstallIatPatch(const char *name, void *replacement, IatPatch &patch,
                         Function &published_original)
    {
        void **slot = FindIatSlot(g_main_module, name);
        if (!slot || !replacement)
            return false;
        DWORD old_protection = 0;
        if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old_protection))
            return false;
        void *const original = *slot;
        if (!original || original == replacement)
        {
            DWORD ignored = 0;
            VirtualProtect(slot, sizeof(void *), old_protection, &ignored);
            return false;
        }
        patch = {slot, original, replacement, true};

        // Publish the callable original before making the wrapper reachable from
        // another thread. InterlockedExchangePointer is the release barrier for
        // both the function pointer and the IatPatch metadata.
        PublishOriginalBeforeIatReplacement(
            published_original, original, reinterpret_cast<void *volatile *>(slot), replacement);
        DWORD ignored = 0;
        VirtualProtect(slot, sizeof(void *), old_protection, &ignored);
        return *slot == replacement;
    }

    bool RestoreIatPatch(IatPatch &patch)
    {
        if (!patch.installed || !patch.slot)
            return true;
        if (*patch.slot != patch.replacement)
        {
            patch.installed = false;
            return true;
        }
        DWORD old_protection = 0;
        bool restored = false;
        if (VirtualProtect(patch.slot, sizeof(void *), PAGE_READWRITE, &old_protection))
        {
            InterlockedExchangePointer(patch.slot, patch.original);
            DWORD ignored = 0;
            VirtualProtect(patch.slot, sizeof(void *), old_protection, &ignored);
            restored = *patch.slot == patch.original;
        }
        if (restored)
            patch.installed = false;
        return restored;
    }

    bool IsExecutableAddress(void *address)
    {
        MEMORY_BASIC_INFORMATION info{};
        if (!address || !VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT)
        {
            return false;
        }
        const DWORD protection = info.Protect & 0xFFu;
        return protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ ||
               protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
    }

    bool IsAddressOwnedByModule(void *address, const wchar_t *expected_name)
    {
        HMODULE owner = nullptr;
        if (!address || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                            reinterpret_cast<LPCWSTR>(address), &owner))
            return false;
        wchar_t path[MAX_PATH]{};
        const DWORD length = GetModuleFileNameW(owner, path, _countof(path));
        if (!length || length >= _countof(path))
            return false;
        const wchar_t *name = wcsrchr(path, L'\\');
        name = name ? name + 1 : path;
        return _wcsicmp(name, expected_name) == 0;
    }

    bool ValidateSteamFunctions()
    {
        if (!g_steam_interface || !g_steam_vtable)
            return false;
        __try
        {
            return *reinterpret_cast<void ***>(g_steam_interface) == g_steam_vtable &&
                   g_steam_vtable[0] == g_steam_functions[0] &&
                   g_steam_vtable[1] == g_steam_functions[1] &&
                   g_steam_vtable[2] == g_steam_functions[2] &&
                   IsAddressOwnedByModule(g_steam_functions[0], L"steamclient.dll") &&
                   IsAddressOwnedByModule(g_steam_functions[1], L"steamclient.dll") &&
                   IsAddressOwnedByModule(g_steam_functions[2], L"steamclient.dll");
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    bool TryCaptureSteamContextUnsafe(void *context)
    {
        if (!context)
            return false;
        void *interface_pointer = *reinterpret_cast<void **>(context);
        if (!interface_pointer)
            return false;
        void **vtable = *reinterpret_cast<void ***>(interface_pointer);
        if (!vtable || !IsExecutableAddress(vtable[0]) || !IsExecutableAddress(vtable[1]) ||
            !IsExecutableAddress(vtable[2]))
            return false;
        if (!IsAddressOwnedByModule(vtable[0], L"steamclient.dll") ||
            !IsAddressOwnedByModule(vtable[1], L"steamclient.dll") ||
            !IsAddressOwnedByModule(vtable[2], L"steamclient.dll"))
        {
            SetCompatibility(CompatibilityState::Unsupported, ErrorCode::SteamVtableOwnerMismatch,
                             "DORMANT：检测到未知 Steam 网络 Hook",
                             "SteamNetworking006 前三个函数并非全部属于 steamclient.dll");
            InterlockedExchange(&g_steam_context_state, -1);
            return false;
        }
        g_steam_interface = interface_pointer;
        g_steam_vtable = vtable;
        g_steam_functions = {vtable[0], vtable[1], vtable[2]};
        g_steam_send = reinterpret_cast<SteamSendFn>(vtable[0]);
        g_steam_available = reinterpret_cast<SteamPacketAvailableFn>(vtable[1]);
        g_steam_receive = reinterpret_cast<SteamReceiveFn>(vtable[2]);
        InterlockedExchange(&g_steam_context_state, 1);
        PublishEvent(IpcEventType::SteamContext,
                     "SteamNetworking006 已捕获并缓存原函数（未修改虚表）",
                     reinterpret_cast<std::uintptr_t>(interface_pointer),
                     reinterpret_cast<std::uintptr_t>(vtable));
        return true;
    }

    bool TryCaptureSteamContext(void *context)
    {
        if (InterlockedCompareExchange(&g_steam_context_state, 0, 0) != 0)
        {
            return g_steam_interface != nullptr;
        }
        AcquireSRWLockExclusive(&g_steam_context_lock);
        bool result = g_steam_interface != nullptr;
        if (!result && InterlockedCompareExchange(&g_steam_context_state, 0, 0) == 0)
        {
            __try
            {
                result = TryCaptureSteamContextUnsafe(context);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                result = false;
            }
        }
        ReleaseSRWLockExclusive(&g_steam_context_lock);
        return result;
    }

    enum class LocalSteamIdResult
    {
        Waiting,
        Ready,
        MissingExports
    };

    LocalSteamIdResult ResolveLocalSteamId(std::uint64_t &steam_id)
    {
        steam_id = 0;
        HMODULE steam_api = GetModuleHandleW(L"steam_api.dll");
        if (!steam_api)
            return LocalSteamIdResult::Waiting;
        const auto get_h_user = reinterpret_cast<SteamGetHUserFn>(
            GetProcAddress(steam_api, "SteamAPI_GetHSteamUser"));
        const auto find_interface = reinterpret_cast<SteamFindUserInterfaceFn>(
            GetProcAddress(steam_api, "SteamInternal_FindOrCreateUserInterface"));
        const auto get_id = reinterpret_cast<SteamGetIdFn>(
            GetProcAddress(steam_api, "SteamAPI_ISteamUser_GetSteamID"));
        if (!get_h_user || !find_interface || !get_id)
            return LocalSteamIdResult::MissingExports;
        static constexpr const char *versions[] = {
            "SteamUser023",
            "SteamUser022",
            "SteamUser021",
            "SteamUser020",
            "SteamUser019",
        };
        const std::int32_t user = get_h_user();
        if (!user)
            return LocalSteamIdResult::Waiting;
        for (const char *version : versions)
        {
            void *interface_pointer = find_interface(user, version);
            if (!interface_pointer)
                continue;
            steam_id = get_id(interface_pointer);
            if (steam_id)
                return LocalSteamIdResult::Ready;
        }
        return LocalSteamIdResult::Waiting;
    }

    enum class RosterReadResult
    {
        Waiting,
        FewerThanTwo,
        Ready,
        TooMany,
        Invalid,
        LocalMismatch,
    };

    RosterReadResult ReadRoster(void *sync_manager, std::uint64_t local_id,
                                std::uint64_t &remote_id)
    {
        remote_id = 0;
        __try
        {
            auto **first = *reinterpret_cast<void ***>(sync_manager);
            auto **last = *reinterpret_cast<void ***>(static_cast<std::uint8_t *>(sync_manager) + 4);
            auto **capacity = *reinterpret_cast<void ***>(static_cast<std::uint8_t *>(sync_manager) + 8);
            if (!first && !last)
                return RosterReadResult::FewerThanTwo;
            if (!first || !last || last < first || capacity < last)
                return RosterReadResult::Waiting;
            const std::ptrdiff_t count = last - first;
            if (count < 2)
                return RosterReadResult::FewerThanTwo;
            if (count > 2)
                return RosterReadResult::TooMany;
            std::uint64_t ids[2]{};
            for (int index = 0; index < 2; ++index)
            {
                auto *device = static_cast<std::uint8_t *>(first[index]);
                auto *identity = device ? *reinterpret_cast<std::uint8_t **>(device + 0x374) : nullptr;
                if (!identity)
                    return RosterReadResult::Waiting;
                ids[index] = *reinterpret_cast<std::uint64_t *>(identity + 8);
            }
            if (!ids[0] || !ids[1] || ids[0] == ids[1])
                return RosterReadResult::Invalid;
            const bool first_local = ids[0] == local_id;
            const bool second_local = ids[1] == local_id;
            if (first_local == second_local)
                return RosterReadResult::LocalMismatch;
            remote_id = first_local ? ids[1] : ids[0];
            return RosterReadResult::Ready;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return RosterReadResult::Waiting;
        }
    }

    bool DiscoverCompatibility(void *sync_manager)
    {
        if (!g_shared || InterlockedCompareExchange(&g_unloading, 0, 0) != 0)
            return false;
        if (GetModuleHandleW(L"tractor_beam_native_hook.dll"))
        {
            SetCompatibility(CompatibilityState::Unsupported, ErrorCode::ThirdPartyHook,
                             "DORMANT：不支持当前第三方网络 Hook",
                             "检测到 tractor_beam_native_hook.dll");
            return false;
        }
        void *backend = nullptr;
        void **backend_vtable = nullptr;
        __try
        {
            backend = *reinterpret_cast<void **>(g_main_base + kNetworkBackendObjectRva);
            backend_vtable = backend ? *reinterpret_cast<void ***>(backend) : nullptr;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            backend = nullptr;
        }
        if (!backend || !backend_vtable)
        {
            SetCompatibility(CompatibilityState::WaitingForSteam, ErrorCode::None,
                             "DORMANT：等待 Steam 联机后端");
            return false;
        }
        if (backend_vtable != reinterpret_cast<void **>(g_main_base + kSteamBackendVtableRva))
        {
            g_shared->backend = backend_vtable == reinterpret_cast<void **>(
                                                      g_main_base + kEosBackendVtableRva)
                                    ? static_cast<std::uint32_t>(BackendKind::Eos)
                                    : static_cast<std::uint32_t>(BackendKind::Unknown);
            SetCompatibility(CompatibilityState::Unsupported, ErrorCode::BackendMismatch,
                             "DORMANT：当前网络后端不受支持",
                             "V2/M4 仅支持 backend 2 / SteamNetworking006");
            return false;
        }
        g_shared->backend = static_cast<std::uint32_t>(BackendKind::Steam);
        if (!g_steam_interface && g_steam_context_init)
        {
            bool descriptor_matches = false;
            __try
            {
                descriptor_matches = *reinterpret_cast<void **>(g_main_base + kSteamNetworkingContextRva) ==
                                     g_main_base + kSteamNetworkingContextInitRva;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                descriptor_matches = false;
            }
            if (descriptor_matches)
            {
                void *context = g_steam_context_init(g_main_base + kSteamNetworkingContextRva);
                TryCaptureSteamContext(context);
            }
        }
        if (!g_steam_interface || !ValidateSteamFunctions())
        {
            SetCompatibility(CompatibilityState::WaitingForSteam, ErrorCode::None,
                             "DORMANT：等待 SteamNetworking006 上下文");
            return false;
        }
        if (!g_local_steam_id)
        {
            const auto identity = ResolveLocalSteamId(g_local_steam_id);
            if (identity == LocalSteamIdResult::MissingExports)
            {
                SetCompatibility(CompatibilityState::Unsupported, ErrorCode::SteamExportsMissing,
                                 "DORMANT：无法读取本地 Steam 身份",
                                 "steam_api.dll 缺少 V2 所需 flat API exports");
                return false;
            }
            if (identity == LocalSteamIdResult::Waiting)
            {
                SetCompatibility(CompatibilityState::WaitingForSteam, ErrorCode::None,
                                 "DORMANT：等待本地 Steam 用户身份");
                return false;
            }
        }
        std::uint64_t remote_id = 0;
        const auto roster = ReadRoster(sync_manager, g_local_steam_id, remote_id);
        if (roster == RosterReadResult::Waiting ||
            roster == RosterReadResult::FewerThanTwo)
        {
            SetCompatibility(CompatibilityState::WaitingForRoster, ErrorCode::None,
                             "DORMANT：等待恰好两个 Steam 玩家");
            return false;
        }
        if (roster != RosterReadResult::Ready)
        {
            const ErrorCode error = roster == RosterReadResult::LocalMismatch
                                        ? ErrorCode::LocalIdentityMismatch
                                        : ErrorCode::RosterShape;
            SetCompatibility(CompatibilityState::Unsupported, error,
                             "DORMANT：不支持当前玩家布局",
                             "V2/M4 要求恰好两个不同 SteamID64 且本地身份唯一匹配");
            return false;
        }
        if (g_remote_steam_id && g_remote_steam_id != remote_id && g_session)
        {
            FailRuntime(ErrorCode::RosterShape, "已冻结的远端 Steam peer 发生变化",
                        g_session->State() == RuntimeState::Active);
            return false;
        }
        const bool roster_changed = g_remote_steam_id != remote_id;
        g_remote_steam_id = remote_id;
        g_local_slot = g_local_steam_id < g_remote_steam_id ? 0u : 1u;
        InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&g_shared->local_peer_token),
                              static_cast<LONG64>(g_local_steam_id % 1000000));
        InterlockedExchange64(reinterpret_cast<volatile LONG64 *>(&g_shared->remote_peer_token),
                              static_cast<LONG64>(g_remote_steam_id % 1000000));
        SetCompatibility(CompatibilityState::Ready, ErrorCode::None,
                         InterlockedCompareExchange(&g_start_requested, 0, 0)
                             ? "Steam 双 peer Ready；等待正式 session"
                             : "DORMANT：Steam 双 peer Ready；等待 Lua Start");
        if (roster_changed)
        {
            PublishEvent(IpcEventType::Roster, "V2 双 peer roster 已冻结（SteamID 已脱敏）",
                         g_local_steam_id % 1000000, g_remote_steam_id % 1000000);
        }
        return true;
    }

    enum class SessionEnvironmentResult
    {
        Ready,
        PendingEnd,
        Ended,
        Invalid
    };

    SessionEnvironmentResult ValidateSessionEnvironment(void *sync_manager)
    {
        if (!g_session)
            return SessionEnvironmentResult::Invalid;
        const bool fatal = g_session->State() == RuntimeState::Active;
        const auto fail = [fatal](ErrorCode error, const char *detail)
        {
            FailRuntime(error, detail, fatal);
            return SessionEnvironmentResult::Invalid;
        };
        if (GetModuleHandleW(L"tractor_beam_native_hook.dll"))
        {
            return fail(ErrorCode::ThirdPartyHook,
                        "third-party networking hook appeared after session freeze");
        }
        void *backend = nullptr;
        void **backend_vtable = nullptr;
        __try
        {
            backend = *reinterpret_cast<void **>(g_main_base + kNetworkBackendObjectRva);
            backend_vtable = backend ? *reinterpret_cast<void ***>(backend) : nullptr;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            backend = nullptr;
        }
        if (!backend || !backend_vtable)
        {
            return SessionEnvironmentResult::Ended;
        }
        if (backend_vtable != reinterpret_cast<void **>(g_main_base + kSteamBackendVtableRva))
        {
            return fail(ErrorCode::BackendMismatch,
                        "Steam backend changed after session freeze");
        }
        if (!ValidateSteamFunctions())
        {
            return fail(ErrorCode::SteamFunctionsChanged,
                        "SteamNetworking006 function pointers changed after validation");
        }
        std::uint64_t remote_id = 0;
        const RosterReadResult roster = ReadRoster(sync_manager, g_local_steam_id, remote_id);
        if (roster == RosterReadResult::Waiting)
        {
            // A transient vector/identity read is not proof that the original
            // peer left. Keep the current gate semantics and wait for either a
            // valid roster or the explicit fewer-than-two observation.
            g_roster_end_tracker.ObserveReady();
            return SessionEnvironmentResult::PendingEnd;
        }
        if (roster == RosterReadResult::FewerThanTwo)
        {
            if (!g_roster_end_tracker.ObserveMissing())
            {
                return SessionEnvironmentResult::PendingEnd;
            }
            return SessionEnvironmentResult::Ended;
        }
        g_roster_end_tracker.ObserveReady();
        if (roster != RosterReadResult::Ready || remote_id != g_remote_steam_id)
        {
            return fail(ErrorCode::RosterShape,
                        "frozen two-peer roster changed during the sidecar session");
        }
        return SessionEnvironmentResult::Ready;
    }

    void *__cdecl SteamContextInitHook(void *init_data)
    {
        EnterHook();
        void *context = g_steam_context_init(init_data);
        if (InterlockedCompareExchange(&g_unloading, 0, 0) == 0 &&
            init_data == g_main_base + kSteamNetworkingContextRva)
        {
            bool descriptor_matches = false;
            __try
            {
                descriptor_matches = *reinterpret_cast<void **>(init_data) ==
                                     g_main_base + kSteamNetworkingContextInitRva;
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                descriptor_matches = false;
            }
            if (descriptor_matches)
                TryCaptureSteamContext(context);
        }
        LeaveHook();
        return context;
    }

    ErrorCode FrameStoreError(FrameStoreResult result)
    {
        switch (result)
        {
        case FrameStoreResult::InvalidOperation:
            return ErrorCode::FrameUnknownPort;
        case FrameStoreResult::Window:
        case FrameStoreResult::Overflow:
            return ErrorCode::FrameWindow;
        case FrameStoreResult::Conflict:
            return ErrorCode::FrameConflict;
        case FrameStoreResult::Capacity:
            return ErrorCode::FrameStoreCapacity;
        default:
            return ErrorCode::FrameStateViolation;
        }
    }

    LuaManifestEntry *FindManifest(std::uint16_t port)
    {
        for (std::uint32_t index = 0; index < g_manifest_count; ++index)
        {
            if (g_manifest[index].port == port)
                return &g_manifest[index];
        }
        return nullptr;
    }

    void PublishOperationEvent(IpcEventType type, const char *text, std::uint32_t frame,
                               std::uint32_t sender_slot, const CustomFrameOpV1 &operation,
                               ErrorCode error = ErrorCode::None)
    {
        auto *event = BeginEvent(type);
        if (!event)
            return;
        event->error = static_cast<std::uint32_t>(error);
        event->session_token = SessionToken(g_session ? g_session->Session() : SessionId{});
        event->peer_token = (sender_slot == g_local_slot ? g_local_steam_id : g_remote_steam_id) %
                            1000000;
        event->operation_frame = frame;
        event->sender_slot = sender_slot;
        event->port = operation.port;
        event->opcode = operation.opcode;
        event->payload = operation.payload;
        CopyText(event->message, sizeof(event->message), text);
        CommitEvent(event);
    }

    class RuntimeCallbacks final : public ISessionCallbacks
    {
    public:
        ErrorCode OnFrameBatch(const DecodedFrameBatch &batch,
                               std::uint32_t local_online_frame) override
        {
            if (!EnsureFrameStores(local_online_frame))
                return ErrorCode::FrameStateViolation;
            std::uint64_t inserted = 0;
            std::uint64_t duplicates = 0;
            for (std::uint16_t index = 0; index < batch.count; ++index)
            {
                const std::uint32_t frame = batch.first_frame + index;
                const auto &operation = batch.records[index];
                if (!IsCanonicalOperation(operation))
                    return ErrorCode::FrameUnknownPort;
                if (!IsNoOp(operation))
                {
                    if (!g_session || g_session->State() != RuntimeState::Active)
                    {
                        return ErrorCode::NonEmptyOperationUnsupported;
                    }
                    if (!FindManifest(operation.port))
                        return ErrorCode::FrameUnknownPort;
                }
                const auto result = g_remote_store.Insert(frame, operation,
                                                          local_online_frame);
                if (result == FrameStoreResult::Inserted)
                {
                    ++inserted;
                    if (!IsNoOp(operation))
                    {
                        InterlockedIncrement64(&g_shared->non_empty_received);
                        PublishOperationEvent(IpcEventType::SyncRecordReceived,
                                              "non-empty record received",
                                              frame, 1u - g_local_slot, operation);
                    }
                }
                else if (result == FrameStoreResult::Duplicate)
                {
                    ++duplicates;
                }
                else
                {
                    return FrameStoreError(result);
                }
            }
            if (g_shared)
            {
                InterlockedIncrement64(&g_shared->batches_received);
                InterlockedAdd64(&g_shared->records_received, static_cast<LONG64>(inserted));
                InterlockedAdd64(&g_shared->duplicate_records, static_cast<LONG64>(duplicates));
                InterlockedExchange(&g_shared->received_through,
                                    static_cast<LONG>(g_remote_store.DisplayThrough()));
            }
            return ErrorCode::None;
        }
    };

    class RuntimeSteamApi final : public ISteamNetworking006Api
    {
    public:
        bool Send(std::uint64_t remote_steam_id, const void *data, std::uint32_t size,
                  int send_mode, int channel) override
        {
            if (!g_shared || !ValidateSteamFunctions() || !g_steam_send ||
                remote_steam_id != g_remote_steam_id)
            {
                return false;
            }
            InterlockedIncrement64(&g_shared->channel_fd_calls);
            InterlockedIncrement64(&g_shared->channel_fd_sends);
            const bool sent = g_steam_send(g_steam_interface, remote_steam_id, data, size,
                                           send_mode, channel);
            SidecarHeaderV1 header{};
            if (size >= sizeof(header))
                std::memcpy(&header, data, sizeof(header));
            if (sent)
            {
                InterlockedIncrement64(&g_shared->packets_sent);
                std::uint32_t first_frame = 0;
                std::uint16_t count = 0;
                if (header.kind == static_cast<std::uint8_t>(MessageKind::FrameBatch) &&
                    size >= sizeof(header) + sizeof(FrameBatchPrefixV1))
                {
                    FrameBatchPrefixV1 prefix{};
                    std::memcpy(&prefix, static_cast<const std::uint8_t *>(data) + sizeof(header),
                                sizeof(prefix));
                    first_frame = prefix.first_frame;
                    count = prefix.record_count;
                }
                PublishEvent(header.kind == static_cast<std::uint8_t>(MessageKind::FrameBatch)
                                 ? IpcEventType::SyncFrameSend
                                 : IpcEventType::SyncHandshake,
                             "channel 0xFD packet sent", first_frame, size,
                             header.message_sequence, SessionToken(g_session ? g_session->Session() : SessionId{}),
                             g_local_steam_id % 1000000, header.crc32, header.kind, count);
            }
            return sent;
        }

        bool Available(std::uint32_t *size, int channel) override
        {
            if (!g_shared || !ValidateSteamFunctions() || !g_steam_available)
                return false;
            InterlockedIncrement64(&g_shared->channel_fd_calls);
            InterlockedIncrement64(&g_shared->channel_fd_polls);
            return g_steam_available(g_steam_interface, size, channel);
        }

        bool Read(void *buffer, std::uint32_t capacity, std::uint32_t *size,
                  std::uint64_t *remote_steam_id, int channel) override
        {
            if (!g_shared || !ValidateSteamFunctions() || !g_steam_receive)
                return false;
            InterlockedIncrement64(&g_shared->channel_fd_calls);
            InterlockedIncrement64(&g_shared->channel_fd_receives);
            return g_steam_receive(g_steam_interface, buffer, capacity, size,
                                   remote_steam_id, channel);
        }
    };

    class RuntimePacketConsumer final : public ISteamPacketConsumer
    {
    public:
        RuntimePacketConsumer(std::uint32_t frame, std::uint64_t now_ms)
            : frame_(frame), now_ms_(now_ms) {}

        bool Consume(const std::uint8_t *packet, std::uint32_t size,
                     std::uint64_t remote_steam_id) override
        {
            DecodedPacket retired{};
            const RetiredPacketResult retired_result = g_retired_session_filter.Consume(
                packet, size, remote_steam_id, retired);
            if (retired_result == RetiredPacketResult::Discarded)
            {
                InterlockedIncrement64(&g_shared->packets_received);
                std::uint32_t first_frame = 0;
                std::uint16_t count = 0;
                if (retired.header.kind == static_cast<std::uint8_t>(MessageKind::FrameBatch) &&
                    retired.payload_size >= sizeof(FrameBatchPrefixV1))
                {
                    FrameBatchPrefixV1 prefix{};
                    std::memcpy(&prefix, retired.payload, sizeof(prefix));
                    first_frame = prefix.first_frame;
                    count = prefix.record_count;
                }
                PublishEvent(retired.header.kind == static_cast<std::uint8_t>(
                                                        MessageKind::FrameBatch)
                                 ? IpcEventType::SyncFrameReceive
                                 : IpcEventType::SyncHandshake,
                             "channel 0xFD stale packet received and discarded",
                             first_frame, size, retired.header.message_sequence,
                             SessionToken(g_retired_session_filter.Session()),
                             remote_steam_id % 1000000, retired.header.crc32,
                             retired.header.kind, count);
                return true;
            }
            if (!g_session || !g_session->Receive(packet, size, frame_, now_ms_))
            {
                if (g_session)
                {
                    FailRuntime(g_session->Error(), g_session->ErrorText(),
                                g_session->State() == RuntimeState::FailedFatal);
                }
                return false;
            }
            InterlockedIncrement64(&g_shared->packets_received);
            SidecarHeaderV1 header{};
            std::memcpy(&header, packet, sizeof(header));
            std::uint32_t first_frame = 0;
            std::uint16_t count = 0;
            if (header.kind == static_cast<std::uint8_t>(MessageKind::FrameBatch) &&
                size >= sizeof(header) + sizeof(FrameBatchPrefixV1))
            {
                FrameBatchPrefixV1 prefix{};
                std::memcpy(&prefix, packet + sizeof(header), sizeof(prefix));
                first_frame = prefix.first_frame;
                count = prefix.record_count;
            }
            PublishEvent(header.kind == static_cast<std::uint8_t>(MessageKind::FrameBatch)
                             ? IpcEventType::SyncFrameReceive
                             : IpcEventType::SyncHandshake,
                         "channel 0xFD packet received", first_frame, size,
                         header.message_sequence, SessionToken(g_session->Session()),
                         remote_steam_id % 1000000, header.crc32, header.kind, count);
            return true;
        }

    private:
        std::uint32_t frame_ = 0;
        std::uint64_t now_ms_ = 0;
    };

    bool IsSmokeManifest()
    {
        return g_manifest_count == 1 && g_manifest[0].version == kSmokeVersion &&
               g_manifest[0].port == kSmokePort &&
               std::strcmp(g_manifest[0].sync_id, kSmokeSyncId) == 0;
    }

    void ProcessTestCommand(std::uint64_t now_ms)
    {
        if (!g_shared)
            return;
        const LONG64 command = InterlockedCompareExchange64(&g_shared->test_command_sequence, 0, 0);
        const LONG64 ack = InterlockedCompareExchange64(&g_shared->test_ack_sequence, 0, 0);
        if (command == 0 || command == ack)
            return;
        TestCommandResult result = TestCommandResult::None;
        const LONG delay = InterlockedCompareExchange(&g_shared->test_delay_ms, 0, 0);
        const auto state = static_cast<RuntimeState>(
            InterlockedCompareExchange(&g_shared->runtime_state, 0, 0));
        if (state != RuntimeState::Active)
            result = TestCommandResult::NotActive;
        else if (!IsSmokeManifest())
            result = TestCommandResult::WrongManifest;
        else if (delay < 1 || delay > 1000)
            result = TestCommandResult::InvalidDelay;
        else if (now_ms < g_test_delay_until_ms)
            result = TestCommandResult::Busy;
        else
        {
            g_test_delay_until_ms = now_ms + static_cast<std::uint64_t>(delay);
            result = TestCommandResult::Accepted;
            PublishEvent(IpcEventType::TestDelay, "测试命令：暂停 sidecar receive drain",
                         static_cast<std::uint32_t>(delay), command);
        }
        InterlockedExchange(&g_shared->test_command_result, static_cast<LONG>(result));
        InterlockedExchange64(&g_shared->test_ack_sequence, command);
    }

    bool DrainPackets(std::uint32_t frame, std::uint64_t now_ms)
    {
        if (!g_session || !g_shared || !g_runtime_transport ||
            now_ms < g_test_delay_until_ms)
            return true;
        const bool fatal = g_session->State() == RuntimeState::Active;
        RuntimePacketConsumer consumer(frame, now_ms);
        const SteamDrainResult result = g_runtime_transport->Drain(
            consumer, kSteamDrainLimit);
        if (result == SteamDrainResult::None)
            return true;
        InterlockedIncrement64(&g_shared->packets_rejected);
        if (result == SteamDrainResult::ConsumerRejected)
            return false;
        if (result == SteamDrainResult::InvalidPacketSize)
        {
            FailRuntime(ErrorCode::PacketSize, "Steam reported an invalid 0xFD packet size", fatal);
        }
        else if (result == SteamDrainResult::WrongPeer)
        {
            FailRuntime(ErrorCode::PacketSender,
                        "Steam channel 0xFD returned a packet from the wrong peer", fatal);
        }
        else
        {
            FailRuntime(ErrorCode::TransportFailure,
                        "Steam channel 0xFD receive failed or returned the wrong size", fatal);
        }
        return false;
    }

    bool GenerateSessionId(SessionId &session)
    {
        session.fill(0);
        return BCRYPT_SUCCESS(BCryptGenRandom(nullptr, session.data(),
                                              static_cast<ULONG>(session.size()),
                                              BCRYPT_USE_SYSTEM_PREFERRED_RNG));
    }

    void PublishSessionFlags()
    {
        if (!g_shared || !g_session)
            return;
        LONG flags = InterlockedCompareExchange(&g_shared->flags, 0, 0);
        flags &= ~(IpcFlagSessionBound | IpcFlagCoordinator | IpcFlagActivationCommitted);
        if (g_session->SessionBound())
            flags |= IpcFlagSessionBound;
        if (g_session->IsCoordinator())
            flags |= IpcFlagCoordinator;
        if (g_session->Committed())
            flags |= IpcFlagActivationCommitted;
        InterlockedExchange(&g_shared->flags, flags);
        std::memcpy(g_shared->session_id, g_session->Session().data(), g_session->Session().size());
        InterlockedExchange(&g_shared->activation_frame,
                            static_cast<LONG>(g_session->ActivationFrame()));
    }

    bool StartSession(void *manager, std::uint32_t frame, std::uint64_t now_ms)
    {
        if (g_session)
            return true;
        if (!g_runtime_steam_api || !g_runtime_callbacks)
            return false;
        SessionConfig config{};
        config.build_hash = g_build_hash;
        config.manifest_hash = g_manifest_hash;
        config.local_steam_id = g_local_steam_id;
        config.remote_steam_id = g_remote_steam_id;
        config.local_online_frame = frame;
        if (!ComputeRosterHash(g_local_steam_id, g_remote_steam_id, config.roster_hash))
        {
            FailRuntime(ErrorCode::RosterShape, "failed to compute frozen roster hash", false);
            return false;
        }
        SessionId session{};
        if (g_local_steam_id < g_remote_steam_id && !GenerateSessionId(session))
        {
            FailRuntime(ErrorCode::HandshakeMismatch, "failed to generate session ID", false);
            return false;
        }
        g_runtime_transport = std::make_unique<SteamSidecarTransport>(
            *g_runtime_steam_api, g_remote_steam_id);
        g_session = std::make_unique<SessionProtocolEngine>(*g_runtime_transport,
                                                            *g_runtime_callbacks);
        if (!g_session->Start(config, session, now_ms))
        {
            FailRuntime(g_session->Error(), g_session->ErrorText(), false);
            return false;
        }
        g_session_manager = manager;
        SetRuntimeState(g_session->State(), g_session->IsCoordinator()
                                                ? "HELLO：coordinator 已发送正式 HELLO"
                                                : "DISCOVERING：等待 coordinator HELLO");
        PublishSessionFlags();
        PublishEvent(IpcEventType::SyncHandshake, "正式 V2/M4 session 已启动",
                     g_local_slot, frame, 0, SessionToken(g_session->Session()));
        return true;
    }

    bool EnsureFrameStores(std::uint32_t frame)
    {
        if (g_frame_stores_initialized)
            return true;
        g_local_sealer.Reset(frame);
        g_remote_store.Reset(frame, FrameSlotState::ReceivedRemote);
        g_frame_stores_initialized = true;
        g_warmup_prefix_retired = false;
        if (g_shared)
        {
            InterlockedExchange(&g_shared->sealed_through, static_cast<LONG>(UINT32_MAX));
            InterlockedExchange(&g_shared->received_through, static_cast<LONG>(UINT32_MAX));
            InterlockedExchange(&g_shared->consumed_through, static_cast<LONG>(UINT32_MAX));
        }
        return true;
    }

    bool SealAndSend(std::uint32_t frame)
    {
        if (!g_session || !EnsureFrameStores(frame))
            return false;
        if (frame > UINT32_MAX - kLeadFrames)
        {
            FailRuntime(ErrorCode::FrameWindow, "F + leadFrames overflowed",
                        g_session->State() == RuntimeState::Active);
            return false;
        }
        const std::uint32_t target = frame + kLeadFrames;
        for (;;)
        {
            SealedFrameBatch batch{};
            const auto result = g_local_sealer.PrepareBatch(target, batch);
            if (result == FrameStoreResult::Missing)
                break;
            if (result != FrameStoreResult::Inserted)
            {
                FailRuntime(FrameStoreError(result), "local frame batch prepare failed",
                            g_session->State() == RuntimeState::Active);
                return false;
            }
            if (!g_session->SendFrameBatch(batch.first_frame, batch.records.data(), batch.count))
            {
                FailRuntime(g_session->Error(), g_session->ErrorText(),
                            g_session->State() == RuntimeState::FailedFatal);
                return false;
            }
            if (g_local_sealer.CommitBatch(batch) != FrameStoreResult::Inserted)
            {
                FailRuntime(ErrorCode::FrameStateViolation, "sealed batch could not be marked sent",
                            g_session->State() == RuntimeState::Active);
                return false;
            }
            if (g_shared)
            {
                InterlockedIncrement64(&g_shared->batches_sent);
                InterlockedAdd64(&g_shared->records_sent, static_cast<LONG64>(batch.count));
                InterlockedExchange64(&g_shared->pending_local_records,
                                      static_cast<LONG64>(g_local_sealer.PendingCount()));
                InterlockedExchange(&g_shared->sealed_through,
                                    static_cast<LONG>(g_local_sealer.SealedThrough()));
            }
            for (std::uint16_t index = 0; index < batch.count; ++index)
            {
                if (IsNoOp(batch.records[index]))
                    continue;
                InterlockedIncrement64(&g_shared->non_empty_sent);
                PublishOperationEvent(IpcEventType::SyncRecordSealed,
                                      "non-empty record sealed and sent",
                                      batch.first_frame + index, g_local_slot,
                                      batch.records[index]);
            }
        }
        const std::uint32_t activation = g_session->ActivationFrame();
        if (g_session->State() == RuntimeState::Warmup && activation != 0)
        {
            if (!g_session->SetActivationRecordsReady(g_local_sealer.Contains(activation),
                                                      g_remote_store.Contains(activation)))
            {
                FailRuntime(g_session->Error(), g_session->ErrorText(), false);
                return false;
            }
        }
        PublishSessionFlags();
        return true;
    }

    void PublishRecoveredStall(std::uint32_t frame)
    {
        if (!g_shared)
            return;
        const std::uint64_t duration = g_stall_tracker.LastDuration();
        InterlockedAdd64(&g_shared->stall_total_ms, static_cast<LONG64>(duration));
        LONG64 previous_max = InterlockedCompareExchange64(&g_shared->stall_max_ms, 0, 0);
        while (static_cast<LONG64>(duration) > previous_max)
        {
            const LONG64 observed = InterlockedCompareExchange64(
                &g_shared->stall_max_ms, static_cast<LONG64>(duration), previous_max);
            if (observed == previous_max)
                break;
            previous_max = observed;
        }
        PublishEvent(IpcEventType::SyncReadyStallEnd, "custom ready stall 已恢复",
                     frame, duration);
        InterlockedExchange(&g_shared->stall_current_ms, 0);
    }

    bool CustomReady(std::uint32_t frame, std::uint64_t now_ms)
    {
        const bool ready = g_local_sealer.Contains(frame) && g_remote_store.Contains(frame);
        const ReadyStallResult observation = g_stall_tracker.Observe(ready, now_ms);
        if (observation == ReadyStallResult::Ready)
            return true;
        if (observation == ReadyStallResult::Recovered)
        {
            PublishRecoveredStall(frame);
            return true;
        }
        if (observation == ReadyStallResult::Started)
        {
            InterlockedExchange(&g_shared->stall_frame, static_cast<LONG>(frame));
            InterlockedExchange(&g_shared->stall_retries, 1);
            PublishEvent(IpcEventType::SyncReadyStallBegin, "等待当前 frame 的 sidecar record", frame);
        }
        else
        {
            InterlockedExchange(&g_shared->stall_retries,
                                static_cast<LONG>(g_stall_tracker.Retries()));
        }
        const std::uint64_t elapsed = g_stall_tracker.CurrentDuration(now_ms);
        InterlockedExchange(&g_shared->stall_current_ms, static_cast<LONG>(elapsed));
        if (observation == ReadyStallResult::TimedOut)
        {
            FailRuntime(ErrorCode::FrameReadyTimeout,
                        "ACTIVE current frame record missing for five seconds", true);
        }
        return false;
    }

    enum class ManifestResetMode
    {
        Preserve,
        Clear
    };

    void RequestSessionReset(bool notify_remote = true,
                             ManifestResetMode manifest_mode = ManifestResetMode::Preserve)
    {
        if (g_session && g_session->SessionBound())
        {
            g_retired_session_filter.Retire(g_session->Session(), g_remote_steam_id,
                                            g_session->NextReceiveSequence());
        }
        if (g_session && notify_remote)
            g_session->EndGracefully();
        g_session.reset();
        g_runtime_transport.reset();
        g_local_sealer = {};
        g_remote_store = {};
        g_frame_stores_initialized = false;
        g_warmup_prefix_retired = false;
        g_roster_end_tracker.Reset();
        g_session_manager = nullptr;
        g_remote_steam_id = 0;
        g_local_slot = UINT32_MAX;
        g_stall_tracker.Reset();
        g_test_delay_until_ms = 0;
        if (manifest_mode == ManifestResetMode::Clear)
        {
            InterlockedExchange(&g_start_requested, 0);
            InterlockedExchange(&g_manifest_reset_pending, 1);
        }
        else
        {
            // Register/Start belongs to the lifetime of this Lua state, not to one
            // Steam lobby. Keep the frozen manifest armed for the next two-peer
            // session; shutdown and Lua state replacement still clear the refs.
            InterlockedExchange(&g_manifest_reset_pending, 0);
        }
        if (g_shared)
        {
            InterlockedExchange(&g_shared->error_code, static_cast<LONG>(ErrorCode::None));
            CopyText(g_shared->error_detail, sizeof(g_shared->error_detail), "");
            InterlockedAnd(&g_shared->flags,
                           static_cast<LONG>(~(IpcFlagSessionBound | IpcFlagCoordinator |
                                               IpcFlagActivationCommitted)));
            InterlockedExchange(&g_shared->activation_frame, static_cast<LONG>(UINT32_MAX));
            InterlockedExchange64(
                reinterpret_cast<volatile LONG64 *>(&g_shared->remote_peer_token), 0);
            InterlockedExchange64(&g_shared->pending_local_records, 0);
            InterlockedExchange64(&g_shared->handler_invocations, 0);
            InterlockedExchange64(&g_shared->dispatch_failures, 0);
            InterlockedExchange(&g_shared->dispatch_guard_frame, static_cast<LONG>(UINT32_MAX));
            InterlockedExchange(&g_shared->dispatch_guard_state,
                                static_cast<LONG>(DispatchGuardState::Idle));
            InterlockedExchange(&g_shared->last_dispatch_frame, static_cast<LONG>(UINT32_MAX));
            InterlockedExchange(&g_shared->last_dispatch_slot, static_cast<LONG>(UINT32_MAX));
            g_shared->last_dispatch_port = 0;
            g_shared->last_dispatch_opcode = 0;
            g_shared->last_dispatch_payload = 0;
        }
        SetRuntimeState(manifest_mode == ManifestResetMode::Preserve
                            ? RuntimeState::Dormant
                            : RuntimeState::Stopping,
                        manifest_mode == ManifestResetMode::Preserve
                            ? "DORMANT：会话已结束；保留 manifest 等待新的双 peer 会话"
                            : "联机会话结束；等待 Lua manifest 清理");
    }

    void BeginLuaStateTransition()
    {
        const bool fatal = g_session && (g_session->State() == RuntimeState::Active ||
                                         g_session->State() == RuntimeState::FailedFatal);
        FailRuntime(ErrorCode::LuaStateChanged,
                    "a different game lua_State was observed before cleanup", fatal);
        if (fatal)
            return;

        // The old state still owns C closures and registry references.  Stop the
        // pre-active session, then wait until that exact state reaches the verified
        // pcall boundary before removing them.  A new state is never bound early.
        RequestSessionReset(true, ManifestResetMode::Clear);
        InterlockedExchange(&g_manifest_reset_pending, 0);
        InterlockedExchange(&g_lua_cleanup_complete, 0);
        InterlockedExchange(&g_lua_cleanup_pending, 1);
        if (g_shared)
        {
            LONG flags = InterlockedCompareExchange(&g_shared->flags, 0, 0);
            flags &= ~(IpcFlagStartRequested | IpcFlagSessionBound |
                       IpcFlagCoordinator | IpcFlagActivationCommitted);
            flags |= IpcFlagLuaCleanupPending;
            InterlockedExchange(&g_shared->flags, flags);
        }
        SetRuntimeState(RuntimeState::FailedPreActive,
                        "FAILED_PRE_ACTIVE：等待旧 Lua state 安全清理后重新绑定");
    }

    int LuaError(void *state, const char *message)
    {
        g_lua_pushnil(state);
        g_lua_pushstring(state, message);
        return 2;
    }

    bool IsMainLuaCall(void *return_address)
    {
        return g_shared && g_shared->main_thread_id != 0 &&
               GetCurrentThreadId() == g_shared->main_thread_id &&
               static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(return_address) -
                                          reinterpret_cast<std::uintptr_t>(g_main_base)) ==
                   kLuaSimulationPcallReturnRva;
    }

    void ClearManifestRefs(void *state)
    {
        if (!state)
            return;
        for (std::uint32_t index = 0; index < g_manifest_count; ++index)
        {
            if (g_manifest[index].handler_ref >= 0)
            {
                g_lua_unref(state, kLuaRegistryIndex, g_manifest[index].handler_ref);
            }
            g_manifest[index] = {};
        }
        g_manifest_count = 0;
        g_manifest_hash.fill(0);
        InterlockedExchange(&g_manifest_frozen, 0);
        InterlockedExchange(&g_start_requested, 0);
        if (g_shared)
        {
            g_shared->manifest_count = 0;
            std::memset(g_shared->manifest_hash, 0, sizeof(g_shared->manifest_hash));
            LONG flags = InterlockedCompareExchange(&g_shared->flags, 0, 0);
            flags &= ~(IpcFlagStartRequested | IpcFlagManifestFrozen | IpcFlagSessionBound |
                       IpcFlagCoordinator | IpcFlagActivationCommitted);
            InterlockedExchange(&g_shared->flags, flags);
        }
    }

    bool PushRawIsaacTable(void *state)
    {
        if (!g_lua_checkstack(state, 10))
            return false;
        g_lua_rawgeti(state, kLuaRegistryIndex, kLuaRegistryGlobals);
        if (g_lua_type(state, -1) != kLuaTypeTable)
            return false;
        g_lua_pushstring(state, "Isaac");
        g_lua_rawget(state, -2);
        return g_lua_type(state, -1) == kLuaTypeTable;
    }

    void RawSetFunction(void *state, const char *name, LuaCFunction function)
    {
        // The fresh Sync table is at -1 before the key/value pair is pushed.
        g_lua_pushstring(state, name);
        g_lua_pushcclosure(state, function, 0);
        g_lua_rawset(state, -3);
    }

    bool RemoveLuaApi(void *state)
    {
        if (!state)
            return true;
        const int top = g_lua_gettop(state);
        bool success = false;
        __try
        {
            if (PushRawIsaacTable(state))
            {
                g_lua_pushstring(state, "Sync");
                g_lua_pushnil(state);
                g_lua_rawset(state, -3);
                success = true;
            }
            g_lua_settop(state, top);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            success = false;
        }
        return success;
    }

    bool RegisterLuaApi(void *state)
    {
        if (!state)
            return false;
        if (g_lua_state && g_lua_state != state)
        {
            FailRuntime(ErrorCode::LuaStateChanged,
                        "a different game lua_State was observed before cleanup",
                        g_session && g_session->State() == RuntimeState::Active);
            return false;
        }
        if (g_lua_state == state)
            return true;
        const int top = g_lua_gettop(state);
        bool success = false;
        PublishEvent(IpcEventType::LuaBindBegin,
                     "在已验证 Lua state 上开始 raw Isaac.Sync 绑定");
        __try
        {
            if (PushRawIsaacTable(state))
            {
                g_lua_createtable(state, 0, 5);
                RawSetFunction(state, "Register", &LuaRegister);
                RawSetFunction(state, "Start", &LuaStart);
                RawSetFunction(state, "IsActive", &LuaIsActive);
                RawSetFunction(state, "GetLocalSlot", &LuaGetLocalSlot);
                RawSetFunction(state, "Send", &LuaSend);

                // Stack: globals, Isaac, Sync. Attach with rawset so a read-only
                // Isaac API metatable cannot raise an unprotected Lua error.
                g_lua_pushstring(state, "Sync");
                g_lua_pushvalue(state, -2);
                g_lua_rawset(state, -4);
                success = true;
            }
            g_lua_settop(state, top);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            success = false;
        }
        if (!success)
            return false;
        g_lua_state = state;
        if (g_shared)
            InterlockedOr(&g_shared->flags, IpcFlagLuaBound);
        PublishEvent(IpcEventType::LuaBound, "Isaac.Sync V2/M4 五项 API 已绑定");
        return true;
    }

    int __cdecl LuaRegister(void *state)
    {
        if (state != g_lua_state || GetCurrentThreadId() != g_shared->main_thread_id)
        {
            return LuaError(state, "Isaac.Sync.Register must run on the bound main Lua state");
        }
        if (InterlockedCompareExchange(&g_manifest_frozen, 0, 0))
        {
            return LuaError(state, "manifest frozen");
        }
        if (g_manifest_count >= g_manifest.size())
            return LuaError(state, "manifest capacity reached");
        if (g_lua_gettop(state) != 4 || g_lua_type(state, 1) != kLuaTypeString ||
            g_lua_type(state, 4) != kLuaTypeFunction)
        {
            return LuaError(state, "expected syncId, version, port, handler");
        }
        std::size_t id_length = 0;
        const char *sync_id = g_lua_tolstring(state, 1, &id_length);
        int version_ok = 0;
        int port_ok = 0;
        const std::int64_t version = g_lua_tointegerx(state, 2, &version_ok);
        const std::int64_t port = g_lua_tointegerx(state, 3, &port_ok);
        if (!sync_id || id_length == 0 || id_length > 96 || !version_ok || version < 0 ||
            version > UINT32_MAX || !port_ok || port < 1 || port > UINT16_MAX)
        {
            return LuaError(state, "manifest argument out of range");
        }
        for (std::uint32_t index = 0; index < g_manifest_count; ++index)
        {
            if (g_manifest[index].port == static_cast<std::uint16_t>(port))
            {
                return LuaError(state, "manifest port already registered");
            }
        }
        auto &entry = g_manifest[g_manifest_count];
        std::memcpy(entry.sync_id, sync_id, id_length);
        entry.sync_id[id_length] = 0;
        entry.version = static_cast<std::uint32_t>(version);
        entry.port = static_cast<std::uint16_t>(port);
        g_lua_pushvalue(state, 4);
        entry.handler_ref = g_lua_ref(state, kLuaRegistryIndex);
        ++g_manifest_count;
        if (g_shared)
            g_shared->manifest_count = g_manifest_count;
        g_lua_pushboolean(state, 1);
        return 1;
    }

    int __cdecl LuaStart(void *state)
    {
        if (state != g_lua_state || GetCurrentThreadId() != g_shared->main_thread_id)
        {
            return LuaError(state, "Isaac.Sync.Start must run on the bound main Lua state");
        }
        if (g_lua_gettop(state) != 0)
            return LuaError(state, "Start takes no arguments");
        if (InterlockedCompareExchange(&g_manifest_frozen, 0, 0))
        {
            g_lua_pushboolean(state, 1);
            return 1;
        }
        if (g_manifest_count == 0)
            return LuaError(state, "manifest is empty");
        std::vector<ManifestEntry> entries;
        entries.reserve(g_manifest_count);
        for (std::uint32_t index = 0; index < g_manifest_count; ++index)
        {
            entries.push_back({g_manifest[index].sync_id, g_manifest[index].version,
                               g_manifest[index].port});
        }
        std::string error;
        if (!ComputeManifestHash(entries, g_manifest_hash, error))
        {
            return LuaError(state, error.c_str());
        }
        InterlockedExchange(&g_manifest_frozen, 1);
        InterlockedExchange(&g_start_requested, 1);
        if (g_shared)
        {
            std::memcpy(g_shared->manifest_hash, g_manifest_hash.data(), g_manifest_hash.size());
            InterlockedOr(&g_shared->flags, IpcFlagManifestFrozen | IpcFlagStartRequested);
        }
        PublishEvent(IpcEventType::LuaManifestFrozen,
                     "manifest 已冻结；等待兼容 Steam 双 peer 后启动");
        g_lua_pushboolean(state, 1);
        return 1;
    }

    int __cdecl LuaIsActive(void *state)
    {
        if (g_lua_gettop(state) != 0)
            return LuaError(state, "IsActive takes no arguments");
        const bool active = g_shared &&
                            static_cast<RuntimeState>(InterlockedCompareExchange(&g_shared->runtime_state, 0, 0)) ==
                                RuntimeState::Active;
        g_lua_pushboolean(state, active ? 1 : 0);
        return 1;
    }

    int __cdecl LuaGetLocalSlot(void *state)
    {
        if (g_lua_gettop(state) != 0)
            return LuaError(state, "GetLocalSlot takes no arguments");
        if (g_local_slot > 1)
            g_lua_pushnil(state);
        else
            g_lua_pushinteger(state, g_local_slot);
        return 1;
    }

    int RejectLuaSend(void *state, ErrorCode error, const char *message,
                      std::uint32_t target = UINT32_MAX,
                      const CustomFrameOpV1 &operation = {})
    {
        if (g_shared)
        {
            InterlockedIncrement64(&g_shared->send_rejected);
            InterlockedExchange(&g_shared->last_send_target, static_cast<LONG>(target));
            InterlockedExchange(&g_shared->last_send_reject_error, static_cast<LONG>(error));
            PublishOperationEvent(IpcEventType::LuaSendRejected, message, target,
                                  g_local_slot <= 1 ? g_local_slot : UINT32_MAX,
                                  operation, error);
        }
        return LuaError(state, message);
    }

    int __cdecl LuaSend(void *state)
    {
        if (!g_shared || state != g_lua_state ||
            GetCurrentThreadId() != g_shared->main_thread_id)
        {
            return RejectLuaSend(state, ErrorCode::LuaSendInactive,
                                 "Isaac.Sync.Send must run on the bound main Lua state");
        }
        const auto runtime = static_cast<RuntimeState>(
            InterlockedCompareExchange(&g_shared->runtime_state, 0, 0));
        if (!InterlockedCompareExchange(&g_manifest_frozen, 0, 0) ||
            runtime != RuntimeState::Active || !g_session)
        {
            return RejectLuaSend(state, ErrorCode::LuaSendInactive, "sync inactive");
        }
        if (g_lua_gettop(state) != 3 || !g_lua_isinteger(state, 1) ||
            !g_lua_isinteger(state, 2) || !g_lua_isinteger(state, 3))
        {
            return RejectLuaSend(state, ErrorCode::LuaSendArgument,
                                 "expected integer port, opcode, payload");
        }
        int port_ok = 0;
        int opcode_ok = 0;
        int payload_ok = 0;
        const std::int64_t port = g_lua_tointegerx(state, 1, &port_ok);
        const std::int64_t opcode = g_lua_tointegerx(state, 2, &opcode_ok);
        const std::int64_t payload = g_lua_tointegerx(state, 3, &payload_ok);
        if (!port_ok || !opcode_ok || !payload_ok || port < 1 || port > UINT16_MAX ||
            opcode < 0 || opcode > UINT16_MAX || payload < INT32_MIN || payload > INT32_MAX)
        {
            return RejectLuaSend(state, ErrorCode::LuaSendArgument,
                                 "send argument out of range");
        }
        const CustomFrameOpV1 operation{static_cast<std::uint16_t>(port),
                                        static_cast<std::uint16_t>(opcode),
                                        static_cast<std::int32_t>(payload)};
        if (!FindManifest(operation.port))
        {
            return RejectLuaSend(state, ErrorCode::LuaSendPort,
                                 "port not registered", UINT32_MAX, operation);
        }
        const std::uint32_t online_frame = static_cast<std::uint32_t>(
            InterlockedCompareExchange(&g_shared->online_frame, 0, 0));
        if (online_frame == UINT32_MAX || !g_local_sealer.Initialized())
        {
            return RejectLuaSend(state, ErrorCode::LuaSendFrameOverflow,
                                 "target frame unavailable", UINT32_MAX, operation);
        }
        std::uint32_t target = UINT32_MAX;
        if (ComputeSendTarget(online_frame, kLeadFrames, g_local_sealer.NextUnsealedFrame(),
                              g_local_sealer.Exhausted(), target) != FrameStoreResult::Inserted)
        {
            return RejectLuaSend(state, ErrorCode::LuaSendFrameOverflow,
                                 "target frame overflow", UINT32_MAX, operation);
        }
        const FrameStoreResult queued = g_local_sealer.Queue(target, operation, online_frame);
        if (queued != FrameStoreResult::Inserted)
        {
            const bool occupied = queued == FrameStoreResult::FrameOccupied ||
                                  queued == FrameStoreResult::Conflict ||
                                  queued == FrameStoreResult::Duplicate;
            return RejectLuaSend(state,
                                 occupied ? ErrorCode::LuaSendFrameOccupied
                                          : ErrorCode::LuaSendFrameOverflow,
                                 occupied ? "frame already occupied"
                                          : "target frame outside local capacity",
                                 target, operation);
        }
        InterlockedIncrement64(&g_shared->send_accepted);
        InterlockedExchange64(&g_shared->pending_local_records,
                              static_cast<LONG64>(g_local_sealer.PendingCount()));
        InterlockedExchange(&g_shared->last_send_target, static_cast<LONG>(target));
        InterlockedExchange(&g_shared->last_send_reject_error,
                            static_cast<LONG>(ErrorCode::None));
        PublishOperationEvent(IpcEventType::LuaSendAccepted, "Lua Send accepted",
                              target, g_local_slot, operation);
        g_lua_pushinteger(state, target);
        return 1;
    }

    bool ResolveLuaHelpers()
    {
        HMODULE lua = GetModuleHandleW(L"Lua5.3.3r.dll");
        if (!lua)
            return false;
#define LUA_EXPORT(target, name)                                            \
    target = reinterpret_cast<decltype(target)>(GetProcAddress(lua, name)); \
    if (!(target))                                                          \
    return false
        LUA_EXPORT(g_lua_checkstack, "lua_checkstack");
        LUA_EXPORT(g_lua_gettop, "lua_gettop");
        LUA_EXPORT(g_lua_settop, "lua_settop");
        LUA_EXPORT(g_lua_type, "lua_type");
        LUA_EXPORT(g_lua_createtable, "lua_createtable");
        LUA_EXPORT(g_lua_pushcclosure, "lua_pushcclosure");
        LUA_EXPORT(g_lua_rawget, "lua_rawget");
        LUA_EXPORT(g_lua_rawgeti, "lua_rawgeti");
        LUA_EXPORT(g_lua_rawset, "lua_rawset");
        LUA_EXPORT(g_lua_pushnil, "lua_pushnil");
        LUA_EXPORT(g_lua_pushboolean, "lua_pushboolean");
        LUA_EXPORT(g_lua_pushinteger, "lua_pushinteger");
        LUA_EXPORT(g_lua_pushstring, "lua_pushstring");
        LUA_EXPORT(g_lua_tolstring, "lua_tolstring");
        LUA_EXPORT(g_lua_tointegerx, "lua_tointegerx");
        LUA_EXPORT(g_lua_isinteger, "lua_isinteger");
        LUA_EXPORT(g_lua_pushvalue, "lua_pushvalue");
        LUA_EXPORT(g_lua_ref, "luaL_ref");
        LUA_EXPORT(g_lua_unref, "luaL_unref");
#undef LUA_EXPORT
        return true;
    }

    int __cdecl LuaPcallkHook(void *state, int nargs, int nresults, int errfunc,
                              std::intptr_t context, void *continuation)
    {
        void *const return_address = _ReturnAddress();
        EnterHook();
        if (InterlockedCompareExchange(&g_unloading, 0, 0) == 0 &&
            IsMainLuaCall(return_address))
        {
            if (InterlockedCompareExchange(&g_lua_cleanup_pending, 0, 0) != 0 &&
                state == g_lua_state)
            {
                ClearManifestRefs(state);
                if (RemoveLuaApi(state))
                {
                    g_lua_state = nullptr;
                    InterlockedExchange(&g_lua_cleanup_pending, 0);
                    InterlockedExchange(&g_lua_cleanup_complete, 1);
                    if (g_shared)
                    {
                        InterlockedAnd(
                            &g_shared->flags,
                            static_cast<LONG>(~(IpcFlagLuaBound | IpcFlagLuaCleanupPending)));
                    }
                    PublishEvent(IpcEventType::LuaCleanupComplete,
                                 "Lua refs 与 Isaac.Sync 已在主线程清理");
                    if (InterlockedCompareExchange(&g_shutdown_started, 0, 0) == 0)
                    {
                        InterlockedExchange(&g_shared->error_code,
                                            static_cast<LONG>(ErrorCode::None));
                        CopyText(g_shared->error_detail, sizeof(g_shared->error_detail), "");
                        SetRuntimeState(RuntimeState::Dormant,
                                        "DORMANT：旧 Lua state 已清理；等待新 state 重新绑定");
                    }
                }
            }
            else if (InterlockedCompareExchange(&g_lua_cleanup_pending, 0, 0) != 0)
            {
                // A different state cannot be bound until the old state has crossed
                // this same verified boundary and removed our closures and refs.
            }
            else if (InterlockedCompareExchange(&g_manifest_reset_pending, 0, 0) != 0 &&
                     state == g_lua_state)
            {
                InterlockedExchange(&g_manifest_reset_pending, 0);
                ClearManifestRefs(state);
                SetRuntimeState(RuntimeState::Dormant, "DORMANT：会话已清理，等待重新 Register/Start");
            }
            else if (!g_lua_state)
            {
                if (!RegisterLuaApi(state))
                {
                    FailRuntime(ErrorCode::LuaRegistrationFailed,
                                "failed to bind Isaac.Sync on the verified Lua callback", false);
                }
            }
            else if (g_lua_state != state)
            {
                BeginLuaStateTransition();
            }
        }
        const int result = g_lua_pcallk(state, nargs, nresults, errfunc, context, continuation);
        LeaveHook();
        return result;
    }

    std::uint32_t ReadOnlineFrame(void *self)
    {
        __try
        {
            return *reinterpret_cast<std::uint32_t *>(static_cast<std::uint8_t *>(self) + 0x0C);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return UINT32_MAX;
        }
    }

    class RuntimeHandlerInvoker final : public IHandlerInvoker
    {
    public:
        HandlerInvokeResult Invoke(std::uint32_t sender_slot,
                                   const CustomFrameOpV1 &operation,
                                   std::uint32_t frame) override
        {
            LuaManifestEntry *manifest = FindManifest(operation.port);
            if (!manifest)
                return HandlerInvokeResult::UnknownPort;
            if (manifest->handler_ref < 0)
                return HandlerInvokeResult::InvalidRef;
            if (!g_lua_state || !g_shared || GetCurrentThreadId() != g_shared->main_thread_id ||
                !g_lua_checkstack(g_lua_state, 5))
                return HandlerInvokeResult::StackFailure;
            const int top = g_lua_gettop(g_lua_state);
            HandlerInvokeResult result = HandlerInvokeResult::LuaFailure;
            __try
            {
                g_lua_rawgeti(g_lua_state, kLuaRegistryIndex, manifest->handler_ref);
                if (g_lua_type(g_lua_state, -1) != kLuaTypeFunction)
                {
                    result = HandlerInvokeResult::InvalidRef;
                }
                else
                {
                    g_lua_pushinteger(g_lua_state, sender_slot);
                    g_lua_pushinteger(g_lua_state, operation.opcode);
                    g_lua_pushinteger(g_lua_state, operation.payload);
                    g_lua_pushinteger(g_lua_state, frame);
                    const int status = g_lua_pcallk(g_lua_state, 4, 0, 0, 0, nullptr);
                    result = status == 0   ? HandlerInvokeResult::Success
                             : status == 1 ? HandlerInvokeResult::YieldFailure
                                           : HandlerInvokeResult::PcallFailure;
                }
                g_lua_settop(g_lua_state, top);
            }
            __except (EXCEPTION_EXECUTE_HANDLER)
            {
                result = HandlerInvokeResult::LuaFailure;
                __try
                {
                    g_lua_settop(g_lua_state, top);
                }
                __except (EXCEPTION_EXECUTE_HANDLER)
                {
                }
            }
            if (result == HandlerInvokeResult::Success)
            {
                InterlockedIncrement64(&g_shared->handler_invocations);
                InterlockedExchange(&g_shared->last_dispatch_frame, static_cast<LONG>(frame));
                InterlockedExchange(&g_shared->last_dispatch_slot, static_cast<LONG>(sender_slot));
                g_shared->last_dispatch_port = operation.port;
                g_shared->last_dispatch_opcode = operation.opcode;
                g_shared->last_dispatch_payload = operation.payload;
                PublishOperationEvent(IpcEventType::SyncDispatch, "Lua handler dispatched",
                                      frame, sender_slot, operation);
            }
            return result;
        }
    };

    class RuntimeOriginalDispatch final : public IOriginalDispatch
    {
    public:
        std::uint32_t Call(void *self, std::uint32_t argument) override
        {
            return g_dispatch(self, argument);
        }
    };

    extern "C" std::uint32_t __fastcall DispatchHook(void *self, void *,
                                                     std::uint32_t argument)
    {
        EnterHook();
        RuntimeHandlerInvoker invoker;
        RuntimeOriginalDispatch original;
        if (!g_shared || !g_session || g_session->State() != RuntimeState::Active ||
            InterlockedCompareExchange(&g_unloading, 0, 0) != 0)
        {
            const std::uint32_t passthrough = original.Call(self, argument);
            LeaveHook();
            return passthrough;
        }
        const std::uint32_t frame = ReadOnlineFrame(self);
        ErrorCode failure = ErrorCode::None;
        std::uint32_t result = 0;
        const auto guard = g_shared ? static_cast<DispatchGuardState>(
                                          InterlockedCompareExchange(&g_shared->dispatch_guard_state, 0, 0))
                                    : DispatchGuardState::Idle;
        const std::uint32_t guard_frame = g_shared ? static_cast<std::uint32_t>(
                                                         InterlockedCompareExchange(&g_shared->dispatch_guard_frame, 0, 0))
                                                   : UINT32_MAX;
        if (guard != DispatchGuardState::Prepared || frame == UINT32_MAX || guard_frame != frame ||
            g_local_slot > 1)
        {
            failure = ErrorCode::DispatchStateViolation;
            result = original.Call(self, argument);
        }
        else
        {
            const CustomFrameOpV1 *local = g_local_sealer.Find(frame);
            const CustomFrameOpV1 *remote = g_remote_store.Find(frame);
            if (!local || !remote)
            {
                failure = ErrorCode::DispatchStateViolation;
                result = original.Call(self, argument);
            }
            else
            {
                std::array<CustomFrameOpV1, 2> operations{};
                operations[g_local_slot] = *local;
                operations[1u - g_local_slot] = *remote;
                const DispatchExecutionResult execution = ExecuteDeterministicDispatch(
                    frame, operations, invoker, original, self, argument);
                result = execution.original_result;
                failure = execution.error;
            }
        }
        if (g_shared)
        {
            if (failure == ErrorCode::None)
            {
                InterlockedExchange(&g_shared->dispatch_guard_state,
                                    static_cast<LONG>(DispatchGuardState::Dispatched));
            }
            else
            {
                InterlockedIncrement64(&g_shared->dispatch_failures);
                InterlockedExchange(&g_shared->dispatch_guard_state,
                                    static_cast<LONG>(DispatchGuardState::Failed));
                const CustomFrameOpV1 empty{};
                PublishOperationEvent(IpcEventType::SyncDispatchFailure,
                                      "deterministic dispatch failed", frame,
                                      UINT32_MAX, empty, failure);
                FailRuntime(failure, failure == ErrorCode::DispatchStateViolation ? "dispatch guard did not match current online frame" : failure == ErrorCode::DispatchRefInvalid ? "dispatch registry ref was invalid"
                                                                                                                                      : failure == ErrorCode::FrameUnknownPort     ? "dispatch port was absent from frozen manifest"
                                                                                                                                                                                   : "Lua handler failed or attempted to yield",
                            true);
            }
        }
        LeaveHook();
        return result;
    }

    extern "C" std::uint32_t __fastcall FrameUpdateHook(void *self, void *)
    {
        EnterHook();
        const std::uint64_t now_ms = MonotonicMs();
        const std::uint32_t frame = ReadOnlineFrame(self);
        if (g_shared && frame != UINT32_MAX)
        {
            if (!g_shared->main_thread_id)
                g_shared->main_thread_id = GetCurrentThreadId();
            InterlockedExchange(&g_shared->online_frame, static_cast<LONG>(frame));
        }
        bool call_original = true;
        if (g_shared && frame != UINT32_MAX &&
            InterlockedCompareExchange(&g_unloading, 0, 0) == 0)
        {
            bool reset_this_frame = false;
            if (g_session && (self != g_session_manager || frame < g_last_observed_frame))
            {
                RequestSessionReset();
                reset_this_frame = true;
            }
            bool compatible = false;
            if (g_session)
            {
                const RuntimeState session_state = g_session->State();
                if (session_state != RuntimeState::FailedPreActive &&
                    session_state != RuntimeState::FailedFatal &&
                    session_state != RuntimeState::Stopping &&
                    session_state != RuntimeState::Stopped)
                {
                    const SessionEnvironmentResult environment =
                        ValidateSessionEnvironment(self);
                    if (environment == SessionEnvironmentResult::Ended)
                    {
                        PublishEvent(IpcEventType::Roster,
                                     "原版 peer roster 已缩减；正常结束 sidecar session",
                                     frame, g_roster_end_tracker.Observations());
                        RequestSessionReset();
                    }
                    else
                    {
                        compatible = environment == SessionEnvironmentResult::Ready ||
                                     environment == SessionEnvironmentResult::PendingEnd;
                    }
                }
            }
            else if (!reset_this_frame)
            {
                compatible = DiscoverCompatibility(self);
            }
            g_last_observed_frame = frame;
            if (!g_session && compatible &&
                InterlockedCompareExchange(&g_start_requested, 0, 0) != 0 &&
                InterlockedCompareExchange(&g_manifest_frozen, 0, 0) != 0)
            {
                StartSession(self, frame, now_ms);
            }
            ProcessTestCommand(now_ms);
            if (g_session)
            {
                const RuntimeState state = g_session->State();
                if (compatible &&
                    (state == RuntimeState::Discovering || state == RuntimeState::Hello ||
                     state == RuntimeState::Warmup || state == RuntimeState::Active) &&
                    !DrainPackets(frame, now_ms))
                {
                    if (g_session->State() == RuntimeState::Active)
                        call_original = false;
                }
                if (g_session && g_session->State() == RuntimeState::Stopping)
                {
                    PublishEvent(IpcEventType::SyncHandshake,
                                 "收到 GOODBYE；正常结束 sidecar session", frame);
                    RequestSessionReset(false);
                }
                if (g_session && !g_session->Tick(frame, now_ms))
                {
                    FailRuntime(g_session->Error(), g_session->ErrorText(),
                                g_session->State() == RuntimeState::FailedFatal);
                }
                if (g_session && (g_session->State() == RuntimeState::Warmup ||
                                  g_session->State() == RuntimeState::Active))
                {
                    if (!SealAndSend(frame) && g_session->State() == RuntimeState::FailedFatal)
                    {
                        call_original = false;
                    }
                }
                if (g_session)
                {
                    PublishSessionFlags();
                    if (g_session->BarrierRequired(frame))
                    {
                        SetRuntimeState(RuntimeState::Warmup,
                                        "WARMUP：activation barrier 等待 ACK commit");
                        PublishEvent(IpcEventType::ActivationBarrier,
                                     "activation barrier 阻止原 frame update", frame,
                                     g_session->ActivationFrame());
                        call_original = false;
                    }
                    else
                    {
                        if (g_session->ActivateIfReady(frame))
                        {
                            if (!g_warmup_prefix_retired)
                            {
                                const std::uint32_t activation = g_session->ActivationFrame();
                                const std::uint32_t local_retired =
                                    g_local_sealer.RetireBefore(activation);
                                const std::uint32_t remote_retired =
                                    g_remote_store.RetireBefore(activation);
                                g_warmup_prefix_retired = true;
                                PublishEvent(IpcEventType::ActivationBarrier,
                                             "activation 前 warmup records 已退役",
                                             activation,
                                             local_retired, 0, 0, 0, 0, 0,
                                             static_cast<std::uint16_t>(remote_retired));
                            }
                            SetRuntimeState(RuntimeState::Active,
                                            "ACTIVE：M4 custom ready gate 与确定性分发已启用");
                            PublishSessionFlags();
                        }
                        // The ready gate is required for every ACTIVE frame, not only
                        // for the transition frame.  It must run before the frame
                        // wrapper prepares the deterministic-dispatch guard.
                        if (g_session && g_session->State() == RuntimeState::Active)
                        {
                            if (!CustomReady(frame, now_ms))
                                call_original = false;
                        }
                        else if (g_session && g_session->State() == RuntimeState::Warmup)
                        {
                            SetRuntimeState(RuntimeState::Warmup,
                                            "WARMUP：交换 activation 前 no-op records");
                        }
                        else if (g_session && (g_session->State() == RuntimeState::Hello ||
                                               g_session->State() == RuntimeState::Discovering))
                        {
                            SetRuntimeState(g_session->State(),
                                            g_session->State() == RuntimeState::Hello
                                                ? "HELLO：正式握手进行中"
                                                : "DISCOVERING：轮询 coordinator HELLO");
                        }
                        else if (g_session && g_session->State() == RuntimeState::FailedFatal)
                        {
                            call_original = false;
                        }
                    }
                }
            }
        }
        bool dispatch_guard_prepared = false;
        if (call_original && g_session && g_session->State() == RuntimeState::Active)
        {
            const auto guard = static_cast<DispatchGuardState>(
                InterlockedCompareExchange(&g_shared->dispatch_guard_state, 0, 0));
            if (guard != DispatchGuardState::Idle)
            {
                FailRuntime(ErrorCode::DispatchStateViolation,
                            "dispatch guard was not idle before frame update", true);
                call_original = false;
            }
            else
            {
                InterlockedExchange(&g_shared->dispatch_guard_frame, static_cast<LONG>(frame));
                InterlockedExchange(&g_shared->dispatch_guard_state,
                                    static_cast<LONG>(DispatchGuardState::Prepared));
                dispatch_guard_prepared = true;
            }
        }
        if (!call_original)
        {
            LeaveHook();
            return 0;
        }
        const std::uint32_t result = g_frame_update(self);
        const std::uint32_t after = ReadOnlineFrame(self);
        if (g_shared && after != UINT32_MAX)
        {
            InterlockedExchange(&g_shared->online_frame, static_cast<LONG>(after));
        }
        if (dispatch_guard_prepared && result == 0)
        {
            const auto guard = static_cast<DispatchGuardState>(
                InterlockedCompareExchange(&g_shared->dispatch_guard_state, 0, 0));
            if (guard == DispatchGuardState::Prepared)
            {
                InterlockedExchange(&g_shared->dispatch_guard_state,
                                    static_cast<LONG>(DispatchGuardState::Idle));
                InterlockedExchange(&g_shared->dispatch_guard_frame, static_cast<LONG>(UINT32_MAX));
            }
            else if (guard == DispatchGuardState::Dispatched)
            {
                InterlockedExchange(&g_shared->dispatch_guard_state,
                                    static_cast<LONG>(DispatchGuardState::Failed));
                FailRuntime(ErrorCode::DispatchStateViolation,
                            "dispatch ran although base frame update did not advance", true);
            }
        }
        if (dispatch_guard_prepared && result != 0 && g_session &&
            g_session->State() == RuntimeState::Active &&
            static_cast<DispatchGuardState>(InterlockedCompareExchange(
                &g_shared->dispatch_guard_state, 0, 0)) != DispatchGuardState::Dispatched)
        {
            InterlockedExchange(&g_shared->dispatch_guard_state,
                                static_cast<LONG>(DispatchGuardState::Failed));
            FailRuntime(ErrorCode::DispatchStateViolation,
                        "successful frame update did not dispatch exactly once", true);
        }
        if (g_session && g_session->State() == RuntimeState::Active && result != 0)
        {
            if (frame == UINT32_MAX || after != frame + 1u)
            {
                FailRuntime(ErrorCode::FrameStateViolation,
                            "base frame update reported success without F to F+1", true);
            }
            else if (g_local_sealer.Consume(frame) != FrameStoreResult::Inserted ||
                     g_remote_store.Consume(frame) != FrameStoreResult::Inserted)
            {
                FailRuntime(ErrorCode::FrameStateViolation,
                            "custom records could not be consumed after successful base update", true);
            }
            else if (g_shared)
            {
                InterlockedExchange(&g_shared->consumed_through, static_cast<LONG>(frame));
                InterlockedExchange(&g_shared->dispatch_guard_state,
                                    static_cast<LONG>(DispatchGuardState::Idle));
                InterlockedExchange(&g_shared->dispatch_guard_frame, static_cast<LONG>(UINT32_MAX));
            }
        }
        LeaveHook();
        return result;
    }

    DWORD WINAPI InitializeRuntime(void *)
    {
        if (!OpenSharedControlBlock())
        {
            FreeLibraryAndExitThread(g_module, static_cast<DWORD>(ErrorCode::MappingMissing));
        }
        SetRuntimeState(RuntimeState::Initializing, "正在验证 Isaac Sync V2/M4 运行环境");
        InterlockedExchange(&g_shared->compatibility_state,
                            static_cast<LONG>(CompatibilityState::Checking));
        InterlockedExchange(&g_shared->online_frame, static_cast<LONG>(UINT32_MAX));
        InterlockedExchange(&g_shared->activation_frame, static_cast<LONG>(UINT32_MAX));
        InterlockedExchange(&g_shared->sealed_through, static_cast<LONG>(UINT32_MAX));
        InterlockedExchange(&g_shared->received_through, static_cast<LONG>(UINT32_MAX));
        InterlockedExchange(&g_shared->consumed_through, static_cast<LONG>(UINT32_MAX));
        InterlockedExchange(&g_shared->stall_frame, static_cast<LONG>(UINT32_MAX));
        InterlockedExchange(&g_shared->last_send_target, static_cast<LONG>(UINT32_MAX));
        InterlockedExchange(&g_shared->dispatch_guard_frame, static_cast<LONG>(UINT32_MAX));
        InterlockedExchange(&g_shared->dispatch_guard_state,
                            static_cast<LONG>(DispatchGuardState::Idle));
        InterlockedExchange(&g_shared->last_dispatch_frame, static_cast<LONG>(UINT32_MAX));
        InterlockedExchange(&g_shared->last_dispatch_slot, static_cast<LONG>(UINT32_MAX));
        g_main_module = GetModuleHandleW(nullptr);
        g_main_base = reinterpret_cast<std::uint8_t *>(g_main_module);
        g_shared->module_base = static_cast<std::uint32_t>(
            reinterpret_cast<std::uintptr_t>(g_main_base));
        if (!IsTargetImage())
        {
            SetCompatibility(CompatibilityState::Unsupported, ErrorCode::TargetImageMismatch,
                             "加载失败：目标不是 isaac-ng.exe");
            SetRuntimeState(RuntimeState::FailedPreActive, "目标映像校验失败");
            return 1;
        }
        if (!ComputeBuildFingerprint(g_build_hash))
        {
            SetCompatibility(CompatibilityState::Unsupported, ErrorCode::BuildFingerprintFailed,
                             "加载失败：无法计算游戏构建指纹");
            SetRuntimeState(RuntimeState::FailedPreActive, "游戏构建指纹计算失败");
            return 2;
        }
        std::memcpy(g_shared->build_hash, g_build_hash.data(), g_build_hash.size());
        if (!ValidateCriticalSites())
        {
            SetCompatibility(CompatibilityState::Unsupported, ErrorCode::CallsiteMismatch,
                             "加载失败：游戏版本或关键机器码不匹配");
            SetRuntimeState(RuntimeState::FailedPreActive, "关键 Hook 点验证失败");
            return 3;
        }
        if (!ResolveLuaHelpers())
        {
            SetCompatibility(CompatibilityState::Unsupported, ErrorCode::LuaRuntimeUnavailable,
                             "加载失败：Lua5.3.3r exports 不完整");
            SetRuntimeState(RuntimeState::FailedPreActive, "Lua runtime 校验失败");
            return 4;
        }
        if (!InstallIatPatch("SteamInternal_ContextInit", reinterpret_cast<void *>(&SteamContextInitHook),
                             g_steam_context_patch, g_steam_context_init))
        {
            SetCompatibility(CompatibilityState::Unsupported, ErrorCode::HookInstallFailed,
                             "加载失败：无法安装 Steam context observer");
            SetRuntimeState(RuntimeState::FailedPreActive, "Steam IAT Hook 安装失败");
            return 5;
        }
        if (!InstallIatPatch("lua_pcallk", reinterpret_cast<void *>(&LuaPcallkHook),
                             g_lua_pcall_patch, g_lua_pcallk) ||
            !InstallFramePatch() ||
            !InstallDispatchPatch())
        {
            RestoreDispatchPatch();
            RestoreFramePatch();
            RestoreIatPatch(g_lua_pcall_patch);
            RestoreIatPatch(g_steam_context_patch);
            SetCompatibility(CompatibilityState::Unsupported, ErrorCode::HookInstallFailed,
                             "加载失败：无法安装 frame/dispatch/Lua wrapper");
            SetRuntimeState(RuntimeState::FailedPreActive, "Hook 安装失败");
            return 6;
        }
        g_runtime_steam_api = std::make_unique<RuntimeSteamApi>();
        g_runtime_callbacks = std::make_unique<RuntimeCallbacks>();
        PublishEvent(IpcEventType::HookInstalled,
                     "已安装 frame、dispatch、Lua pcall 与 Steam context wrapper；Start 前 0xFD 为零");
        SetCompatibility(CompatibilityState::WaitingForSteam, ErrorCode::None,
                         "DORMANT：等待 Steam 联机环境与 Lua Register/Start");
        SetRuntimeState(RuntimeState::Dormant,
                        "DORMANT：V2/M4 已加载，未启动 sidecar");
        return 0;
    }

} // namespace

extern "C" DWORD WINAPI IsaacSyncShutdown(void *)
{
    if (InterlockedExchange(&g_shutdown_started, 1) != 0)
        return 1;
    if (!g_shared)
        return 2;
    const auto state = static_cast<RuntimeState>(
        InterlockedCompareExchange(&g_shared->runtime_state, 0, 0));
    if (state == RuntimeState::Active || state == RuntimeState::FailedFatal)
    {
        SetCompatibility(static_cast<CompatibilityState>(g_shared->compatibility_state),
                         ErrorCode::ShutdownUnsafe, g_shared->status,
                         "ACTIVE 或 FAILED_FATAL 状态拒绝卸载；请先返回菜单");
        InterlockedExchange(&g_shutdown_started, 0);
        return 3;
    }
    if (g_lua_state)
    {
        InterlockedExchange(&g_lua_cleanup_complete, 0);
        InterlockedExchange(&g_lua_cleanup_pending, 1);
        InterlockedOr(&g_shared->flags, IpcFlagLuaCleanupPending);
        const ULONGLONG deadline = GetTickCount64() + kLuaCleanupTimeoutMs;
        while (GetTickCount64() < deadline &&
               InterlockedCompareExchange(&g_lua_cleanup_complete, 0, 0) == 0)
            Sleep(1);
        if (InterlockedCompareExchange(&g_lua_cleanup_complete, 0, 0) == 0)
        {
            InterlockedExchange(&g_lua_cleanup_pending, 0);
            InterlockedAnd(&g_shared->flags,
                           static_cast<LONG>(~IpcFlagLuaCleanupPending));
            SetCompatibility(static_cast<CompatibilityState>(g_shared->compatibility_state),
                             ErrorCode::LuaCleanupUnsafe,
                             "卸载失败：无法在主线程清理 Lua refs",
                             "5 秒内没有命中已绑定 state 的安全 lua_pcallk");
            InterlockedExchange(&g_shutdown_started, 0);
            return 4;
        }
    }
    SetRuntimeState(RuntimeState::Unloading, "正在恢复 V2 Hook 并安全卸载");
    InterlockedExchange(&g_unloading, 1);
    const bool lua_restored = RestoreIatPatch(g_lua_pcall_patch);
    const bool dispatch_restored = RestoreDispatchPatch();
    const bool frame_restored = RestoreFramePatch();
    const bool steam_restored = RestoreIatPatch(g_steam_context_patch);
    if (!lua_restored || !dispatch_restored || !frame_restored || !steam_restored)
    {
        InterlockedExchange(&g_unloading, 0);
        SetCompatibility(static_cast<CompatibilityState>(g_shared->compatibility_state),
                         ErrorCode::ShutdownUnsafe,
                         "卸载失败：无法证明所有 Hook 已恢复",
                         "DLL 保持加载；可排除内存保护冲突后重试安全卸载");
        InterlockedExchange(&g_shutdown_started, 0);
        return 6;
    }
    const ULONGLONG deadline = GetTickCount64() + 5000;
    ULONGLONG zero_since = 0;
    while (GetTickCount64() < deadline)
    {
        if (InterlockedCompareExchange(&g_active_hooks, 0, 0) == 0)
        {
            if (!zero_since)
                zero_since = GetTickCount64();
            if (GetTickCount64() - zero_since >= 100)
                break;
        }
        else
        {
            zero_since = 0;
        }
        Sleep(1);
    }
    if (!zero_since || GetTickCount64() - zero_since < 100)
    {
        InterlockedExchange(&g_unloading, 0);
        SetCompatibility(static_cast<CompatibilityState>(g_shared->compatibility_state),
                         ErrorCode::ShutdownUnsafe, "卸载失败：仍有 Hook 正在执行",
                         "目标字节已恢复，但 DLL 为安全起见保持加载");
        InterlockedExchange(&g_shutdown_started, 0);
        return 5;
    }
    InterlockedExchange(&g_unloading, 0);
    PublishEvent(IpcEventType::HookRestored,
                 "frame/dispatch call、Lua pcall IAT 与 Steam context IAT 已恢复");
    PublishEvent(IpcEventType::SyncSummary, "V2/M4 session summary",
                 static_cast<std::uint64_t>(g_shared->records_sent),
                 static_cast<std::uint64_t>(g_shared->records_received));
    PublishEvent(IpcEventType::Shutdown, "Isaac Sync V2/M4 已安全卸载");
    SetRuntimeState(RuntimeState::Unloaded, "Isaac Sync V2/M4 已卸载");
    InterlockedExchange(&g_unloading, 1);
    g_session.reset();
    g_runtime_callbacks.reset();
    g_runtime_transport.reset();
    g_runtime_steam_api.reset();
    CloseSharedControlBlock();
    FreeLibraryAndExitThread(g_module, 0);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
    if (reason == DLL_PROCESS_ATTACH)
    {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
        HANDLE thread = CreateThread(nullptr, 0, &InitializeRuntime, nullptr, 0, nullptr);
        if (thread)
            CloseHandle(thread);
    }
    return TRUE;
}
