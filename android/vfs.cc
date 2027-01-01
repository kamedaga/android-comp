#include "android.h"
#include "storage.h"
#include "cgroup.h"
#include "task_profiles.h"
#include "properties.h"
#include "ram_files.h"
#include <l4/re/env>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>

namespace Capcomp {
static bool own_attribute(Thread_state &thread, std::string const &name, char const *attr)
{
    return name == std::string("proc/self/attr/") + attr || name == std::string("proc/thread-self/attr/") + attr
        || name == "proc/self/task/" + std::to_string(thread.tid) + "/attr/" + attr;
}

// L4Re の名前空間は列挙できない。公開したディレクトリのうち実際に参照できる項目だけを返す。
static long android_directory(Thread_state &thread, std::string const &name, unsigned flags)
{
    if (!(flags & O_DIRECTORY) || (flags & (O_ACCMODE | O_CREAT | O_APPEND | O_TRUNC)))
        return -ENOSYS;
    auto open = [&](std::initializer_list<char const *> entries) -> long {
        auto &root = *thread.filesystem->root;
        std::shared_ptr<File_object> item;
        long result = lookup_file(root, name.c_str(), item);
        if (result != -EISDIR) return result < 0 ? result : -ENOTDIR;
        auto desc = std::make_shared<File_description>();
        desc->object = std::make_shared<File_object>();
        desc->object->kind = File_object::Kind::Directory;
        desc->object->path = name;
        for (auto entry : entries)
            if (!lookup_file(root, (name + "/" + entry).c_str(), item))
                desc->object->directory_entries.emplace_back(entry);
        desc->flags = flags & (O_NONBLOCK | Linux_o_path);
        return thread.files->install(std::move(desc), flags & O_CLOEXEC);
    };
    if (name == "mnt/expand") return open({});
    if (name == "apex/com.android.i18n/etc/icu") return open({"icudt76l.dat"});
    if (name == "apex/com.android.tzdata/etc/tz/versioned/9/icu")
        return open({"metaZones.res", "timezoneTypes.res", "windowsZones.res", "zoneinfo64.res"});
    if (name == "apex/com.android.tethering/etc/bpf/netd_shared") return open({"netd.o"});
    if (name == "apex/com.android.tethering/etc/bpf/net_shared") return open({"clatd.o"});
    return -ENOSYS;
}

long android_change(Thread_state &thread, Registers &r)
{
    std::string name;
    long result = prepare_path_change(thread, r, name);
    if (result < 0) return result;
    if (storage_enabled()) {
        result = storage_change(thread, r, name);
        if (result != -ENOSYS) return result;
    }
    return network_change(thread, r, name);
}

long android_open(Thread_state &thread, Registers &r)
{
    Registers args = r;
    std::string name;
    uint32_t bind = 0;
    long result = prepare_open(thread, args, name, &bind);
    if (result < 0) return result;
    if (storage_path(name)) return storage_open(thread, args, name);
    if (name == "system/etc/xtables.lock" && thread.filesystem->temporary &&
        L4Re::Env::env()->get_cap<void>("xtables").is_valid())
        name = "tmp/xtables.lock";
    if (name == "dev/kmsg" && (args.rdx & O_ACCMODE) == O_WRONLY && android_log_mode == Log_mode::Boot)
        return open_kmsg(thread, args.rdx);
    if (name == "dev/fuse") return open_volume(thread, args.rdx);
    result = android_directory(thread, name, args.rdx);
    if (result != -ENOSYS) return result;
    result = profile_open(thread, name, args.rdx);
    if (result != -ENOSYS) return result;
    result = network_open(thread, args, name);
    if (result != -ENOSYS) return result;
    if (name == "sys/fs/selinux/access" || name == "sys/fs/selinux/class/service_manager/perms"
        || name == "sys/fs/selinux/class/hwservice_manager/perms"
        || ((args.rdx & O_ACCMODE) != O_RDONLY && !name.compare(0, 5, "proc/")
            && (own_attribute(thread, name, "current")
                || (thread.filesystem->ram && own_attribute(thread, name, "fscreate")))))
        return open_selinux(thread, name, args.rdx);

    if (name != "dev/__properties__" && name != "dev" && name != "/")
        return open_path(thread, args, std::move(name), bind);
    long fd = open_path(thread, args, name);
    if (fd < 0) return fd;
    auto &file = *thread.files->get(fd)->object;
    if (name == "/") {
        if (storage_enabled()) file.directory_entries.emplace_back("data/");
        return fd;
    }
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

long android_xattr(Thread_state &thread, Registers &r)
{
    std::string path;
    long result = path_at(thread, AT_FDCWD, r.rdi, path, r.rax == 191);
    if (result < 0) return result;
    Linux_stat stat{};
    auto label = network_metadata(thread, path, stat);
    if (!label) {
        bool disk = storage_path(path);
        result = disk ? storage_xattr(thread, r, path) : linux_syscall(thread, r);
        // 明示的な xattr がなければ、配布版 plat_file_contexts の親ディレクトリの値を使う。
        auto ram = thread.filesystem->ram;
        if (result != -ENODATA) return result;
        if (disk) {
            if (storage_stat(path, stat) < 0 || !S_ISDIR(stat.mode)) return result;
        } else {
            if (!ram) return result;
            auto it = ram->data.find(path);
            if (it == ram->data.end() || it->second->kind != File_object::Kind::Directory)
                return result;
        }
        label = path == "data/user" || path == "data/user_de"
            ? "u:object_r:system_userdir_file:s0" : "u:object_r:system_data_file:s0";
    }
    auto &space = *thread.process->address_space;
    char attr[256];
    result = guest_path(space, r.rsi, attr);
    if (result < 0) return result;
    if (strcmp(attr, "security.selinux")) return -ENODATA;
    size_t size = strlen(label) + 1;
    if (!r.r10) return size;
    if (r.r10 < size) return -ERANGE;
    if (!Guest_access(space).copy_out(r.rdx, label, size)) return -EFAULT;
    return size;
}

long android_stat(Thread_state &thread, std::string const &name, Linux_stat &stat, bool nofollow)
{
    if (storage_enabled() && !name.compare(0, 12, "data_mirror/")) {
        auto profile = profile_mirror(name);
        if (!profile.empty()) return storage_stat(profile, stat, nofollow);
    }
    if (storage_path(name)) return storage_stat(name, stat, nofollow);
    if (long status = profile_stat(name, stat)) return status;
    if (!external_storage_source(name))
        return network_stat(thread, name, stat);
    std::shared_ptr<File_object> file;
    if (lookup_file(*thread.filesystem->root, name.c_str(), file) != -EISDIR) return 0;
    // vold がユーザー 0 用に用意する外部ストレージの属性。
    stat.mode = 0040710;
    bool pass_through = name == "mnt/pass_through/0";
    stat.uid = pass_through ? 0 : 2000;
    stat.gid = pass_through ? 1023 : 9997;
    stat.inode = std::hash<std::string>{}(name);
    return 1;
}

long android_statfs(Thread_state &thread, Registers &r)
{
    std::string name;
    long result = path_at(thread, AT_FDCWD, r.rdi, name);
    if (result < 0) return result;
    Linux_stat node{};
    if (storage_path(name)) {
        result = storage_stat(name, node);
        return result < 0 ? result : storage_space(thread, r.rsi);
    }
    long profile = profile_stat(name, node);
    if (profile < 0) return profile;
    if (cgroup_path(name)) {
        result = cgroup_mode(name);
        if (result < 0) return result;
    } else if (!profile && name != "sys/fs/selinux") return linux_syscall(thread, r);
    std::shared_ptr<File_object> status;
    if (!profile && !cgroup_path(name) && lookup_file(*thread.filesystem->root, "sys/fs/selinux/status", status) < 0) return -ENOENT;
    Linux_statfs stat{};
    stat.type = profile ? 0x27e0eb : cgroup_path(name) ? 0x63677270 : 0xf97cff8c;
    stat.block_size = stat.fragment_size = Page_size;
    stat.name_length = 255;
    if (!Guest_access(*thread.process->address_space).store(r.rsi, stat)) return -EFAULT;
    return 0;
}

}
