#include "task.h"
#include "execution.h"
#include "launch.h"
#include "cgroup.h"
#include "bpf.h"
#include <l4/re/env>
#include "../network/program.h"
#include "../include/credentials.h"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>

namespace Capcomp {
static Bpf_map *map_of(File_description const &file)
{
    auto ops = file.object->ops.get();
    return ops && ops->type == &Bpf_map::tag ? static_cast<Bpf_map *>(ops) : nullptr;
}

long Bpf_map::fork_cap(unsigned flags, File_cap &cap) const
{
    if (!gate.is_valid()) return -EOPNOTSUPP;
    cap = {unsigned(android_setup().index), gate.get().cap(),
           (flags & O_ACCMODE) == O_RDONLY ? L4_CAP_FPAGE_R : L4_CAP_FPAGE_RW};
    return 0;
}

std::shared_ptr<File_ops> restore_map(L4Re::Util::Unique_cap<void> slot)
{
    auto map = std::make_shared<Bpf_map>();
    map->gate = L4Re::Util::Unique_cap<Map_gate>(L4::Cap<Map_gate>(slot.release().cap()));
    unsigned writable;
    if (map->gate->info(map->info, writable) < 0 || map->info.keys > sizeof(Map_bytes)
        || map->info.values > sizeof(Map_bytes)) return {};
    return map;
}

L4Re::Util::Unique_cap<Pins> android_registry()
{
    auto files = L4Re::Env::env()->get_cap<L4Re::Namespace>("linux_files");
    auto registry = L4Re::Util::make_unique_cap<Pins>();
    if (!files.is_valid() || !registry.is_valid() ||
        files->query("sys/fs/bpf/registry", registry.get(), L4Re::Namespace::To_non_blocking) < 0)
        return {};
    return registry;
}

bool android_pin(std::string const &name, Pin &pin)
{
    auto registry = android_registry();
    if (!registry.is_valid()) return false;
    if (name == "sys/fs/bpf" || name == "sys/fs/bpf/net_shared") {
        pin.mode = 0041777;
        return true;
    }
    Pin_name path{};
    if (name.size() >= sizeof(path.text)) return false;
    strcpy(path.text, name.c_str());
    return registry->change(7, path, {}, {}, pin) >= 0;
}

namespace {
enum Command : unsigned { Lookup = 1, Update, Delete, Next, Object_get = 7 };
constexpr unsigned Read_only = 8, Write_only = 16;

// x86-64のunion bpf_attr。未対応の末尾フィールドはゼロの場合だけ受理する。
struct Object { uint64_t path; uint32_t fd, flags; };
struct Element { uint32_t fd, pad; uint64_t key, value, flags; };

long install(Thread_state &thread, std::shared_ptr<Bpf_map> map, unsigned flags)
{
    int fd = thread.files->find_free_fd();
    if (fd < 0)
        return fd;
    auto file = std::make_shared<File_description>();
    file->object = std::make_shared<File_object>();
    file->object->kind = File_object::Kind::External;
    file->object->ops = std::move(map);
    file->flags = flags == Read_only ? O_RDONLY : flags == Write_only ? O_WRONLY : O_RDWR;
    return thread.files->replace(fd, std::move(file), true);
}

long pin_operation(unsigned op, std::string const &name, Pin &pin, std::string const &dest = {})
{
    auto pins = L4Re::Env::env()->get_cap<Pins>("pins");
    if (!pins.is_valid()) return -ENOENT;
    Pin_name a{}, b{};
    if (name.compare(0, 11, "sys/fs/bpf/") || (!dest.empty() && dest.compare(0, 11, "sys/fs/bpf/")))
        return -EXDEV;
    if (name.size() >= sizeof(a.text) || dest.size() >= sizeof(b.text)) return -ENAMETOOLONG;
    strcpy(a.text, name.c_str());
    strcpy(b.text, dest.c_str());
    Pin input = pin;
    return pins->change(op, a, b, input, pin);
}

long open_map(Thread_state &thread, Object const &attr)
{
    if (attr.fd || (attr.flags && attr.flags != Read_only && attr.flags != Write_only))
        return -EINVAL;
    std::string path;
    long error = path_at(thread, AT_FDCWD, attr.path, path);
    if (error < 0)
        return error;
    constexpr char root[] = "sys/fs/bpf/";
    auto ns = L4Re::Env::env()->get_cap<L4Re::Namespace>("bpffs");
    if (path.compare(0, sizeof(root) - 1, root))
        return -ENOENT;

    auto map = std::make_shared<Bpf_map>();
    Pin pin{};
    bool dynamic = L4Re::Env::env()->get_cap<Pins>("pins").is_valid();
    if (dynamic && pin_operation(7, path, pin) < 0) return -ENOENT;
    // SystemServerはCLATのpinを照会できる。TCへの接続権限は付与しない。
    constexpr char clat[] = "sys/fs/bpf/net_shared/prog_clatd_";
    if (!dynamic && !path.compare(0, sizeof(clat) - 1, clat)) {
        if (!android_pin(path, pin) || !pin.program) return -ENOENT;
        map->program = pin.program;
        map->program_type = 3;
        return install(thread, map, Read_only);
    }
    constexpr char prefix[] = "sys/fs/bpf/netd_shared/prog_netd_";
    if (!path.compare(0, sizeof(prefix) - 1, prefix)) {
        // プログラム一覧は管理用に公開したNetwork Taskに限る。
        if (!L4Re::Env::env()->get_cap<void>("bpf_programs").is_valid())
            return -ENOENT;
        for (unsigned i = 0; i < std::size(hooks); ++i) {
            std::string name(hooks[i].section);
            name = name.substr(0, name.find('$'));
            std::replace(name.begin(), name.end(), '/', '_');
            if (path == prefix + name)
                map->program = i + 1;
        }
        if (!map->program || (dynamic && pin.program != map->program))
            return -ENOENT;
    } else {
        map->gate = L4Re::Util::make_unique_cap<Map_gate>();
        if (!map->gate.is_valid())
            return -ENOMEM;
        // Zygote子Taskでは専用のファイルNamespace内の公開Mapだけを検索する。
        auto name = path.c_str() + sizeof(root) - 1;
        if (!ns.is_valid() && !dynamic) {
            ns = L4Re::Env::env()->get_cap<L4Re::Namespace>("linux_files");
            name = path.c_str();
        }
        if (!ns.is_valid() || ns->query(name, map->gate.get(),
                      L4Re::Namespace::To_non_blocking) < 0)
            return -ENOENT;
        unsigned writable;
        if (map->gate->info(map->info, writable) < 0 ||
            !map->info.keys || map->info.keys > sizeof(Map_bytes) || !map->info.values || map->info.values > sizeof(Map_bytes))
            return -EIO;
        if (dynamic && pin.map != map->info.id) return -ENOENT;
        if (attr.flags != Read_only && !writable)
            return -EACCES;
    }
    return install(thread, map, attr.flags);
}
}

long bpf_path(Thread_state &thread, Registers const &r, std::string const &name)
{
    Pin pin{};
    switch (r.rax) {
    case 83: case 258:
        pin.mode = 0040000 | ((r.rax == 83 ? r.rsi : r.rdx) & 0777);
        return pin_operation(6, name, pin);
    case 90: case 268:
        pin.mode = (r.rax == 90 ? r.rsi : r.rdx) & 07777;
        return pin_operation(90, name, pin);
    case 92: case 260:
        pin.uid = r.rax == 92 ? r.rsi : r.rdx;
        pin.gid = r.rax == 92 ? r.rdx : r.r10;
        return pin_operation(92, name, pin);
    case 82: case 264: case 316: {
        if (r.rax == 316 && r.r8 > 1) return -EOPNOTSUPP;
        std::string dest;
        long result = path_at(thread, r.rax == 82 ? AT_FDCWD : int(r.rdx),
                              r.rax == 82 ? r.rsi : r.r10, dest);
        return result < 0 ? result : pin_operation(r.rax == 316 && r.r8 ? 316 : 82, name, pin, dest);
    }
    case 87: case 263: return pin_operation(87, name, pin);
    default: return -EOPNOTSUPP;
    }
}

// attachとqueryは先頭のtarget_fdだけが共通で、同じ位置のフィールドの意味が違う。
struct Hook_attr {
    uint32_t target, program_or_type, type_or_query, flags;
    uint64_t ids;
    uint32_t count, pad;
};

static long program_call(Thread_state &thread, unsigned cmd, Registers const &r, Hook_attr a)
{
    auto dir = thread.files->get(a.target);
    if (!dir) return -EBADF;
    if (dir->object->kind != File_object::Kind::Directory || !cgroup_path(dir->object->path))
        return -EINVAL;
    auto issuer = L4Re::Env::env()->get_cap<Launcher>("launcher");
    if (!issuer.is_valid()) return -EPERM;
    auto path = dir->object->path.substr(strlen("sys/fs/cgroup"));
    Group_path group{};
    if (path.size() >= sizeof(group.text)) return -ENAMETOOLONG;
    strcpy(group.text, path.empty() ? "/" : path.c_str());
    unsigned type = a.type_or_query, id = 0, result = 0;
    if (cmd == 8) {
        auto file = thread.files->get(a.program_or_type);
        if (!file) return -EBADF;
        auto program = map_of(*file);
        if (!program || !(id = program->program) || hooks[id - 1].type != type)
            return -EINVAL;
        if (a.flags) return -EOPNOTSUPP;
    } else if (cmd == 16) {
        type = a.program_or_type;
        if (a.type_or_query > 1) return -EINVAL;
        id = a.type_or_query;
        if (r.rdx < 28 || !thread.process->address_space->writable(r.rsi, 28))
            return -EFAULT;
    }
    long error = issuer->hook(cmd, group, type, id, result);
    if (error < 0) return error;
    if (cmd == 16) {
        auto capacity = a.count;
        a.count = result ? 1 : 0;
        a.flags = 0;
        Guest_access access(*thread.process->address_space);
        if (!access.copy_out(r.rsi, &a, 28)) return -EFAULT;
        if (result && a.ids) {
            if (!capacity) return -ENOSPC;
            if (!access.store(a.ids, result)) return -EFAULT;
        }
    }
    return 0;
}

static long object_info(Thread_state &thread, Registers const &r)
{
    struct Info { unsigned fd, length; uint64_t data; };
    auto &space = *thread.process->address_space;
    if (r.rdx < sizeof(Info) || !space.writable(r.rsi, sizeof(Info))) return -EFAULT;
    Info attr;
    if (!Guest_access(space).load(r.rsi, attr)) return -EFAULT;
    auto file = thread.files->get(attr.fd);
    if (!file) return -EBADF;
    auto map = map_of(*file);
    if (!map || !map->btf.empty()) return -EINVAL;
    auto length = std::min<size_t>(attr.length, sizeof(Map_info));
    if (!space.writable(attr.data, length)) return -EFAULT;
    Map_info info = map->info;
    if (map->program) {
        info = {map->program_type, map->program, 0, 0, 0, 0};
        auto pins = L4Re::Env::env()->get_cap<Pins>("pins");
        if (pins.is_valid() && pins->lengths(map->program, info.limit, info.flags) < 0)
            return -EIO;
    }
    Guest_access access(space);
    attr.length = length;
    if (!access.copy_out(attr.data, &info, length)
        || !access.store(r.rsi + offsetof(Info, length), attr.length))
        return -EFAULT;
    return 0;
}

static long load_program(Thread_state &thread, uint8_t const *bytes, unsigned size)
{
    auto &space = *thread.process->address_space;
    auto pins = L4Re::Env::env()->get_cap<Pins>("pins");
    if (!pins.is_valid()) return -EPERM;
    struct Load { unsigned type, count; uint64_t instructions; } a{};
    memcpy(&a, bytes, std::min<size_t>(size, sizeof(a)));
    if (!a.count || a.count > 65536) return -EINVAL;
    if (!space.readable(a.instructions, a.count * 8)) return -EFAULT;
    unsigned candidates = ~0U;
    for (unsigned i = 0; i < a.count;) {
        Instructions code{};
        unsigned n = std::min<unsigned>(a.count - i, std::size(code.words));
        if (!Guest_access(space).copy_in(code.words, a.instructions + i * 8, n * 8)) return -EFAULT;
        for (unsigned j = 0; j < n; ++j) {
            auto &word = code.words[j];
            if ((word & 0xf0ff) != 0x1018) continue;
            auto file = thread.files->get(word >> 32);
            if (!file || !map_of(*file) || !map_of(*file)->gate.is_valid()) return -EBADF;
            word = uint32_t(word) | (uint64_t(map_of(*file)->info.id) << 32);
        }
        unsigned matches = 0;
        long result = pins->match(a.count, i, candidates, code, matches);
        if (result < 0 || !matches) return -EINVAL;
        candidates = matches;
        i += n;
    }
    auto map = std::make_shared<Bpf_map>();
    // IPv4/IPv6で命令列が同じ場合も接続先は別。expected_attach_typeを優先する。
    unsigned expected = 0;
    if (size >= 72) memcpy(&expected, bytes + 68, sizeof(expected));
    if (expected) {
        for (unsigned i = 0; i < std::size(hooks); ++i)
            if (hooks[i].type != expected) candidates &= ~(1u << i);
    }
    if (!candidates) return -EINVAL;
    map->program = __builtin_ffs(candidates);
    map->candidates = candidates;
    map->program_type = a.type;
    return install(thread, map, Read_only);
}

static long pin_object(Thread_state &thread, uint8_t const *bytes, unsigned size)
{
    Object a{};
    memcpy(&a, bytes, std::min<size_t>(size, sizeof(a)));
    std::string path;
    auto err = path_at(thread, AT_FDCWD, a.path, path);
    if (err < 0) return err;
    auto file = thread.files->get(a.fd);
    if (!file) return -EBADF;
    auto obj = map_of(*file);
    if (!obj || (!obj->gate.is_valid() && !obj->program) || a.flags) return -EINVAL;
    if (obj->candidates && (obj->candidates & (obj->candidates - 1))) {
        for (unsigned i = 0; i < std::size(hooks); ++i) {
            if (!(obj->candidates & (1u << i))) continue;
            std::string section(hooks[i].section);
            std::replace(section.begin(), section.end(), '/', '_');
            if (path.size() >= section.size() && !path.compare(path.size()-section.size(), section.size(), section))
                obj->program = i + 1;
        }
    }
    Pin pin{obj->info.id, obj->program, 0600, 0, 0};
    return pin_operation(6, path, pin);
}

static long load_btf(Thread_state &thread, uint8_t const *bytes, unsigned size)
{
    auto &space = *thread.process->address_space;
    if (!L4Re::Env::env()->get_cap<void>("bpf_loader").is_valid()) return -EPERM;
    struct Btf { uint64_t data, log; unsigned length; } a{};
    memcpy(&a, bytes, std::min<size_t>(size, sizeof(a)));
    if (a.length < 24 || a.length > 1024 * 1024) return -EINVAL;
    auto map = std::make_shared<Bpf_map>();
    map->btf.resize(a.length);
    if (!Guest_access(space).copy_in(map->btf.data(), a.data, a.length)) return -EFAULT;
    struct Header { uint16_t magic; uint8_t version, flags; unsigned size, types, type_len, strings, str_len; } h;
    memcpy(&h, map->btf.data(), sizeof(h));
    if (h.magic != 0xeb9f || h.version != 1 || h.flags || h.size < sizeof(h) ||
        uint64_t(h.size) + h.types + h.type_len > a.length ||
        uint64_t(h.size) + h.strings + h.str_len > a.length) return -EINVAL;
    return install(thread, map, Read_only);
}

static long create_map(Thread_state &thread, uint8_t const *bytes, unsigned size)
{
    auto ns = L4Re::Env::env()->get_cap<L4Re::Namespace>("bpf_loader");
    if (ns.is_valid() && size >= 60 && bytes[28]) {
        struct Definition {
            uint32_t type, keys, values, limit, flags, inner, numa;
            char name[16];
            uint32_t ifindex, btf, key_type, value_type;
        } def;
        memcpy(&def, bytes, sizeof(def));
        if (def.name[15] || def.inner || def.numa || def.ifindex) return -EINVAL;
        if (def.btf) {
            auto file = thread.files->get(def.btf);
            if (!file || !map_of(*file) || map_of(*file)->btf.empty()) return -EBADF;
        }
        auto map = std::make_shared<Bpf_map>();
        map->gate = L4Re::Util::make_unique_cap<Map_gate>();
        if (!map->gate.is_valid()) return -ENOMEM;
        if (ns->query(def.name, map->gate.get(), L4Re::Namespace::To_non_blocking) < 0)
            return -ENOENT;
        unsigned writable;
        auto &info = map->info;
        if (map->gate->info(info, writable) < 0 || !writable) return -EPERM;
        if (def.type != info.type || def.keys != info.keys || def.values != info.values ||
            def.limit != info.limit || def.flags != info.flags) return -EINVAL;
        return install(thread, map, 0);
    }
    for (size_t i = 20; i < size; ++i)
        if (bytes[i]) return -E2BIG;
    // netdは起動時に一時的なARRAYを作り、書き込み権限を確かめる。pin済みMapと区別する。
    if (!L4Re::Env::env()->get_cap<void>("bpf_programs").is_valid()) return -EPERM;
    struct Create { unsigned type, keys, values, limit, flags; } a{};
    memcpy(&a, bytes, std::min<size_t>(size, sizeof(a)));
    if (a.type != 2 || a.flags) return -EOPNOTSUPP;
    if (a.keys != 4 || !a.values || a.values > sizeof(Map_bytes) || !a.limit) return -EINVAL;
    auto memory = thread.process->address_space->memory;
    if (!memory.is_valid()) return -EACCES;
    size_t stride = (a.values + 7u) & ~7u;
    size_t bytes_needed = l4_round_page(stride * a.limit);
    if (bytes_needed > thread.process->memlock[0]) return -ENOMEM;
    static unsigned id = 0x80000000;
    auto map = std::make_shared<Bpf_map>();
    map->info = {a.type, id++, a.keys, a.values, a.limit, 0};
    map->stride = stride;
    map->array = std::make_unique<Local_dataspace>();
    if (map->array->allocate(bytes_needed, memory) < 0) return -ENOMEM;
    return install(thread, map, 0);
}

long bpf_call(Thread_state &thread, Registers const &r)
{
    unsigned cmd = r.rdi, size = r.rdx;
    if (size > 4096) return -E2BIG;
    auto &space = *thread.process->address_space;
    uint8_t bytes[4096];
    if (!Guest_access(space).copy_in(bytes, r.rsi, size)) return -EFAULT;
    size_t used;
    switch (cmd) {
    case 0: return create_map(thread, bytes, size);
    case 5: return load_program(thread, bytes, size);
    case 6: return pin_object(thread, bytes, size);
    case 15: return object_info(thread, r);
    case 18: return load_btf(thread, bytes, size);
    case Lookup: case Update: case Delete: case Next: used = sizeof(Element); break;
    case Object_get: used = sizeof(Object); break;
    case 8: case 9: used = 16; break;
    case 16: used = 28; break;
    default: return -ENOSYS;
    }
    for (size_t i = used; i < size; ++i)
        if (bytes[i]) return -E2BIG;
    if (cmd == 8 || cmd == 9 || cmd == 16) {
        Hook_attr attr{};
        memcpy(&attr, bytes, std::min<size_t>(size, sizeof(attr)));
        return program_call(thread, cmd, r, attr);
    }
    if (cmd == Object_get) {
        Object attr{};
        memcpy(&attr, bytes, std::min<size_t>(size, sizeof(attr)));
        return open_map(thread, attr);
    }
    Element attr{};
    memcpy(&attr, bytes, std::min<size_t>(size, sizeof(attr)));
    // 外部MapへのIPC中にfdが閉じられても、取得済みのオブジェクトを保持する。
    auto file = thread.files->share(attr.fd);
    if (!file)
        return -EBADF;
    auto map = map_of(*file);
    if (!map || !map->btf.empty() || map->program || (cmd != Update && attr.flags) || (cmd == Delete && attr.value))
        return -EINVAL;
    bool write = cmd == Update || cmd == Delete;
    if ((file->flags & O_ACCMODE) == (write ? O_RDONLY : O_WRONLY))
        return -EPERM;

    Map_bytes key{}, value{};
    if (cmd != Next || attr.key) {
        if (!Guest_access(space).copy_in(key.data, attr.key, map->info.keys))
            return -EFAULT;
    }
    unsigned index = 0;
    memcpy(&index, key.data, sizeof(index));
    if (map->array) {
        if (cmd == Delete) return -EINVAL;
        if (cmd != Next && index >= map->info.limit) return cmd == Update ? -E2BIG : -ENOENT;
    }
    if (cmd == Delete) {
        State_release unlock;
        return map->gate->erase(key);
    }
    if (cmd == Update) {
        if (!Guest_access(space).copy_in(value.data, attr.value, map->info.values))
            return -EFAULT;
        if (map->array) {
            if (attr.flags > 2) return -EINVAL;
            if (attr.flags == 1) return -EEXIST;
            memcpy(map->array->data + index * map->stride, value.data, map->info.values);
            return 0;
        }
        State_release unlock;
        return map->gate->update(key, value, attr.flags);
    }

    unsigned length = cmd == Next ? map->info.keys : map->info.values;
    if (!space.writable(attr.value, length))
        return -EFAULT;
    if (map->array) {
        if (cmd == Next) {
            index = !attr.key || index >= map->info.limit ? 0 : index + 1;
            if (index == map->info.limit) return -ENOENT;
            memcpy(value.data, &index, sizeof(index));
        } else memcpy(value.data, map->array->data + index * map->stride, length);
        return Guest_access(space).copy_out(attr.value, value.data, length) ? 0 : -EFAULT;
    }
    long result;
    {
        State_release unlock;
        result = cmd == Next ? map->gate->next(!attr.key, key, value) : map->gate->lookup(key, value);
    }
    if (!result && !Guest_access(space).copy_out(attr.value, value.data, length))
        return -EFAULT;
    return result;
}

long bpf_fcntl(Thread_state &thread, Registers &r)
{
    auto file = thread.files->get(r.rdi);
    if (r.rsi != 37 || !file || !map_of(*file)) return linux_syscall(thread, r);
    auto address = r.rdx;
    auto map = map_of(*file);
    if (!map || !map->btf.empty() || map->program) return -EINVAL;
    struct flock lock;
    if (!Guest_access(*thread.process->address_space).load(address, lock)) return -EFAULT;
    if (lock.l_whence != SEEK_SET || lock.l_pid || lock.l_start < 0 || lock.l_len < 0)
        return -EINVAL;
    if (lock.l_type != F_UNLCK && lock.l_type != F_WRLCK && lock.l_type != F_RDLCK)
        return -EINVAL;
    for (unsigned i = thread.files->next_open(); i < Nr_open; i = thread.files->next_open(i + 1)) {
        auto other = thread.files->get(i);
        if (!other || other == file) continue;
        auto peer = map_of(*other);
        if (!peer || peer->info.id != map->info.id || peer->lock == F_UNLCK) continue;
        if (lock.l_type != F_UNLCK && (peer->lock == F_WRLCK || lock.l_type == F_WRLCK))
            return -EAGAIN;
    }
    map->lock = lock.l_type;
    return 0;
}
}
