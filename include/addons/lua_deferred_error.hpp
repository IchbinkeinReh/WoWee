#pragma once

/// Lua errors raised from C++ without skipping destructors.
///
/// The Lua library is built as C, so lua_error - and luaL_error, luaL_check*,
/// luaL_opt* and luaL_argerror, which end in it - leave the C function with
/// a longjmp. No destructor between that call and the protected call runs: a
/// std::string or std::vector alive at that moment keeps its heap block for
/// good (LeakSanitizer reported SendChatMessage's language list this way).
///
/// So where such objects are alive the error is not raised there. The body
/// leaves the message on the stack with deferLuaError, which formats it as
/// luaL_error does (the position, then the text), and returns kLuaRaise up to
/// a frame that holds nothing of its own; raiseDeferred raises it there, once
/// the body's locals are gone. The message and the moment it reaches Lua are
/// the same as before.

#include <cstdarg>

extern "C" {
#include <lua.h>
#include <lauxlib.h>
}

namespace wowee::addons {

/// What a body returns when its error message is on the stack. A C function
/// returns a count of results, never below zero.
inline constexpr int kLuaRaise = -1;

/// luaL_error's message, pushed and not raised; returns kLuaRaise.
inline int deferLuaError(lua_State* L, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    luaL_where(L, 1);
    lua_pushvfstring(L, fmt, ap);
    va_end(ap);
    lua_concat(L, 2);
    return kLuaRaise;
}

/// The body's result handed on, or its deferred error raised.
inline int raiseDeferred(lua_State* L, int bodyResult) {
    if (bodyResult == kLuaRaise) return lua_error(L);
    return bodyResult;
}

}  // namespace wowee::addons
