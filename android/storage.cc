#include "storage.h"
#include "launch.h"
#include "execution.h"
#include "pipe.h"
#include "../include/app_storage.h"
#include <l4/re/env>
#include <l4/util/util.h>
#include "bpf.h"
#include "lifecycle.h"
#include <algorithm>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>

namespace Capcomp {
namespace {
using namespace Storage;
constexpr unsigned F2fs_magic = 0xf2f52010;
L4::Cap<Storage::Factory> storage_factory()
{
    static auto gate = L4Re::Env::env()->get_cap<Storage::Factory>("f2fs");
    return gate;
}

L4::Cap<Channel> app_channel()
{
    static auto gate = L4Re::Env::env()->get_cap<Channel>("app_storage");
    return gate;
}

std::string &app_package()
{
    static std::string name;
    return name;
}

struct Connection {
    L4Re::Util::Unique_cap<Channel> gate = L4Re::Util::make_unique_cap<Channel>();
    Local_dataspace buffer;
    pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;

    long connect(unsigned index)
    {
        auto worker = L4Re::Util::make_unique_cap<Storage::Factory>();
        if (!worker.is_valid() || !gate.is_valid() || !buffer.cap.is_valid()) return -ENOMEM;
        L4::Ipc::Snd_fpage item;
        long error;
        if (app_channel().is_valid()) {
            auto task = L4Re::Env::env()->task();
            error = l4_error(task->map(task, app_channel().fpage(L4_CAP_FPAGE_RS), gate.get().snd_base()));
            if (error < 0) return error;
        } else {
            error = storage_factory()->worker(index, L4::Ipc::Small_buf(worker.get().cap()), item);
            if (error < 0 || !item.cap_received()) return error < 0 ? error : -EIO;
            error = worker->connect(L4::Ipc::Small_buf(gate.get().cap()), item);
            if (error < 0 || !item.cap_received()) return error < 0 ? error : -EIO;
        }
        return attach();
    }

    long attach()
    {
        L4::Ipc::Snd_fpage item;
        long error = gate->buffer(L4::Ipc::Small_buf(buffer.cap.get().cap()), item);
        if (error < 0 || !item.cap_received()) return error < 0 ? error : -EIO;
        // Most channels start with a path lookup. Fault in the rest on demand.
        using F = L4Re::Rm::F;
        buffer.size = Buffer_size;
        return L4Re::Env::env()->rm()->attach(&buffer.data, buffer.size,
            F::Search_addr | F::RW | F::No_eager_map, L4::Ipc::make_cap_rw(buffer.cap.get()));
    }

    // Drop Files before waiting for another user of this dataspace. Callers
    // pin the file description and copy guest arguments before releasing it.
    struct Lock {
        State_release release;
        pthread_mutex_t &mutex;
        explicit Lock(Connection &connection) : mutex(connection.mutex) { pthread_mutex_lock(&mutex); }
        ~Lock() { pthread_mutex_unlock(&mutex); }
    };

    static char const *path(std::string const &name)
    {
        return name == "data" ? "/" : name.c_str() + 4;
    }

    // Only probe components after lookup actually hit a link or a non-directory.
    // Readlink overwrites the first path slot, leaving xattrs and labels intact.
    long expand(std::string &name, bool final)
    {
        for (auto end = name.find('/', 5); ; end = name.find('/', end + 1)) {
            bool last = end == name.npos;
            if (last && !final) return 0;
            auto prefix = name.substr(0, end);
            if (storage_path(prefix)) {
                Request request{};
                request.op = Op::Readlink;
                Reply reply{};
                auto text = reinterpret_cast<char *>(buffer.data);
                std::strcpy(text, path(prefix));
                long error = gate->request(request, reply);
                if (!error) {
                    if (!reply.count || reply.count >= Path_size) return -EIO;
                    std::string_view target(text, reply.count);
                    std::string result;
                    if (target.front() != '/') result = prefix.substr(0, prefix.rfind('/'));
                    while (!target.empty()) {
                        auto slash = target.find('/');
                        auto part = target.substr(0, slash);
                        if (part == "..") {
                            if (result.find('/') == result.npos) return -EACCES;
                            result.resize(result.rfind('/'));
                        } else if (!part.empty() && part != ".") {
                            if (!result.empty()) result += '/';
                            result.append(part);
                            if (result == "data/data") result = "data/user/0";
                        }
                        if (slash == target.npos) break;
                        target.remove_prefix(slash + 1);
                    }
                    if (!last) result.append(name, end);
                    if (result.size() >= Path_size) return -ENAMETOOLONG;
                    if (!storage_path(result)) return -EACCES;
                    name = std::move(result);
                    return 1;
                }
                if (error != -EINVAL) return error;
            }
            if (last) return 0;
        }
    }

    long paths(Request request, Reply &reply, std::string name, std::string dest = {})
    {
        if (name.size() >= Path_size || dest.size() >= Path_size) return -ENAMETOOLONG;
        for (unsigned depth = 0; ; ++depth) {
            auto first = request.handle ? name.c_str() + name.rfind('/') + 1 : path(name);
            std::strcpy(reinterpret_cast<char *>(buffer.data), first);
            if (!dest.empty())
                std::strcpy(reinterpret_cast<char *>(buffer.data + Path_size),
                            request.op == Op::Symlink ? dest.c_str() : path(dest));
            long error = gate->request(request, reply);
            if (error != -ENOTDIR && (error != -ELOOP || request.nofollow)) return error;
            if (depth >= 40) return -ELOOP;
            long result = expand(name, error == -ELOOP);
            if (!result && request.op == Op::Rename) result = expand(dest, false);
            if (result <= 0) return result ? result : error;
            request.handle = 0;
        }
    }

    long named(Request request, Reply &reply, std::string const &name,
               std::string const &dest = {}, std::string label = {})
    {
        Lock lock(*this);
        if (label.size() > Max_value) return -E2BIG;
        request.count = label.size();
        if (!label.empty()) std::memcpy(buffer.data + Value_offset, label.data(), label.size());
        return paths(request, reply, name, dest);
    }

};

// The Files lock protects lazy creation. Different opens can run on different
// workers, while dup shares the original channel, handle and position.
long connection(std::shared_ptr<Connection> &out)
{
    static std::vector<std::shared_ptr<Connection>> pool;
    static unsigned next;
    if (pool.empty()) {
        unsigned count = 1;
        // Restricted applications receive only their own channel, never the factory.
        if (!app_channel().is_valid()) {
            long error = storage_factory()->worker_count(count);
            if (error < 0) return error;
            if (!count) return -EIO;
        }
        pool.resize(count);
    }
    unsigned index = next++ % pool.size();
    if (!pool[index]) {
        auto link = std::make_shared<Connection>();
        long error = link->connect(index);
        if (error < 0) return error;
        pool[index] = std::move(link);
    }
    out = pool[index];
    return 0;
}

void fill_stat(Attributes const &s, Linux_stat &stat)
{
    stat.device = F2fs_magic;
    stat.inode = s.ino;
    stat.links = s.links;
    stat.mode = s.mode;
    stat.uid = s.uid;
    stat.gid = s.gid;
    stat.size = s.size;
    stat.block_size = Page_size;
    stat.blocks = s.blocks * (Page_size / 512);
    stat.access_time = s.atime;
    stat.access_nsec = s.atime_ns;
    stat.modify_time = s.mtime;
    stat.modify_nsec = s.mtime_ns;
    stat.change_time = s.ctime;
    stat.change_nsec = s.ctime_ns;
}

// Keep the handle alive across close and partial munmap. The last mapping
// releases the server-side view even when the initial descriptor is gone.
struct Mapped_file final : File_mapping {
    std::shared_ptr<File_ops> owner;
    std::shared_ptr<Connection> link;
    unsigned handle, token;
    bool shared;

    long call(Op op)
    {
        Request in{};
        in.op = op;
        in.handle = handle;
        in.offset = token;
        Reply out{};
        return link->gate->request(in, out);
    }
    uint32_t shared_protocol() const override { return shared ? File_protocol : 0; }
    long clone_view(l4_cap_idx_t slot) override
    {
        L4::Ipc::Snd_fpage item;
        long error = link->gate->clone_view(handle, token, L4::Ipc::Small_buf(slot), item);
        return error < 0 || item.cap_received() ? error : -EIO;
    }
    long sync() override { return shared ? call(Op::Sync) : 0; }
    ~Mapped_file() { if (owner) call(Op::Unmap); }
};

struct Inherited_view final : File_mapping {
    L4Re::Util::Unique_cap<Shared_view> gate;

    explicit Inherited_view(L4Re::Util::Unique_cap<void> cap)
        : gate(L4::Cap<Shared_view>(cap.release().cap())) {}
    ~Inherited_view() { gate->sync(1); }
    uint32_t shared_protocol() const override { return File_protocol; }
    long sync() override { return gate->sync(0); }
    long clone_view(l4_cap_idx_t slot) override
    {
        L4::Ipc::Snd_fpage item;
        long error = gate->clone_view(L4::Ipc::Small_buf(slot), item);
        return error < 0 || item.cap_received() ? error : -EIO;
    }
};

long restore_storage_mapping(Memory_backing &backing, L4Re::Util::Unique_cap<void> slot)
{
    auto view = std::make_shared<Inherited_view>(std::move(slot));
    backing.cap = L4Re::Util::make_unique_cap<L4Re::Dataspace>();
    if (!backing.cap.is_valid()) return -ENOMEM;
    L4::Ipc::Snd_fpage item;
    long result = view->gate->memory(L4::Ipc::Small_buf(backing.cap.get().cap()), item);
    if (result < 0 || !item.cap_received()) return result < 0 ? result : -EIO;
    backing.mapped_file = std::move(view);
    return 0;
}

struct Remote final : File_ops, std::enable_shared_from_this<Remote> {
    static inline char tag;
    std::shared_ptr<Connection> link;
    unsigned handle, mode_bits;
    Code_policy code_policy = Code_policy::Rewrite;
    L4Re::Util::Unique_cap<File_token> token;
    long delegate(File_description &, l4_cap_idx_t) override;

    Remote(std::shared_ptr<Connection> link, Reply const &reply)
        : File_ops(&tag), link(std::move(link)), handle(reply.handle), mode_bits(reply.stat.mode) {}
    void descriptor_closed() override
    {
        // A POSIX lock is released by closing any alias, even if dup keeps the handle alive.
        Request request{};
        request.op = Op::Lock;
        request.handle = handle;
        request.range = {0, UINT64_MAX, Unlock, 0};
        Reply reply{};
        link->gate->request(request, reply);
    }
    ~Remote()
    {
        Request request{};
        request.op = Op::Close;
        request.handle = handle;
        Reply reply{};
        link->gate->request(request, reply);
    }
    long mode() const override { return mode_bits; }
    unsigned fs_type() const override { return F2fs_magic; }
    unsigned events() override { return Ready_read | Ready_write; }
    long stat(Linux_stat &stat) override
    {
        Request request{};
        request.op = Op::Stat;
        request.handle = handle;
        Reply reply{};
        State_release release;
        long error = link->gate->request(request, reply);
        if (!error) fill_stat(reply.stat, stat);
        return error;
    }
    long read(Thread_state &thread, Registers const &r) override { return transfer(thread, r); }
    long write(Thread_state &thread, Registers const &r) override { return transfer(thread, r); }
    long map(Thread_state &, Map_request) override;
    long transfer(Thread_state &, Registers const &);
    long list(File_description &, Address_space &, Registers const &);
    long seek(File_description &, Registers const &);
};

long Remote::delegate(File_description &file, l4_cap_idx_t memory)
{
    if (file.flags & Linux_o_path) return -EOPNOTSUPP;
    if (delegation.protocol) return 0;
    auto cap = L4Re::Util::make_unique_cap<File_token>();
    if (!cap.is_valid()) return -ENOMEM;
    if (!file.shared_offset) {
        auto shared = std::make_shared<Shared_offset>();
        if (shared->page.allocate(Page_size, L4::Cap<L4Re::Mem_alloc>(memory)) < 0) return -ENOMEM;
        // Remote の read/write、seek、getdents はすべて Position_lock を取る。
        // 同じファイル記述の位置だけ引き継ぎ、別の FD の通信とは競合させない。
        std::lock_guard lock(file.position_mutex);
        shared->value().offset = file.offset;
        shared->value().flags = file.flags;
        file.shared_offset = std::move(shared);
    }
    L4::Ipc::Snd_fpage item;
    long error = link->gate->delegate(handle, L4::Ipc::Small_buf(cap.get().cap()), item);
    if (error < 0 || !item.cap_received()) return error < 0 ? error : -EIO;
    token = std::move(cap);
    delegation = {File_protocol, token.get().cap()};
    return 0;
}

long receive_storage(File_description &file, l4_cap_idx_t slot, uint32_t pid)
{
    auto link = std::make_shared<Connection>();
    if (!link->gate.is_valid() || !link->buffer.cap.is_valid()) return -ENOMEM;
    Reply reply{};
    L4::Ipc::Snd_fpage item;
    auto token = L4::Cap<File_token>(slot);
    long error = token->acquire(pid, reply, L4::Ipc::Small_buf(link->gate.get().cap()), item);
    if (error < 0 || !item.cap_received()) return error < 0 ? error : -EIO;
    if (S_ISDIR(reply.stat.mode) != (file.object->kind == File_object::Kind::Directory))
        return -EINVAL;
    if ((error = link->attach()) < 0) return error;
    file.object->inode = reply.stat.ino;
    file.object->ops = std::make_shared<Remote>(link, reply);
    return 0;
}

// dex2oat の OAT .text には分岐変位・RIP 相対・OatQuickMethodHeader の
// 長さに 0f 05 が現れる。全出現箇所が既知のパターンに一致する場合だけ許可する。
static bool verify_oat_false_positives(Guest_mapping const &part)
{
    unsigned char *view = nullptr;
    size_t off = part.backing->pool_offset + part.offset;
    size_t sz = part.mapped_size();
    if (!sz) return false;
    long rc = L4Re::Env::env()->rm()->attach(&view, sz,
        L4Re::Rm::F::R | L4Re::Rm::F::Search_addr | L4Re::Rm::F::No_eager_map,
        L4::Ipc::make_cap(part.backing->dataspace(), L4_CAP_FPAGE_R), off);
    if (rc < 0) return false;
    rc = part.backing->dataspace()->map_region(off, L4Re::Dataspace::F::R,
        reinterpret_cast<uintptr_t>(view), reinterpret_cast<uintptr_t>(view) + sz);
    bool ok = rc >= 0;
    if (ok) {
        size_t hits = 0;
        for (size_t i = 0; i + 1 < sz; ++i) {
            if (view[i] != 0x0f || view[i + 1] != 0x05) continue;
            ++hits;
            bool jcc = i >= 2 && view[i - 2] == 0x0f && view[i - 1] >= 0x80 && view[i - 1] <= 0x8f
                       && i + 3 < sz && view[i + 2] == 0x00 && view[i + 3] == 0x00;
            bool jmp = i >= 1 && view[i - 1] == 0xe9
                       && i + 3 < sz && view[i + 2] == 0x00 && view[i + 3] == 0x00;
            bool mov_imm = i >= 3 && view[i - 3] == 0xc7 && (view[i - 2] & 0xc0) == 0x40
                           && i + 3 < sz && view[i + 2] == 0x00 && view[i + 3] == 0x00;
            bool mov_rip3 = i >= 3 && view[i - 3] == 0x8b
                            && (view[i - 2] == 0x05 || view[i - 2] == 0x0d || view[i - 2] == 0x15
                                || view[i - 2] == 0x1d || view[i - 2] == 0x35 || view[i - 2] == 0x3d)
                            && i + 2 < sz && view[i + 2] <= 0x04;
            bool mov_rip2 = i >= 2 && view[i - 2] == 0x8b
                            && (view[i - 1] == 0x05 || view[i - 1] == 0x0d || view[i - 1] == 0x15
                                || view[i - 1] == 0x1d || view[i - 1] == 0x35 || view[i - 1] == 0x3d)
                            && i + 3 < sz && view[i + 3] <= 0x04;
            bool oat_hdr = i + 6 < sz && view[i + 2] == 0x00
                           && view[i + 3] == 0x48 && view[i + 4] == 0x85
                           && view[i + 5] == 0x84 && view[i + 6] == 0x24;
            if (!(jcc || jmp || mov_imm || mov_rip3 || mov_rip2 || oat_hdr)) {
                ok = false;
                break;
            }
        }
        ok = ok && hits > 0;
    }
    if (L4Re::Env::env()->rm()->detach(view, nullptr) < 0)
        return false;
    return ok;
}

long Remote::map(Thread_state &thread, Map_request request)
{
    auto address = request.address;
    auto size = request.size;
    auto flags = request.flags;
    auto offset = request.offset;
    auto shared = request.shared;
    auto open_flags = request.open_flags;
    if (open_flags & Linux_o_path) return -EBADF;
    if (!S_ISREG(mode_bits)) return -ENODEV;
    if ((flags & PF_X) && (shared || (flags & PF_W))) return -EACCES;
    bool writable = (open_flags & 3) == O_RDWR;
    if ((open_flags & 3) == O_WRONLY || (shared && !writable && (flags & PF_W))) return -EACCES;
    if (size > INT64_MAX || offset > INT64_MAX - size) return -ENOMEM;
    auto &space = *thread.process->address_space;
    if (space.arena(address, size).reserve() < 0) return -ENOMEM;
    unsigned rights = shared ? unsigned(Map_shared) : 0;
    if (shared && writable) rights |= Write;
    std::vector<Guest_mapping> parts;
    for (size_t done = 0; done < size;) {
        auto backing = std::make_shared<Memory_backing>();
        backing->cap = L4Re::Util::make_unique_cap<L4Re::Dataspace>();
        if (!backing->cap.is_valid()) return -ENOMEM;
        Map_view region{};
        L4::Ipc::Snd_fpage item;
        long error;
        {
            State_release release;
            error = link->gate->mapping(handle, offset + done,
                                        std::min<size_t>(size - done, Region_bytes), rights, region,
                                        L4::Ipc::Small_buf(backing->cap.get().cap()), item);
        }
        if (error < 0 || !item.cap_received()) return error < 0 ? error : -EIO;
        auto view = std::make_shared<Mapped_file>();
        view->owner = shared_from_this();
        view->link = link;
        view->handle = handle;
        view->token = region.token;
        view->shared = shared;
        if (region.offset >= region.size || region.offset > offset + done ||
            (region.size | region.offset) % Page_size) return -EIO;
        backing->mapped_file = std::move(view);
        backing->file = true;
        backing->size = region.size;
        backing->read_only = shared && !writable;
        size_t length = std::min<size_t>(size - done, region.size - region.offset);
        Guest_mapping part{address + done, length, region.offset, flags, std::move(backing)};
        part.file_base = offset + done - region.offset;
        // The storage server already gives MAP_PRIVATE a new, unpublished
        // dataspace. It never joins the shared cache or participates in writeback.
        if (flags & PF_X) {
            // A new snapshot must be checked even if inode and mtime match a prior mmap.
            error = prepare_executable(space, part, true, false, 0, code_policy);
            if (error == -ENOEXEC && code_policy == Code_policy::Verify_only
                && verify_oat_false_positives(part)) {
                part.prepared = true;
                error = 0;
            }
            if (error < 0) return error;
        }
        parts.push_back(std::move(part));
        done += length;
    }
    if (long error = request.revalidate(space)) return error;
    if (request.address != address) {
        for (auto &part : parts)
            part.address = request.address + (part.address - address);
        address = request.address;
    }
    // Publish the entire range in one edit, including MAP_FIXED replacement.
    auto edit = space.mappings.replace(address, size);
    auto insert = edit.next.begin();
    if (insert != edit.next.end() && insert->address < address) ++insert;
    edit.next.insert(insert, parts.begin(), parts.end());
    long error = change_mappings(space, address, size, std::move(edit), request.fixed);
    return error < 0 ? -ENOMEM : long(address);
}

long Remote::transfer(Thread_state &thread, Registers const &r)
{
    auto file = thread.files->share(uint32_t(r.rdi));
    if (!file || file->object->ops.get() != this) return -EBADF;
    unsigned flags = file->status_flags();
    bool writing = r.rax == 1 || r.rax == 18 || r.rax == 20;
    bool positioned = r.rax == 17 || r.rax == 18;
    if ((flags & Linux_o_path) || (flags & 3) == (writing ? O_RDONLY : O_WRONLY)) return -EBADF;
    if (S_ISDIR(mode_bits)) return -EISDIR;
    if (positioned && r.r10 > INT64_MAX) return -EINVAL;
    auto &space = *thread.process->address_space;
    Io_vector single{r.rsi, r.rdx};
    Io_vector const *vectors = &single;
    size_t count = 1;
    std::vector<Io_vector> storage;
    if (r.rax == 19 || r.rax == 20) {
        if (r.rdx > 1024) return -EINVAL;
        count = r.rdx;
        storage.resize(count);
        if (!Guest_access(space).copy_in(storage.data(), r.rsi, count * sizeof(Io_vector)))
            return -EFAULT;
        vectors = storage.data();
    }
    uint64_t total = 0;
    for (size_t i = 0; i < count; ++i) {
        if (vectors[i].size > LONG_MAX - total) return -EINVAL;
        total += vectors[i].size;
    }

    Connection::Lock lock(*link);
    Position_lock offset_lock(*file);
    if (!offset_lock) return -EAGAIN;
    auto &position = file->position();
    Request request{};
    request.op = writing ? Op::Write : Op::Read;
    request.handle = handle;
    request.offset = positioned ? r.r10 : position;
    if (writing && (flags & O_APPEND)) request.flags = Append;
    long done = 0;
    for (size_t i = 0; i < count; ++i) {
        auto vector = vectors[i];
        while (vector.size) {
            request.count = std::min<uint64_t>(vector.size, Buffer_size);
            if (writing && !Guest_access(space).copy_in(link->buffer.data, vector.base, request.count))
                return done ? done : -EFAULT;
            Reply reply{};
            long error = link->gate->request(request, reply);
            if (error < 0) return done ? done : error;
            if (reply.count > request.count) return done ? done : -EIO;
            if (!writing && !Guest_access(space).copy_out(vector.base, link->buffer.data, reply.count))
                return done ? done : -EFAULT;
            request.offset = writing ? reply.end : request.offset + reply.count;
            if (!positioned) position = request.offset;
            done += reply.count;
            if (reply.count < request.count) return done;
            vector.base += reply.count;
            vector.size -= reply.count;
        }
    }
    return done;
}

long Remote::seek(File_description &file, Registers const &r)
{
    Connection::Lock lock(*link);
    Position_lock offset_lock(file);
    if (!offset_lock) return -EAGAIN;
    auto &position = file.position();
    uint64_t base;
    switch (int(r.rdx)) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = position; break;
    case SEEK_END: {
        Request request{};
        request.op = Op::Stat;
        request.handle = handle;
        Reply reply{};
        long error = link->gate->request(request, reply);
        if (error < 0) return error;
        base = reply.stat.size;
        break;
    }
    default: return -EINVAL;
    }
    if (r.rsi > INT64_MAX ? 0 - r.rsi > base : r.rsi > INT64_MAX - base) return -EINVAL;
    position = base + r.rsi;
    return position;
}

long Remote::list(File_description &file, Address_space &space, Registers const &r)
{
    if (!S_ISDIR(mode_bits)) return -ENOTDIR;
    Connection::Lock lock(*link);
    Position_lock offset_lock(file);
    if (!offset_lock) return -EAGAIN;
    auto &position = file.position();
    Request request{};
    request.op = Op::List;
    request.handle = handle;
    request.offset = position;
    Reply reply{};
    long error = link->gate->request(request, reply);
    if (error < 0) return error;
    if (reply.count > Buffer_size / sizeof(Storage::Entry)) return -EIO;
    struct Dirent {
        uint64_t ino, next;
        uint16_t length;
        uint8_t type;
        char name[Path_size];
    };
    size_t used = 0;
    for (unsigned i = 0; i < reply.count; ++i) {
        Storage::Entry entry;
        std::memcpy(&entry, link->buffer.data + i * sizeof(entry), sizeof(entry));
        auto length = strnlen(entry.name, Path_size);
        if (length == Path_size) return -EIO;
        size_t bytes = (offsetof(Dirent, name) + length + 8) & ~size_t(7);
        if (bytes > r.rdx - used) return used ? long(used) : -EINVAL;
        if (entry.next <= position) return -EIO;
        Dirent dirent{entry.ino, entry.next, uint16_t(bytes), entry.type, {}};
        std::memcpy(dirent.name, entry.name, length);
        if (!Guest_access(space).copy_out(r.rsi + used, &dirent, bytes)) return used ? long(used) : -EFAULT;
        position = entry.next;
        used += bytes;
    }
    return used;
}

long file_lock(Thread_state &thread, Registers &r)
{
    bool whole = r.rax == 73;
    if (!whole && r.rsi != F_GETLK && r.rsi != F_SETLK && r.rsi != F_SETLKW)
        return bpf_fcntl(thread, r);
    auto file = thread.files->share(uint32_t(r.rdi));
    if (!file || !file->object->ops || file->object->ops->type != &Remote::tag)
        return linux_syscall(thread, r);
    if (file->flags & Linux_o_path) return -EBADF;
    auto &remote = static_cast<Remote &>(*file->object->ops);
    auto &space = *thread.process->address_space;
    Request request{};
    request.handle = remote.handle;
    bool wait = false;
    struct flock lock{};
    if (whole) {
        request.op = Op::Flock;
        wait = !(r.rsi & 4);
        unsigned action = r.rsi & ~4u;
        if (action != 1 && action != 2 && action != 8) return -EINVAL;
        request.range = {0, UINT64_MAX, action == 1 ? Shared_lock : action == 2 ? Exclusive_lock : Unlock, 0};
    } else {
        if (!Guest_access(space).load(r.rdx, lock)) return -EFAULT;
        if (lock.l_type != F_RDLCK && lock.l_type != F_WRLCK && lock.l_type != F_UNLCK)
            return -EINVAL;
        if (r.rsi == F_GETLK && lock.l_type == F_UNLCK) return -EINVAL;
        request.op = r.rsi == F_GETLK ? Op::Query_lock : Op::Lock;
        wait = r.rsi == F_SETLKW;
        Registers seek{};
        seek.rdx = lock.l_whence;
        int64_t base = 0;
        if (lock.l_whence == SEEK_CUR) {
            base = remote.seek(*file, seek);
            if (base < 0) return base;
        } else if (lock.l_whence == SEEK_END) {
            Linux_stat stat{};
            if (long error = remote.stat(stat)) return error;
            base = stat.size;
        } else if (lock.l_whence != SEEK_SET) return -EINVAL;
        int64_t start, end = INT64_MAX;
        if (__builtin_add_overflow(base, lock.l_start, &start) ||
            (lock.l_len && __builtin_add_overflow(start, lock.l_len, &end))) return -EOVERFLOW;
        if (end < start) std::swap(start, end);
        if (start < 0) return -EINVAL;
        request.range = {uint64_t(start), lock.l_len ? uint64_t(end) : UINT64_MAX,
                         uint32_t(lock.l_type), 0};
    }
    Reply reply{};
    for (;;) {
        long error;
        {
            State_release release;
            error = remote.link->gate->request(request, reply);
            if (error == -EAGAIN && wait) l4_sleep(1);
        }
        if (error != -EAGAIN || !wait) {
            if (error < 0 || request.op != Op::Query_lock) return error;
            lock.l_type = reply.range.type;
            if (lock.l_type != F_UNLCK) {
                lock.l_whence = SEEK_SET;
                lock.l_start = reply.range.start;
                lock.l_len = reply.range.end == UINT64_MAX ? 0 : reply.range.end - reply.range.start;
                lock.l_pid = reply.range.pid;
            }
            return Guest_access(space).store(r.rdx, lock) ? 0 : -EFAULT;
        }
        if (thread.process->group_exiting || signal_ready(thread)) return -EINTR;
    }
}

static long storage_space(Thread_state &thread, uint64_t address, Remote *remote)
{
    std::shared_ptr<Connection> link;
    long error = 0;
    if (remote) link = remote->link;
    else error = connection(link);
    if (error < 0) return error;
    Request request{};
    request.op = Op::Space;
    Reply reply{};
    {
        State_release release;
        error = link->gate->request(request, reply);
    }
    if (error < 0) return error;
    Linux_statfs stat{};
    stat.type = F2fs_magic;
    stat.block_size = stat.fragment_size = Page_size;
    stat.name_length = 255;
    stat.blocks = reply.blocks;
    stat.blocks_free = stat.blocks_available = reply.free_blocks;
    stat.files = reply.nodes;
    stat.files_free = reply.free_nodes;
    return Guest_access(*thread.process->address_space).store(address, stat) ? 0 : -EFAULT;
}

long descriptor(Thread_state &thread, Registers &r)
{
    auto file = thread.files->share(uint32_t(r.rdi));
    auto ops = file ? file->object->ops.get() : nullptr;
    if (!ops || ops->type != &Remote::tag) return linux_syscall(thread, r);
    auto &remote = *static_cast<Remote *>(ops);
    if (r.rax == 138) return storage_space(thread, r.rsi, &remote);
    if (file->flags & Linux_o_path) return -EBADF;
    Request request{};
    request.handle = remote.handle;
    switch (r.rax) {
    case 8: return remote.seek(*file, r);
    case 17: case 18: case 19: case 20: return remote.transfer(thread, r);
    case 217: return remote.list(*file, *thread.process->address_space, r);
    case 74: case 75:
        request.op = Op::Sync;
        if (r.rax == 75) request.flags = Data_only;
        break;
    case 77:
        request.op = Op::Truncate;
        request.offset = r.rsi;
        break;
    case 91:
        request.op = Op::Update;
        request.flags = Set_mode;
        request.mode = r.rsi;
        break;
    case 93:
        request.op = Op::Update;
        request.flags = Set_owner;
        request.uid = r.rsi;
        request.gid = r.rdx;
        break;
    default: return -EOPNOTSUPP;
    }
    State_release release;
    Reply reply{};
    return remote.link->gate->request(request, reply);
}

long truncate_path(Thread_state &thread, Registers &r)
{
    std::string name;
    long result = path_at(thread, AT_FDCWD, r.rdi, name);
    if (result < 0) return result;
    if (!storage_path(name)) return linux_syscall(thread, r);
    return storage_change(thread, r, name);
}
} // namespace

long storage_xattr(Thread_state &thread, Registers &r, std::string const &path)
{
    auto &space = *thread.process->address_space;
    Request request{};
    std::shared_ptr<Connection> link;
    std::shared_ptr<File_description> file;
    if (path.empty()) {
        file = thread.files->share(uint32_t(r.rdi));
        if (!file || (file->flags & Linux_o_path)) return -EBADF;
        auto ops = file->object->ops.get();
        if (!ops || ops->type != &Remote::tag) return linux_syscall(thread, r);
        auto &remote = *static_cast<Remote *>(ops);
        link = remote.link;
        request.handle = remote.handle;
    } else {
        if (path.size() >= Path_size) return -ENAMETOOLONG;
        if (long error = connection(link)) return error;
    }
    request.op = r.rax <= 190 ? Op::SetAttr : r.rax <= 193 ? Op::GetAttr :
                 r.rax <= 196 ? Op::ListAttr : Op::RemoveAttr;
    bool list = request.op == Op::ListAttr;
    char key[Path_size]{};
    if (!list) {
        long result = guest_path(space, r.rsi, key);
        if (result < 0) return result;
    }
    if (request.op == Op::SetAttr || request.op == Op::RemoveAttr) {
        if (std::strncmp(key, "user.", 5) && thread.process->identity.uid.effective)
            return -EPERM;
    }
    if (request.op == Op::SetAttr) {
        if (r.r8 > 2) return -EINVAL;
        if (r.r10 > Max_value) return -E2BIG;
        request.flags = r.r8;
    }
    if (request.op != Op::RemoveAttr)
        request.count = std::min<uint64_t>(list ? r.rdx : r.r10, Max_value);
    Connection::Lock lock(*link);
    auto data = link->buffer.data;
    request.nofollow = (r.rax - 188) % 3 == 1;
    std::memcpy(data + Path_size, key, sizeof(key));
    auto value = data + Value_offset;
    if (request.op == Op::SetAttr && request.count &&
        !Guest_access(space).copy_in(value, r.rdx, request.count)) return -EFAULT;
    Reply reply{};
    long error = request.handle ? link->gate->request(request, reply) : link->paths(request, reply, path);
    if (error < 0) return error;
    if (request.count && reply.count) {
        if (reply.count > request.count) return -ERANGE;
        if (!Guest_access(space).copy_out(list ? r.rsi : r.rdx, value, reply.count)) return -EFAULT;
    }
    return reply.count;
}

static long xattr_syscall(Thread_state &thread, Registers &r)
{
    if ((r.rax - 188) % 3 == 2) return storage_xattr(thread, r, {});
    std::string path;
    long result = path_at(thread, AT_FDCWD, r.rdi, path, (r.rax - 188) % 3 == 0);
    if (result < 0) return result;
    if (!storage_path(path)) return linux_syscall(thread, r);
    return storage_xattr(thread, r, path);
}

long storage_symlink(Thread_state &thread, Registers const &r, std::string const &name)
{
    char target[Path_size];
    long error = guest_path(*thread.process->address_space, r.rdi, target);
    if (error < 0) return error;
    std::shared_ptr<Connection> link;
    if ((error = connection(link)) < 0) return error;
    Request request{};
    request.op = Op::Symlink;
    request.uid = thread.process->identity.uid.effective;
    request.gid = thread.process->identity.gid.effective;
    Reply reply{};
    return link->named(request, reply, name, target, thread.creation_xattr.second);
}

static long readlink_syscall(Thread_state &thread, Registers &r)
{
    bool at = r.rax == 267;
    std::string name;
    long error = path_at(thread, at ? int32_t(r.rdi) : AT_FDCWD, at ? r.rsi : r.rdi, name, false);
    if (error < 0 || !storage_path(name)) return linux_syscall(thread, r);
    int size = at ? r.r10 : r.rdx;
    if (size <= 0) return -EINVAL;
    std::shared_ptr<Connection> link;
    if ((error = connection(link)) < 0) return error;
    auto &space = *thread.process->address_space;
    Connection::Lock lock(*link);
    Request request{};
    request.op = Op::Readlink;
    Reply reply{};
    error = link->paths(request, reply, name);
    if (error < 0) return error;
    auto count = std::min<unsigned>(size, reply.count);
    if (!Guest_access(space).copy_out(at ? r.rdx : r.rsi, link->buffer.data, count)) return -EFAULT;
    return count;
}

void register_storage()
{
    // Binder may deliver a file to a task with no mounted volume.
    android_setup().file_protocol = File_protocol;
    android_setup().file_receivers.push_back({File_protocol, receive_storage, true});
    android_setup().restore_mapping = restore_storage_mapping;
    register_syscall(72, file_lock, State_domain::Files);
    register_syscall(73, file_lock, State_domain::Files);
    if (storage_factory().is_valid())
        android_setup().inherited.push_back({"f2fs", L4_CAP_FPAGE_RS});
    for (auto number : {8, 17, 19, 20, 138, 217})
        register_syscall(number, descriptor, State_domain::Files);
    for (auto number : {18, 74, 75, 77, 91, 93})
        register_syscall(number, descriptor);
    register_syscall(76, truncate_path);
    register_syscall(89, readlink_syscall, State_domain::Files);
    register_syscall(267, readlink_syscall, State_domain::Files);
    for (auto number : {188, 189, 190, 193, 194, 195, 196, 197, 198, 199})
        register_syscall(number, xattr_syscall);
}

bool storage_enabled() { return storage_factory().is_valid() || app_channel().is_valid(); }

bool use_app_storage(std::string const &package)
{
    if (!app_channel().is_valid()) return false;
    auto &name = app_package();
    if (name.empty()) name = package;
    return name == package;
}

long prepare_external(std::string const &name, unsigned uid, unsigned gid, bool files)
{
    std::shared_ptr<Connection> link;
    long error = connection(link);
    if (error < 0) return error;
    Request request{};
    Reply reply{};
    request.op = Op::Prepare;
    error = link->named(request, reply, name);
    if (error < 0 || !files) return error;
    request.op = Op::Mkdir;
    request.uid = uid;
    request.gid = gid;
    request.mode = 0700;
    for (auto dir : {"/cache", "/files"}) {
        error = link->named(request, reply, name + dir);
        if (error && error != -EEXIST && error != -EROFS) return error;
    }
    return 0;
}

std::string profile_mirror(std::string const &name)
{
    static constexpr std::pair<std::string_view, std::string_view> roots[] = {
        {"data_mirror/cur_profiles/0/", "data/misc/profiles/cur/0/"},
        {"data_mirror/ref_profiles/", "data/misc/profiles/ref/"},
    };
    for (auto [source, target] : roots) {
        if (name.compare(0, source.size(), source)) continue;
        auto leaf = name.substr(source.size());
        if (!leaf.empty() && leaf.find('/') == leaf.npos) return std::string(target) + leaf;
    }
    return {};
}

bool storage_path(std::string const &name)
{
    if (app_channel().is_valid()) {
        auto const &package = app_package();
        if (package.empty()) return false;
        if (name.compare(0, 5, "data/")) return false;
        // The storage task checks ownership, including packages sharing a UID.
        if (!name.compare(4, sizeof(Dex_cache) - 1, Dex_cache) ||
            !name.compare(4, sizeof(Current_profiles) - 1, Current_profiles)) return true;
        for (std::string_view parent : App_parents) {
            if (name.compare(4, parent.size(), parent) != 0) continue;
            auto start = 4 + parent.size();
            auto end = start + package.size();
            return !name.compare(start, package.size(), package) &&
                   (name.size() == end || name[end] == '/');
        }
        return false;
    }
    // vold's mount tree is a per-namespace view, never persistent storage.
    if (name == "data/misc/vold/mnt" || !name.compare(0, 19, "data/misc/vold/mnt/")) return false;
    return storage_enabled() && (name == "data" || !name.compare(0, 5, "data/"));
}

long storage_open(Thread_state &thread, Registers const &args, std::string const &name)
{
    unsigned flags = args.rdx;
    if ((flags & 3) == 3) return -EINVAL;
    if (flags & Linux_o_path) flags &= Linux_o_path | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
    if ((flags & O_DIRECTORY) && (flags & O_CREAT)) return -EINVAL;

    Request request{};
    request.op = Op::Open;
    request.range.pid = thread.process->pid;
    request.mode = args.r10 & ~thread.filesystem->umask;
    request.uid = thread.process->identity.uid.effective;
    request.gid = thread.process->identity.gid.effective;
    if (flags & O_DSYNC) {
        request.flags |= Sync_write;
        if ((flags & O_SYNC) != O_SYNC) request.flags |= Data_only;
    }
    if (!(flags & Linux_o_path)) {
        if ((flags & 3) != O_WRONLY) request.flags |= Read;
        if ((flags & 3) != O_RDONLY) request.flags |= Write;
    }
    // Profile Saver and profman close files without fsync. Commit their writes
    // before ART can publish a reference profile or the VM can be stopped.
    if ((request.flags & Write) && name.rfind("data/misc/profiles/", 0) == 0)
        request.flags |= Sync_write;
    request.nofollow = flags & O_NOFOLLOW;
    if (flags & O_DIRECTORY) request.flags |= Directory;
    if (flags & O_CREAT) request.flags |= Create;
    if (flags & O_EXCL) request.flags |= Exclusive;
    if (flags & O_TRUNC) request.flags |= Truncate;

    // Single-component openat uses the open directory, even after rename.
    std::shared_ptr<Connection> link;
    auto parent = thread.files->share(uint32_t(args.rdi));
    if (parent && parent->object->ops && parent->object->ops->type == &Remote::tag) {
        auto prefix = parent->object->path + "/";
        if (name.compare(0, prefix.size(), prefix) == 0 &&
            name.find('/', prefix.size()) == name.npos) {
            auto &dir = static_cast<Remote &>(*parent->object->ops);
            link = dir.link;
            request.handle = dir.handle;
        }
    }
    if (!link) {
        long result = connection(link);
        if (result < 0) return result;
    }
    Reply reply{};
    long error = link->named(request, reply, name, {},
                             flags & O_CREAT ? thread.creation_xattr.second : std::string{});
    if (error < 0) return error;
    auto file = std::make_shared<File_description>();
    file->object = std::make_shared<File_object>();
    file->object->kind = S_ISDIR(reply.stat.mode) ? File_object::Kind::Directory : File_object::Kind::External;
    auto remote = std::make_shared<Remote>(link, reply);
    // dex2oat never emits syscalls. Reject ambiguous code and let ART fall
    // back instead of changing bytes that may be data inside an instruction.
    if (name.rfind("data/dalvik-cache/", 0) == 0)
        remote->code_policy = Code_policy::Verify_only;
    file->object->ops = std::move(remote);
    file->object->path = name;
    file->object->inode = reply.stat.ino;
    file->flags = flags & (3 | O_APPEND | O_NONBLOCK | O_SYNC | Linux_o_path | O_DIRECTORY);
    return thread.files->install(std::move(file), flags & O_CLOEXEC);
}

long storage_stat(std::string const &name, Linux_stat &stat, bool nofollow)
{
    std::shared_ptr<Connection> link;
    long error = connection(link);
    if (error < 0) return error;
    Request request{};
    request.op = Op::Stat;
    request.nofollow = nofollow;
    Reply reply{};
    error = link->named(request, reply, name);
    if (error < 0) return error;
    fill_stat(reply.stat, stat);
    return 1;
}

long storage_space(Thread_state &thread, uint64_t address)
{
    return storage_space(thread, address, nullptr);
}

long storage_change(Thread_state &thread, Registers const &r, std::string const &name)
{
    bool at = r.rax >= 258;
    bool rename = r.rax == 82 || r.rax == 264 || r.rax == 316;
    std::string dest;
    if (rename) {
        long result = path_at(thread, at ? int32_t(r.rdx) : AT_FDCWD, at ? r.r10 : r.rsi, dest, false);
        if (result < 0) return result;
        if (storage_path(name) != storage_path(dest)) return -EXDEV;
    }
    if (!storage_path(name)) return -ENOSYS;
    Request request{};
    switch (r.rax) {
    case 83: case 258:
        request.op = Op::Mkdir;
        request.uid = thread.process->identity.uid.effective;
        request.gid = thread.process->identity.gid.effective;
        request.mode = (at ? r.rdx : r.rsi) & ~thread.filesystem->umask;
        break;
    case 87: case 84: case 263:
        request.op = Op::Remove;
        if (r.rax == 84 || (at && r.rdx == AT_REMOVEDIR)) request.flags = Directory;
        break;
    case 82: case 264: case 316:
        request.op = Op::Rename;
        // artd installs the completed temporary files with rename(2).
        if (dest.rfind("data/dalvik-cache/", 0) == 0 || dest.rfind("data/misc/profiles/ref/", 0) == 0)
            request.flags |= Sync_write;
        if (r.rax == 316) {
            if (r.r8 > 2) return -EINVAL;
            if (r.r8 == 1) request.flags = No_replace;
            if (r.r8 == 2) request.flags = Exchange;
        }
        break;
    case 76:
        request.op = Op::Truncate;
        request.offset = r.rsi;
        break;
    case 90: case 268:
        request.op = Op::Update;
        request.flags = Set_mode;
        request.mode = at ? r.rdx : r.rsi;
        break;
    case 92: case 260:
        request.op = Op::Update;
        request.flags = Set_owner;
        request.uid = at ? r.rdx : r.rsi;
        request.gid = at ? r.r10 : r.rdx;
        break;
    default: return -EOPNOTSUPP;
    }
    std::shared_ptr<Connection> link;
    long error = connection(link);
    if (error < 0) return error;
    Reply reply{};
    return link->named(request, reply, name, dest,
                       request.op == Op::Mkdir ? thread.creation_xattr.second : std::string{});
}
} // namespace Capcomp
