#include "android.h"
#include "launch.h"
#include "ram_files.h"
#include <algorithm>
#include <cstring>
#include <fcntl.h>

namespace Capcomp {
namespace {
constexpr unsigned New_ns = 0x20000, Slave = 1 << 19, Recursive = 1 << 14, Bind = 4096;

long link_user_zero(Ram_files &ram)
{
    if (!ram.data.count("data/user") || !ram.data.count("data/data")) return -ENOENT;
    auto link = ram_make_directory("data/user/0", 0777);
    link->ram_attrs->mode = 0120777;
    link->size = sizeof("/data/data") - 1;
    if (!ram.data.emplace(link->path, link).second) return -EEXIST;
    ram.links.emplace(link->path, "data/data");
    return 0;
}

long tmpfs(Fs_context &fs, std::string const &target)
{
    if (target != "data/data" && target != "data/user" && target != "data/user_de"
        && target != "data/misc/profiles/cur" && target != "data/misc/profiles/ref")
        return -EOPNOTSUPP;
    auto &ram = *fs.ram;
    if (!ram.data.count(target)) return -ENOENT;
    auto prefix = target + "/";
    auto below = [&](auto const &entry) { return !entry.first.compare(0, prefix.size(), prefix); };
    for (auto it = ram.data.lower_bound(prefix); it != ram.data.end() && below(*it);)
        it = ram.data.erase(it);
    for (auto it = ram.links.lower_bound(prefix); it != ram.links.end() && below(*it);)
        it = ram.links.erase(it);
    fs.binds.erase(std::remove_if(fs.binds.begin(), fs.binds.end(), below), fs.binds.end());
    ram.data[target] = ram_make_directory(target, 0751);
    return 0;
}

// 暗号化領域の実データは共有せず、Launcherが割り当てたUIDで空のCE/DE領域を作る。
long bind_app(Fs_context &fs, unsigned uid, std::string const &source, std::string const &target)
{
    auto package = target.substr(target.rfind('/') + 1);
    if (package.empty() || package.front() == '.') return -EINVAL;
    auto de = "data_mirror/data_de/null/0/" + package;
    auto ce = "data_mirror/data_ce/null/0/" + package;
    bool device = source == de && target == "data/user_de/0/" + package;
    if (!device && (source != ce || target != "data/data/" + package)) return -EOPNOTSUPP;
    auto &ram = *fs.ram;
    auto it = ram.data.find(target);
    if (it == ram.data.end() || it->second->kind != File_object::Kind::Directory) return -ENOENT;
    if (device) {
        for (auto const &path : {de, ce})
            if (ram.data.emplace(path, ram_make_directory(path, 0700, uid)).second)
                ram.extra_roots.push_back(path);
    }
    if (!ram.data.count(source)) return -ENOENT;
    fs.binds.emplace_back(target, source);
    return 0;
}

template<size_t N>
long expect_string(Address_space &space, uintptr_t address, char const (&expected)[N])
{
    for (size_t i = 0; i < N; ++i) {
        if (address > UINTPTR_MAX - i || !space.readable(address + i, 1)) return -EFAULT;
        if (*reinterpret_cast<char const *>(address + i) != expected[i]) return -EOPNOTSUPP;
    }
    return 0;
}
}

void init_app_dirs(Fs_context &fs, std::string const &package, unsigned uid)
{
    if (!fs.ram || package.empty() || package.front() == '.' || package.find('/') != package.npos) return;
    auto &ram = *fs.ram;
    if (!ram.data.count("data/user_de")) return;
    for (auto const &entry : fs.binds)
        if (entry.first == "data/user_de/0/" + package) return;
    ram.data.emplace("data/user_de/0", ram_make_directory("data/user_de/0", 0711));
    if (!ram.data.count("data/user/0")) link_user_zero(ram);
    for (auto const &base : {"data/data/", "data/user_de/0/"}) {
        auto path = base + package;
        ram.data.emplace(path, ram_make_directory(path, 0700, uid));
    }
}

long android_mount(Thread_state &thread, Registers &r)
{
    if (thread.process->identity.uid.effective) return -EPERM;
    auto uid = assigned_uid(*thread.process);
    if (r.rax == 272) {
        if (r.rdi != New_ns) return -EOPNOTSUPP;
        auto next = std::make_shared<Fs_context>(*thread.filesystem);
        // unshare前のFDは元の実体を参照する。子専用のマウント変更だけを分離する。
        if (uid && next->ram) {
            long result = refresh_dirs(*next);
            if (result < 0) return result;
            next->ram = std::make_shared<Ram_files>(*next->ram);
            next->ram->shared.reset();
        }
        next->private_mounts = true;
        thread.filesystem = next;
        if (thread.tid == thread.process->pid) thread.process->filesystem = next;
        return 0;
    }
    auto &fs = *thread.filesystem;
    if (!fs.private_mounts) return -EOPNOTSUPP;
    std::string source, target;
    if (r.rax == 88 || r.rax == 266) {
        if (!uid || !fs.ram) return -EPERM;
        long result = path_at(thread, AT_FDCWD, r.rdi, source);
        if (!result) result = path_at(thread, r.rax == 88 ? AT_FDCWD : int32_t(r.rsi),
                                      r.rax == 88 ? r.rsi : r.rdx, target, false);
        if (result < 0) return result;
        if (source != "data/data" || target != "data/user/0") return -EOPNOTSUPP;
        return link_user_zero(*fs.ram);
    }
    auto &space = *thread.process->address_space;
    if (r.r10 == (Slave | Recursive)) return expect_string(space, r.rsi, "/");
    if (r.r10 == (2 | 4 | 8)) {
        if (!uid || !fs.ram) return -EPERM;
        long result = expect_string(space, r.rdx, "tmpfs");
        if (!result) result = expect_string(space, r.r8, "uid=0,gid=0,mode=0751");
        if (!result) result = path_at(thread, AT_FDCWD, r.rsi, target);
        return result < 0 ? result : tmpfs(fs, target);
    }
    if (r.r10 != (Bind | Recursive)) return -EOPNOTSUPP;
    long result = path_at(thread, AT_FDCWD, r.rdi, source);
    if (!result) result = path_at(thread, AT_FDCWD, r.rsi, target);
    if (result < 0) return result;
    if (!source.compare(0, 12, "data_mirror/"))
        return uid && fs.ram ? bind_app(fs, *uid, source, target) : -EPERM;
    if ((source != "mnt/user/0" && source != "mnt/installer/0") || target != "storage")
        return -EOPNOTSUPP;
    std::shared_ptr<File_object> file;
    if (lookup_file(*fs.root, source.c_str(), file) != -EISDIR ||
        lookup_file(*fs.root, target.c_str(), file) != -EISDIR)
        return -ENOENT;
    fs.binds.emplace_back(target, source);
    return 0;
}
}
