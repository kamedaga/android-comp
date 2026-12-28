#include "android.h"
#include "bpf.h"
#include "cgroup.h"
#include <l4/re/env>
#include <cstring>

namespace Capcomp {
static char const *network_metadata(Thread_state &thread, std::string const &name, Linux_stat &stat)
{
    if (name == "apex/com.android.tethering/bin/for-system" ||
        name == "apex/com.android.tethering/bin/for-system/clatd") {
        bool binary = name.back() == 'd';
        std::shared_ptr<File_object> file;
        if (lookup_file(*thread.filesystem->root, name.c_str(), file) != (binary ? 0 : -EISDIR)) return nullptr;
        stat.mode = binary ? 0106755 : 0040750;
        stat.uid = 1029;
        stat.gid = binary ? 1029 : 1000;
        if (binary) stat.size = file->size;
        return binary ? "u:object_r:clatd_exec:s0" : "u:object_r:system_file:s0";
    }
    constexpr char shared[] = "sys/fs/bpf/net_shared/";
    if (name != "sys/fs/bpf" && name != "sys/fs/bpf/net_shared" &&
        name.compare(0, sizeof(shared) - 1, shared)) return nullptr;
    Pin pin{};
    if (!android_pin(name, pin)) return nullptr;
    stat.mode = pin.mode & 0040000 ? pin.mode : 0100000 | pin.mode;
    stat.uid = pin.uid;
    stat.gid = pin.gid;
    stat.inode = pin.map ? pin.map : 0x10000 + pin.program;
    return name == "sys/fs/bpf" ? "u:object_r:fs_bpf:s0" : "u:object_r:fs_bpf_net_shared:s0";
}

long network_xattr(Thread_state &thread, Registers &r)
{
    std::string path;
    long result = path_at(thread, AT_FDCWD, r.rdi, path, r.rax == 191);
    if (result < 0) return result;
    Linux_stat stat{};
    auto label = network_metadata(thread, path, stat);
    if (!label) return linux_syscall(thread, r);
    auto &space = *thread.process->address_space;
    char attr[256];
    result = guest_path(space, r.rsi, attr);
    if (result < 0) return result;
    if (strcmp(attr, "security.selinux")) return -ENODATA;
    size_t size = strlen(label) + 1;
    if (!r.r10) return size;
    if (r.r10 < size) return -ERANGE;
    if (!space.writable(r.rdx, size)) return -EFAULT;
    memcpy(reinterpret_cast<void *>(r.rdx), label, size);
    return size;
}

long network_stat(Thread_state &thread, std::string const &name, Linux_stat &stat)
{
    if (network_metadata(thread, name, stat)) return 1;
    if (!name.compare(0, 11, "sys/fs/bpf/")) {
        auto pins = L4Re::Env::env()->get_cap<Pins>("pins");
        Pin_name path{};
        if (!pins.is_valid() || name.size() >= sizeof(path.text)) return -ENOENT;
        strcpy(path.text, name.c_str());
        Pin pin{};
        if (pins->change(7, path, {}, {}, pin) < 0) return -ENOENT;
        stat.mode = (pin.mode & 0040000) ? pin.mode : 0100000 | pin.mode;
        stat.uid = pin.uid;
        stat.gid = pin.gid;
        stat.inode = pin.map ? pin.map : 0x10000 + pin.program;
        return 1;
    }
    if (cgroup_path(name)) {
        long mode = cgroup_mode(name);
        if (mode < 0) return mode;
        stat.mode = mode;
        stat.inode = std::hash<std::string>{}(name);
        return 1;
    }
    return 0;
}

long network_change(Thread_state &thread, Registers &r)
{
    std::string name;
    long result = prepare_path_change(thread, r, name);
    if (result < 0) return result;
    if ((r.rax == 258 || r.rax == 83) && !name.compare(0, 11, "sys/fs/bpf/")) {
        auto ns = L4Re::Env::env()->get_cap<L4Re::Namespace>("bpffs");
        auto dir = L4Re::Util::make_unique_cap<void>();
        if (ns.is_valid() && dir.is_valid() &&
            ns->query(name.c_str() + 11, dir.get(), L4Re::Namespace::To_non_blocking) >= 0)
            return -EEXIST;
        return bpf_path(thread, r, name);
    }
    if (!name.compare(0, 11, "sys/fs/bpf/")) return bpf_path(thread, r, name);
    bool remove_dir = r.rax == 84 || (r.rax == 263 && r.rdx == AT_REMOVEDIR);
    if (cgroup_path(name) && (remove_dir || r.rax == 83 || r.rax == 258))
        return change_cgroup(name, remove_dir);
    return change_named_path(thread, r, name);
}

namespace {
struct Setting final : File_ops {
    char value;
    explicit Setting(char c) : value(c) {}
    long mode() const override { return 0100644; }
    long write(Thread_state &thread, Registers const &r) override
    {
        auto description = thread.files->get(r.rdi);
        auto &space = *thread.process->address_space;
        if ((description->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
        if (!r.rdx || r.rdx > 2) return -EINVAL;
        if (!space.readable(r.rsi, r.rdx)) return -EFAULT;
        auto text = reinterpret_cast<char const *>(r.rsi);
        if (*text != value || (r.rdx == 2 && text[1] != '\n')) return -EOPNOTSUPP;
        return r.rdx;
    }
};

}

long network_open(Thread_state &thread, Registers const &r, std::string const &name)
{
    if (cgroup_path(name)) return open_cgroup(thread, name, r.rdx);
    auto kind = File_object::Kind::External;
    std::shared_ptr<File_ops> ops;
    char const *entry = nullptr;
    if (name == "apex/com.android.tethering/etc/bpf/netd_shared") entry = "netd.o";
    else if (name == "apex/com.android.tethering/etc/bpf/net_shared") entry = "clatd.o";
    if (entry) {
        if (!(r.rdx & O_DIRECTORY) || (r.rdx & (O_ACCMODE | O_CREAT | O_APPEND | O_TRUNC)))
            return -ENOSYS; // 通常の open_path で処理する。
        auto &root = *thread.filesystem->root;
        std::shared_ptr<File_object> file;
        long result = lookup_file(root, name.c_str(), file);
        if (result != -EISDIR) return result < 0 ? result : -ENOTDIR;
        // ディレクトリだけが公開された場合、未公開のオブジェクトを列挙しない。
        if (lookup_file(root, (name + "/" + entry).c_str(), file) < 0) entry = nullptr;
        kind = File_object::Kind::Directory;
    } else if (!name.compare(0, 9, "proc/sys/") && L4Re::Env::env()->get_cap<void>("bpf_loader").is_valid()) {
        if (name == "proc/sys/kernel/unprivileged_bpf_disabled") ops = std::make_shared<Setting>('0');
        else if (name == "proc/sys/net/core/bpf_jit_enable" || name == "proc/sys/net/core/bpf_jit_kallsyms")
            ops = std::make_shared<Setting>('1');
        else return -ENOSYS;
        if (r.rdx & O_DIRECTORY) return -ENOTDIR;
    } else return -ENOSYS;
    auto desc = std::make_shared<File_description>();
    desc->object = std::make_shared<File_object>();
    desc->object->kind = kind;
    desc->object->ops = std::move(ops);
    desc->object->path = name;
    if (entry) desc->object->directory_entries.emplace_back(entry);
    desc->flags = r.rdx & (O_ACCMODE | O_NONBLOCK | Linux_o_path);
    return thread.files->install(std::move(desc), r.rdx & O_CLOEXEC);
}
}
