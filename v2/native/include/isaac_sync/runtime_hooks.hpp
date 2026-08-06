#pragma once

#include <Windows.h>

#include <cstddef>
#include <cstdint>

namespace isaac_sync::v2::runtime {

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

bool InstallRelativeCallPatch(std::uint8_t* call, const std::uint8_t* expected,
                              std::size_t expected_size, void* replacement,
                              CallPatch& patch, void* volatile* published_original);
bool RestoreRelativeCallPatch(CallPatch& patch);

bool InstallIatPatch(HMODULE module, const char* name, void* replacement, IatPatch& patch,
                     void* volatile* published_original);
bool RestoreIatPatch(IatPatch& patch);

} // namespace isaac_sync::v2::runtime
