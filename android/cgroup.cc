#include "cgroup.h"
#include "launch.h"
#include "task_profiles.h"
#include "../include/credentials.h"
#include <l4/re/env>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <charconv>
#include <string_view>
#include <fcntl.h>

namespace Capcomp {
namespace {
constexpr char Root[] = "sys/fs/cgroup";
constexpr char const *Controls[] = {"cgroup.procs", "cgroup.controllers", "cgroup.subtree_control", "cgroup.events"};

long request(Group_op op, std::string const &path, unsigned arg = 0,
             std::string *out = nullptr, unsigned *flags = nullptr)
{
    auto issuer = L4Re::Env::env()->get_cap<Launcher>("launcher");
    if (!issuer.is_valid())
        return -ENOENT;
    Group_path input{}, reply{};
    if (path.size() >= sizeof(input.text))
        return -ENAMETOOLONG;
    memcpy(input.text, path.c_str(), path.size() + 1);
    unsigned state;
    long result = issuer->group(unsigned(op), input, arg, reply, state);
    if (result < 0)
        return result;
    if (out) *out = reply.text;
    if (flags) *flags = state;
    return 0;
}

std::string relative(std::string const &name)
{
    return name == Root ? "/" : name.substr(sizeof(Root) - 1);
}

struct Node {
    std::string path, control;
    unsigned state = 0;

    long resolve(std::string const &name)
    {
        path = relative(name);
        auto slash = path.rfind('/');
        auto last = path.substr(slash + 1);
        if (last.compare(0, 7, "cgroup.") == 0) {
            if (std::find(std::begin(Controls), std::end(Controls), last) == std::end(Controls))
                return -ENOENT;
            control = last;
            path.resize(slash ? slash : 1);
            if (path == "/" && control == "cgroup.events")
                return -ENOENT;
        }
        return request(Group_op::Inspect, path, 0, nullptr, &state);
    }

    long mode() const
    {
        if (control.empty())
            return 0040755;
        return control == "cgroup.procs" && (state & Can_move) ? 0100644 : 0100444;
    }
};
}

static bool parse_pid(std::string_view text, unsigned &pid)
{
    if (text.empty()) return false;
    auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, pid);
    return result.ec == std::errc{} && result.ptr == end && pid <= INT32_MAX;
}

long cgroup_membership(Thread_state &thread, std::string const &name, std::string &text)
{
    long profiles = profile_proc(thread, name, text);
    if (profiles && (name.size() < 7 || name.substr(name.size()-7) != "/cgroup")) return profiles;
    constexpr std::string_view prefix = "proc/", suffix = "/cgroup";
    std::string_view id(name);
    if (id.substr(0, prefix.size()) != prefix) return 0;
    id.remove_prefix(prefix.size());
    if (id.size() <= suffix.size() || id.substr(id.size() - suffix.size()) != suffix) return 0;
    id.remove_suffix(suffix.size());
    unsigned pid = 0;
    if (id != "self" && id != "thread-self") {
        if (!parse_pid(id, pid) || !pid) return -ENOENT;
        if (pid == thread.process->pid || profiles) pid = 0;
    }
    std::string path;
    long result = request(Group_op::Membership, "/", pid, &path);
    if (result < 0 && pid) return -ENOENT;
    if (result < 0 && result != -ENOENT) return result;
    text += "0::" + (path.empty() ? "/" : path) + "\n";
    return 1;
}

long cgroup_mode(std::string const &name)
{
    Node node;
    long result = node.resolve(name);
    return result < 0 ? result : node.mode();
}

long change_cgroup(std::string const &name, bool remove)
{
    return request(remove ? Group_op::Remove : Group_op::Create, relative(name));
}

struct Cgroup_file final : File_ops {
    std::string name;
    bool directory;
    Cgroup_file(std::string const &path, bool dir) : name(path), directory(dir) {}
    long fork_cap(unsigned, File_cap &cap) const override
    {
        if (!directory) return -EOPNOTSUPP;
        cap = {unsigned(android_setup().index), L4_INVALID_CAP, L4_CAP_FPAGE_R};
        return 0;
    }
    long mode() const override { return cgroup_mode(name); }
    unsigned fs_type() const override { return 0x63677270; }
    long read(Thread_state &thread, Registers const &r) override
    {
        return read_cgroup(thread, *thread.files->get(r.rdi), r);
    }
    long write(Thread_state &thread, Registers const &r) override
    {
        return write_cgroup(thread, *thread.files->get(r.rdi), r);
    }
};

std::shared_ptr<File_ops> restore_cgroup_directory(std::string const &name)
{
    return cgroup_path(name) ? std::make_shared<Cgroup_file>(name, true) : nullptr;
}

long open_cgroup(Thread_state &thread, std::string const &name, unsigned flags)
{
    Node node;
    long result = node.resolve(name);
    if (result < 0)
        return result;
    if ((flags & O_DIRECTORY) && !node.control.empty())
        return -ENOTDIR;
    if (!(flags & Linux_o_path) && (flags & 3) && !(node.mode() & 0200))
        return -EACCES;
    auto object = std::make_shared<File_object>();
    object->path = name;
    object->ops = std::make_shared<Cgroup_file>(name, node.control.empty());
    object->inode = std::hash<std::string>{}(name);
    if (node.control.empty()) {
        if (!(flags & Linux_o_path) && (flags & 3))
            return -EISDIR;
        object->kind = File_object::Kind::Directory;
        for (auto control : Controls)
            if (node.path != "/" || strcmp(control, "cgroup.events"))
                object->directory_entries.emplace_back(control);
        for (unsigned i = 0;; ++i) {
            std::string child;
            result = request(Group_op::Child, node.path, i, &child);
            if (result < 0)
                return result;
            if (child.empty())
                break;
            object->directory_entries.push_back(child + "/");
        }
    } else
        object->kind = File_object::Kind::External;
    auto desc = std::make_shared<File_description>();
    desc->object = object;
    desc->flags = flags & (O_ACCMODE | Linux_o_path);
    return thread.files->install(std::move(desc), flags & O_CLOEXEC);
}

long write_cgroup(Thread_state &thread, File_description &file, Registers const &r)
{
    if (file.object->kind == File_object::Kind::Directory) return -EISDIR;
    if ((file.flags & O_ACCMODE) == O_RDONLY || (file.flags & Linux_o_path))
        return -EBADF;
    if (!r.rdx || r.rdx > 11)
        return -EINVAL;
    char text[11];
    if (!Guest_access(*thread.process->address_space).copy_in(text, r.rsi, r.rdx))
        return -EFAULT;
    std::string_view input(text, r.rdx);
    if (input.back() == '\n') input.remove_suffix(1);
    unsigned pid;
    if (!parse_pid(input, pid)) return -EINVAL;
    auto &name = file.object->path;
    long result = request(Group_op::Move, relative(name.substr(0, name.rfind('/'))), pid);
    return result < 0 ? result : long(r.rdx);
}

long read_cgroup(Thread_state &thread, File_description &file, Registers const &r)
{
    if (file.object->kind == File_object::Kind::Directory) return -EISDIR;
    if ((file.flags & O_ACCMODE) == O_WRONLY || (file.flags & Linux_o_path))
        return -EBADF;
    Node node;
    long result = node.resolve(file.object->path);
    if (result < 0)
        return result;
    std::string text;
    if (node.control == "cgroup.procs") {
        for (unsigned i = 0;; ++i) {
            std::string pid;
            result = request(Group_op::Member, node.path, i, &pid);
            if (result < 0)
                return result;
            if (pid.empty())
                break;
            text += pid + "\n";
        }
    } else if (node.control == "cgroup.events")
        text = (node.state & Populated) ? "populated 1\n" : "populated 0\n";
    else
        text = "\n"; // 試験用cgroups.jsonのControllersは空。資源枠はL4Reが管理する。
    if (file.position() >= text.size())
        return 0;
    size_t count = std::min<size_t>(r.rdx, text.size() - file.position());
    if (!Guest_access(*thread.process->address_space).copy_out(r.rsi, text.data() + file.position(), count))
        return -EFAULT;
    file.position() += count;
    return count;
}
}
