#include "server.h"
#include <l4/re/error_helper>
#include "protocol.h"
#include "locks.h"
#include "mapping.h"
#include <l4/re/env>
#include <l4/re/util/object_registry>
#include <l4/re/util/unique_cap>
#include <pthread-l4.h>
#include <sys/stat.h>
#include <array>
#include <cstring>
#include <latch>
#include <list>
#include <map>
#include <mutex>
#include <thread>
#include <chrono>
#include <atomic>

namespace {
using namespace Storage;
using L4::Ipc::Snd_fpage;
using L4Re::Util::make_unique_cap;
using pf2fs::Filesystem;
using pf2fs::File;
using pf2fs::Result;

template<class T> int status(Result<T> const &result)
{
    return result ? 0 : -int(result.error());
}

Attributes attributes(pf2fs::Stat const &s)
{
    return {s.ino, s.mode, s.uid, s.gid, s.links, s.size, s.blocks, s.atime, s.mtime,
            s.ctime, s.atime_nsec, s.mtime_nsec, s.ctime_nsec};
}

struct Volume {
    Filesystem &fs;
    Locks locks;
    std::array<File_bucket, 127> buckets;
    std::atomic<bool> dirty{false};

    // A long-lived server has no unmount on VM shutdown. Flush dirty file
    // pages even when writers close without fsync and memory pressure is low.
    void writeback()
    {
        for (;;) {
            std::this_thread::sleep_for(std::chrono::seconds(30));
            if (!dirty.exchange(false)) continue;
            auto result = fs.checkpoint();
            if (!result) {
                dirty = true;
                printf("f2fs-storage: writeback error=%d\n", int(result.error()));
            }
        }
    }

    File_bucket &bucket(uint32_t ino) { return buckets[ino % buckets.size()]; }
};

struct Open_file {
    File file;
    uint32_t ino, access;
    bool read_only;
};

struct Handle {
    std::shared_ptr<Open_file> opened;
    uint32_t pid;
    unsigned next_mapping = 0;
    std::map<unsigned, std::shared_ptr<Region>> mappings{};
};

struct Worker;
struct Token final : L4::Epiface_t<Token, File_token> {
    Worker &worker;
    std::shared_ptr<Open_file> opened;
    L4Re::Util::Unique_cap<L4::Rcv_endpoint> gate = make_unique_cap<L4::Rcv_endpoint>();

    Token(Worker &worker, std::shared_ptr<Open_file> file)
        : worker(worker), opened(std::move(file)) {}
    ~Token();
    l4_ret_t op_acquire(File_token::Rights, unsigned pid, Reply &reply, Snd_fpage &out);
};

struct View final : L4::Epiface_t<View, Shared_view> {
    Worker &worker;
    std::shared_ptr<Open_file> file;
    std::shared_ptr<Region> region;
    L4Re::Util::Unique_cap<L4::Rcv_endpoint> gate = make_unique_cap<L4::Rcv_endpoint>();

    View(Worker &worker, std::shared_ptr<Open_file> file, std::shared_ptr<Region> region)
        : worker(worker), file(std::move(file)), region(std::move(region)) {}
    ~View() { if (region) flush(true); }

    l4_ret_t op_memory(Shared_view::Rights, Snd_fpage &out)
    {
        if (!region) return -EBADF;
        auto rights = file->access & Write ? L4_CAP_FPAGE_RW : L4_CAP_FPAGE_R;
        out = Snd_fpage(region->memory.get(), rights);
        return 0;
    }
    l4_ret_t op_clone_view(Shared_view::Rights, Snd_fpage &out);
    l4_ret_t op_sync(Shared_view::Rights, unsigned release) { return flush(release); }
    int flush(bool release);
};

struct Session final : L4::Epiface_t<Session, Channel> {
    Worker &worker;
    Volume &volume;
    bool file_only = false;
    L4Re::Util::Unique_cap<L4::Rcv_endpoint> gate = make_unique_cap<L4::Rcv_endpoint>();
    L4Re::Util::Unique_cap<L4Re::Dataspace> memory = make_unique_cap<L4Re::Dataspace>();
    uint8_t *data = nullptr;
    std::map<unsigned, Handle> handles;
    unsigned next = 0;

    Scope scope;
    Session(Worker &worker, Volume &volume, Scope const &scope)
        : worker(worker), volume(volume), scope(scope) {}
    l4_ret_t op_delegate(Channel::Rights, unsigned id, Snd_fpage &out);
    l4_ret_t op_clone_view(Channel::Rights, unsigned id, unsigned token, Snd_fpage &out);

    enum class Access { Package, Read_only, Shared };
    bool allowed(std::string_view path, Request const &request, Access &access) const
    {
        auto op = request.op;
        if (!scope.pid) return true;
        if (path.ends_with("/..") || path.ends_with("/.") || path.contains("/../") ||
            path.contains("/./") || path.contains("//")) return false;
        std::string_view shared = scope.shared_files;
        if (!shared.empty() && path.starts_with(shared)) {
            access = Access::Shared;
            auto file = path.substr(shared.size());
            return !file.empty() && !file.contains('/') && (op == Op::Stat ||
                   (op == Op::Open && !(request.flags & (Write | Create | Truncate))));
        }
        std::string_view leaf = scope.leaf;
        for (unsigned i = 0; i < std::size(scope.parents); ++i) {
            std::string_view parent = scope.parents[i];
            if (parent.empty() || !path.starts_with(parent)) continue;
            auto relative = path.substr(parent.size());
            if (scope.by_owner & (1u << i)) {
                // The trusted service creates these directories. A shared UID
                // can write profiles for each of its packages, never the root.
                auto slash = relative.find('/');
                if (relative.empty() || !slash) return false;
                if (slash == relative.npos) {
                    if (op != Op::Stat) return false;
                    slash = relative.size();
                }
                auto directory = volume.fs.stat(std::string(path.substr(0, parent.size() + slash)));
                return directory && directory->is_directory() && directory->uid == scope.uid;
            }
            if (!relative.starts_with(leaf)) continue;
            if (scope.read_only & (1u << i)) {
                access = Access::Read_only;
                if (op == Op::Open) {
                    if (request.flags & (Write | Create | Truncate)) return false;
                } else if (op != Op::Stat && op != Op::GetAttr && op != Op::ListAttr && op != Op::Readlink)
                    return false;
            }
            if (relative.size() == leaf.size()) {
                if (op == Op::Prepare) return scope.provision & (1u << i);
                return op != Op::Remove && op != Op::Rename && op != Op::Mkdir && op != Op::Symlink;
            }
            if (relative[leaf.size()] == '/') return op != Op::Prepare;
        }
        return false;
    }
    ~Session()
    {
        for (auto &[id, handle] : handles) close(handle);
        if (data)
            L4Re::Env::env()->rm()->detach(data, nullptr);
    }

    l4_ret_t op_buffer(Channel::Rights, Snd_fpage &out)
    {
        if (!data) {
            auto env = L4Re::Env::env();
            if (!memory.is_valid() || env->mem_alloc()->alloc(Buffer_size, memory.get()) < 0)
                return -ENOMEM;
            if (env->rm()->attach(&data, Buffer_size, L4Re::Rm::F::Search_addr | L4Re::Rm::F::RW | L4Re::Rm::F::No_eager_map,
                                  L4::Ipc::make_cap_rw(memory.get())) < 0)
                return -ENOMEM;
        }
        out = Snd_fpage(memory.get(), L4_CAP_FPAGE_RW);
        return 0;
    }

    Result<File> create(pf2fs::PathView path, unsigned type, Request const &in,
                        std::string_view target = {})
    {
        auto file = type == S_IFLNK ? volume.fs.symlink(target, path)
                                    : volume.fs.create(path, type | (in.mode & 07777));
        if (!file) return file;
        pf2fs::AttributeUpdate owner;
        owner.uid = in.uid;
        owner.gid = in.gid;
        auto result = volume.fs.update(*file, owner);
        if (!result) return std::unexpected(result.error());
        if (in.count) {
            auto attr = volume.fs.setxattr(*file, "security.selinux", {data + Value_offset, in.count},
                                          pf2fs::XattrOption::kNone, pf2fs::XattrAccess::kSystem);
            if (!attr) return std::unexpected(attr.error());
        }
        return file;
    }

    bool readable(auto const &stat) const
    {
        return stat.is_regular() && stat.uid == scope.shared_uid && !(stat.mode & 0022) &&
               ((stat.mode & 0004) || (stat.gid == scope.shared_gid && (stat.mode & 0040)));
    }

    int open(pf2fs::PathView path, Request const &in, Reply &out, Access grant = Access::Package)
    {
        if (handles.size() >= 32768) return -EMFILE;
        auto &fs = volume.fs;
        auto file = fs.lookup(path);
        if (in.flags & Create) {
            if (file && (in.flags & Exclusive)) return -EEXIST;
            if (!file && file.error() == std::errc::no_such_file_or_directory) {
                file = create(path, S_IFREG, in);
                if (!file && file.error() == std::errc::file_exists && !(in.flags & Exclusive))
                    file = fs.lookup(path);
            }
        }
        if (!file) return status(file);
        auto stat = file->stat();
        if (grant == Access::Shared && !readable(stat)) return -EACCES;
        if (stat.is_symlink() && (!in.nofollow || (in.flags & (Read | Write | Truncate | Create))))
            return -ELOOP;
        if ((in.flags & Directory) && !stat.is_directory()) return -ENOTDIR;
        if (stat.is_directory() && (in.flags & (Write | Truncate | Create))) return -EISDIR;
        if (!stat.is_directory() && !stat.is_regular() && !stat.is_symlink()) return -EOPNOTSUPP;
        if (!fs.writable() && (in.flags & Write)) return -EROFS;
        if (in.flags & Truncate) {
            auto &bucket = volume.bucket(stat.ino);
            std::lock_guard lock(bucket.mutex);
            auto result = fs.truncate(*file, 0);
            if (!result) return status(result);
            bucket.shrink(stat.ino, 0);
            stat = file->stat();
        }
        while (!++next || handles.count(next)) {}
        auto access = in.flags & (Read | Write | Sync_write | Data_only);
        auto opened = std::make_shared<Open_file>(std::move(*file), stat.ino, access, grant != Access::Package);
        handles.emplace(next, Handle{std::move(opened), scope.pid ? scope.pid : in.range.pid});
        out.handle = next;
        out.stat = attributes(stat);
        return 0;
    }

    int list(Handle &handle, uint64_t start, Reply &out)
    {
        if (!(handle.opened->access & Read)) return -EBADF;
        auto const &directory = handle.opened->file;
        auto stat = directory.stat();
        if (!stat.is_directory()) return -ENOTDIR;
        auto emit = [&](Entry const &entry) {
            std::memcpy(data + out.count++ * sizeof(entry), &entry, sizeof(entry));
        };
        // The first two F2FS slots are reserved for "." and "..".
        if (!start) emit({1, stat.ino, 4, "."});
        if (start < 2) emit({2, stat.parent, 4, ".."});
        std::array<pf2fs::Entry, 128> entries;
        auto count = volume.fs.read_directory(directory, std::max<uint64_t>(start, 2), entries);
        if (!count) return status(count);
        static_assert((entries.size() + 2) * sizeof(Entry) <= Buffer_size);
        for (size_t i = 0; i < *count; ++i) {
            auto const &e = entries[i];
            if (e.name.size() >= Path_size) return -EIO;
            Entry entry{e.next_offset, e.ino, e.type, {}};
            std::memcpy(entry.name, e.name.data(), e.name.size());
            emit(entry);
        }
        return 0;
    }

    int xattr(File const &file, Request const &in, Reply &out)
    {
        using pf2fs::XattrOption;
        constexpr auto access = pf2fs::XattrAccess::kSystem;
        auto &fs = volume.fs;
        char name[Path_size];
        std::memcpy(name, data + Path_size, sizeof(name));
        if (in.op != Op::ListAttr && !std::memchr(name, 0, sizeof(name))) return -ERANGE;
        std::span<uint8_t> value(data + Value_offset, in.count);
        if (in.op == Op::GetAttr || in.op == Op::ListAttr) {
            auto result = in.op == Op::ListAttr ? fs.listxattr(file, value)
                                               : fs.getxattr(file, name, value, access);
            if (result) out.count = *result;
            return status(result);
        }
        if (scope.pid && std::strncmp(name, "user.", 5)) return -EPERM;
        if (in.flags > 2) return -EINVAL;
        auto option = in.op == Op::RemoveAttr ? XattrOption::kRemove :
                      in.flags == 1 ? XattrOption::kCreate :
                      in.flags == 2 ? XattrOption::kReplace : XattrOption::kNone;
        return status(fs.setxattr(file, name, value, option, access));
    }

    // Only an exact provisionable root from the launcher's grant reaches
    // this path. Never follow a link while building its parent directories.
    int prepare(std::string_view path)
    {
        if (!scope.pid) return -EACCES;
        auto &fs = volume.fs;
        auto root = fs.stat(path);
        if (root) return root->is_directory() ? 0 : -ENOTDIR;
        if (root.error() != std::errc::no_such_file_or_directory) return status(root);
        for (auto end = path.find('/', 1); ; end = path.find('/', end + 1)) {
            auto prefix = path.substr(0, end);
            auto dir = fs.stat(prefix);
            if (!dir && dir.error() == std::errc::no_such_file_or_directory) {
                Request request{};
                request.mode = 0755;
                if (end == path.npos) {
                    request.uid = scope.uid;
                    request.gid = scope.gid;
                    request.mode = 0700;
                }
                auto file = create(prefix, S_IFDIR, request);
                if (!file && file.error() != std::errc::file_exists) return status(file);
                dir = fs.stat(prefix);
            }
            if (!dir) return status(dir);
            if (!dir->is_directory()) return -ENOTDIR;
            if (end == path.npos) return 0;
        }
    }

    int named(Request const &in, Reply &out)
    {
        // Never validate a path and subsequently parse it from shared memory again.
        Access grant = Access::Package;
        char names[2][Path_size];
        std::memcpy(names, data, sizeof(names));
        for (unsigned i = 0; i < (in.op == Op::Rename ? 2u : 1u); ++i) {
            if (!std::memchr(names[i], 0, Path_size)) return -ENAMETOOLONG;
            if (names[i][0] != '/') return -EINVAL;
            if (!allowed(names[i], in, grant)) return -EACCES;
        }
        auto &fs = volume.fs;
        auto path = names[0];
        switch (in.op) {
        case Op::Open: return open(path, in, out, grant);
        case Op::Stat: {
            auto stat = fs.stat(path);
            if (stat && grant == Access::Shared && !readable(*stat)) return -EACCES;
            if (stat && stat->is_symlink() && !in.nofollow) return -ELOOP;
            if (stat) out.stat = attributes(*stat);
            return status(stat);
        }
        case Op::Prepare: return prepare(path);
        case Op::Symlink:
            if (!std::memchr(names[1], 0, Path_size)) return -ENAMETOOLONG;
            if (!*names[1]) return -ENOENT;
            return status(create(path, S_IFLNK, in, names[1]));
        case Op::Readlink: {
            auto file = fs.lookup(path);
            if (!file) return status(file);
            auto stat = file->stat();
            if (!stat.is_symlink()) return -EINVAL;
            if (stat.size >= Path_size) return -ENAMETOOLONG;
            auto result = fs.read(*file, 0, {data, Path_size});
            if (!result) return status(result);
            out.count = *result;
            return 0;
        }
        case Op::Mkdir:
            return status(create(path, S_IFDIR, in));
        case Op::Remove:
            return status(fs.remove(path, in.flags & Directory));
        case Op::Rename: {
            auto mode = (in.flags & Exchange) ? pf2fs::RenameMode::kExchange :
                        (in.flags & No_replace) ? pf2fs::RenameMode::kNoReplace : pf2fs::RenameMode::kReplace;
            auto result = fs.rename(path, names[1], mode);
            if (!result || !(in.flags & Sync_write)) return status(result);
            // A file fsync before rename does not persist the new directory entry.
            return status(fs.checkpoint());
        }
        case Op::ListAttr: case Op::GetAttr: case Op::SetAttr: case Op::RemoveAttr:
        case Op::Update:
        case Op::Truncate: {
            auto file = fs.lookup(path);
            if (!file) return status(file);
            if (!in.nofollow && file->stat().is_symlink()) return -ELOOP;
            if (in.op == Op::Update || in.op == Op::Truncate) return update(*file, in);
            return xattr(*file, in, out);
        }
        default: return -EBADF;
        }
    }

    int update(File const &file, Request const &in)
    {
        if (in.op == Op::Truncate) {
            auto ino = file.stat().ino;
            auto &bucket = volume.bucket(ino);
            std::lock_guard lock(bucket.mutex);
            auto result = volume.fs.truncate(file, in.offset);
            if (result) bucket.shrink(ino, in.offset);
            return status(result);
        }
        pf2fs::AttributeUpdate attrs;
        if (in.flags & Set_mode) attrs.mode = in.mode & 07777;
        if (in.flags & Set_owner) {
            if (in.uid != UINT32_MAX) attrs.uid = in.uid;
            if (in.gid != UINT32_MAX) attrs.gid = in.gid;
        }
        return status(volume.fs.update(file, attrs));
    }

    l4_ret_t op_mapping(Channel::Rights, unsigned id, uint64_t offset, unsigned size,
                        unsigned flags, Map_view &view, Snd_fpage &out)
    {
        auto it = handles.find(id);
        if (it == handles.end()) return -EBADF;
        auto &handle = it->second;
        if (!(handle.opened->access & Read) || (flags & Write && !(handle.opened->access & Write))) return -EACCES;
        if (!size || size > 64 * 1024 * 1024 || offset > uint64_t(INT64_MAX) - size ||
            (size | offset) % pf2fs::block_size || !handle.opened->file.stat().is_regular()) return -EINVAL;
        auto &bucket = volume.bucket(handle.opened->ino);
        std::lock_guard lock(bucket.mutex);
        if (flags & ~(Map_shared | Write)) return -EINVAL;
        bool shared = flags & Map_shared;
        std::shared_ptr<Region> region;
        if (shared) {
            bucket.regions.remove_if([](auto const &entry) { return entry.expired(); });
            for (auto const &entry : bucket.regions) {
                auto r = entry.lock();
                if (!r || r->ino != handle.opened->ino || r->offset >= offset + size ||
                    r->offset + r->size <= offset) continue;
                // Return the longest prefix backed by one dataspace. Stop a
                // new allocation at the next existing region.
                if (r->offset > offset) {
                    size = r->offset - offset;
                    continue;
                }
                region = std::move(r);
                break;
            }
        }
        if (!region) {
            region = std::make_shared<Region>();
            if (int error = region->load(volume.fs, handle.opened->file, offset, size)) return error;
            bucket.overlay(handle.opened->ino, offset, region->data, size, false);
            if (shared)
                bucket.regions.push_back(region);
            else if (int error = region->detach_private())
                return error;
        }
        if (shared && (flags & Write)) region->writable = true;
        while (!++handle.next_mapping || handle.mappings.count(handle.next_mapping)) {}
        view = {handle.next_mapping, unsigned(offset - region->offset), unsigned(region->size)};
        handle.mappings.emplace(view.token, region);
        out = Snd_fpage(region->memory.get(), !shared || (flags & Write) ? L4_CAP_FPAGE_RW : L4_CAP_FPAGE_R);
        return 0;
    }

    void close(Handle &handle)
    {
        volume.locks.release(handle.opened->ino, handle.pid, uintptr_t(handle.opened.get()), gate.get());
        if (handle.mappings.empty()) return;
        std::lock_guard lock(volume.bucket(handle.opened->ino).mutex);
        for (auto &[offset, region] : handle.mappings)
            region->flush(volume.fs, handle.opened->file);
        handle.mappings.clear();
    }

    l4_ret_t op_request(Channel::Rights, Request const &in, Reply &out)
    {
        out = {};
        if (!data || in.count > Buffer_size || in.offset > INT64_MAX) return -EINVAL;
        auto &fs = volume.fs;
        if (in.op != Op::Read && in.op != Op::Write && in.count > Max_value) return -E2BIG;
        if (in.op == Op::Space) {
            auto space = fs.space();
            out.blocks = space.blocks;
            out.free_blocks = space.free_blocks;
            out.nodes = space.nodes;
            out.free_nodes = space.free_nodes;
            return 0;
        }
        if (scope.pid) {
            if ((in.op == Op::Mkdir || in.op == Op::Open || in.op == Op::Symlink) &&
                (in.uid != scope.uid || in.gid != scope.gid || in.count)) return -EPERM;
            if (in.op == Op::Update && (in.flags & Set_owner)) return -EPERM;
        }
        if (file_only) {
            if (!in.handle || in.op == Op::Update || in.op == Op::SetAttr || in.op == Op::RemoveAttr)
                return -EACCES;
        }
        if (!in.handle) return named(in, out);
        auto it = handles.find(in.handle);
        if (it == handles.end()) return -EBADF;
        auto &handle = it->second;
        if (handle.opened->read_only && (in.op == Op::Update || in.op == Op::SetAttr ||
            in.op == Op::RemoveAttr || in.op == Op::Open)) return -EACCES;
        switch (in.op) {
        case Op::Open: {
            if (!handle.opened->file.stat().is_directory()) return -ENOTDIR;
            char name[Path_size];
            std::memcpy(name, data, sizeof(name));
            if (!std::memchr(name, 0, sizeof(name))) return -ENAMETOOLONG;
            if (!*name || std::strchr(name, '/') || !std::strcmp(name, "..")) return -EINVAL;
            return open({handle.opened->file, name}, in, out);
        }
        case Op::ListAttr: case Op::GetAttr: case Op::SetAttr: case Op::RemoveAttr:
            return xattr(handle.opened->file, in, out);
        case Op::Lock:
        case Op::Query_lock:
        case Op::Flock: {
            bool flock = in.op == Op::Flock;
            auto range = in.range;
            range.pid = handle.pid;
            if (in.op == Op::Lock &&
                ((range.type == Shared_lock && !(handle.opened->access & Read)) ||
                 (range.type == Exclusive_lock && !(handle.opened->access & Write)))) return -EBADF;
            return volume.locks.apply(handle.opened->ino, flock ? uintptr_t(handle.opened.get()) : handle.pid,
                                      gate.get(), flock, in.op == Op::Query_lock, range, out.range);
        }
        case Op::Unmap: {
            std::lock_guard lock(volume.bucket(handle.opened->ino).mutex);
            if (in.offset > UINT32_MAX) return -EINVAL;
            auto pos = handle.mappings.find(in.offset);
            if (pos == handle.mappings.end()) return -EINVAL;
            auto result = pos->second->flush(fs, handle.opened->file);
            handle.mappings.erase(pos);
            return result;
        }
        case Op::Close:
            close(handle);
            handles.erase(it);
            return 0;
        case Op::Stat:
            out.stat = attributes(handle.opened->file.stat());
            return 0;
        case Op::Read: {
            if (!(handle.opened->access & Read)) return -EBADF;
            auto &bucket = volume.bucket(handle.opened->ino);
            std::shared_lock lock(bucket.mutex);
            auto n = fs.read(handle.opened->file, in.offset, {data, in.count});
            if (n) {
                out.count = *n;
                bucket.overlay(handle.opened->ino, in.offset, data, *n, false);
            }
            return status(n);
        }
        case Op::Write: {
            if (!(handle.opened->access & Write)) return -EBADF;
            auto &bucket = volume.bucket(handle.opened->ino);
            std::lock_guard lock(bucket.mutex);
            auto offset = (in.flags & Append) ? handle.opened->file.stat().size : in.offset;
            auto n = fs.write(handle.opened->file, offset, {data, in.count});
            if (!n) return status(n);
            volume.dirty = true;
            bucket.overlay(handle.opened->ino, offset, data, *n, true);
            if (handle.opened->access & Sync_write) {
                auto sync = fs.sync(handle.opened->file, handle.opened->access & Data_only);
                if (!sync) return status(sync);
            }
            out.count = *n;
            out.end = offset + *n;
            return 0;
        }
        case Op::List: return list(handle, in.offset, out);
        case Op::Sync: {
            auto &bucket = volume.bucket(handle.opened->ino);
            std::lock_guard lock(bucket.mutex);
            int error = bucket.each(handle.opened->ino, [&](Region &r) { return r.flush(fs, handle.opened->file); });
            if (error) return error;
            return status(fs.sync(handle.opened->file, in.flags & Data_only));
        }
        case Op::Truncate:
            if (!(handle.opened->access & Write)) return -EINVAL;
            return update(handle.opened->file, in);
        case Op::Update: return update(handle.opened->file, in);
        default: return -EINVAL;
        }
    }
};

struct Workers {
    Volume volume;
    unsigned count;
    std::array<L4::Cap<void>, Max_channels> gates;
    std::latch ready;
    Workers(Filesystem &fs, unsigned n) : volume{fs, {}, {}}, count(n), ready(n) {}
};

struct Worker final : L4::Epiface_t<Worker, Factory> {
    Workers &pool;
    L4Re::Util::Registry_server<> server;
    std::list<Session> sessions;
    std::list<Token> tokens;
    std::list<View> views;
    L4Re::Util::Unique_cap<L4::Rcv_endpoint> outgoing = make_unique_cap<L4::Rcv_endpoint>();

    explicit Worker(Workers &pool)
        : pool(pool), server(L4::Cap<L4::Thread>(pthread_l4_cap(pthread_self())),
                             L4Re::Env::env()->factory()) {}

    l4_ret_t op_worker(Factory::Rights, unsigned index, Snd_fpage &out)
    {
        out = Snd_fpage(pool.gates[index % pool.count], L4_CAP_FPAGE_RS);
        return 0;
    }

    l4_ret_t op_connect(Factory::Rights, Snd_fpage &out) { return connect({}, out); }

    l4_ret_t op_restrict_to(Factory::Rights, Scope const &scope, Snd_fpage &out)
    {
        if (!scope.pid || !scope.uid) return -EINVAL;
        if (!*scope.leaf || scope.leaf[0] == '.' || !std::memchr(scope.leaf, 0, sizeof(scope.leaf)) ||
            std::strchr(scope.leaf, '/')) return -EINVAL;
        if (!std::memchr(scope.shared_files, 0, sizeof(scope.shared_files))) return -EINVAL;
        for (auto const &parent : scope.parents) {
            if (!*parent) continue;
            if (parent[0] != '/' || !std::memchr(parent, 0, sizeof(parent)) ||
                !std::string_view(parent).ends_with('/')) return -EINVAL;
        }
        return connect(scope, out);
    }

    template<class T> void collect(std::list<T> &objects)
    {
        auto task = L4Re::Env::env()->task();
        for (auto it = objects.begin(); it != objects.end();) {
            if (l4_error(task->cap_valid(it->gate.get())) == 0) {
                server.registry()->unregister_obj(&*it, false);
                it = objects.erase(it);
            } else ++it;
        }
    }

    template<class T> long publish(T &session, Snd_fpage &out)
    {
        auto env = L4Re::Env::env();
        auto task = env->task();
        // Grant the only counted reference to the caller. Keep a weak server
        // binding to detect task death without trusting a client supplied ID.
        if (!outgoing.is_valid() || !session.gate.is_valid() ||
            l4_error(env->factory()->create_gate(outgoing.get(), L4::Cap<L4::Thread>(), 0)) ||
            l4_error(task->map(task, outgoing.get().fpage(L4_CAP_FPAGE_RWS),
                l4_map_obj_control(session.gate.get().cap(), L4_MAP_ITEM_MAP) |
                L4_FPAGE_C_IPCGATE_SVR | L4_FPAGE_C_NO_REF_CNT)) ||
            !server.registry()->register_obj(&session, session.gate.get()).is_valid()) {
            return -EIO;
        }
        out = Snd_fpage(outgoing.get(), L4_CAP_FPAGE_RS, Snd_fpage::Grant);
        return 0;
    }

    long inherit(std::shared_ptr<Open_file> file, std::shared_ptr<Region> region,
                 L4::Cap<void> source, Snd_fpage &out)
    {
        collect(views);
        if (views.size() >= 1024) return -EMFILE;
        auto &view = views.emplace_back(*this, std::move(file), std::move(region));
        long error = publish(view, out);
        if (error) views.pop_back();
        else pool.volume.locks.share(uintptr_t(view.file.get()), source, view.gate.get());
        return error;
    }

    long connect(Scope const &scope, Snd_fpage &out, std::shared_ptr<Open_file> file = {},
                 uint32_t pid = 0, L4::Cap<void> source = L4::Cap<void>())
    {
        collect(tokens);
        collect(views);
        collect(sessions);
        if (sessions.size() >= 1024) return -EMFILE;
        auto &session = sessions.emplace_back(*this, pool.volume, scope);
        if (file) {
            session.file_only = true;
            session.handles.emplace(++session.next, Handle{std::move(file), pid});
        }
        long error = publish(session, out);
        if (error) sessions.pop_back();
        else if (session.file_only)
            pool.volume.locks.share(uintptr_t(session.handles.at(1).opened.get()), source, session.gate.get());
        return error;
    }
};

int View::flush(bool release)
{
    if (!region) return -EBADF;
    auto &volume = worker.pool.volume;
    std::lock_guard lock(volume.bucket(file->ino).mutex);
    int error = region->flush(volume.fs, file->file);
    if (release) {
        volume.locks.release(file->ino, 0, uintptr_t(file.get()), gate.get());
        region.reset();
        file.reset();
    } else if (!error) {
        error = status(volume.fs.sync(file->file, false));
    }
    return error;
}

l4_ret_t View::op_clone_view(Shared_view::Rights, Snd_fpage &out)
{
    if (!region) return -EBADF;
    return worker.inherit(file, region, gate.get(), out);
}

l4_ret_t Session::op_clone_view(Channel::Rights, unsigned id, unsigned token, Snd_fpage &out)
{
    auto it = handles.find(id);
    if (it == handles.end()) return -EBADF;
    auto &handle = it->second;
    auto view = handle.mappings.find(token);
    if (view == handle.mappings.end()) return -EINVAL;
    return worker.inherit(handle.opened, view->second, gate.get(), out);
}

l4_ret_t Session::op_delegate(Channel::Rights, unsigned id, Snd_fpage &out)
{
    auto it = handles.find(id);
    if (it == handles.end()) return -EBADF;
    worker.collect(worker.tokens);
    if (worker.tokens.size() >= 1024) return -EMFILE;
    auto &token = worker.tokens.emplace_back(worker, it->second.opened);
    long error = worker.publish(token, out);
    if (error) worker.tokens.pop_back();
    else volume.locks.share(uintptr_t(token.opened.get()), gate.get(), token.gate.get());
    return error;
}

Token::~Token()
{
    worker.pool.volume.locks.release(opened->ino, 0, uintptr_t(opened.get()), gate.get());
}

l4_ret_t Token::op_acquire(File_token::Rights, unsigned pid, Reply &reply, Snd_fpage &out)
{
    if (!pid) return -EINVAL;
    reply = {};
    reply.handle = 1;
    reply.stat = attributes(opened->file.stat());
    return worker.connect({}, out, opened, pid, gate.get());
}

[[noreturn]] void run(Workers &pool, unsigned index)
{
    Worker worker(pool);
    if (index)
        pool.gates[index] = L4Re::chkcap(worker.server.registry()->register_obj(&worker));
    pool.ready.arrive_and_wait();
    if (!index) {
        pool.gates[0] = L4Re::chkcap(worker.server.registry()->register_obj(&worker, "f2fs"));
        printf("f2fs-storage ready: CPUs=%u recovered=%zu\n", fs::CpuCount(),
               pool.volume.fs.recovered_inodes());
    }
    worker.server.loop();
}
} // namespace

[[noreturn]] void serve_storage(Filesystem &fs)
{
    Workers pool(fs, std::min(fs::CpuCount(), Max_channels));
    std::thread(&Volume::writeback, &pool.volume).detach();
    for (unsigned i = 1; i < pool.count; ++i)
        std::thread(run, std::ref(pool), i).detach();
    run(pool, 0);
}
