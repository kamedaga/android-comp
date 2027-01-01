#pragma once
#include "../include/credentials.h"
#include <l4/re/env>
#include <l4/re/dataspace>
#include <l4/re/util/unique_cap>
#include <l4/sys/factory>
#include <l4/sys/ipc_gate>
#include <cstring>
#include <map>
#include <set>
#include <cerrno>
#include <vector>
#include <string>
#include <memory>
#include <mutex>
#include <l4/sys/task>
#include <l4/sys/semaphore>
#include "server.h"
#include "foreign_server.h"
#include "lua_cap.h"

namespace Android_launcher {
using Capcomp::Launcher;
using Capcomp::Spawner;

extern std::mutex registry_lock;
using Capcomp::Spawn_reply;

struct Grant {
    std::string name;
    L4Re::Util::Ref_cap<void>::Cap source;
    L4_cap_fpage_rights rights;
};
using Grants = std::vector<Grant>;

struct App {
    unsigned uid;
    l4_mword_t quota;
    std::string context;
    L4Re::Util::Ref_cap<void>::Cap files, properties;
    Grants grants;
};

// 通常のZygoteは一つの起動要求に一つのPIDを返す。応答待ちの間は次の予約を受けない。
struct Issuer : L4::Epiface_t<Issuer, Capcomp::App_issuer> {
    L4Re::Util::Ref_cap<L4::Rcv_endpoint>::Cap gate;
    unsigned next = 1, ticket = 0, child = 0, uid = 0, gid = 0;
    bool isolated_only = false;
    Capcomp::App_name app{};
    Capcomp::App_domain domain = Capcomp::App_domain::Default;
    l4_ret_t op_prepare(Capcomp::App_issuer::Rights, unsigned uid, unsigned gid, Capcomp::App_domain domain,
                        Capcomp::App_name const &name, unsigned &ticket);
    l4_ret_t op_finish(Capcomp::App_issuer::Rights, unsigned ticket, unsigned pid);
};

struct Spawn_server : L4::Epiface_t<Spawn_server, Spawner> {
    unsigned owner, app_id;
    L4Re::Util::Ref_cap<L4::Rcv_endpoint>::Cap endpoint;
    Grants inherited;
    std::vector<App> apps;
    Issuer issuer;
    unsigned delegate_uid = 0, issuer_owner = 0;
    std::unique_ptr<Spawn_server> delegate;
    bool booted = false;
    // Moeはallocator消滅時に、別Taskが参照中のDataspaceも破棄する。
    // system_serverの接続をZygoteが閉じるまで、発行元を親側でも保持する。
    L4Re::Util::Unique_cap<L4::Factory> system_memory;
    L4Re::Util::Ref_cap<L4::Factory>::Cap factory;
    App const *profile() const;
    l4_ret_t op_spawn(Spawner::Rights, unsigned pid, Spawn_reply &reply, L4::Ipc::Snd_fpage &task);
    l4_ret_t op_reap(Spawner::Rights, unsigned child);
};
using L4::Ipc::Snd_fpage;

// 起動側が子の終了を待っている間も、ローダーのIPCスレッドで発行要求を受ける。
struct Commit_server : L4::Epiface_t<Commit_server, L4::Factory, Ned::Foreign_server_object> {
    L4Re::Util::Ref_cap<L4::Factory>::Cap budget;
    L4Re::Util::Unique_cap<L4::Factory> reply_slot;
    l4_ret_t op_create(L4::Factory::Rights, L4::Ipc::Cap<void> &reply, long type,
                       L4::Ipc::Varg_list<> &&args);
};

struct Principal : L4::Epiface_t<Principal, Launcher, Ned::Foreign_server_object> {
    unsigned owner;
    Capcomp::Identity identity{};
    // Task 用の予約は spawn で消費する。同じ Task 内の ID は終了まで保持する。
    std::map<unsigned, Capcomp::Id_kind> ids;
    l4_ret_t op_allocate_id(Launcher::Rights, Capcomp::Id_kind kind, unsigned &id);
    l4_ret_t op_retire_id(Launcher::Rights, unsigned id);
    std::string group = "/";
    unsigned next_group_ref = 1;
    std::map<unsigned, std::string> socket_groups;
    bool manages_groups = false;
    unsigned group_manager = 0;
    l4_ret_t op_hook(Launcher::Rights, unsigned command, Capcomp::Group_path const &path,
                     unsigned type, unsigned id, unsigned &result);
    l4_ret_t op_group(Launcher::Rights, unsigned op, Capcomp::Group_path const &path,
                      unsigned arg, Capcomp::Group_path &reply, unsigned &flags);
    std::map<unsigned, L4Re::Util::Unique_del_cap<L4::Ipc_gate>> outgoing, hw_outgoing;

    enum Phase { Pending, Need_gid, Need_uid, Ready } phase = Ready;
    unsigned parent = 0, gid = 0;
    Capcomp::App_name app_name{};
    L4Re::Util::Unique_del_cap<L4::Semaphore> start;
    L4Re::Util::Unique_cap<L4::Factory> memory;
    L4Re::Util::Unique_cap<L4Re::Dataspace> tmp;
    std::unique_ptr<Spawn_server> spawner;
    std::unique_ptr<Commit_server> commit;
    L4Re::Util::Unique_del_cap<L4::Task> task;

    long install(Spawn_reply &, char const *name, L4::Cap<void>, L4_cap_fpage_rights rights);
    long install_app(Spawn_reply &, App const &app, Spawn_server &server);
    l4_ret_t op_specialize(Launcher::Rights, unsigned group, unsigned id, Capcomp::App_name &name);
    // 子を生成しないサービスもBinderと同じ身元でLinux ABIを初期化する。
    l4_ret_t op_self(Launcher::Rights, unsigned &pid, unsigned &uid);
    l4_ret_t op_identify(Launcher::Rights, unsigned &id);
    l4_ret_t op_outgoing(Launcher::Rights, unsigned target, unsigned hardware, Snd_fpage &gate);
    l4_ret_t op_incoming(Launcher::Rights, unsigned source, unsigned hardware, Capcomp::Identity &info, Snd_fpage &gate);
};

extern std::map<unsigned, std::unique_ptr<Principal>> principals;
extern unsigned next_owner;
void remove_principal(unsigned owner);
void prune_hooks();
int add_task(lua_State *);
int enable_commit(lua_State *);
int remove_task(lua_State *);
int enable_spawn(lua_State *);
int add_app(lua_State *);
}
