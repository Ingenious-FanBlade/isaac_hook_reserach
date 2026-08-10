#include "isaac_sync/runtime_lua.hpp"

#include <Windows.h>

namespace isaac_sync::v2::runtime {

bool LuaAdapter::Resolve()
{
    HMODULE lua = GetModuleHandleW(L"Lua5.3.3r.dll");
    if (!lua)
        return false;
#define LUA_EXPORT(member, name)                                             \
    member = reinterpret_cast<decltype(member)>(GetProcAddress(lua, name));  \
    if (!member)                                                             \
        return false
    LUA_EXPORT(checkstack, "lua_checkstack");
    LUA_EXPORT(gettop, "lua_gettop");
    LUA_EXPORT(settop, "lua_settop");
    LUA_EXPORT(type, "lua_type");
    LUA_EXPORT(createtable, "lua_createtable");
    LUA_EXPORT(pushcclosure, "lua_pushcclosure");
    LUA_EXPORT(rawget, "lua_rawget");
    LUA_EXPORT(rawgeti, "lua_rawgeti");
    LUA_EXPORT(rawset, "lua_rawset");
    LUA_EXPORT(pushnil, "lua_pushnil");
    LUA_EXPORT(pushboolean, "lua_pushboolean");
    LUA_EXPORT(pushinteger, "lua_pushinteger");
    LUA_EXPORT(pushnumber, "lua_pushnumber");
    LUA_EXPORT(pushstring, "lua_pushstring");
    LUA_EXPORT(tolstring, "lua_tolstring");
    LUA_EXPORT(tointegerx, "lua_tointegerx");
    LUA_EXPORT(tonumberx, "lua_tonumberx");
    LUA_EXPORT(isinteger, "lua_isinteger");
    LUA_EXPORT(pushvalue, "lua_pushvalue");
    LUA_EXPORT(ref, "luaL_ref");
    LUA_EXPORT(unref, "luaL_unref");
#undef LUA_EXPORT
    return true;
}

bool LuaAdapter::IsResolved() const
{
    return checkstack && gettop && settop && type && createtable && pushcclosure && rawget &&
           rawgeti && rawset && pushnil && pushboolean && pushinteger && pushnumber && pushstring &&
           tolstring && tointegerx && tonumberx && isinteger && pushvalue && ref && unref;
}

ManifestStartRequestResult ManifestStartGate::RequestStart(
    std::size_t manifest_count) noexcept
{
    if (Frozen())
        return ManifestStartRequestResult::AlreadyFrozen;
    if (manifest_count == 0)
        return ManifestStartRequestResult::EmptyManifest;
    bool expected = false;
    if (!start_requested_.compare_exchange_strong(expected, true,
                                                   std::memory_order_acq_rel,
                                                   std::memory_order_acquire))
    {
        return ManifestStartRequestResult::AlreadyRequested;
    }
    return ManifestStartRequestResult::Requested;
}

bool ManifestStartGate::TryFreezeAfterCallback(bool callback_succeeded) noexcept
{
    if (!callback_succeeded || !StartRequested())
        return false;
    bool expected = false;
    return frozen_.compare_exchange_strong(expected, true,
                                           std::memory_order_acq_rel,
                                           std::memory_order_acquire);
}

LuaNumericResult ReadLuaNumericPayload(const LuaAdapter& adapter, void* state, int index,
                                       std::uint16_t port, std::uint16_t opcode,
                                       CustomFrameOpV2& output)
{
    constexpr int lua_type_number = 3;
    output = {};
    if (!state || !adapter.type || !adapter.isinteger || !adapter.tointegerx ||
        !adapter.tonumberx || adapter.type(state, index) != lua_type_number)
        return LuaNumericResult::NotNumber;
    if (adapter.isinteger(state, index))
    {
        int valid = 0;
        const std::int64_t payload = adapter.tointegerx(state, index, &valid);
        if (!valid || payload < INT32_MIN || payload > INT32_MAX)
            return LuaNumericResult::IntegerRange;
        output = MakeInt32Operation(port, opcode, static_cast<std::int32_t>(payload));
        return LuaNumericResult::Success;
    }
    int valid = 0;
    const double payload = adapter.tonumberx(state, index, &valid);
    if (!valid || !MakeFloat64Operation(port, opcode, payload, output))
        return LuaNumericResult::FloatNotFinite;
    return LuaNumericResult::Success;
}

bool PushLuaNumericPayload(const LuaAdapter& adapter, void* state,
                           const CustomFrameOpV2& operation)
{
    if (!state) return false;
    std::int32_t integer_payload = 0;
    if (DecodeInt32Payload(operation, integer_payload))
    {
        if (!adapter.pushinteger) return false;
        adapter.pushinteger(state, integer_payload);
        return true;
    }
    double float_payload = 0.0;
    if (DecodeFloat64Payload(operation, float_payload))
    {
        if (!adapter.pushnumber) return false;
        adapter.pushnumber(state, float_payload);
        return true;
    }
    return false;
}

} // namespace isaac_sync::v2::runtime
