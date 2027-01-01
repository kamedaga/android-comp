#include "task_profiles.h"
#include "../include/scheduling.h"
#include "execution.h"
#include "local_dataspace.h"
#include <charconv>
#include "id_table.h"
#include "extension.h"
#include <fcntl.h>
#include <string_view>

namespace Capcomp {
namespace {
using namespace Scheduling;
using View = std::string_view;
constexpr View roots[] = {"dev/cpuctl", "dev/cpuset", "dev/blkio"};
constexpr View names[] = {"", "background", "system", "system-background", "foreground",
    "foreground_window", "top-app", "rt", "restricted", "camera-daemon", "nnapi-hal", "dex2oat",
    "application", "application/background", "application/performance", "system/background", "system/performance"};
static_assert(std::size(names) == Count);

bool supported(Controller c, Group g)
{
    if (c == Blkio) return g == Root || g == Background;
    if (c == Cpuset) return g != Rt && g != Neural && g != Dex;
    return g != Restricted && g < Application;
}

uint32_t replace(uint32_t groups, Controller c, Group g)
{
    auto shift = 5 * c;
    return (groups & ~(31U << shift)) | (unsigned(g) << shift);
}

// system_server だけが更新する。ID 再利用時に前の世代の設定を適用しない。
struct alignas(64) Target {
    uint64_t instance, thread[3], process[3], priority;
};
using Profile_table = Id_table<Target>;
static_assert(Profile_table::Bytes == (256UL << 20) + 8192);
std::unique_ptr<Local_dataspace> area;
Profile_table *table;
bool writer;
uint64_t sequence;

Target read_target(Thread_state &thread, unsigned id)
{
    auto target = table->find(id);
    if (!target) return {};
    auto instance = published_process(thread, id).instance;
    if (!instance || __atomic_load_n(&target->instance, __ATOMIC_ACQUIRE) != instance) return {};
    Target result{};
    for (unsigned c = 0; c < 3; ++c) {
        result.thread[c] = __atomic_load_n(&target->thread[c], __ATOMIC_ACQUIRE);
        result.process[c] = __atomic_load_n(&target->process[c], __ATOMIC_ACQUIRE);
    }
    result.priority = __atomic_load_n(&target->priority, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&target->instance, __ATOMIC_ACQUIRE) != instance) return {};
    return result;
}

void sync_profile(Thread_state &t)
{
    if (table && !writer) {
        auto self = read_target(t, t.tid);
        auto all = t.tid == t.process->pid ? self : read_target(t, t.process->pid);
        auto &last = t.scheduling_revision;
        auto latest = last;
        for (auto c : {Cpu, Cpuset, Blkio}) {
            auto v = std::max(self.thread[c], all.process[c]);
            if ((v >> 6) > last && (v & 63) < Count) {
                t.scheduling_group = replace(t.scheduling_group, c, Group(v & 63));
                latest = std::max(latest, v >> 6);
            }
        }
        auto nice = self.priority;
        if ((nice >> 6) > last && (nice & 63) < 40) {
            t.nice = int(nice & 63) - 20;
            latest = std::max(latest, nice >> 6);
        }
        last = latest;
    }
    Scheduling::apply(t);
}

long publish(Thread_state &t, unsigned id, bool all, unsigned controller, unsigned value)
{
    if (!writer || !table) return -ESRCH;
    auto view = published_process(t, id);
    if (view.kind == Process_view::Thread) {
        auto process = published_process(t, view.parent);
        if (process.kind != Process_view::Running) return -ESRCH;
        if (all) {
            id = view.parent;
            view = process;
        }
    } else if (view.kind != Process_view::Running) return -ESRCH;
    if (table->ensure(id, area->cap.get()) < 0) return -ENOMEM;
    auto &target = table->at(id);
    if (__atomic_load_n(&target.instance, __ATOMIC_ACQUIRE) != view.instance) {
        __atomic_store_n(&target.instance, 0, __ATOMIC_RELEASE);
        for (unsigned i = 0; i < 3; ++i) {
            __atomic_store_n(&target.thread[i], 0, __ATOMIC_RELAXED);
            __atomic_store_n(&target.process[i], 0, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&target.priority, 0, __ATOMIC_RELAXED);
        __atomic_store_n(&target.instance, view.instance, __ATOMIC_RELEASE);
    }
    auto &slot = controller == 3 ? target.priority : (all ? target.process : target.thread)[controller];
    __atomic_store_n(&slot, (++sequence << 6) | value, __ATOMIC_RELEASE);
    return 0;
}

bool parse(View text, unsigned &id)
{
    auto end = text.data() + text.size();
    auto r = std::from_chars(text.data(), end, id);
    return r.ec == std::errc{} && r.ptr == end;
}

struct Path {
    Controller controller = Cpu;
    Group group = Root;
    enum Kind { Directory, Tasks, Processes, Cpus } kind = Directory;

    long resolve(View name)
    {
        for (auto c : {Cpu, Cpuset, Blkio}) {
            auto root = roots[c];
            if (name.substr(0, root.size()) != root) continue;
            controller = c;
            name.remove_prefix(root.size());
            if (name.empty()) return 1;
            if (name.front() != '/') return 0;
            name.remove_prefix(1);
            auto slash = name.rfind('/');
            for (unsigned i = 1; i < Count; ++i) {
                if (!supported(c, Group(i))) continue;
                if (name == names[i]) {
                    group = Group(i);
                    return 1;
                }
                if (slash != View::npos && name.substr(0, slash) == names[i]) group = Group(i);
            }
            if (group != Root) name.remove_prefix(slash + 1);
            if (name == "tasks") kind = Tasks;
            else if (name == "cgroup.procs") kind = Processes;
            else if (c == Cpuset && name == "cpus") kind = Cpus;
            else return -ENOENT;
            return 1;
        }
        return 0;
    }
    long mode() const { return kind == Directory ? 0040755 : kind == Cpus ? 0100444 : 0100664; }
};

struct Profile_file final : File_ops {
    Path path;
    explicit Profile_file(Path p) : path(p) {}
    long mode() const override { return path.mode(); }
    unsigned fs_type() const override { return 0x27e0eb; }
    long write(Thread_state &t, Registers const &r) override
    {
        if (path.kind == Path::Directory) return -EISDIR;
        auto fd = t.files->get(r.rdi);
        if (path.kind == Path::Cpus || (fd->flags & O_ACCMODE) == O_RDONLY || (fd->flags & Linux_o_path))
            return -EBADF;
        char buf[11];
        if (!r.rdx || r.rdx > sizeof(buf)) return -EINVAL;
        if (!Guest_access(*t.process->address_space).copy_in(buf, r.rsi, r.rdx)) return -EFAULT;
        View text(buf, r.rdx);
        if (text.back() == '\n') text.remove_suffix(1);
        unsigned id;
        if (!parse(text, id)) return -EINVAL;
        Process_guard lock;
        bool all = path.kind == Path::Processes;
        if (!id) id = all ? t.process->pid : t.tid;
        if (t.process->identity.uid.effective >= 10000 && !writer) return -EACCES;
        bool found = false;
        for (auto target : t.process->threads) {
            if (target->exited() || (all ? t.process->pid : target->tid) != id) continue;
            auto old = target->scheduling_group;
            target->scheduling_group = replace(old, path.controller, path.group);
            long result = Scheduling::apply(*target);
            if (result < 0) {
                target->scheduling_group = old;
                return result;
            }
            found = true;
        }
        if (!found) {
            long result = publish(t, id, all, path.controller, path.group);
            if (result < 0) return result;
        }
        return r.rdx;
    }
    long read(Thread_state &t, Registers const &r) override
    {
        if (path.kind == Path::Directory) return -EISDIR;
        auto fd = t.files->get(r.rdi);
        if ((fd->flags & O_ACCMODE) == O_WRONLY || (fd->flags & Linux_o_path)) return -EBADF;
        std::string text;
        if (path.kind == Path::Cpus) {
            auto cpus = l4_sched_cpu_set(0, 0);
            l4_umword_t limit;
            if (l4_error(L4Re::Env::env()->scheduler()->info(&limit, &cpus))) return -EIO;
            for (auto mask = cpus.map; mask; mask &= mask - 1) {
                if (!text.empty()) text += ",";
                text += std::to_string(__builtin_ctzl(mask));
            }
            text += "\n";
        } else {
            Process_guard lock;
            for (auto target : t.process->threads) {
                if (target->exited() || group(target->scheduling_group, path.controller) != path.group) continue;
                text += std::to_string(path.kind == Path::Tasks ? target->tid : t.process->pid) + "\n";
                if (path.kind == Path::Processes) break;
            }
        }
        auto &offset = fd->position();
        if (offset >= text.size()) return 0;
        size_t count = std::min<size_t>(r.rdx, text.size() - offset);
        if (!Guest_access(*t.process->address_space).copy_out(r.rsi, text.data() + offset, count)) return -EFAULT;
        offset += count;
        return count;
    }
};
}

// JoinCgroup actions for services started directly by the launcher.
uint32_t service_profile(uint32_t groups, std::string_view name)
{
    if (name == "ProcessCapacityHigh") return replace(groups, Cpuset, Foreground);
    if (name == "ServiceCapacityLow") return replace(groups, Cpuset, System_background);
    if (name == "CameraServiceCapacity") return replace(groups, Cpuset, Camera);
    if (name == "CameraServicePerformance") return replace(groups, Cpu, Camera);
    if (name == "HighPerformance") return replace(groups, Cpu, Foreground);
    if (name == "MaxPerformance") return replace(groups, Cpu, Top);
    fail("Unsupported service task profile");
}

void initialize_profiles(Thread_state &t)
{
    t.process->sync_scheduling = sync_profile;
    auto env = L4Re::Env::env();
    auto cap = env->get_cap<L4Re::Dataspace>("profile_writer");
    writer = cap.is_valid();
    // The launcher assigns the scheduling capability only to system_server.
    if (writer) t.process->allow_realtime = true;
    if (!writer) cap = env->get_cap<L4Re::Dataspace>("profile_reader");
    if (!cap.is_valid()) return;
    area = std::make_unique<Local_dataspace>();
    if (area->copy_cap(cap, writer ? L4_CAP_FPAGE_RW : L4_CAP_FPAGE_R) < 0 ||
        area->attach_sparse(Profile_table::Bytes, writer ? L4Re::Rm::F::RW : L4Re::Rm::F::R) < 0)
        fail("Cannot map task profiles");
    table = reinterpret_cast<Profile_table *>(area->data);
}

long profile_priority(Thread_state &t, Registers &r)
{
    long result = linux_syscall(t, r);
    if (r.rax == 141 && r.rdi) return result;
    auto id = uint32_t(r.rax == 141 ? r.rsi : r.rdi);
    if (result == -ESRCH && r.rax == 141)
        return publish(t, id, false, 3, std::clamp(int(r.rdx), -20, 19) + 20);
    if (result < 0) return result;
    for (auto target : t.process->threads)
        if (!target->exited() && target->tid == (id ? id : t.tid))
            return Scheduling::apply(*target);
    return -ESRCH;
}

long profile_stat(std::string const &name, Linux_stat &stat)
{
    Path path;
    long result = path.resolve(name);
    if (result <= 0) return result;
    stat.mode = path.mode();
    stat.uid = stat.gid = 1000;
    stat.inode = std::hash<std::string>{}(name);
    return 1;
}

long profile_open(Thread_state &t, std::string const &name, unsigned flags)
{
    Path p;
    long result = p.resolve(name);
    if (result <= 0) return result ? result : -ENOSYS;
    bool dir = p.kind == Path::Directory;
    if (!dir && (flags & O_DIRECTORY)) return -ENOTDIR;
    if (dir && (flags & O_ACCMODE)) return -EISDIR;
    if (p.kind == Path::Cpus && (flags & O_ACCMODE)) return -EACCES;
    auto object = std::make_shared<File_object>();
    object->path = name;
    object->ops = std::make_shared<Profile_file>(p);
    object->kind = dir ? File_object::Kind::Directory : File_object::Kind::External;
    object->inode = std::hash<std::string>{}(name);
    if (dir) {
        object->directory_entries = {"tasks", "cgroup.procs"};
        if (p.controller == Cpuset) object->directory_entries.emplace_back("cpus");
        for (unsigned i = 1; i < Count; ++i) {
            if (!supported(p.controller, Group(i))) continue;
            auto slash = names[i].rfind('/');
            auto parent = slash == View::npos ? View{} : names[i].substr(0, slash);
            if (parent == names[p.group])
                object->directory_entries.emplace_back(std::string(names[i].substr(slash + 1)) + "/");
        }
    }
    auto desc = std::make_shared<File_description>();
    desc->object = object;
    desc->flags = flags & (O_ACCMODE | O_CLOEXEC | Linux_o_path);
    return t.files->install(std::move(desc), flags & O_CLOEXEC);
}

long profile_proc(Thread_state &t, std::string const &name, std::string &text)
{
    if (name == "proc/cgroups") {
        text = "#subsys_name\thierarchy\tnum_cgroups\tenabled\ncpu\t1\t11\t1\ncpuset\t2\t14\t1\nblkio\t3\t2\t1\n";
        return 1;
    }
    if (name == "proc/mounts" || name == "proc/self/mounts") {
        text = "none /dev/cpuctl cgroup rw,cpu 0 0\nnone /dev/cpuset cgroup rw,cpuset 0 0\n"
               "none /dev/blkio cgroup rw,blkio 0 0\nnone /sys/fs/cgroup cgroup2 rw 0 0\n";
        return 1;
    }
    View path(name);
    if (path.size() < 13 || path.substr(0,5) != "proc/" || path.substr(path.size()-7) != "/cgroup") return 0;
    path = path.substr(5, path.size()-12);
    unsigned id = 0;
    if (path == "self") id = t.process->pid;
    else if (path == "thread-self") id = t.tid;
    else if (!parse(path, id)) return 0;
    Process_guard lock;
    for (auto target : t.process->threads) {
        if (target->tid != id || target->exited()) continue;
        auto groups = target->scheduling_group;
        std::shared_ptr<File_object> config;
        if (!groups && lookup_file(*t.filesystem->root, "etc/cgroups.json", config) < 0) return 0;
        text = "1:cpu:/" + std::string(names[group(groups, Cpu)]) +
               "\n2:cpuset:/" + std::string(names[group(groups, Cpuset)]) +
               "\n3:blkio:/" + std::string(names[group(groups, Blkio)]) + "\n";
        return 1;
    }
    return 0;
}
}
