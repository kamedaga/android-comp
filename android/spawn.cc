#include "launch.h"
#include "task.h"
#include "../include/credentials.h"
#include <l4/re/env>
#include <cstring>

namespace Capcomp {
namespace {
long configure_child(Task_setup &setup, Spawn_reply const &reply)
{
    static_assert(sizeof(Spawn_reply::Entry::name) <= sizeof(l4re_env_cap_entry_t::name));
    if (!reply.count || reply.count > std::size(reply.caps)) return -EIO;
    for (unsigned i = 0; i < reply.count; ++i) {
        auto const &cap = reply.caps[i];
        if (!cap.name[0] || cap.name[sizeof(cap.name) - 1]) return -EIO;
        auto slot = Spawn_reply::slot_for(cap.name, i);
        for (auto const &other : setup.installed)
            if (other.cap == slot || !std::strcmp(other.name, cap.name)) return -EIO;
        setup.installed.emplace_back(cap.name, slot);
    }
    auto &settings = setup.settings[android_setup().index];
    settings = (settings & Log_mode_mask) | (uint64_t(reply.uid) << Uid_shift);
    setup.ready_timeout_seconds = 30;
    setup.inherit_named = false;
    setup.inherit_suspend = reply.inherit_suspend;
    setup.signal_grant = reply.signal_manager ? Signal_grant::Manager : Signal_grant::Application;
    setup.signal_uid = reply.uid;
    return 0;
}

struct Spawn final : Task_provider {
    L4::Cap<Spawner> spawner;
    unsigned owner = 0;

    explicit Spawn(L4::Cap<Spawner> gate) : spawner(gate) {}
    ~Spawn() override { if (owner) spawner->reap(owner); }

    long create(uint32_t pid, L4::Cap<L4::Task> slot, Task_setup &setup) override
    {
        L4::Ipc::Snd_fpage item;
        Spawn_reply reply{};
        long result = spawner->spawn(pid, reply, L4::Ipc::Small_buf(slot.cap()), item);
        if (result < 0) return result;
        // 受領後の検査や起動が失敗しても発行元で回収する。
        owner = reply.owner;
        if (!item.cap_received() || !owner) return -EIO;
        return configure_child(setup, reply);
    }
};
}

long android_clone(Thread_state &thread, Registers &r)
{
    auto spawner = L4Re::Env::env()->get_cap<Spawner>("zygote_spawn");
    if (!spawner.is_valid()) return linux_syscall(thread, r);
    return clone_process(thread, r, std::make_unique<Spawn>(spawner));
}
}
