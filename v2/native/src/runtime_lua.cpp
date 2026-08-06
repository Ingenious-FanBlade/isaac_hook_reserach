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
    LUA_EXPORT(pushstring, "lua_pushstring");
    LUA_EXPORT(tolstring, "lua_tolstring");
    LUA_EXPORT(tointegerx, "lua_tointegerx");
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
           rawgeti && rawset && pushnil && pushboolean && pushinteger && pushstring && tolstring &&
           tointegerx && isinteger && pushvalue && ref && unref;
}

} // namespace isaac_sync::v2::runtime
