#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <cstdint>
#include <cstdio>

namespace {
constexpr std::uint32_t kMagic = 0x464D5349;
constexpr std::uint32_t kAbi = 4;
constexpr std::uint32_t kSharedSize = 1901648;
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
    if (swprintf_s(name, L"Local\\IsaacSyncV2.M5Fixed.%lu", GetCurrentProcessId()) < 0) {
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
    FlushViewOfFile(g_view, 32);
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
