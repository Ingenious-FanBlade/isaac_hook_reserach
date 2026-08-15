#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
#define ISAAC_SYNC_WIDEN_IMPL(value) L##value
#define ISAAC_SYNC_WIDEN(value) ISAAC_SYNC_WIDEN_IMPL(value)

constexpr std::uint32_t kMagic = 0x30315349;
constexpr std::uint32_t kAbi = 5;
constexpr std::uint32_t kSharedSize = 1967200;
constexpr std::uint32_t kEventOffset = 1120;
HMODULE g_module = nullptr;
HANDLE g_mapping = nullptr;
void* g_view = nullptr;

void CloseMapping() {
    if (g_view != nullptr) {
        UnmapViewOfFile(g_view);
        g_view = nullptr;
    }
    if (g_mapping != nullptr) {
        CloseHandle(g_mapping);
        g_mapping = nullptr;
    }
}

bool PublishMapping() {
    wchar_t name[96]{};
    if (swprintf_s(name,
                   L"Local\\IsaacSync." ISAAC_SYNC_WIDEN(ISAAC_SYNC_PRODUCT_VERSION) L".%lu",
                   GetCurrentProcessId()) < 0) {
        return false;
    }
    g_mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, kSharedSize, name);
    if (g_mapping == nullptr) {
        return false;
    }
    g_view = MapViewOfFile(g_mapping, FILE_MAP_ALL_ACCESS, 0, 0, kSharedSize);
    if (g_view == nullptr) {
        CloseMapping();
        return false;
    }
    ZeroMemory(g_view, kSharedSize);
    auto* bytes = static_cast<std::uint8_t*>(g_view);
    *reinterpret_cast<std::uint32_t*>(bytes + 0) = kMagic;
    *reinterpret_cast<std::uint32_t*>(bytes + 4) = kAbi;
    *reinterpret_cast<std::uint32_t*>(bytes + 8) = kSharedSize;
    *reinterpret_cast<std::uint32_t*>(bytes + 12) = GetCurrentProcessId();
    *reinterpret_cast<std::int32_t*>(bytes + 16) = 2;
    *reinterpret_cast<std::int64_t*>(bytes + 40) = 1;
    auto* event = bytes + kEventOffset;
    *reinterpret_cast<std::uint32_t*>(event + 16) = 45;
    *reinterpret_cast<std::uint32_t*>(event + 20) = 2;
    *reinterpret_cast<std::uint32_t*>(event + 80) = 400;
    *reinterpret_cast<std::uint32_t*>(event + 84) = 1;
    *reinterpret_cast<std::uint32_t*>(event + 88) = UINT32_MAX;
    *reinterpret_cast<std::uint16_t*>(event + 92) = 0x12AB;
    *reinterpret_cast<std::uint16_t*>(event + 94) = 2;
    *reinterpret_cast<std::uint32_t*>(event + 96) = 2;
    *reinterpret_cast<std::uint64_t*>(event + 104) = 0x3FF8000000000000ull;
    strcpy_s(reinterpret_cast<char*>(event + 112), 128, "fixture float64 dispatch");
    *reinterpret_cast<std::int64_t*>(event) = 1;
    FlushViewOfFile(g_view, kSharedSize);
    return true;
}
} // namespace

extern "C" __declspec(dllexport) DWORD WINAPI IsaacSyncShutdown(void*) {
    CloseMapping();
    FreeLibraryAndExitThread(g_module, 0);
}

BOOL WINAPI DllMain(HMODULE module, DWORD reason, void*) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
        return PublishMapping() ? TRUE : FALSE;
    }
    if (reason == DLL_PROCESS_DETACH) {
        CloseMapping();
    }
    return TRUE;
}
