#include "registry.h"
#include "../capcomp/include/id_allocator.h"
#include <cerrno>

namespace Android_launcher {
std::mutex registry_lock;
std::map<unsigned, std::unique_ptr<Principal>> principals;
unsigned next_owner = 1;
static unsigned hw_manager;
// boot/services.lua の固定 PID と、起動途中の動的な発行は並行する。
static constexpr unsigned First_dynamic_id = 128;
static Capcomp::Id_allocator dynamic_ids(First_dynamic_id);
static std::set<unsigned> fixed_ids;

static bool in_use(unsigned id)
{
    for (auto const &entry : principals)
        if (entry.second->identity.pid == id || entry.second->ids.count(id)) return true;
    return false;
}

static bool reserve_fixed_id(unsigned pid)
{
    std::lock_guard<std::mutex> guard(registry_lock);
    if (in_use(pid)) return false;
    fixed_ids.insert(pid);
    return true;
}

l4_ret_t Principal::op_allocate_id(Launcher::Rights, Capcomp::Id_kind kind, unsigned &id)
{
    using Capcomp::Id_kind;
    if (kind != Id_kind::Task && kind != Id_kind::Process && kind != Id_kind::Thread)
        return -L4_EINVAL;
    std::lock_guard<std::mutex> guard(registry_lock);
    if (!parent && !spawner) return -L4_EPERM;
    long result = dynamic_ids.allocate([](unsigned pid) {
        return fixed_ids.count(pid) || in_use(pid);
    });
    if (result < 0) return result;
    id = result;
    ids.emplace(id, kind);
    return 0;
}

l4_ret_t Principal::op_retire_id(Launcher::Rights, unsigned id)
{
    std::lock_guard<std::mutex> guard(registry_lock);
    // 子の初期 PID は Principal 自体が保持し、reap の際に破棄する。
    // spawn に消費された予約の取り消しや重複通知も同じ結果になる。
    ids.erase(id);
    return 0;
}

l4_ret_t Principal::op_specialize(Launcher::Rights, unsigned group, unsigned id, Capcomp::App_name &name)
{
    std::lock_guard<std::mutex> guard(registry_lock);
    if (group > 1 || phase != (group ? Need_gid : Need_uid) || id != (group ? gid : identity.uid))
        return -L4_EPERM;
    phase = group ? Need_uid : Ready;
    name = app_name;
    if (phase == Ready)
        printf("[launcher] specialized owner=%u uid=%u context=%s\n", owner, id, identity.context);
    return 0;
}

l4_ret_t Principal::op_self(Launcher::Rights, unsigned &pid, unsigned &uid)
{
    std::lock_guard<std::mutex> guard(registry_lock);
    if (phase != Ready) return -L4_EPERM;
    pid = identity.pid;
    uid = identity.uid;
    return 0;
}

l4_ret_t Principal::op_identify(Launcher::Rights, unsigned &id)
{
    std::lock_guard<std::mutex> guard(registry_lock);
    if (phase != Ready)
        return -L4_EPERM;
    id = owner;
    return 0;
}

l4_ret_t Principal::op_outgoing(Launcher::Rights, unsigned target, unsigned hardware, Snd_fpage &gate)
{
    std::lock_guard<std::mutex> guard(registry_lock);
    // HwBinderのhandle 0は通常のServiceManagerとは別のTaskを指す。
    if (hardware && !target) target = hw_manager;
    if (target == owner || !principals.count(target))
        return -L4_ENOENT;
    if (phase != Ready || principals.at(target)->phase != Ready)
        return -L4_EPERM;
    auto &channel = (hardware ? hw_outgoing : outgoing)[target];
    if (!channel.is_valid()) {
        auto cap = L4Re::Util::make_unique_del_cap<L4::Ipc_gate>();
        if (!cap.is_valid() || l4_error(L4Re::Env::env()->factory()->create(cap.get())) < 0)
            return -L4_ENOMEM;
        channel = std::move(cap);
    }
    gate = Snd_fpage(channel.get(), L4_CAP_FPAGE_R);
    return 0;
}

l4_ret_t Principal::op_incoming(Launcher::Rights, unsigned source, unsigned hardware, Capcomp::Identity &info, Snd_fpage &gate)
{
    std::lock_guard<std::mutex> guard(registry_lock);
    auto it = principals.find(source);
    if (it == principals.end())
        return -L4_ENOENT;
    auto &sender = *it->second;
    if (phase != Ready || sender.phase != Ready)
        return -L4_EPERM;
    auto &channels = hardware ? sender.hw_outgoing : sender.outgoing;
    auto channel = channels.find(owner);
    if (channel == channels.end() || !channel->second.is_valid())
        return -L4_ENOENT;
    // 受信側だけが自分のThreadにgateを束縛できる。削除権限はLauncherに残す。
    gate = Snd_fpage(channel->second.get(), L4_CAP_FPAGE_RWS | L4_FPAGE_C_OBJ_RIGHT1);
    info = sender.identity;
    return 0;
}

int add_task(lua_State *l)
{
    auto endpoint = Lua::check_cap(l, 1)->cap<L4::Rcv_endpoint>();
    auto uid = luaL_checkinteger(l, 2);
    auto pid = luaL_checkinteger(l, 3);
    if (uid < 0 || uid > UINT32_MAX || pid <= 0 || pid >= Capcomp::Id_limit || !next_owner)
        return luaL_error(l, "Invalid launcher identity");
    size_t size;
    auto context = luaL_checklstring(l, 4, &size);
    if (!size || size >= sizeof(Capcomp::Identity::context) || memchr(context, 0, size))
        return luaL_error(l, "Invalid security context");
    if (!reserve_fixed_id(pid)) return luaL_error(l, "Conflicting launcher PID");
    auto entry = std::make_unique<Principal>();
    entry->owner = next_owner++;
    entry->manages_groups = lua_isboolean(l, 5) && lua_toboolean(l, 5);
    entry->identity.uid = uid;
    entry->identity.pid = pid;
    memcpy(entry->identity.context, context, size);
    unsigned owner = entry->owner;
    if (!Ned::foreign_server->registry()->register_obj(entry.get(), endpoint.get()).is_valid())
        return luaL_error(l, "Cannot register launcher endpoint");
    {
        std::lock_guard<std::mutex> guard(registry_lock);
        if (lua_toboolean(l, 6)) hw_manager = owner;
        principals.emplace(owner, std::move(entry));
    }
    lua_pushinteger(l, owner);
    return 1;
}

void remove_principal(unsigned owner)
{
    // unregisterはIPCスレッドの停止を待つので、表のロック外で行う。
    auto it = principals.find(owner);
    if (it == principals.end())
        return;
    for (auto server = it->second->spawner.get(); server; server = server->delegate.get()) {
        if (server->issuer.gate.get().is_valid())
            Ned::server.registry()->unregister_obj(&server->issuer);
        Ned::server.registry()->unregister_obj(server);
    }
    if (it->second->commit)
        Ned::foreign_server->registry()->unregister_obj(it->second->commit.get());
    Ned::foreign_server->registry()->unregister_obj(it->second.get());
    std::lock_guard<std::mutex> guard(registry_lock);
    // どちらが終了してもgate自体を削除する。PIDを再利用してもownerは再利用しない。
    principals.erase(it);
    prune_hooks();
    for (auto &entry : principals) {
        entry.second->outgoing.erase(owner);
        entry.second->hw_outgoing.erase(owner);
    }
    if (owner == hw_manager) hw_manager = 0;
}

int remove_task(lua_State *l)
{
    unsigned owner = luaL_checkinteger(l, 1);
    for (auto it = principals.begin(); it != principals.end();) {
        auto &entry = *it++->second;
        if (entry.parent == owner)
            remove_principal(entry.owner);
    }
    remove_principal(owner);
    return 0;
}

}
