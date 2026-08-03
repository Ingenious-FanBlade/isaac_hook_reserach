#include "isaac_sync/ipc.hpp"
#include "isaac_sync/protocol.hpp"

#include <TlHelp32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <string>
#include <vector>

using namespace isaac_sync::v1;

namespace {

constexpr std::uint32_t kFrameCallRva = 0x50B8E5;
constexpr std::uint32_t kDispatchCallRva = 0x5110AB;
constexpr std::uint32_t kLuaRegistrationRva = 0x466960;
constexpr std::uint32_t kManagerPointerRva = 0x87169C;
constexpr std::uint32_t kSteamNetworkingContextRva = 0x85C51C;
constexpr std::uint32_t kSteamNetworkingContextInitRva = 0x676090;
constexpr std::uint32_t kNetworkBackendObjectRva = 0x879A58;
constexpr std::uint32_t kSteamBackendVtableRva = 0x7A2440;
constexpr std::uint32_t kEosBackendVtableRva = 0x7A2530;
constexpr std::array<std::uint8_t, 5> kFrameCallBytes{{0xE8, 0x96, 0x50, 0x00, 0x00}};
constexpr std::array<std::uint8_t, 15> kDispatchFeature{{
    0x6A, 0x00, 0x8B, 0xCF, 0xE8, 0x90, 0xC5, 0xFF, 0xFF,
    0x8B, 0x8F, 0xB0, 0x18, 0x00, 0x00,
}};
constexpr std::array<int, 25> kLuaRegistrationFeature{{
    0x55, 0x8B, 0xEC, 0x6A, 0xFF, 0x68, -1, -1, -1, -1,
    0x64, 0xA1, -1, -1, -1, -1, 0x50, 0x81, 0xEC, 0x44, 0x01, 0x00, 0x00, 0x53, -1,
}};

using FrameUpdateFn = std::uint32_t(__thiscall*)(void*);
using SteamContextInitFn = void*(__cdecl*)(void*);
using SteamGetHUserFn = std::int32_t(__cdecl*)();
using SteamFindUserInterfaceFn = void*(__cdecl*)(std::int32_t, const char*);
using SteamGetIdFn = std::uint64_t(__cdecl*)(void*);

struct CallPatch {
    std::uint8_t* call = nullptr;
    std::int32_t original_displacement = 0;
    std::int32_t replacement_displacement = 0;
    bool installed = false;
};

struct IatPatch {
    void** slot = nullptr;
    void* original = nullptr;
    void* replacement = nullptr;
    bool installed = false;
};

HMODULE g_module = nullptr;
HMODULE g_main_module = nullptr;
std::uint8_t* g_main_base = nullptr;
HANDLE g_mapping = nullptr;
SharedControlBlockV1* g_shared = nullptr;
FrameUpdateFn g_frame_update = nullptr;
SteamContextInitFn g_steam_context_init = nullptr;
void* g_steam_interface = nullptr;
std::uint64_t g_local_steam_id = 0;
CallPatch g_frame_patch{};
IatPatch g_steam_context_patch{};
volatile LONG g_unloading = 0;
volatile LONG g_shutdown_started = 0;
volatile LONG g_active_hooks = 0;
volatile LONG g_steam_context_state = 0;
SRWLOCK g_steam_context_lock = SRWLOCK_INIT;

extern "C" std::uint32_t __fastcall FrameUpdateHook(void* self, void* unused);
void* __cdecl SteamContextInitHook(void* init_data);

void EnterHook() { InterlockedIncrement(&g_active_hooks); }
void LeaveHook() { InterlockedDecrement(&g_active_hooks); }

void CopyText(char* destination, std::size_t capacity, const char* text) {
    if (!destination || !capacity) return;
    strncpy_s(destination, capacity, text ? text : "", _TRUNCATE);
}

IpcEventV1* BeginEvent(IpcEventType type) {
    if (!g_shared || InterlockedCompareExchange(&g_unloading, 0, 0) != 0) return nullptr;
    const LONG64 sequence = InterlockedIncrement64(&g_shared->write_sequence);
    auto& event = g_shared->events[static_cast<std::size_t>((sequence - 1) % kIpcEventCapacity)];
    const LONG64 previous = InterlockedCompareExchange64(&event.sequence, 0, 0);
    if (previous > 0 && sequence - previous >= kIpcEventCapacity) {
        InterlockedIncrement64(&g_shared->overwritten_events);
    }
    InterlockedExchange64(&event.sequence, -sequence);
    std::memset(reinterpret_cast<std::uint8_t*>(&event) + sizeof(event.sequence), 0,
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

void CommitEvent(IpcEventV1* event) {
    if (!event) return;
    const LONG64 sequence = -event->sequence;
    if (sequence <= 0) return;
    MemoryBarrier();
    InterlockedExchange64(&event->sequence, sequence);
}

void PublishEvent(IpcEventType type, const char* text = nullptr,
                  std::uint64_t value0 = 0, std::uint64_t value1 = 0) {
    auto* event = BeginEvent(type);
    if (!event) return;
    event->value0 = value0;
    event->value1 = value1;
    CopyText(event->message, sizeof(event->message), text);
    CommitEvent(event);
}

void SetRuntimeState(RuntimeState state, const char* status) {
    if (!g_shared) return;
    CopyText(g_shared->status, sizeof(g_shared->status), status);
    InterlockedExchange(&g_shared->runtime_state, static_cast<LONG>(state));
    PublishEvent(IpcEventType::RuntimeStateChanged, status);
}

void SetCompatibility(CompatibilityState state, ErrorCode error, const char* status,
                      const char* detail = nullptr) {
    if (!g_shared) return;
    const char* safe_status = status ? status : "";
    const char* safe_detail = detail ? detail : "";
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
    if (!changed) return;
    PublishEvent(state == CompatibilityState::Unsupported ? IpcEventType::Error
                                                          : IpcEventType::CompatibilityChanged,
                 detail ? detail : status);
}

bool OpenSharedControlBlock() {
    wchar_t name[64]{};
    BuildIpcMappingName(GetCurrentProcessId(), name);
    g_mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, name);
    if (!g_mapping) return false;
    g_shared = static_cast<SharedControlBlockV1*>(MapViewOfFile(
        g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(SharedControlBlockV1)));
    if (!g_shared || g_shared->magic != kIpcMagic || g_shared->abi_version != kIpcAbiVersion ||
        g_shared->struct_size != sizeof(SharedControlBlockV1) ||
        g_shared->process_id != GetCurrentProcessId()) {
        if (g_shared) UnmapViewOfFile(g_shared);
        CloseHandle(g_mapping);
        g_shared = nullptr;
        g_mapping = nullptr;
        return false;
    }
    return true;
}

void CloseSharedControlBlock() {
    if (g_shared) {
        UnmapViewOfFile(g_shared);
        g_shared = nullptr;
    }
    if (g_mapping) {
        CloseHandle(g_mapping);
        g_mapping = nullptr;
    }
}

bool IsTargetImage() {
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, _countof(path));
    if (!length || length >= _countof(path)) return false;
    const wchar_t* filename = wcsrchr(path, L'\\');
    filename = filename ? filename + 1 : path;
    return _wcsicmp(filename, L"isaac-ng.exe") == 0;
}

bool MatchPattern(const std::uint8_t* address, const int* pattern, std::size_t count) {
    for (std::size_t i = 0; i < count; ++i) {
        if (pattern[i] >= 0 && address[i] != static_cast<std::uint8_t>(pattern[i])) return false;
    }
    return true;
}

bool IsImageRangeValid(std::uint32_t rva, std::size_t size) {
    __try {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_main_base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(g_main_base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
            return false;
        }
        const std::size_t image_size = nt->OptionalHeader.SizeOfImage;
        return rva <= image_size && size <= image_size - rva;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool ValidateCriticalSites() {
    if (!IsImageRangeValid(kFrameCallRva, kFrameCallBytes.size()) ||
        kDispatchCallRva < 4 ||
        !IsImageRangeValid(kDispatchCallRva - 4, kDispatchFeature.size()) ||
        !IsImageRangeValid(kLuaRegistrationRva, kLuaRegistrationFeature.size()) ||
        !IsImageRangeValid(kManagerPointerRva, sizeof(void*)) ||
        !IsImageRangeValid(kSteamNetworkingContextRva, sizeof(void*)) ||
        !IsImageRangeValid(kNetworkBackendObjectRva, sizeof(void*))) {
        return false;
    }
    bool steam_descriptor_matches = false;
    __try {
        steam_descriptor_matches = *reinterpret_cast<void**>(
            g_main_base + kSteamNetworkingContextRva) ==
            g_main_base + kSteamNetworkingContextInitRva;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        steam_descriptor_matches = false;
    }
    if (!steam_descriptor_matches) return false;
    if (std::memcmp(g_main_base + kFrameCallRva, kFrameCallBytes.data(),
                    kFrameCallBytes.size()) != 0) return false;
    if (std::memcmp(g_main_base + kDispatchCallRva - 4, kDispatchFeature.data(),
                    kDispatchFeature.size()) != 0) return false;
    return MatchPattern(g_main_base + kLuaRegistrationRva, kLuaRegistrationFeature.data(),
                        kLuaRegistrationFeature.size());
}

void AppendU16(std::vector<std::uint8_t>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::uint8_t>(value));
    bytes.push_back(static_cast<std::uint8_t>(value >> 8));
}

void AppendU32(std::vector<std::uint8_t>& bytes, std::uint32_t value) {
    for (unsigned shift = 0; shift < 32; shift += 8) {
        bytes.push_back(static_cast<std::uint8_t>(value >> shift));
    }
}

bool ComputeBuildFingerprint(Hash256& output) {
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(nullptr, path, _countof(path));
    if (!length || length >= _countof(path)) return false;
    std::ifstream input(std::filesystem::path(path), std::ios::binary);
    if (!input) return false;
    std::vector<std::uint8_t> image((std::istreambuf_iterator<char>(input)),
                                    std::istreambuf_iterator<char>());
    if (image.size() < sizeof(IMAGE_DOS_HEADER)) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        static_cast<std::size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS32) > image.size()) {
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(image.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE || nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC) {
        return false;
    }
    const auto* sections = IMAGE_FIRST_SECTION(nt);
    const std::size_t section_offset = reinterpret_cast<const std::uint8_t*>(sections) - image.data();
    if (nt->FileHeader.NumberOfSections == 0 || nt->FileHeader.NumberOfSections > 96 ||
        section_offset > image.size() ||
        static_cast<std::size_t>(nt->FileHeader.NumberOfSections) * sizeof(IMAGE_SECTION_HEADER) >
            image.size() - section_offset) {
        return false;
    }
    const std::uint8_t* text = nullptr;
    std::uint32_t text_size = 0;
    for (unsigned index = 0; index < nt->FileHeader.NumberOfSections; ++index) {
        char name[9]{};
        std::memcpy(name, sections[index].Name, 8);
        if (std::strcmp(name, ".text") != 0) continue;
        const std::size_t offset = sections[index].PointerToRawData;
        text_size = sections[index].SizeOfRawData;
        if (offset + text_size > image.size()) return false;
        text = image.data() + offset;
        break;
    }
    if (!text || !text_size) return false;

    std::vector<std::uint8_t> bytes;
    AppendU32(bytes, nt->FileHeader.TimeDateStamp);
    AppendU32(bytes, nt->OptionalHeader.SizeOfImage);
    bytes.insert(bytes.end(), text, text + text_size);
    AppendU16(bytes, kProtocolVersion);
    bytes.push_back(kCustomChannel);
    AppendU16(bytes, kLeadFrames);
    AppendU16(bytes, kMaxBatchRecords);
    constexpr std::uint32_t critical_rvas[] = {
        kFrameCallRva, kDispatchCallRva, kLuaRegistrationRva, kManagerPointerRva,
        kSteamNetworkingContextRva, kSteamNetworkingContextInitRva,
        kNetworkBackendObjectRva, kSteamBackendVtableRva,
    };
    for (const auto rva : critical_rvas) AppendU32(bytes, rva);
    return Sha256(bytes.data(), bytes.size(), output);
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

bool InstallFramePatch() {
    auto* call = g_main_base + kFrameCallRva;
    if (std::memcmp(call, kFrameCallBytes.data(), kFrameCallBytes.size()) != 0) return false;
    g_frame_update = reinterpret_cast<FrameUpdateFn>(DecodeCallTarget(call));
    g_frame_patch.call = call;
    g_frame_patch.original_displacement = *reinterpret_cast<std::int32_t*>(call + 1);
    const auto next = static_cast<std::int64_t>(reinterpret_cast<std::uintptr_t>(call + 5));
    const auto target = static_cast<std::int64_t>(
        reinterpret_cast<std::uintptr_t>(&FrameUpdateHook));
    const std::int64_t displacement = target - next;
    if (displacement < (std::numeric_limits<std::int32_t>::min)() ||
        displacement > (std::numeric_limits<std::int32_t>::max)()) return false;
    g_frame_patch.replacement_displacement = static_cast<std::int32_t>(displacement);

    auto threads = SuspendOtherThreads();
    DWORD old_protection = 0;
    const bool writable = VirtualProtect(call + 1, sizeof(std::int32_t), PAGE_EXECUTE_READWRITE,
                                         &old_protection) != FALSE;
    if (writable) {
        *reinterpret_cast<std::int32_t*>(call + 1) = g_frame_patch.replacement_displacement;
        DWORD ignored = 0;
        VirtualProtect(call + 1, sizeof(std::int32_t), old_protection, &ignored);
        FlushInstructionCache(GetCurrentProcess(), call, 5);
        g_frame_patch.installed = true;
    }
    ResumeThreads(threads);
    return writable;
}

void RestoreFramePatch() {
    if (!g_frame_patch.installed || !g_frame_patch.call) return;
    auto threads = SuspendOtherThreads();
    auto* displacement = reinterpret_cast<std::int32_t*>(g_frame_patch.call + 1);
    DWORD old_protection = 0;
    if (*displacement == g_frame_patch.replacement_displacement &&
        VirtualProtect(displacement, sizeof(*displacement), PAGE_EXECUTE_READWRITE,
                       &old_protection)) {
        *displacement = g_frame_patch.original_displacement;
        DWORD ignored = 0;
        VirtualProtect(displacement, sizeof(*displacement), old_protection, &ignored);
        FlushInstructionCache(GetCurrentProcess(), g_frame_patch.call, 5);
    }
    g_frame_patch.installed = false;
    ResumeThreads(threads);
}

void** FindIatSlot(HMODULE module, const char* import_name) {
    auto* base = reinterpret_cast<std::uint8_t*>(module);
    const auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return nullptr;
    const auto* nt = reinterpret_cast<IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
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
            const auto* entry = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + original->u1.AddressOfData);
            if (std::strcmp(reinterpret_cast<const char*>(entry->Name), import_name) == 0) {
                return reinterpret_cast<void**>(&thunk->u1.Function);
            }
        }
    }
    return nullptr;
}

bool InstallSteamContextPatch() {
    void** slot = FindIatSlot(g_main_module, "SteamInternal_ContextInit");
    if (!slot) return false;
    DWORD old_protection = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_protection)) return false;
    g_steam_context_patch = {slot, *slot, reinterpret_cast<void*>(&SteamContextInitHook), true};
    g_steam_context_init = reinterpret_cast<SteamContextInitFn>(*slot);
    InterlockedExchangePointer(slot, g_steam_context_patch.replacement);
    DWORD ignored = 0;
    VirtualProtect(slot, sizeof(void*), old_protection, &ignored);
    return true;
}

void RestoreSteamContextPatch() {
    auto& patch = g_steam_context_patch;
    if (!patch.installed || !patch.slot) return;
    DWORD old_protection = 0;
    if (VirtualProtect(patch.slot, sizeof(void*), PAGE_READWRITE, &old_protection)) {
        if (*patch.slot == patch.replacement) InterlockedExchangePointer(patch.slot, patch.original);
        DWORD ignored = 0;
        VirtualProtect(patch.slot, sizeof(void*), old_protection, &ignored);
    }
    patch.installed = false;
}

bool IsExecutableAddress(void* address) {
    MEMORY_BASIC_INFORMATION info{};
    if (!address || !VirtualQuery(address, &info, sizeof(info)) || info.State != MEM_COMMIT) return false;
    const DWORD protection = info.Protect & 0xFFu;
    return protection == PAGE_EXECUTE || protection == PAGE_EXECUTE_READ ||
           protection == PAGE_EXECUTE_READWRITE || protection == PAGE_EXECUTE_WRITECOPY;
}

bool IsAddressOwnedByModule(void* address, const wchar_t* expected_name) {
    HMODULE owner = nullptr;
    if (!address || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                                       reinterpret_cast<LPCWSTR>(address), &owner)) return false;
    wchar_t path[MAX_PATH]{};
    const DWORD length = GetModuleFileNameW(owner, path, _countof(path));
    if (!length || length >= _countof(path)) return false;
    const wchar_t* name = wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    return _wcsicmp(name, expected_name) == 0;
}

bool TryCaptureSteamContextUnsafe(void* context) {
    if (!context) return false;
    void* interface_pointer = *reinterpret_cast<void**>(context);
    if (!interface_pointer) return false;
    void** vtable = *reinterpret_cast<void***>(interface_pointer);
    if (!vtable || !IsExecutableAddress(vtable[0]) || !IsExecutableAddress(vtable[1]) ||
        !IsExecutableAddress(vtable[2])) {
        SetCompatibility(CompatibilityState::Unsupported, ErrorCode::SteamContextMismatch,
                         "DORMANT：SteamNetworking006 接口布局不匹配",
                         "Steam context 已返回接口，但其前三个虚表槽无效");
        InterlockedExchange(&g_steam_context_state, -1);
        return false;
    }
    if (!IsAddressOwnedByModule(vtable[0], L"steamclient.dll") ||
        !IsAddressOwnedByModule(vtable[1], L"steamclient.dll") ||
        !IsAddressOwnedByModule(vtable[2], L"steamclient.dll")) {
        SetCompatibility(CompatibilityState::Unsupported, ErrorCode::SteamVtableOwnerMismatch,
                         "DORMANT：检测到未知 Steam 网络 Hook",
                         "SteamNetworking006 前三个函数并非全部属于 steamclient.dll");
        InterlockedExchange(&g_steam_context_state, -1);
        return false;
    }
    g_steam_interface = interface_pointer;
    InterlockedExchange(&g_steam_context_state, 1);
    PublishEvent(IpcEventType::SteamContext, "SteamNetworking006 已捕获（未修改虚表）",
                 reinterpret_cast<std::uintptr_t>(interface_pointer),
                 reinterpret_cast<std::uintptr_t>(vtable));
    return true;
}

bool TryCaptureSteamContext(void* context) {
    if (InterlockedCompareExchange(&g_steam_context_state, 0, 0) != 0) return g_steam_interface != nullptr;
    AcquireSRWLockExclusive(&g_steam_context_lock);
    bool result = g_steam_interface != nullptr;
    if (!result && InterlockedCompareExchange(&g_steam_context_state, 0, 0) == 0) {
        __try {
            result = TryCaptureSteamContextUnsafe(context);
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            result = false;
        }
    }
    ReleaseSRWLockExclusive(&g_steam_context_lock);
    return result;
}

enum class LocalSteamIdResult { Waiting, Ready, MissingExports };

LocalSteamIdResult ResolveLocalSteamId(std::uint64_t& steam_id) {
    steam_id = 0;
    HMODULE steam_api = GetModuleHandleW(L"steam_api.dll");
    if (!steam_api) return LocalSteamIdResult::Waiting;
    const auto get_h_user = reinterpret_cast<SteamGetHUserFn>(
        GetProcAddress(steam_api, "SteamAPI_GetHSteamUser"));
    const auto find_interface = reinterpret_cast<SteamFindUserInterfaceFn>(
        GetProcAddress(steam_api, "SteamInternal_FindOrCreateUserInterface"));
    const auto get_id = reinterpret_cast<SteamGetIdFn>(
        GetProcAddress(steam_api, "SteamAPI_ISteamUser_GetSteamID"));
    if (!get_h_user || !find_interface || !get_id) return LocalSteamIdResult::MissingExports;
    static constexpr const char* versions[] = {
        "SteamUser023", "SteamUser022", "SteamUser021", "SteamUser020", "SteamUser019",
    };
    const std::int32_t user = get_h_user();
    if (!user) return LocalSteamIdResult::Waiting;
    for (const char* version : versions) {
        void* interface_pointer = find_interface(user, version);
        if (!interface_pointer) continue;
        steam_id = get_id(interface_pointer);
        if (steam_id) return LocalSteamIdResult::Ready;
    }
    return LocalSteamIdResult::Waiting;
}

enum class RosterReadResult { Waiting, Ready, TooMany, Invalid, LocalMismatch };

RosterReadResult ReadRoster(void* sync_manager, std::uint64_t local_id,
                            std::uint64_t& remote_id) {
    remote_id = 0;
    __try {
        auto** first = *reinterpret_cast<void***>(sync_manager);
        auto** last = *reinterpret_cast<void***>(static_cast<std::uint8_t*>(sync_manager) + 4);
        auto** capacity = *reinterpret_cast<void***>(static_cast<std::uint8_t*>(sync_manager) + 8);
        if (!first || !last || last < first || capacity < last) return RosterReadResult::Waiting;
        const std::ptrdiff_t count = last - first;
        if (count < 2) return RosterReadResult::Waiting;
        if (count > 2) return RosterReadResult::TooMany;
        std::uint64_t ids[2]{};
        for (int index = 0; index < 2; ++index) {
            auto* device = static_cast<std::uint8_t*>(first[index]);
            auto* identity = device ? *reinterpret_cast<std::uint8_t**>(device + 0x374) : nullptr;
            if (!identity) return RosterReadResult::Waiting;
            ids[index] = *reinterpret_cast<std::uint64_t*>(identity + 8);
        }
        if (!ids[0] || !ids[1] || ids[0] == ids[1]) return RosterReadResult::Invalid;
        const bool first_local = ids[0] == local_id;
        const bool second_local = ids[1] == local_id;
        if (first_local == second_local) return RosterReadResult::LocalMismatch;
        remote_id = first_local ? ids[1] : ids[0];
        return RosterReadResult::Ready;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return RosterReadResult::Waiting;
    }
}

void MarkUnsupported(ErrorCode error, const char* status, const char* detail) {
    SetCompatibility(CompatibilityState::Unsupported, error, status, detail);
}

void TryDiscoverCompatibility(void* sync_manager) {
    if (!g_shared || InterlockedCompareExchange(&g_unloading, 0, 0) != 0) return;
    const auto current = static_cast<CompatibilityState>(
        InterlockedCompareExchange(&g_shared->compatibility_state, 0, 0));
    if (current == CompatibilityState::Ready || current == CompatibilityState::Unsupported) return;

    if (GetModuleHandleW(L"tractor_beam_native_hook.dll")) {
        MarkUnsupported(ErrorCode::ThirdPartyHook, "DORMANT：不支持当前第三方网络 Hook",
                        "检测到 tractor_beam_native_hook.dll");
        return;
    }

    void* backend = nullptr;
    void** backend_vtable = nullptr;
    __try {
        backend = *reinterpret_cast<void**>(g_main_base + kNetworkBackendObjectRva);
        backend_vtable = backend ? *reinterpret_cast<void***>(backend) : nullptr;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        backend = nullptr;
    }
    if (!backend || !backend_vtable) {
        SetCompatibility(CompatibilityState::WaitingForSteam, ErrorCode::None,
                         "DORMANT：等待 Steam 联机后端");
        return;
    }
    if (backend_vtable != reinterpret_cast<void**>(g_main_base + kSteamBackendVtableRva)) {
        g_shared->backend = backend_vtable == reinterpret_cast<void**>(g_main_base + kEosBackendVtableRva)
            ? static_cast<std::uint32_t>(BackendKind::Eos)
            : static_cast<std::uint32_t>(BackendKind::Unknown);
        MarkUnsupported(ErrorCode::BackendMismatch, "DORMANT：当前网络后端不受支持",
                        "V1 仅支持 backend 2 / SteamNetworking006");
        return;
    }
    g_shared->backend = static_cast<std::uint32_t>(BackendKind::Steam);

    if (!g_steam_interface && g_steam_context_init) {
        bool descriptor_matches = false;
        __try {
            descriptor_matches = *reinterpret_cast<void**>(g_main_base + kSteamNetworkingContextRva) ==
                                 g_main_base + kSteamNetworkingContextInitRva;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            descriptor_matches = false;
        }
        if (descriptor_matches) {
            void* context = g_steam_context_init(g_main_base + kSteamNetworkingContextRva);
            TryCaptureSteamContext(context);
        }
    }
    if (!g_steam_interface) {
        SetCompatibility(CompatibilityState::WaitingForSteam, ErrorCode::None,
                         "DORMANT：等待 SteamNetworking006 上下文");
        return;
    }

    if (!g_local_steam_id) {
        const LocalSteamIdResult identity = ResolveLocalSteamId(g_local_steam_id);
        if (identity == LocalSteamIdResult::MissingExports) {
            MarkUnsupported(ErrorCode::SteamExportsMissing, "DORMANT：无法读取本地 Steam 身份",
                            "steam_api.dll 缺少 V1 所需的 flat API exports");
            return;
        }
        if (identity == LocalSteamIdResult::Waiting) {
            SetCompatibility(CompatibilityState::WaitingForSteam, ErrorCode::None,
                             "DORMANT：等待本地 Steam 用户身份");
            return;
        }
    }
    std::uint64_t remote_id = 0;
    switch (ReadRoster(sync_manager, g_local_steam_id, remote_id)) {
    case RosterReadResult::Waiting:
        SetCompatibility(CompatibilityState::WaitingForRoster, ErrorCode::None,
                         "DORMANT：等待恰好两个 Steam 玩家");
        return;
    case RosterReadResult::TooMany:
        MarkUnsupported(ErrorCode::RosterShape, "DORMANT：不支持当前玩家布局",
                        "V1 要求恰好两个 NetInputDevice");
        return;
    case RosterReadResult::Invalid:
        MarkUnsupported(ErrorCode::RosterShape, "DORMANT：玩家身份无效",
                        "两个设备必须具有非零且不同的 SteamID64");
        return;
    case RosterReadResult::LocalMismatch:
        MarkUnsupported(ErrorCode::LocalIdentityMismatch, "DORMANT：本地身份交叉检查失败",
                        "本地 SteamID64 未唯一匹配 NetInputDevice roster");
        return;
    case RosterReadResult::Ready:
        break;
    }

    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&g_shared->local_peer_token),
                          static_cast<LONG64>(g_local_steam_id % 1000000));
    InterlockedExchange64(reinterpret_cast<volatile LONG64*>(&g_shared->remote_peer_token),
                          static_cast<LONG64>(remote_id % 1000000));
    SetCompatibility(CompatibilityState::Ready, ErrorCode::None,
                     "DORMANT：Steam 双 peer 兼容性检查通过；sidecar 未启动");
    PublishEvent(IpcEventType::Roster, "两 peer roster 已冻结用于诊断（未开始握手）",
                 g_local_steam_id % 1000000, remote_id % 1000000);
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
        if (descriptor_matches) TryCaptureSteamContext(context);
    }
    LeaveHook();
    return context;
}

extern "C" std::uint32_t __fastcall FrameUpdateHook(void* self, void*) {
    EnterHook();
    if (g_shared) {
        if (!g_shared->main_thread_id) g_shared->main_thread_id = GetCurrentThreadId();
        __try {
            InterlockedExchange(&g_shared->online_frame,
                                static_cast<LONG>(*reinterpret_cast<std::uint32_t*>(
                                    static_cast<std::uint8_t*>(self) + 0x0C)));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
        TryDiscoverCompatibility(self);
    }
    const std::uint32_t result = g_frame_update(self);
    if (g_shared) {
        __try {
            InterlockedExchange(&g_shared->online_frame,
                                static_cast<LONG>(*reinterpret_cast<std::uint32_t*>(
                                    static_cast<std::uint8_t*>(self) + 0x0C)));
        } __except (EXCEPTION_EXECUTE_HANDLER) {
        }
    }
    LeaveHook();
    return result;
}

DWORD WINAPI InitializeRuntime(void*) {
    if (!OpenSharedControlBlock()) {
        FreeLibraryAndExitThread(g_module, static_cast<DWORD>(ErrorCode::MappingMissing));
    }
    SetRuntimeState(RuntimeState::Initializing, "正在验证 Isaac Sync V1 运行环境");
    InterlockedExchange(&g_shared->compatibility_state,
                        static_cast<LONG>(CompatibilityState::Checking));
    g_main_module = GetModuleHandleW(nullptr);
    g_main_base = reinterpret_cast<std::uint8_t*>(g_main_module);
    g_shared->module_base = static_cast<std::uint32_t>(
        reinterpret_cast<std::uintptr_t>(g_main_base));

    if (!IsTargetImage()) {
        SetCompatibility(CompatibilityState::Unsupported, ErrorCode::TargetImageMismatch,
                         "加载失败：目标不是 isaac-ng.exe");
        SetRuntimeState(RuntimeState::FailedPreActive, "目标映像校验失败");
        return 1;
    }
    Hash256 build_hash{};
    if (!ComputeBuildFingerprint(build_hash)) {
        SetCompatibility(CompatibilityState::Unsupported, ErrorCode::BuildFingerprintFailed,
                         "加载失败：无法计算游戏构建指纹");
        SetRuntimeState(RuntimeState::FailedPreActive, "游戏构建指纹计算失败");
        return 2;
    }
    std::memcpy(g_shared->build_hash, build_hash.data(), build_hash.size());
    if (!ValidateCriticalSites()) {
        SetCompatibility(CompatibilityState::Unsupported, ErrorCode::CallsiteMismatch,
                         "加载失败：游戏版本或关键机器码不匹配");
        SetRuntimeState(RuntimeState::FailedPreActive, "关键 Hook 点验证失败");
        return 3;
    }
    if (!InstallSteamContextPatch() || !InstallFramePatch()) {
        RestoreFramePatch();
        RestoreSteamContextPatch();
        SetCompatibility(CompatibilityState::Unsupported, ErrorCode::HookInstallFailed,
                         "加载失败：无法安装透明观察 Hook");
        SetRuntimeState(RuntimeState::FailedPreActive, "Hook 安装失败");
        return 4;
    }
    PublishEvent(IpcEventType::HookInstalled,
                 "已安装 frame wrapper 与 Steam context observer；channel 0xFD 调用为零");
    SetCompatibility(CompatibilityState::WaitingForSteam, ErrorCode::None,
                     "DORMANT：等待 Steam 联机环境");
    SetRuntimeState(RuntimeState::Dormant, "DORMANT：M1+M2 骨架已加载，未启动 sidecar");
    return 0;
}

} // namespace

extern "C" DWORD WINAPI IsaacSyncShutdown(void*) {
    if (InterlockedExchange(&g_shutdown_started, 1) != 0) return 1;
    if (!g_shared) return 2;
    const auto state = static_cast<RuntimeState>(
        InterlockedCompareExchange(&g_shared->runtime_state, 0, 0));
    if (state == RuntimeState::Active || state == RuntimeState::FailedFatal) {
        SetCompatibility(static_cast<CompatibilityState>(g_shared->compatibility_state),
                         ErrorCode::ShutdownUnsafe, g_shared->status,
                         "ACTIVE 或 FAILED_FATAL 状态拒绝卸载");
        InterlockedExchange(&g_shutdown_started, 0);
        return 3;
    }

    SetRuntimeState(RuntimeState::Unloading, "正在恢复 Hook 并卸载 Isaac Sync V1");
    InterlockedExchange(&g_unloading, 1);
    RestoreFramePatch();
    RestoreSteamContextPatch();
    const ULONGLONG deadline = GetTickCount64() + 5000;
    ULONGLONG zero_since = 0;
    while (GetTickCount64() < deadline) {
        if (InterlockedCompareExchange(&g_active_hooks, 0, 0) == 0) {
            if (!zero_since) zero_since = GetTickCount64();
            if (GetTickCount64() - zero_since >= 100) break;
        } else {
            zero_since = 0;
        }
        Sleep(1);
    }
    if (!zero_since || GetTickCount64() - zero_since < 100) {
        InterlockedExchange(&g_unloading, 0);
        SetCompatibility(static_cast<CompatibilityState>(g_shared->compatibility_state),
                         ErrorCode::ShutdownUnsafe, "卸载失败：仍有 Hook 正在执行",
                         "目标字节已恢复，但 DLL 为安全起见保持加载");
        InterlockedExchange(&g_shutdown_started, 0);
        return 4;
    }
    InterlockedExchange(&g_unloading, 0);
    PublishEvent(IpcEventType::HookRestored, "frame call 与 Steam context IAT 已恢复");
    PublishEvent(IpcEventType::Shutdown, "Isaac Sync V1 已安全卸载");
    SetRuntimeState(RuntimeState::Unloaded, "Isaac Sync V1 已卸载，目标字节已恢复");
    InterlockedExchange(&g_unloading, 1);
    CloseSharedControlBlock();
    FreeLibraryAndExitThread(g_module, 0);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = instance;
        DisableThreadLibraryCalls(instance);
        HANDLE thread = CreateThread(nullptr, 0, &InitializeRuntime, nullptr, 0, nullptr);
        if (thread) CloseHandle(thread);
    }
    return TRUE;
}
