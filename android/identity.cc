#include "launch.h"
#include "guest.h"
#include "../include/credentials.h"
#include <l4/re/env>

namespace Capcomp {
namespace {
// Launcher は1つの子 Task に1件だけ発行する。同じ Task の別プロセスには適用しない。
struct Pending_launch {
    uint32_t pid;
    unsigned uid;
    bool gid_set;
};
std::optional<Pending_launch> pending;

long allocate_id(Id_kind kind)
{
    unsigned id;
    auto issuer = L4Re::Env::env()->get_cap<Launcher>("launcher");
    long result = issuer->allocate_id(kind, id);
    if (result < 0) return result;
    return id;
}

void retire_id(uint32_t id)
{
    auto issuer = L4Re::Env::env()->get_cap<Launcher>("launcher");
    if (long error = issuer->retire_id(id))
        fail("Cannot retire launcher ID", error);
}

constexpr Id_provider launcher_ids{allocate_id, retire_id};
}

std::optional<unsigned> assigned_uid(Process_state const &process)
{
    if (pending && pending->pid == process.pid) return pending->uid;
    return std::nullopt;
}

void configure_identity(Thread_state &thread, bool child)
{
    auto issuer = L4Re::Env::env()->get_cap<Launcher>("launcher");
    if (!issuer.is_valid()) return;
    // Spawner が親子それぞれに専用の launcher gate を渡す系統だけで使用する。
    if (child || L4Re::Env::env()->get_cap<Spawner>("zygote_spawn").is_valid())
        android_setup().ids = &launcher_ids;
    auto &process = *thread.process;
    if (child) {
        unsigned uid = android_setup().settings >> Uid_shift;
        pending = Pending_launch{process.pid, uid, false};
        return;
    }
    unsigned uid;
    if (issuer->self(process.pid, uid) < 0) fail("Cannot obtain launch identity");
    thread.tid = process.pid;
    process.external_parent_pid = process.pid == 1 ? 0 : 1;
    process.identity.uid = process.identity.gid = {uid, uid, uid};
}

long android_set_ids(Thread_state &thread, Registers &r)
{
    auto &process = *thread.process;
    if (!assigned_uid(process)) return identity_call(thread, r);

    // 予約済みの子は setresgid → setresuid の順に3つのIDを一度に確定する。
    bool group = !pending->gid_set;
    unsigned id = r.rdi;
    if (r.rax != (group ? 119U : 117U) || id == UINT32_MAX
        || id != unsigned(r.rsi) || id != unsigned(r.rdx) || (!group && id != pending->uid)) return -EPERM;

    Id_change change;
    if (process.identity.uid.effective == 1053) {
        // WebView 子の UID/GID は Launcher が予約した isolated UID に限る。
        if (id != pending->uid || id < 99000 || id > 99999) return -EPERM;
        change = {group, {id, id, id}};
    } else {
        if (process.identity.uid.effective) return -EPERM;
        long error = prepare_id_change(process.identity, r, change);
        if (error < 0) return error;
    }
    App_name app{};
    auto issuer = L4Re::Env::env()->get_cap<Launcher>("launcher");
    if (!issuer.is_valid() || issuer->specialize(group, id, app) < 0) return -EPERM;

    // 発行元の状態が進んだ後に、失敗し得るID検査を残さない。
    commit_id_change(thread, change);
    if (group)
        pending->gid_set = true;
    else {
        pending.reset();
        if (app.text[0] && !app.text[sizeof(app.text) - 1])
            init_app_dirs(*thread.filesystem, app.text, id, process.identity.gid.effective);
        // SIM Toolkit と TelephonyProvider は radio UID の同一プロセスで動作する。
        if (id == 1001)
            init_app_dirs(*thread.filesystem, "com.android.providers.telephony", id, process.identity.gid.effective);
    }
    return 0;
}
}
