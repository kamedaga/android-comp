#include "registry.h"
#include "../capcomp/include/page_pool.h"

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

static int pool_account(lua_State *l)
{
    auto issuer = L4Re::Env::env()->get_cap<void>("pool_issuer");
    if (!issuer.is_valid()) return 0;
    auto memory = Lua::check_cap(l, 1)->cap<L4::Factory>();
    auto account = L4Re::Util::make_unique_cap<void>();
    if (!account.is_valid() || Capcomp::Pool::send_cap(issuer.cap(), Capcomp::Pool::Account,
            memory.get().cap(), account.get().cap()) < 0)
        return luaL_error(l, "Cannot register page pool budget");
    auto cap = Lua::push_void_cap(l);
    cap->set(account.get());
    cap->set_rights(L4_CAP_FPAGE_RS);
    account.release();
    return 1;
}

struct Bindings : Lua::Lib {
    Bindings() : Lib(P_env) {}
    void init(lua_State *l) override
    {
        Lua::lua_require_module(l, Lua::package);
        Lua::register_method(l, "pool_account", pool_account);
        Lua::register_method(l, "copy_config", copy_config);
        Lua::register_method(l, "add_task", add_task);
        Lua::register_method(l, "enable_commit", enable_commit);
        Lua::register_method(l, "enable_spawn", enable_spawn);
        Lua::register_method(l, "add_app", add_app);
        Lua::register_method(l, "remove_task", remove_task);
        lua_pop(l, 1);
    }
} bindings;
}
