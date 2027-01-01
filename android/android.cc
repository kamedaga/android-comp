#include "android.h"
#include "storage.h"
#include "bpf.h"
#include "cgroup.h"
#include "task_profiles.h"
#include "launch.h"
#include "memfd.h"
#include "properties.h"
#include "ram_files.h"
#include <l4/re/env>

extern "C" { void *__dso_handle = &__dso_handle; }

namespace Capcomp {
static void initialize(Thread_state &thread, Environment *environment)
{
    auto &fs = *thread.filesystem;
    fs.root->privileged_xattr = "security.selinux";
    init_ram_files(fs, "data", "data.dirs");
    if (storage_enabled() && fs.ram)
        fs.binds.emplace_back("data/data", "data/user/0");
    if (fs.ram && fs.ram->data.count("data/misc/vold/mnt"))
        fs.binds.emplace_back("mnt", "data/misc/vold/mnt");
    configure_launcher(thread, environment);
    initialize_profiles(thread);
    if (L4Re::Env::env()->get_cap<void>("xtables").is_valid()) {
        auto &caps = android_setup().inherited;
        caps.push_back({"xtables", L4_CAP_FPAGE_RW});
        caps.push_back({"pins", L4_CAP_FPAGE_R});
        caps.push_back({"bpf_programs", L4_CAP_FPAGE_R});
    }
    if (environment || L4Re::Env::env()->get_cap<void>("prop_update").is_valid())
        initialize_properties(*fs.root);
    initialize_sockets(thread, environment);
    if (environment)
        android_setup().settings |= static_cast<uint64_t>(android_log_mode);
}

Guest_setup &android_setup()
{
    static Guest_setup setup{initialize, {
        {"android_log", L4_CAP_FPAGE_R},
        {"prop_changed", L4_CAP_FPAGE_RS},
        {"lmkd_sockets", L4_CAP_FPAGE_RS},
    }, launcher_option};
    return setup;
}

__attribute__((constructor)) static void load_android()
{
    android_setup().restore_file = [](L4Re::Util::Unique_cap<void> cap, std::string const *directory) {
        return directory ? restore_cgroup_directory(*directory) : restore_map(std::move(cap));
    };
    android_setup().stat = android_stat;
    android_setup().proc_text = cgroup_membership;
    register_setup(android_setup());
    register_storage();
    register_inet();
    register_syscall(16, [](Thread_state &thread, Registers &r) -> long {
        // libcutils は memfd でも ASHMEM_GET_SIZE で互換性を確認する。
        constexpr uint32_t Ashmem_get_size = 0x7704;
        if (uint32_t(r.rsi) == Ashmem_get_size) {
            Files_guard files;
            auto fd = thread.files->get(uint32_t(r.rdi));
            if (fd && fd->object->kind == File_object::Kind::Memfd)
                return memfd_size(*fd->object->shared_backing);
        }
        return linux_syscall(thread, r);
    }, State_domain::Running);
    for (auto number : {141, 142, 144}) register_syscall(number, profile_priority);
    register_syscall(41, android_socket, State_domain::Files);
    register_syscall(321, [](Thread_state &thread, Registers &r) { return bpf_call(thread, r); }, State_domain::Files);
    register_syscall(191, android_xattr);
    register_syscall(192, android_xattr);
    for (auto number : {82, 83, 84, 87, 90, 92, 258, 260, 263, 264, 268, 316})
        register_syscall(number, android_change);
    for (auto number : {56, 57, 58}) register_syscall(number, android_clone);
    for (auto number : {105, 106, 113, 114, 117, 119}) register_syscall(number, android_set_ids);
    register_syscall(88, android_mount);   // symlink
    register_syscall(266, android_mount);  // symlinkat
    register_syscall(2, android_open, State_domain::Files);     // open
    register_syscall(257, android_open, State_domain::Files);   // openat
    register_syscall(42, android_connect, State_domain::Files);
    register_syscall(49, android_bind, State_domain::Files);
    register_syscall(137, android_statfs, State_domain::Files);
    register_syscall(272, android_mount);  // unshare
    register_syscall(165, android_mount);  // mount
    register_syscall(166, android_mount);  // umount2
}
}
