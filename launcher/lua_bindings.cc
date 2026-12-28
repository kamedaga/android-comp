#include "registry.h"

namespace Android_launcher {
// 他の設定ファイルの内容を子Taskに見せないよう、公開前に別のDataspaceへ切り出す。
static int copy_config(lua_State *l)
{
    auto dst = Lua::check_cap(l, 1)->cap<L4Re::Dataspace>();
    auto src = Lua::check_cap(l, 2)->cap<L4Re::Dataspace>();
    auto offset = luaL_checkinteger(l, 3);
    auto size = luaL_checkinteger(l, 4);
    if (dst->copy_in(0, src.get(), offset, size) < 0)
        return luaL_error(l, "Cannot copy Android configuration");
    return 0;
}

struct Bindings : Lua::Lib {
    Bindings() : Lib(P_env) {}
    void init(lua_State *l) override
    {
        Lua::lua_require_module(l, Lua::package);
        Lua::register_method(l, "copy_config", copy_config);
        Lua::register_method(l, "add_task", add_task);
        Lua::register_method(l, "enable_spawn", enable_spawn);
        Lua::register_method(l, "add_app", add_app);
        Lua::register_method(l, "remove_task", remove_task);
        lua_pop(l, 1);
    }
} bindings;
}
