#include "../../include/credentials.h"
#include "../../include/app_storage.h"
#include <l4/re/util/object_registry>
#include <l4/re/env>
#include <l4/re/util/unique_cap>
#include <l4/sys/semaphore>
#include <l4/sys/typeinfo_svr>
#include <cstdio>
#include <cerrno>
#include <cstring>

using namespace Capcomp;
using L4::Ipc::Snd_fpage;

// 試験では子を一つずつ生成する。PID と資格情報を参照する owner は別に採番する。
struct App {
    unsigned pid = 0, owner = 0;
    bool group_set = false, ready = false;
    L4Re::Util::Unique_del_cap<L4::Ipc_gate> channel;
} app;

// 親の起動と子の資格情報確定には別々のgateを使う。
struct Principal : L4::Epiface_t<Principal, Launcher> {
    // 非連続な番号と最初の発行失敗で標準採番へのフォールバックを検出する。
    unsigned process_requests = 0;
    unsigned local_process = 0, pending_task = 0, worker = 0;
    l4_ret_t op_allocate_id(Launcher::Rights, Id_kind kind, unsigned &id)
    {
        static unsigned next = 1000;
        if (kind == Id_kind::Process) {
            switch (++process_requests) {
            case 1: return -EAGAIN;
            case 2: id = 0; return 0;
            case 3: id = Id_limit; return 0;
            }
            if (local_process) return -EBUSY;
            local_process = next;
        } else if (kind == Id_kind::Task) {
            // 最初の fork は spawn 後に失敗する。親の取り消しを受けてから次を許可する。
            if (child || pending_task) return -EBUSY;
            pending_task = next;
        } else if (kind == Id_kind::Thread) {
            // F2FS の FD 受け渡し試験では親も同時に読み取りスレッドを作る。
            if (worker) return -EBUSY;
            worker = next;
        } else return -EINVAL;
        id = next;
        next += 7;
        return 0;
    }
    l4_ret_t op_retire_id(Launcher::Rights, unsigned id)
    {
        if (id == local_process) local_process = 0;
        if (id == pending_task) pending_task = 0;
        if (id == worker) worker = 0;
        return 0;
    }
    l4_ret_t op_self(Launcher::Rights, unsigned &pid, unsigned &uid)
    {
        if (child && !app.ready) return -L4_EPERM;
        pid = child ? app.pid : 1;
        uid = child ? 10001 : 0;
        return 0;
    }
    l4_ret_t op_group(Launcher::Rights, unsigned, Group_path const &, unsigned, Group_path &, unsigned &)
    { return -L4_EPERM; }
    l4_ret_t op_hook(Launcher::Rights, unsigned, Group_path const &, unsigned, unsigned, unsigned &)
    { return -L4_EPERM; }
    bool child = false;
    l4_ret_t op_specialize(Launcher::Rights, unsigned group, unsigned id, App_name &name)
    {
        if (!child || !app.pid || app.ready || group == app.group_set || id != (group ? 10002U : 10001U)) return -L4_EPERM;
        app.group_set = group;
        app.ready = !group;
        if (!group) std::strcpy(name.text, "test.client");
        return 0;
    }
    l4_ret_t op_identify(Launcher::Rights, unsigned &owner)
    {
        if (child && !app.ready) return -L4_EPERM;
        owner = child ? app.owner : 1;
        return 0;
    }
    l4_ret_t op_outgoing(Launcher::Rights, unsigned target, unsigned hardware, Snd_fpage &gate)
    {
        if (!child || !app.ready || target != 1 || hardware) return -L4_EPERM;
        if (!app.channel.is_valid()) {
            app.channel = L4Re::Util::make_unique_del_cap<L4::Ipc_gate>();
            if (!app.channel.is_valid() || l4_error(L4Re::Env::env()->factory()->create(app.channel.get())) < 0)
                return -L4_ENOMEM;
        }
        gate = Snd_fpage(app.channel.get(), L4_CAP_FPAGE_R);
        return 0;
    }
    l4_ret_t op_incoming(Launcher::Rights, unsigned source, unsigned hardware, Identity &info, Snd_fpage &gate)
    {
        if (child || !app.ready || source != app.owner || hardware || !app.channel.is_valid())
            return -L4_EPERM;
        info = {10001, app.pid, "u:r:platform_app:s0"};
        gate = Snd_fpage(app.channel.get(), L4_CAP_FPAGE_RWS | L4_FPAGE_C_OBJ_RIGHT1);
        return 0;
    }
};

struct Issuer : L4::Epiface_t<Issuer, App_issuer> {
    bool pending = false;
    l4_ret_t op_prepare(App_issuer::Rights, unsigned uid, unsigned gid, App_domain domain,
                        App_name const &app, unsigned &ticket)
    {
        if (pending || uid != 10001 || gid != 10002 || domain != App_domain::Platform
            || std::strcmp(app.text, "test.client")) return -L4_EINVAL;
        pending = true;
        ticket = 37;
        return 0;
    }
    l4_ret_t op_finish(App_issuer::Rights, unsigned ticket, unsigned pid)
    {
        if (!pending || ticket != 37 || pid != 1234) return -L4_EINVAL;
        pending = false;
        std::puts("PASS: Zygote request and reply.");
        return 0;
    }
};

struct Spawn_server : L4::Epiface_t<Spawn_server, Spawner> {
    L4Re::Util::Unique_del_cap<L4::Task> task;
    l4_ret_t op_spawn(Spawner::Rights, unsigned pid, Spawn_reply &reply, Snd_fpage &result)
    {
        if (task.is_valid()) return -L4_EBUSY;
        auto env = L4Re::Env::env();
        task = L4Re::Util::make_unique_del_cap<L4::Task>();
        auto area = l4_fpage(Child_utcb, L4_PAGESHIFT, 0);
        if (!task.is_valid() || l4_error(env->factory()->create_task(task.get(), &area)) < 0) return -L4_ENOMEM;
        reply = {};
        auto install = [&](char const *source, char const *name, L4_cap_fpage_rights access) {
            auto &cap = reply.caps[reply.count];
            auto slot = Spawn_reply::slot_for(name, reply.count);
            std::strcpy(cap.name, name);
            ++reply.count;
            return l4_error(task->map(env->task(), env->get_cap<void>(source).fpage(access),
                                      L4::Cap<void>(slot).snd_base()));
        };
        if (install("app_launcher", "launcher", L4_CAP_FPAGE_RS) < 0
            || install("app_memory", "linux_memory", L4_CAP_FPAGE_RS) < 0
            || install("app_files", "linux_files", L4_CAP_FPAGE_R) < 0
            || install("app_tmp", "linux_tmp", L4_CAP_FPAGE_RW) < 0
            || install("app_start", "linux_start", L4_CAP_FPAGE_RS) < 0
            || install("android_log", "android_log", L4_CAP_FPAGE_R) < 0
            || install("linux_binder", "linux_binder", L4_CAP_FPAGE_RS) < 0)
            return -L4_EIO;
        auto factory = env->get_cap<Storage::Factory>("f2fs");
        if (factory.is_valid()) {
            auto scope = app_scope(10001, 10002, pid, "test.client");
            auto channel = L4Re::Util::make_unique_cap<Storage::Channel>();
            Snd_fpage item;
            if (!channel.is_valid() ||
                factory->restrict_to(scope, L4::Ipc::Small_buf(channel.get().cap()), item) < 0 ||
                !item.cap_received()) return -L4_EIO;
            auto &cap = reply.caps[reply.count];
            std::strcpy(cap.name, "app_storage");
            auto slot = Spawn_reply::slot_for(cap.name, reply.count++);
            if (l4_error(task->map(env->task(), channel.get().fpage(L4_CAP_FPAGE_RS),
                                  L4::Cap<void>(slot).snd_base())) < 0) return -L4_EIO;
        }
        static unsigned next_owner = 88;
        app.pid = pid;
        reply.owner = app.owner = next_owner++;
        reply.uid = 10001;
        result = Snd_fpage(task.get(), L4_CAP_FPAGE_RWS);
        env->get_cap<L4::Semaphore>("app_start")->up();
        return 0;
    }
    l4_ret_t op_reap(Spawner::Rights, unsigned owner)
    {
        if (owner != app.owner || !task.is_valid()) return -L4_EINVAL;
        task.reset();
        std::puts(app.ready ? "PASS: Launcher reaped app." : "PASS: Launcher reaped failed fork.");
        app = App{};
        return 0;
    }
};

int main()
{
    static L4Re::Util::Registry_server<> server;
    static Principal principal;
    static Issuer issuer;
    static Spawn_server spawner;
    static Principal app_principal;
    app_principal.child = true;
    if (!server.registry()->register_obj(&principal, "launcher").is_valid()
        || !server.registry()->register_obj(&spawner, "zygote_spawn").is_valid()
        || !server.registry()->register_obj(&app_principal, "app_launcher").is_valid()
        || !server.registry()->register_obj(&issuer, "app_issuer").is_valid()) return 1;
    server.loop();
}
