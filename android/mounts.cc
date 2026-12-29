#include "android.h"
#include "launch.h"
#include "ram_files.h"
#include "socket.h"
#include <cstdlib>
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
    Guest_access access(space);
    for (size_t i = 0; i < N; ++i) {
        char value;
        if (address > UINTPTR_MAX - i || !access.load(address + i, value)) return -EFAULT;
        if (value != expected[i]) return -EOPNOTSUPP;
    }
    return 0;
}
}

static void init_external_storage(Fs_context &fs, std::string const &package, unsigned uid)
{
    // 外部ストレージをbindした子にだけ、ユーザー0のアプリ別領域を用意する。
    // このRAM領域は子のマウント名前空間内に閉じ、他のTaskとは共有しない。
    auto mount = std::find_if(fs.binds.begin(), fs.binds.end(), [](auto const &entry) {
        return entry.first == "storage" && external_storage_source(entry.second);
    });
    if (mount == fs.binds.end()) return;
    auto source = mount->second;
    auto &ram = *fs.ram;
    auto root = source + "/emulated";
    ram.extra_roots.push_back(root);
    ram.data.emplace(root, ram_make_directory(root, 0711));
    auto volume = root + "/0";
    for (auto const *dir : {"", "/Android", "/Android/data", "/Android/media", "/Android/obb"}) {
        auto path = volume + dir;
        ram.data.emplace(path, ram_make_directory(path, 0711));
    }
    for (auto const *dir : {"data", "media", "obb"}) {
        auto path = volume + "/Android/" + dir + "/" + package;
        ram.data.emplace(path, ram_make_directory(path, 0700, uid));
    }
    for (auto const *dir : {"/cache", "/files"}) {
        auto path = volume + "/Android/data/" + package + dir;
        ram.data.emplace(path, ram_make_directory(path, 0700, uid));
    }
    if (source == "mnt/pass_through/0") {
        fs.binds.emplace_back("mnt/user/0/emulated", root);
        fs.binds.emplace_back("data/media", root);
    }
    ram.links.emplace("sdcard", volume);
    ram.links.emplace("storage/self/primary", volume);
}

void init_app_dirs(Fs_context &fs, std::string const &package, unsigned uid)
{
    if (!fs.ram || package.empty() || package.front() == '.' || package.find('/') != package.npos) return;
    auto &ram = *fs.ram;
    init_external_storage(fs, package, uid);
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

bool external_storage_source(std::string const &path)
{
    return path == "mnt/user/0" || path == "mnt/installer/0" || path == "mnt/pass_through/0";
}

// voldの名前空間内でのみ、配布版MediaProviderへ渡すマウント用端点を作る。
static std::shared_ptr<File_description> volume_channel;
static std::weak_ptr<File_description> volume_fd;
static bool volume_mounted;

static bool vold_namespace(Fs_context const &fs)
{
    return fs.ram && std::any_of(fs.binds.begin(), fs.binds.end(), [](auto const &bind) {
        return bind.first == "mnt" && bind.second == "data/misc/vold/mnt";
    });
}

long open_volume(Thread_state &thread, unsigned flags)
{
    if (thread.process->identity.uid.effective || !vold_namespace(*thread.filesystem)) return -EACCES;
    if ((flags & O_ACCMODE) != O_RDWR) return -EINVAL;
    if (volume_mounted || !volume_fd.expired()) return -EBUSY;
    // FUSE_INIT (7.31)。データ領域はRAMのまま、初期化要求はパケット単位で供給する。
    struct Init {
        uint32_t length, opcode;
        uint64_t unique, node;
        uint32_t uid, gid, pid, padding;
        uint32_t major, minor, readahead, flags;
    } init{sizeof(Init), 26, 1, 0, 0, 0, thread.process->pid, 0, 7, 31, 0, 0};
    std::shared_ptr<File_description> ends[2];
    long error = make_packet_channel(thread, ends, &init, sizeof(init));
    if (error < 0) return error;
    int fd = thread.files->install(ends[0], flags & O_CLOEXEC);
    if (fd >= 0) {
        volume_fd = ends[0];
        volume_channel = ends[1];
    }
    return fd;
}

static long vold_mount(Thread_state &thread, Registers &r)
{
    auto &fs = *thread.filesystem;
    auto &ram = *fs.ram;
    std::string src, dst;
    long result = path_at(thread, AT_FDCWD, r.rdi, src);
    if (result < 0) return result;
    if (r.rax == 166) {
        if (src == "data/misc/vold/mnt/user/0/emulated" && volume_mounted) {
            volume_channel.reset();
            volume_mounted = false;
            return 0;
        }
        // path_at は bind されたパスを既に実体へ変換している。
        auto it = std::find_if(fs.binds.begin(), fs.binds.end(), [&](auto const &bind) {
            return bind.second == src && bind.first.compare(0, 4, "mnt/") == 0;
        });
        if (it == fs.binds.end()) return -EINVAL;
        fs.binds.erase(it);
        return 0;
    }
    result = path_at(thread, r.rax == 266 ? int32_t(r.rsi) : AT_FDCWD,
                     r.rax == 266 ? r.rdx : r.rsi, dst, false);
    if (result < 0) return result;
    if (r.rax == 266 || r.rax == 88) {
        if (src != "storage/emulated/0" || (dst != "data/misc/vold/mnt/user/0/self/primary"
            && dst != "data/misc/vold/mnt/pass_through/0/self/primary")) return -EOPNOTSUPP;
        auto link = ram_make_directory(dst, 0777);
        link->ram_attrs->mode = 0120777;
        link->size = src.size() + 1;
        if (!ram.data.emplace(dst, link).second) return -EEXIST;
        ram.links.emplace(dst, src);
        return 0;
    }
    if (r.r10 == Bind && (src == "data/media/0/Android/data" || src == "data/media/0/Android/obb")
        && dst == "data/misc/vold/mnt/user/0/emulated/" + src.substr(11)) {
        fs.binds.insert(fs.binds.begin(), {"mnt/user/0/emulated/" + src.substr(11), src});
        return 0;
    }
    if (src == "data/media" && dst == "data/misc/vold/mnt/pass_through/0/emulated" && r.r10 == Bind) {
        fs.binds.insert(fs.binds.begin(), {"mnt/pass_through/0/emulated", src});
        return 0;
    }
    if (src == "dev/fuse" && dst == "data/misc/vold/mnt/user/0/emulated") {
        auto &space = *thread.process->address_space;
        char options[256];
        if (guest_path(space, r.r8, options) < 0) return -EFAULT;
        if (strncmp(options, "fd=", 3)) return -EINVAL;
        char *end;
        auto fd = strtol(options + 3, &end, 10);
        if (end == options + 3 || *end != ',' || fd < 0 || fd > INT32_MAX || !volume_channel
            || !thread.files->get(fd) || thread.files->get(fd) != volume_fd.lock().get()) return -EBADF;
        long error = expect_string(space, r.rdx, "fuse");
        if (error < 0) return error;
        volume_mounted = true;
        volume_fd.reset();
        return 0;
    }
    return -EOPNOTSUPP;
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
    if (vold_namespace(fs))
        return vold_mount(thread, r);
    if (r.rax == 166) return -ENOSYS;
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
    if (!external_storage_source(source) || target != "storage")
        return -EOPNOTSUPP;
    std::shared_ptr<File_object> file;
    if (lookup_file(*fs.root, source.c_str(), file) != -EISDIR ||
        lookup_file(*fs.root, target.c_str(), file) != -EISDIR)
        return -ENOENT;
    fs.binds.emplace_back(target, source);
    return 0;
}
}
