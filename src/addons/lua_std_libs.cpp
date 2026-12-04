#include "addons/inner_fields.hpp"
#include "addons/lua_std_libs.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

#include <cstdint>
#include <initializer_list>

namespace wowee::addons {

namespace {

// The low 32 bits of the number as a whole one, as _ftol2 (0x0088b9f6) has
// them; a number past 64 bits has none.
uint32_t bitsOf(lua_State* L, int arg) {
    const double v = luaL_checknumber(L, arg);
    if (!(v > -9.2e18 && v < 9.2e18)) return 0;
    return static_cast<uint32_t>(static_cast<int64_t>(v));
}

int pushBits(lua_State* L, uint32_t v) {
    lua_pushnumber(L, static_cast<double>(v));
    return 1;
}

int bitNot(lua_State* L) { return pushBits(L, ~bitsOf(L, 1)); }   // 0x00850cc0

// 0x00850d00 and the two after it: as many as there are.
int bitAnd(lua_State* L) {
    uint32_t v = bitsOf(L, 1);
    for (int i = 2; i <= lua_gettop(L); ++i) v &= bitsOf(L, i);
    return pushBits(L, v);
}
int bitOr(lua_State* L) {
    uint32_t v = bitsOf(L, 1);
    for (int i = 2; i <= lua_gettop(L); ++i) v |= bitsOf(L, i);
    return pushBits(L, v);
}
int bitXor(lua_State* L) {
    uint32_t v = bitsOf(L, 1);
    for (int i = 2; i <= lua_gettop(L); ++i) v ^= bitsOf(L, i);
    return pushBits(L, v);
}

// Shifts count modulo 32 (0x00850e80, 0x00850ee0, 0x00850f40).
int bitLeft(lua_State* L) {
    const uint32_t by = bitsOf(L, 2) & 31u;
    return pushBits(L, bitsOf(L, 1) << by);
}
int bitRight(lua_State* L) {
    const uint32_t by = bitsOf(L, 2) & 31u;
    return pushBits(L, bitsOf(L, 1) >> by);
}
int bitArithmeticRight(lua_State* L) {
    const uint32_t by = bitsOf(L, 2) & 31u;
    lua_pushnumber(L, static_cast<double>(static_cast<int32_t>(bitsOf(L, 1)) >> by));
    return 1;
}

// 0x00850f90: the rest of two whole numbers, with the sign of the first; by
// one that is none, 1 over it.
int bitMod(lua_State* L) {
    const auto by = static_cast<int32_t>(bitsOf(L, 2));
    if (by == 0) {
        lua_pushnumber(L, 1.0 / lua_tonumber(L, 2));
        return 1;
    }
    const auto v = static_cast<int32_t>(bitsOf(L, 1));
    lua_pushnumber(L, by == -1 ? 0.0 : static_cast<double>(v % by));
    return 1;
}

// 0x00851b20: count values of a list from a place on, answered in order, the
// rest moved down.
int tableRemoveMulti(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    const int size = static_cast<int>(lua_objlen(L, 1));
    const int at = static_cast<int>(luaL_optinteger(L, 2, size));
    const int count = static_cast<int>(luaL_optinteger(L, 3, 1));
    if (size == 0) return 0;
    if (at < 1 || count < 0 || at > size || static_cast<int64_t>(at) + count - 1 > size)
        return luaL_error(L, "parameters out of bounds");
    luaL_checkstack(L, count, "too many values");
    for (int i = at; i < at + count; ++i) lua_rawgeti(L, 1, i);
    for (int i = at; i + count <= size; ++i) {
        lua_rawgeti(L, 1, i + count);
        lua_rawseti(L, 1, i);
    }
    for (int i = size - count + 1; i <= size; ++i) {
        lua_pushnil(L);
        lua_rawseti(L, 1, i);
    }
    return count;
}

// 0x00851a90, the table.remove of 12340's Lua: only an empty list answers
// nothing. A place outside 1..n is not refused as 5.1.5 refuses it: t[pos] is
// answered, the entries above it moved down and t[n] cleared - remove(t, 0)
// moves every entry down one, remove(t, n + 2) answers nil and drops t[n].
int tableRemove(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    const int e = static_cast<int>(lua_objlen(L, 1));
    int pos = static_cast<int>(luaL_optinteger(L, 2, e));
    if (e == 0) return 0;
    lua_rawgeti(L, 1, pos);
    for (; pos < e; ++pos) {
        lua_rawgeti(L, 1, pos + 1);
        lua_rawseti(L, 1, pos);
    }
    lua_pushnil(L);
    lua_rawseti(L, 1, e);
    return 1;
}

// 0x00851c30, table.concat: a value that is not a string or number is
// "bad argument #1 to 'concat' (table contains non-strings)".
int tableConcat(lua_State* L) {
    size_t lsep = 0;
    const char* sep = luaL_optlstring(L, 2, "", &lsep);
    luaL_checktype(L, 1, LUA_TTABLE);
    int i = static_cast<int>(luaL_optinteger(L, 3, 1));
    const int last = lua_isnoneornil(L, 4) ? static_cast<int>(lua_objlen(L, 1))
                                           : static_cast<int>(luaL_checkinteger(L, 4));
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    for (; i <= last; ++i) {
        lua_rawgeti(L, 1, i);
        luaL_argcheck(L, lua_isstring(L, -1), 1, "table contains non-strings");
        luaL_addvalue(&b);
        if (i != last) luaL_addlstring(&b, sep, lsep);
    }
    luaL_pushresult(&b);
    return 1;
}

// 0x00854f20, coroutine.running: the coroutine, or nothing at all - not nil -
// on the main thread.
int coroutineRunning(lua_State* L) { return lua_pushthread(L) ? 0 : 1; }

// 0x00851480, math.deg: times 57.29577951308232 (5.1.5 divides by pi/180).
int mathDeg(lua_State* L) {
    lua_pushnumber(L, luaL_checknumber(L, 1) * 57.29577951308232);
    return 1;
}

// 0x00852210: one UTF-8 character's code and how many bytes it took. A lead
// byte of 10xxxxxx or a bad follower is 0x80000000 and a string's end inside
// a character 0xffffffff - both write nothing.
uint32_t utf8Decode(const unsigned char* p, int& used) {
    used = 0;
    uint32_t c = *p;
    if (c == 0) return 0xffffffffu;
    ++used;
    int more;
    if ((c & 0xfe) == 0xfc) { c &= 1; more = 5; }
    else if ((c & 0xfc) == 0xf8) { c &= 3; more = 4; }
    else if ((c & 0xf8) == 0xf0) { c &= 7; more = 3; }
    else if ((c & 0xf0) == 0xe0) { c &= 0xf; more = 2; }
    else if ((c & 0xe0) == 0xc0) { c &= 0x1f; more = 1; }
    else return (c & 0x80) ? 0x80000000u : c;
    for (int i = 0; i < more; ++i) {
        const unsigned char b = *++p;
        if (b == 0) return 0xffffffffu;
        ++used;
        if ((b & 0xc0) != 0x80) return 0x80000000u;
        c = (c << 6) | (b & 0x3fu);
    }
    return c;
}

// 0x00852320: the character back as UTF-8, up to six bytes; past 0x7fffffff none.
void utf8Encode(uint32_t c, luaL_Buffer& b) {
    const auto put = [&b](uint32_t v) { luaL_addchar(&b, static_cast<char>(v & 0xffu)); };
    const auto cont = [&](int shift) { put(((c >> shift) & 0x3fu) | 0x80u); };
    if (c < 0x80u) { put(c); return; }
    if (c < 0x800u) { put((c >> 6) | 0xc0u); cont(0); return; }
    if (c < 0x10000u) { put((c >> 12) | 0xe0u); cont(6); cont(0); return; }
    if (c < 0x200000u) { put((c >> 18) | 0xf0u); cont(12); cont(6); cont(0); return; }
    if (c < 0x400000u) { put(((c >> 24) & 0xffu) | 0xf8u); cont(18); cont(12); cont(6); cont(0); return; }
    if (c > 0x7fffffffu) return;
    put((((c >> 24) & 0xffu) >> 6) | 0xfcu);
    put(((c >> 24) & 0x3fu) | 0x80u);
    cont(18); cont(12); cont(6); cont(0);
}

// string.lower (0x00852580) and string.upper (0x00852680): by character, not
// byte - A-Z, U+00C0..U+00DE (the multiplication sign with them) and the
// Cyrillic U+0410..U+042F move by 0x20, U+0401 to U+0451; upper the other
// way, U+00DF and U+00FF staying.
template <bool Upper>
int stringCase(lua_State* L) {
    size_t len = 0;
    const char* s = luaL_checklstring(L, 1, &len);
    luaL_Buffer b;
    luaL_buffinit(L, &b);
    for (size_t at = 0; at < len;) {
        int used = 0;
        uint32_t c = utf8Decode(reinterpret_cast<const unsigned char*>(s + at), used);
        // An embedded zero: the client would read no bytes there and never
        // get past it; here it is skipped.
        if (used == 0) used = 1;
        if (!Upper) {
            if (c - 0x41u <= 0x19u || c - 0xc0u <= 0x1eu || c - 0x410u <= 0x1fu) c += 0x20;
            else if (c == 0x401u) c = 0x451u;
        } else {
            if (c - 0x61u <= 0x19u || c - 0xe0u <= 0x1eu || c - 0x430u <= 0x1fu) c -= 0x20;
            else if (c == 0x451u) c = 0x401u;
        }
        utf8Encode(c, b);
        at += static_cast<size_t>(used);
    }
    luaL_pushresult(&b);
    return 1;
}

// string.gsub (0x00853980): 5.1.5's body, but the replacement's type is
// checked where it is used - add_value 0x00853860, on a match - not before
// the matching starts. So gsub(s, p, nil) answers s, 0 where nothing
// matches, and with n below one it is never looked at.
lua_CFunction s_gsub = nullptr;
int stringGsub(lua_State* L) {
    const int tr = lua_type(L, 3);
    if (tr == LUA_TNUMBER || tr == LUA_TSTRING || tr == LUA_TFUNCTION || tr == LUA_TTABLE) return s_gsub(L);
    size_t len = 0;
    luaL_checklstring(L, 1, &len);
    const char* p = luaL_checkstring(L, 2);
    const int most = luaL_optint(L, 4, static_cast<int>(len) + 1);
    if (most >= 1) {
        // Whether the pattern matches where gsub would try it: string.find
        // walks the same places with the same anchor, and its errors for a
        // malformed pattern are the same.
        lua_getglobal(L, "string");
        lua_getfield(L, -1, "find");
        lua_remove(L, -2);
        lua_pushvalue(L, 1);
        lua_pushstring(L, p);
        lua_call(L, 2, 1);
        if (!lua_isnil(L, -1)) return luaL_argerror(L, 3, "string/function/table expected");
        lua_pop(L, 1);
    }
    lua_pushvalue(L, 1);
    lua_pushinteger(L, 0);
    return 2;
}

// getfenv (0x008543e0): 5.1.5's, then the environment's metatable's
// __environment in its place where there is one (luaL_getmetafield).
int baseGetfenv(lua_State* L) {
    if (lua_isfunction(L, 1)) {
        lua_pushvalue(L, 1);
    } else {
        lua_Debug ar;
        const int level = luaL_optint(L, 1, 1);
        luaL_argcheck(L, level >= 0, 1, "level must be non-negative");
        if (lua_getstack(L, level, &ar) == 0) luaL_argerror(L, 1, "invalid level");
        lua_getinfo(L, "f", &ar);
        if (lua_isnil(L, -1)) luaL_error(L, "no function environment for tail call at level %d", level);
    }
    if (lua_iscfunction(L, -1)) lua_pushvalue(L, LUA_GLOBALSINDEX);
    else lua_getfenv(L, -1);
    luaL_getmetafield(L, -1, "__environment");
    return 1;
}

// coroutine.resume / wrap (0x00854cb0, 0x00854d30) through 0x00854c00, the
// older auxresume: only a coroutine with nothing left (status 0, an empty
// stack) is refused here, as dead; a running or normal one goes on to
// lua_resume, which says it cannot resume a non-suspended coroutine.
int auxResume(lua_State* L, lua_State* co, int narg) {
    if (!lua_checkstack(co, narg)) luaL_error(L, "too many arguments to resume");
    if (lua_status(co) == 0 && lua_gettop(co) == 0) {
        lua_pushliteral(L, "cannot resume dead coroutine");
        return -1;
    }
    lua_xmove(L, co, narg);
    lua_setlevel(L, co);
    const int status = lua_resume(co, narg);
    if (status == 0 || status == LUA_YIELD) {
        const int nres = lua_gettop(co);
        if (!lua_checkstack(L, nres + 1)) luaL_error(L, "too many results to resume");
        lua_xmove(co, L, nres);
        return nres;
    }
    lua_xmove(co, L, 1);
    return -1;
}
int coroutineResume(lua_State* L) {
    lua_State* co = lua_tothread(L, 1);
    luaL_argcheck(L, co, 1, "coroutine expected");
    const int r = auxResume(L, co, lua_gettop(L) - 1);
    if (r < 0) {
        lua_pushboolean(L, 0);
        lua_insert(L, -2);
        return 2;
    }
    lua_pushboolean(L, 1);
    lua_insert(L, -(r + 1));
    return r + 1;
}
int auxWrap(lua_State* L) {
    lua_State* co = lua_tothread(L, lua_upvalueindex(1));
    const int r = auxResume(L, co, lua_gettop(L));
    if (r < 0) {
        if (lua_isstring(L, -1)) {
            luaL_where(L, 1);
            lua_insert(L, -2);
            lua_concat(L, 2);
        }
        lua_error(L);
    }
    return r;
}
int coroutineWrap(lua_State* L) {
    lua_State* nl = lua_newthread(L);
    luaL_argcheck(L, lua_isfunction(L, 1) && !lua_iscfunction(L, 1), 1, "Lua function expected");
    lua_pushvalue(L, 1);
    lua_xmove(L, nl, 1);
    lua_pushcclosure(L, auxWrap, 1);
    return 1;
}

const luaL_Reg kBit[] = {
    {"bnot", bitNot},       {"band", bitAnd},       {"bor", bitOr},
    {"bxor", bitXor},       {"lshift", bitLeft},    {"rshift", bitRight},
    {"arshift", bitArithmeticRight}, {"mod", bitMod}, {nullptr, nullptr},
};

void dropField(lua_State* L, const char* table, const char* name) {
    lua_getglobal(L, table);
    lua_pushnil(L);
    lua_setfield(L, -2, name);
    lua_pop(L, 1);
}

void alias(lua_State* L, const char* global, const char* table, const char* field) {
    lua_getglobal(L, table);
    lua_getglobal(L, global);
    if (!lua_isnil(L, -1)) lua_setfield(L, -2, field);
    else lua_pop(L, 1);
    lua_pop(L, 1);
}

}  // namespace

/// next, pairs and table.foreach, without what an object's table has of ours (inner_fields.hpp).
static int objectNext(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_settop(L, 2);
    if (inner_fields::next(L, 1)) return 2;
    lua_pushnil(L);
    return 1;
}
static int objectPairs(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    lua_pushvalue(L, lua_upvalueindex(1));
    lua_pushvalue(L, 1);
    lua_pushnil(L);
    return 3;
}
static int objectForeach(lua_State* L) {
    luaL_checktype(L, 1, LUA_TTABLE);
    luaL_checktype(L, 2, LUA_TFUNCTION);
    lua_pushnil(L);
    while (inner_fields::next(L, 1)) {
        lua_pushvalue(L, 2);
        lua_pushvalue(L, -3);
        lua_pushvalue(L, -3);
        lua_call(L, 2, 1);
        if (!lua_isnil(L, -1)) return 1;
        lua_pop(L, 2);
    }
    return 0;
}

void openInterfaceLibs(lua_State* L) {
    for (const lua_CFunction open : {luaopen_base, luaopen_table, luaopen_string, luaopen_math}) {
        lua_pushcfunction(L, open);
        lua_call(L, 0, 0);
    }
    lua_pushcfunction(L, objectNext);
    lua_pushvalue(L, -1);
    lua_setglobal(L, "next");
    lua_pushcclosure(L, objectPairs, 1);
    lua_setglobal(L, "pairs");
    lua_getglobal(L, "table");
    lua_pushcfunction(L, objectForeach);
    lua_setfield(L, -2, "foreach");
    lua_pop(L, 1);
    // newproxy stays, despite the name. It returns a userdata with a fresh
    // metatable and reaches nothing else; what it buys is __index and
    // __newindex on a value that cannot be tampered with, which is exactly how
    // Blizzard's own RestrictedFrames builds secure frame handles.
    for (const char* name : {"dofile", "loadfile", "load"}) {
        lua_pushnil(L);
        lua_setglobal(L, name);
    }
    dropField(L, "math", "randomseed");

    lua_getglobal(L, "table");
    lua_pushcfunction(L, tableRemoveMulti);
    lua_setfield(L, -2, "removemulti");
    lua_pushcfunction(L, tableRemove);
    lua_setfield(L, -2, "remove");
    lua_pushcfunction(L, tableConcat);
    lua_setfield(L, -2, "concat");
    lua_pop(L, 1);
    lua_getglobal(L, "string");
    lua_getfield(L, -1, "gsub");
    s_gsub = lua_tocfunction(L, -1);
    lua_pop(L, 1);
    if (s_gsub) {
        lua_pushcfunction(L, stringGsub);
        lua_setfield(L, -2, "gsub");
    }
    lua_pushcfunction(L, stringCase<false>);
    lua_setfield(L, -2, "lower");
    lua_pushcfunction(L, stringCase<true>);
    lua_setfield(L, -2, "upper");
    lua_pop(L, 1);
    lua_getglobal(L, "math");
    lua_pushcfunction(L, mathDeg);
    lua_setfield(L, -2, "deg");
    lua_pop(L, 1);
    lua_getglobal(L, "coroutine");
    if (lua_istable(L, -1)) {
        lua_pushcfunction(L, coroutineRunning);
        lua_setfield(L, -2, "running");
        lua_pushcfunction(L, coroutineResume);
        lua_setfield(L, -2, "resume");
        lua_pushcfunction(L, coroutineWrap);
        lua_setfield(L, -2, "wrap");
    }
    lua_pop(L, 1);
    lua_pushcfunction(L, baseGetfenv);
    lua_setglobal(L, "getfenv");

    luaL_register(L, "bit", kBit);
    lua_pop(L, 1);
}

void setInterfaceLibAliases(lua_State* L) {
    lua_getglobal(L, "table");
    for (const char* name : {"foreach", "foreachi"}) {
        lua_getfield(L, -1, name);
        lua_setglobal(L, name);
    }
    lua_pop(L, 1);
    alias(L, "strtrim", "string", "trim");
    alias(L, "strsplit", "string", "split");
    alias(L, "strjoin", "string", "join");
    alias(L, "strreplace", "string", "replace");
}

void dropForeignGlobals(lua_State* L) {
    static constexpr const char* kForeign[] = {
        // 1.12's and 2.4's: buffs by slot, and a name spelled its own way.
        "GetPlayerBuff", "GetPlayerBuffApplications", "GetPlayerBuffDispelType", "GetPlayerBuffTexture",
        "GetPlayerBuffTimeLeft", "CancelPlayerBuff", "GetNumLaguages", "GetInspectPVPRankProgress",
        // FrameXML names these where it never comes by (moneyframe.lua,
        // blizzard_macroui.lua); the client has none of them.
        "AddSendMailMoney", "AddSendMailCOD", "PickupSendMailMoney", "PickupSendMailCOD", "SaveMacros",
        // Later clients'.
        "GetSpellBookItemInfo", "GetSpellBookItemName", "PickupSpellBookItem", "IsSpellPassive", "GetNumBagSlots",
        "ACTION_BUTTON_SHOW_GRID_REASON_CVAR", "ACTION_BUTTON_SHOW_GRID_REASON_EVENT",
        // Fonts neither the exe nor 12340's Fonts.xml makes (its are
        // SystemFont_Small, SystemFont_Med1, ...).
        "SystemFont", "SystemFontSmall",
        // Neither the exe nor its interface has these: the minimap pings
        // through Minimap:PingLocation (0x0057ed70), and /reload is
        // SLASH_RELOAD1 alone.
        "Minimap_Ping", "SLASH_RELOADUI1",
    };
    for (const char* name : kForeign) {
        lua_pushnil(L);
        lua_setglobal(L, name);
    }
    // 5.0's gfind, kept for the 1.12/2.4.3 interfaces: 12340's string table
    // (0x00a478e0) has a gfind that only raises this (0x00853760, 5.1 built
    // without LUA_COMPAT_GFIND), and no global of that name.
    lua_getglobal(L, "string");
    if (lua_istable(L, -1)) {
        lua_pushcfunction(L, [](lua_State* S) -> int {
            return luaL_error(S, "'string.gfind' was renamed to 'string.gmatch'");
        });
        lua_setfield(L, -2, "gfind");
    }
    lua_pop(L, 1);
    lua_pushnil(L);
    lua_setglobal(L, "gfind");
}

}  // namespace wowee::addons
