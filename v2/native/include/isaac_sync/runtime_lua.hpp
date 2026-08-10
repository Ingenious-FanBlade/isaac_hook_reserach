#pragma once

#include "protocol.hpp"

#include <Windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace isaac_sync::v2::runtime {

using LuaPcallkFn = int(__cdecl *)(void*, int, int, int, std::intptr_t, void*);
using LuaCFunction = int(__cdecl *)(void*);
using LuaCheckStackFn = int(__cdecl *)(void*, int);
using LuaGetTopFn = int(__cdecl *)(void*);
using LuaSetTopFn = void(__cdecl *)(void*, int);
using LuaTypeFn = int(__cdecl *)(void*, int);
using LuaCreateTableFn = void(__cdecl *)(void*, int, int);
using LuaPushCClosureFn = void(__cdecl *)(void*, LuaCFunction, int);
using LuaRawGetFn = int(__cdecl *)(void*, int);
using LuaRawGetIFn = int(__cdecl *)(void*, int, std::int64_t);
using LuaRawSetFn = void(__cdecl *)(void*, int);
using LuaPushNilFn = void(__cdecl *)(void*);
using LuaPushBooleanFn = void(__cdecl *)(void*, int);
using LuaPushIntegerFn = void(__cdecl *)(void*, std::int64_t);
using LuaPushNumberFn = void(__cdecl *)(void*, double);
using LuaPushStringFn = const char*(__cdecl *)(void*, const char*);
using LuaToStringFn = const char*(__cdecl *)(void*, int, std::size_t*);
using LuaToIntegerFn = std::int64_t(__cdecl *)(void*, int, int*);
using LuaToNumberFn = double(__cdecl *)(void*, int, int*);
using LuaIsIntegerFn = int(__cdecl *)(void*, int);
using LuaPushValueFn = void(__cdecl *)(void*, int);
using LuaRefFn = int(__cdecl *)(void*, int);
using LuaUnrefFn = void(__cdecl *)(void*, int, int);

struct LuaAdapter {
    LuaPcallkFn pcallk = nullptr;
    LuaCheckStackFn checkstack = nullptr;
    LuaGetTopFn gettop = nullptr;
    LuaSetTopFn settop = nullptr;
    LuaTypeFn type = nullptr;
    LuaCreateTableFn createtable = nullptr;
    LuaPushCClosureFn pushcclosure = nullptr;
    LuaRawGetFn rawget = nullptr;
    LuaRawGetIFn rawgeti = nullptr;
    LuaRawSetFn rawset = nullptr;
    LuaPushNilFn pushnil = nullptr;
    LuaPushBooleanFn pushboolean = nullptr;
    LuaPushIntegerFn pushinteger = nullptr;
    LuaPushNumberFn pushnumber = nullptr;
    LuaPushStringFn pushstring = nullptr;
    LuaToStringFn tolstring = nullptr;
    LuaToIntegerFn tointegerx = nullptr;
    LuaToNumberFn tonumberx = nullptr;
    LuaIsIntegerFn isinteger = nullptr;
    LuaPushValueFn pushvalue = nullptr;
    LuaRefFn ref = nullptr;
    LuaUnrefFn unref = nullptr;

    bool Resolve();
    bool IsResolved() const;
};

class ManifestInvalidLatch {
public:
    void Invalidate() noexcept {
        invalid_.store(true, std::memory_order_release);
    }
    bool IsInvalid() const noexcept {
        return invalid_.load(std::memory_order_acquire);
    }
    bool Clear() noexcept {
        return invalid_.exchange(false, std::memory_order_acq_rel);
    }

private:
    std::atomic<bool> invalid_{false};
};

enum class ManifestStartRequestResult {
    EmptyManifest,
    Requested,
    AlreadyRequested,
    AlreadyFrozen,
};

class ManifestStartGate {
public:
    bool CanRegister() const noexcept {
        return !Frozen();
    }
    bool StartRequested() const noexcept {
        return start_requested_.load(std::memory_order_acquire);
    }
    bool Frozen() const noexcept {
        return frozen_.load(std::memory_order_acquire);
    }
    ManifestStartRequestResult RequestStart(std::size_t manifest_count) noexcept;
    bool TryFreezeAfterCallback(bool callback_succeeded) noexcept;
    void CancelStartRequest() noexcept {
        start_requested_.store(false, std::memory_order_release);
    }
    void Reset() noexcept {
        start_requested_.store(false, std::memory_order_release);
        frozen_.store(false, std::memory_order_release);
    }

private:
    std::atomic<bool> start_requested_{false};
    std::atomic<bool> frozen_{false};
};

enum class LuaNumericResult {
    Success,
    NotNumber,
    IntegerRange,
    FloatNotFinite,
};

LuaNumericResult ReadLuaNumericPayload(const LuaAdapter& adapter, void* state, int index,
                                       std::uint16_t port, std::uint16_t opcode,
                                       CustomFrameOpV2& output);
bool PushLuaNumericPayload(const LuaAdapter& adapter, void* state,
                           const CustomFrameOpV2& operation);

} // namespace isaac_sync::v2::runtime
