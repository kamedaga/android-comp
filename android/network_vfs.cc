#include "android.h"
#include "bpf.h"
#include "cgroup.h"
#include "../network/client.h"
#include <l4/re/env>
#include <cstring>
#include <charconv>

namespace Capcomp {
char const *network_metadata(Thread_state &thread, std::string const &name, Linux_stat &stat)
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

long network_change(Thread_state &thread, Registers &r, std::string const &name)
{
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
struct Network_control final : File_ops {
    L4Re::Util::Unique_cap<Inet> peer;
    std::string path;
    explicit Network_control(std::string path) : path(std::move(path)) {}
    long mode() const override { return 0100644; }

    long request(bool set, int &value)
    {
        Inet_message in{}, out{};
        if (path.size() > sizeof(in.data)) return -ENAMETOOLONG;
        in.op = 17;
        in.flags = set;
        in.arg = value;
        in.length = path.size();
        memcpy(in.data, path.data(), path.size());
        long result = peer->request(in, out);
        value = int(out.arg);
        return result;
    }

    long read(Thread_state &thread, Registers const &r) override
    {
        auto file = thread.files->share(r.rdi);
        if (!file || (file->flags & O_ACCMODE) == O_WRONLY) return -EBADF;
        int value = 0;
        long result = request(false, value);
        if (result < 0) return result;
        auto text = std::to_string(value) + "\n";
        auto &pos = file->position();
        if (pos >= text.size()) return 0;
        auto n = std::min<size_t>(r.rdx, text.size() - pos);
        if (!Guest_access(*thread.process->address_space).copy_out(r.rsi, text.data() + pos, n))
            return -EFAULT;
        pos += n;
        return n;
    }

    long write(Thread_state &thread, Registers const &r) override
    {
        auto file = thread.files->share(r.rdi);
        if (!file || (file->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
        if (!r.rdx) return 0;
        char text[32];
        if (r.rdx > sizeof(text)) return -EINVAL;
        if (!Guest_access(*thread.process->address_space).copy_in(text, r.rsi, r.rdx))
            return -EFAULT;
        auto end = text + r.rdx;
        while (end != text && (end[-1] == '\n' || !end[-1])) --end;
        int value;
        auto parsed = std::from_chars(text, end, value);
        if (parsed.ec != std::errc{} || parsed.ptr != end) return -EINVAL;
        long result = request(true, value);
        if (result < 0) return result;
        file->position() += r.rdx;
        return r.rdx;
    }
};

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
        char text[2];
        if (!Guest_access(space).copy_in(text, r.rsi, r.rdx)) return -EFAULT;
        if (*text != value || (r.rdx == 2 && text[1] != '\n')) return -EOPNOTSUPP;
        return r.rdx;
    }
};

}

long network_open(Thread_state &thread, Registers const &r, std::string const &name)
{
    if (name == "sys/class/net" && L4Re::Env::env()->get_cap<void>("network").is_valid()) {
        if (!(r.rdx & O_DIRECTORY)) return -EISDIR;
        auto file = std::make_shared<File_description>();
        file->object = std::make_shared<File_object>();
        file->object->kind = File_object::Kind::Directory;
        file->object->path = name;
        {
            State_release unlock;
            L4Re::Util::Unique_cap<Inet> peer;
            long error = connect_network(peer);
            if (error < 0) return error;
            for (unsigned index = 1; ; ++index) {
                Inet_message in{}, out{};
                in.op = 16;
                in.arg = 0x8910; // SIOCGIFNAME
                in.length = 40;
                memcpy(in.data + 16, &index, sizeof(index));
                error = peer->request(in, out);
                if (error == -ENODEV) break;
                if (error < 0) return error;
                file->object->directory_entries.push_back(std::string(reinterpret_cast<char *>(out.data)) + "/");
            }
        }
        return thread.files->install(std::move(file), r.rdx & O_CLOEXEC);
    }
    if (cgroup_path(name)) return open_cgroup(thread, name, r.rdx);
    std::shared_ptr<File_ops> ops;
    if (!name.compare(0, 13, "proc/sys/net/") &&
        L4Re::Env::env()->get_cap<void>("linux_net_admin").is_valid() &&
        L4Re::Env::env()->get_cap<void>("network").is_valid()) {
        auto control = std::make_shared<Network_control>(name.substr(13));
        State_release unlock;
        long error = connect_network(control->peer);
        if (error < 0) return error;
        int value = 0;
        error = control->request(false, value);
        if (error < 0) return error;
        ops = std::move(control);
    } else if (!name.compare(0, 9, "proc/sys/") && L4Re::Env::env()->get_cap<void>("bpf_loader").is_valid()) {
        if (name == "proc/sys/kernel/unprivileged_bpf_disabled") ops = std::make_shared<Setting>('0');
        else if (name == "proc/sys/net/core/bpf_jit_enable" || name == "proc/sys/net/core/bpf_jit_kallsyms")
            ops = std::make_shared<Setting>('1');
        else return -ENOSYS;
        if (r.rdx & O_DIRECTORY) return -ENOTDIR;
    } else return -ENOSYS;
    auto desc = std::make_shared<File_description>();
    desc->object = std::make_shared<File_object>();
    desc->object->kind = File_object::Kind::External;
    desc->object->ops = std::move(ops);
    desc->object->path = name;
    desc->flags = r.rdx & (O_ACCMODE | O_NONBLOCK | Linux_o_path);
    return thread.files->install(std::move(desc), r.rdx & O_CLOEXEC);
}
}
