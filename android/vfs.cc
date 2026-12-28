#include "android.h"
#include "cgroup.h"
#include "properties.h"
#include <l4/re/env>
#include <cstring>
#include <fcntl.h>

namespace Capcomp {
static bool own_attribute(Thread_state &thread, std::string const &name, char const *attr)
{
    return name == std::string("proc/self/attr/") + attr || name == std::string("proc/thread-self/attr/") + attr
        || name == "proc/self/task/" + std::to_string(thread.tid) + "/attr/" + attr;
}

long android_open(Thread_state &thread, Registers &r)
{
    Registers args = r;
    std::string name;
    long result = prepare_open(thread, args, name);
    if (result < 0) return result;
    if (name == "system/etc/xtables.lock" && thread.filesystem->temporary &&
        L4Re::Env::env()->get_cap<void>("xtables").is_valid())
        name = "tmp/xtables.lock";
    result = network_open(thread, args, name);
    if (result != -ENOSYS) return result;
    if (name == "sys/fs/selinux/access" || name == "sys/fs/selinux/class/service_manager/perms"
        || name == "sys/fs/selinux/class/hwservice_manager/perms"
        || ((args.rdx & O_ACCMODE) != O_RDONLY && !name.compare(0, 5, "proc/")
            && (own_attribute(thread, name, "current")
                || (thread.filesystem->ram && own_attribute(thread, name, "fscreate")))))
        return open_selinux(thread, name, args.rdx);

    if (name != "dev/__properties__" && name != "dev")
        return open_path(thread, args, std::move(name));
    long fd = open_path(thread, args, name);
    if (fd < 0) return fd;
    auto &file = *thread.files->get(fd)->object;
    if (name == "dev") {
        std::shared_ptr<File_object> properties;
        if (file.kind == File_object::Kind::Directory &&
            !lookup_file(*thread.filesystem->root, "dev/__properties__", properties))
            file.directory_entries.emplace_back("__properties__");
    } else if (file.kind == File_object::Kind::Regular) {
        result = prepare_property_mapping(file);
        if (result < 0) {
            thread.files->close(fd);
            return result;
        }
    }
    return fd;
}

long android_statfs(Thread_state &thread, Registers &r)
{
    std::string name;
    long result = path_at(thread, AT_FDCWD, r.rdi, name);
    if (result < 0) return result;
    if (cgroup_path(name)) {
        result = cgroup_mode(name);
        if (result < 0) return result;
    } else if (name != "sys/fs/selinux") return linux_syscall(thread, r);
    std::shared_ptr<File_object> status;
    if (!cgroup_path(name) && lookup_file(*thread.filesystem->root, "sys/fs/selinux/status", status) < 0) return -ENOENT;
    Linux_statfs stat{};
    stat.type = cgroup_path(name) ? 0x63677270 : 0xf97cff8c;
    stat.block_size = stat.fragment_size = Page_size;
    stat.name_length = 255;
    if (!thread.process->address_space->writable(r.rsi, sizeof(stat))) return -EFAULT;
    std::memcpy(reinterpret_cast<void *>(r.rsi), &stat, sizeof(stat));
    return 0;
}

}
