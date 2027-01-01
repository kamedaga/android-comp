#include "registry.h"
#include "../capcomp/include/page_pool.h"
#include "../include/app_storage.h"

namespace Android_launcher {
// Lua 側で m() により絞った権限を保存する。生成時に親の名前空間を再検索しない。
static void read_grants(lua_State *l, int index, Grants &grants)
{
    if (lua_isnoneornil(l, index)) return;
    luaL_checktype(l, index, LUA_TTABLE);
    lua_pushnil(l);
    while (lua_next(l, index)) {
        luaL_checktype(l, -2, LUA_TSTRING);
        size_t length;
        auto name = lua_tolstring(l, -2, &length);
        auto cap = Lua::check_cap(l, -1);
        if (!length || length >= sizeof(Spawn_reply::Entry::name) || memchr(name, 0, length)
            || !cap->rights() || (cap->rights() & ~L4_CAP_FPAGE_RWS))
            luaL_error(l, "Invalid child capability");
        grants.push_back({name, cap->cap<void>(), cap->rights()});
        lua_pop(l, 1);
    }
}

// 子の窓口をforeign_serverへ登録するため、生成要求はLauncherの主Threadで受ける。
int enable_spawn(lua_State *l)
{
    unsigned owner = luaL_checkinteger(l, 1);
    auto parent = principals.find(owner);
    auto delegate_uid = luaL_optinteger(l, 7, 0);
    if (parent == principals.end() || delegate_uid < 0 || delegate_uid >= UINT32_MAX)
        return luaL_error(l, "Invalid spawn owner");
    auto &root = parent->second->spawner;
    if (delegate_uid ? (!root || root->delegate || lua_isnoneornil(l, 5)) : bool(root))
        return luaL_error(l, "Invalid spawn owner");
    auto server = std::make_unique<Spawn_server>();
    server->owner = owner;
    server->endpoint = Lua::check_cap(l, 2)->cap<L4::Rcv_endpoint>();
    server->factory = Lua::check_cap(l, 3)->cap<L4::Factory>();
    auto uid = luaL_checkinteger(l, 4);
    if (uid < 0 || uid >= UINT32_MAX || (!uid && lua_isnoneornil(l, 5)))
        return luaL_error(l, "Invalid child UID");
    server->app_id = uid;
    read_grants(l, 6, server->inherited);
    if (!Ned::server.registry()->register_obj(server.get(), server->endpoint.get()).is_valid())
        return luaL_error(l, "Cannot register spawn endpoint");
    if (!lua_isnoneornil(l, 5)) {
        server->issuer.gate = Lua::check_cap(l, 5)->cap<L4::Rcv_endpoint>();
        if (!Ned::server.registry()->register_obj(&server->issuer, server->issuer.gate.get()).is_valid()) {
            Ned::server.registry()->unregister_obj(server.get());
            return luaL_error(l, "Cannot register app issuer");
        }
    }
    if (delegate_uid) {
        server->issuer.isolated_only = true;
        server->owner = 0;
        root->delegate_uid = delegate_uid;
        root->delegate = std::move(server);
    } else {
        std::lock_guard<std::mutex> guard(registry_lock);
        root = std::move(server);
    }
    return 0;
}

// 共有するのは読取り専用の公開先。allocatorと一時領域は生成のたびに分ける。
int add_app(lua_State *l)
{
    auto parent = principals.find(luaL_checkinteger(l, 1));
    if (parent == principals.end() || !parent->second->spawner
        || !parent->second->spawner->issuer.gate.get().is_valid())
        return luaL_error(l, "App profile requires a Zygote");
    auto &server = *parent->second->spawner;
    auto uid = luaL_checkinteger(l, 2);
    size_t size;
    auto label = luaL_checklstring(l, 3, &size);
    auto quota = luaL_checkinteger(l, 4);
    if (uid < 0 || uid >= UINT32_MAX || quota <= 0 || !size
        || size >= sizeof(Capcomp::Identity::context) || memchr(label, 0, size))
        return luaL_error(l, "Invalid app profile");
    App app{unsigned(uid), quota, label, Lua::check_cap(l, 5)->cap<void>(), {}, {}};
    read_grants(l, 7, app.grants);
    if (!lua_isnoneornil(l, 6))
        app.properties = Lua::check_cap(l, 6)->cap<void>();
    auto target = lua_toboolean(l, 8) ? server.delegate.get() : &server;
    if (!target) return luaL_error(l, "Missing child Zygote");
    target->apps.push_back(std::move(app));
    return 0;
}

l4_ret_t Issuer::op_prepare(Capcomp::App_issuer::Rights, unsigned user, unsigned group,
                            Capcomp::App_domain requested, Capcomp::App_name const &name, unsigned &result)
{
    if (!user || user == UINT32_MAX || group == UINT32_MAX || !next) return -L4_EINVAL;
    if (isolated_only && (user < 99000 || user > 99999 || group != user)) return -L4_EPERM;
    if (ticket) return -L4_EBUSY;
    result = ticket = next++;
    app = name;
    domain = requested;
    uid = user;
    gid = group;
    child = 0;
    printf("[launcher] reserved request=%u uid=%u gid=%u\n", ticket, uid, gid);
    return 0;
}

l4_ret_t Issuer::op_finish(Capcomp::App_issuer::Rights, unsigned request, unsigned pid)
{
    if (!request || request != ticket) return -L4_EPERM;
    ticket = 0;
    // 接続切断・fork失敗・異なるPIDの応答では資格情報を有効化しない。
    if (!pid) return 0;
    std::lock_guard<std::mutex> guard(registry_lock);
    auto it = principals.find(child);
    if (it == principals.end() || it->second->identity.pid != pid) return -L4_EPERM;
    auto &p = *it->second;
    if (p.phase != Principal::Pending) return -L4_EPERM;
    p.phase = Principal::Need_gid;
    if (l4_ipc_error(p.start->up(), l4_utcb())) {
        p.phase = Principal::Pending;
        return -L4_EIO;
    }
    printf("[launcher] approved owner=%u pid=%u uid=%u gid=%u\n", child, pid, uid, gid);
    return 0;
}

// 初回のsystem_serverだけはソケット開通前に生成する。同じUIDを指定したアプリには渡さない。
App const *Spawn_server::profile() const
{
    if (issuer.ticket && issuer.child) return nullptr;
    // system_serverの予約した通常アプリだけを分類する。isolated UIDは対象外。
    // Binderの送信元と/proc/self/attr/currentは同じプロファイルから取る。
    auto context = issuer.isolated_only ? "u:r:isolated_app:s0" : "u:r:untrusted_app:s0";
    unsigned aid = issuer.uid % 100000;
    if (aid >= 10000 && aid <= 19999) {
        if (issuer.domain == Capcomp::App_domain::Platform) context = "u:r:platform_app:s0";
        if (issuer.domain == Capcomp::App_domain::Privileged) context = "u:r:priv_app:s0";
    }
    App const *fallback = nullptr;
    for (auto const &app : apps) {
        if (app.properties.get().is_valid()) {
            if (!booted && !issuer.ticket) return &app;
        } else if (issuer.ticket) {
            if (app.uid == issuer.uid) return &app;
            if (!app.uid && app.context == context) fallback = &app;
        }
    }
    return fallback;
}

long Principal::install(Spawn_reply &reply, char const *name, L4::Cap<void> source, L4_cap_fpage_rights rights)
{
    if (reply.count == std::size(reply.caps) || strlen(name) >= sizeof(reply.caps[0].name))
        return -L4_ENOMEM;
    for (unsigned i = 0; i < reply.count; ++i)
        if (!strcmp(reply.caps[i].name, name)) return -L4_EINVAL;
    auto &cap = reply.caps[reply.count];
    auto slot = Spawn_reply::slot_for(name, reply.count);
    long error = l4_error(task->map(L4Re::Env::env()->task(), source.fpage(rights),
                                    L4::Cap<void>(slot).snd_base()));
    if (error < 0) return error;
    strcpy(cap.name, name);
    ++reply.count;
    return 0;
}

long Principal::install_app(Spawn_reply &reply, App const &app, Spawn_server &server)
{
    memory = L4Re::Util::make_unique_cap<L4::Factory>();
    tmp = L4Re::Util::make_unique_cap<L4Re::Dataspace>();
    auto env = L4Re::Env::env();
    if (!memory.is_valid() || !tmp.is_valid()
        || l4_error(env->user_factory()->create(memory.get()) << app.quota << "allow=") < 0
        || l4_error(memory->create(tmp.get()) << l4_mword_t(4096)) < 0)
        return -L4_ENOMEM;
    auto issuer = env->get_cap<void>("pool_issuer");
    if (issuer.is_valid()) {
        auto account = L4Re::Util::make_unique_cap<void>();
        if (!account.is_valid() || Capcomp::Pool::send_cap(issuer.cap(), Capcomp::Pool::Account,
                memory.get().cap(), account.get().cap()) < 0 ||
            install(reply, "linux_pool", account.get(), L4_CAP_FPAGE_RS) < 0)
            return -L4_ENOMEM;
    }
    if (install(reply, "linux_memory", memory.get(), L4_CAP_FPAGE_RS) < 0
        || install(reply, "linux_files", app.files.get(), L4_CAP_FPAGE_R) < 0
        || install(reply, "linux_tmp", tmp.get(), L4_CAP_FPAGE_RW) < 0)
        return -L4_ENOMEM;
    if (!app.properties.get().is_valid()) {
        start = L4Re::Util::make_unique_del_cap<L4::Semaphore>();
        if (!start.is_valid() || l4_error(server.factory->create(start.get())) < 0
            || install(reply, "linux_start", start.get(), L4_CAP_FPAGE_RS) < 0)
            return -L4_ENOMEM;
    } else if (install(reply, "prop_update", app.properties.get(), L4_CAP_FPAGE_RW) < 0
               || install(reply, "app_issuer", server.issuer.gate.get(), L4_CAP_FPAGE_R) < 0)
        return -L4_ENOMEM;
    return 0;
}

// The child receives only its channel. It cannot create a session or choose
// other packages by changing a pathname or the uid in an open request.
static long install_storage(Principal &entry, Spawn_reply &reply)
{
    auto factory = L4Re::Env::env()->get_cap<Storage::Factory>("f2fs");
    if (!factory.is_valid()) return 0;
    auto &name = entry.app_name.text;
    if (!name[0] || name[0] == '.' || name[sizeof(name) - 1] || std::strchr(name, '/'))
        return -L4_EINVAL;
    auto scope = Capcomp::app_scope(entry.identity.uid, entry.gid, entry.identity.pid, name);
    auto worker = L4Re::Util::make_unique_cap<Storage::Factory>();
    auto channel = L4Re::Util::make_unique_cap<Storage::Channel>();
    if (!worker.is_valid() || !channel.is_valid()) return -L4_ENOMEM;
    Snd_fpage item;
    long error = factory->worker(scope.pid, L4::Ipc::Small_buf(worker.get().cap()), item);
    if (error < 0 || !item.cap_received()) return error < 0 ? error : -L4_EIO;
    error = worker->restrict_to(scope, L4::Ipc::Small_buf(channel.get().cap()), item);
    if (error < 0 || !item.cap_received()) return error < 0 ? error : -L4_EIO;
    return entry.install(reply, "app_storage", channel.get(), L4_CAP_FPAGE_RS);
}

l4_ret_t Spawn_server::op_spawn(Spawner::Rights, unsigned pid, Spawn_reply &reply, Snd_fpage &result)
{
    if (!pid || pid > INT32_MAX || !next_owner)
        return -L4_EINVAL;
    {
        std::lock_guard<std::mutex> guard(registry_lock);
        auto parent = principals.find(owner);
        if (parent == principals.end()) return -L4_EPERM;
        auto &ids = parent->second->ids;
        auto reservation = ids.find(pid);
        if (reservation == ids.end() || reservation->second != Capcomp::Id_kind::Task)
            return -L4_EPERM;
    }
    bool delegating = delegate && issuer.ticket && issuer.uid == delegate_uid;
    if (delegating && delegate->owner) return -L4_EBUSY;
    auto app = this->profile();
    if (issuer.gate.get().is_valid() && !app) return -L4_EPERM;
    bool requested = issuer.ticket != 0;
    auto entry = std::make_unique<Principal>();
    entry->owner = next_owner++;
    entry->parent = owner;
    entry->phase = requested ? Principal::Pending : Principal::Need_gid;
    entry->identity = {requested ? issuer.uid : app ? app->uid : app_id, pid, "u:r:untrusted_app:s0"};
    entry->gid = requested ? issuer.gid : entry->identity.uid;
    entry->task = L4Re::Util::make_unique_del_cap<L4::Task>();
    auto area = l4_fpage(Capcomp::Child_utcb, L4_PAGESHIFT, 0);
    if (!entry->task.is_valid() || l4_error(factory->create_task(entry->task.get(), &area)) < 0)
        return -L4_ENOMEM;
    reply = {};
    if (app) {
        reply.inherit_suspend = app->properties.get().is_valid();
        // 同じ UID のアプリには付与しない。初回の system_server 用プロファイルだけ。
        reply.signal_manager = !requested && !booted && app->properties.get().is_valid();
        if (requested) entry->app_name = issuer.app;
        std::strcpy(entry->identity.context, app->context.c_str());
        long error = entry->install_app(reply, *app, *this);
        if (error < 0) return error;
        if (requested && !delegating && !issuer.isolated_only && issuer.uid < 99000 &&
            issuer.app.text[0]) {
            error = install_storage(*entry, reply);
            if (error < 0) return error;
        }
    }
    for (auto const &grant : app ? app->grants : inherited) {
        auto error = entry->install(reply, grant.name.c_str(), grant.source.get(), grant.rights);
        if (error < 0) return error;
    }
    auto registry = Ned::foreign_server->registry();
    auto gate = registry->register_obj(entry.get());
    if (!gate.is_valid())
        return -L4_ENOMEM;
    // 親の発行窓口をコピーせず、新しい窓口を子の初期slotへ直接置く。
    if (entry->install(reply, "launcher", gate, L4_CAP_FPAGE_RS) < 0) {
        registry->unregister_obj(entry.get());
        return -L4_ENOMEM;
    }
    result = Snd_fpage(entry->task.get(), L4_CAP_FPAGE_RWS);
    unsigned child = reply.owner = entry->owner;
    reply.uid = entry->identity.uid;
    if (requested) issuer.child = child;
    if (delegating) delegate->owner = child;
    // 子 Zygote では system_server が fork 後の cgroup 配置を担当する。
    if (delegate && reply.inherit_suspend) delegate->issuer_owner = child;
    entry->group_manager = issuer_owner;
    // 初回forkの一つだけ。通常のアプリは従来どおりreap時に資源枠を戻す。
    if (reply.inherit_suspend)
        system_memory = std::move(entry->memory);
    booted = true;
    std::lock_guard<std::mutex> guard(registry_lock);
    // 子の登録まで予約を保持し、途中失敗は生成元の retire_id で戻す。
    principals.at(owner)->ids.erase(pid);
    entry->group = principals.at(owner)->group;
    principals.emplace(child, std::move(entry));
    printf("[launcher] spawn parent=%u owner=%u pid=%u\n", owner, child, pid);
    return 0;
}

l4_ret_t Spawn_server::op_reap(Spawner::Rights, unsigned child)
{
    auto it = principals.find(child);
    if (it == principals.end() || it->second->parent != owner)
        return -L4_EPERM;
    // 応答を受け取れず子が先に終了しても、以降の予約を塞がない。
    if (issuer.child == child) issuer.ticket = 0;
    if (delegate && delegate->owner == child) {
        delegate->owner = 0;
        delegate->issuer.ticket = 0;
    }
    remove_principal(child);
    printf("[launcher] reap owner=%u\n", child);
    return 0;
}

}
