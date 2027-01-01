#pragma once
#include <l4/sys/capability>
#include <l4/sys/cxx/ipc_iface>
#include <l4/sys/cxx/ipc_types>
#include <cstdint>

namespace Storage {
// One mapping may span several dataspaces. Bound each server allocation.
constexpr unsigned Region_bytes = 64U << 20;
constexpr unsigned Buffer_size = 128 * 1024;
constexpr unsigned Path_size = 256;

constexpr unsigned Value_offset = 2 * Path_size;
constexpr unsigned Max_value = 65536;

// Paths occupy the first (and for rename, second) Path_size bytes of the
// channel's dataspace. Read/write and directory replies reuse the same space.
enum class Op : uint32_t {
    Open, Close, Stat, Space, Read, Write, List, Sync, Truncate, Mkdir, Remove, Rename, Update, Lock, Query_lock, Flock,
    GetAttr, SetAttr, RemoveAttr, ListAttr, Unmap, Symlink, Readlink, Prepare
};
enum Flags : uint32_t {
    Read = 1, Write = 2, Create = 4, Exclusive = 8, Directory = 16, Truncate = 32,
    Append = 64, Data_only = 128, No_replace = 256, Exchange = 512,
    Set_mode = 1024, Set_owner = 2048, Sync_write = 4096, Map_shared = 8192
};
enum Lock_type : uint32_t { Shared_lock, Exclusive_lock, Unlock };
struct Range {
    uint64_t start, end;
    uint32_t type, pid;
};
struct Request {
    Range range;
    Op op;
    uint32_t handle, flags, mode, uid, gid, count, nofollow;
    uint64_t offset;
};
struct Attributes {
    uint32_t ino, mode, uid, gid, links;
    uint64_t size, blocks;
    int64_t atime, mtime, ctime;
    uint32_t atime_ns, mtime_ns, ctime_ns;
};
struct Reply {
    Range range;
    uint32_t handle, count;
    uint64_t end;
    Attributes stat;
    uint64_t blocks, free_blocks, nodes, free_nodes;
};
struct Entry {
    uint64_t next;
    uint32_t ino;
    uint8_t type;
    char name[Path_size];
};

// Only the trusted launcher can request a channel rooted at these paths.
struct Scope {
    uint32_t uid, gid, pid, provision;
    char leaf[192];
    uint32_t read_only, by_owner;
    char parents[7][24];
    // Direct children only. Grant read access by file owner and group/mode.
    char shared_files[32];
    uint32_t shared_uid, shared_gid;
};
static_assert(sizeof(Scope) <= 448);

// The public gate only assigns channels. A handle is local to its channel.
struct Factory : L4::Kobject_t<Factory, L4::Kobject, 0x5a78> {
    L4_INLINE_RPC(l4_ret_t, worker, (unsigned index, L4::Ipc::Small_buf slot, L4::Ipc::Snd_fpage &gate));
    L4_INLINE_RPC(l4_ret_t, connect, (L4::Ipc::Small_buf slot, L4::Ipc::Snd_fpage &gate));
    L4_INLINE_RPC(l4_ret_t, restrict_to, (Scope const &scope, L4::Ipc::Small_buf slot,
                                         L4::Ipc::Snd_fpage &gate));
    L4_INLINE_RPC(l4_ret_t, worker_count, (unsigned &count));
    using Rpcs = L4::Typeid::Rpcs<worker_t, connect_t, restrict_to_t, worker_count_t>;
};
// A token names one open description. Redeeming it creates a private
// channel, so concurrent clients never reuse each other's transfer buffers.
constexpr uint32_t File_protocol = 0x5a7a;
struct File_token : L4::Kobject_t<File_token, L4::Kobject, File_protocol> {
    L4_INLINE_RPC(l4_ret_t, acquire, (unsigned pid, Reply &reply, L4::Ipc::Small_buf slot,
                                     L4::Ipc::Snd_fpage &gate));
    using Rpcs = L4::Typeid::Rpcs<acquire_t>;
};

// A view outlives the original FD. Its holder can only map this region,
// flush it, or grant another reference to the same region at fork.
struct Shared_view : L4::Kobject_t<Shared_view, L4::Kobject, 0x5a7b> {
    L4_INLINE_RPC(l4_ret_t, memory, (L4::Ipc::Small_buf slot, L4::Ipc::Snd_fpage &memory));
    L4_INLINE_RPC(l4_ret_t, clone_view, (L4::Ipc::Small_buf slot, L4::Ipc::Snd_fpage &view));
    L4_INLINE_RPC(l4_ret_t, sync, (unsigned release));
    using Rpcs = L4::Typeid::Rpcs<memory_t, clone_view_t, sync_t>;
};

struct Map_view {
    uint32_t token, offset, size;
};
struct Channel : L4::Kobject_t<Channel, L4::Kobject, 0x5a79> {
    L4_INLINE_RPC(l4_ret_t, buffer, (L4::Ipc::Small_buf slot, L4::Ipc::Snd_fpage &memory));
    L4_INLINE_RPC(l4_ret_t, request, (Request const &in, Reply &out));
    L4_INLINE_RPC(l4_ret_t, mapping, (unsigned handle, uint64_t offset, unsigned size, unsigned flags, Map_view &view,
                                     L4::Ipc::Small_buf slot, L4::Ipc::Snd_fpage &memory));
    L4_INLINE_RPC(l4_ret_t, delegate, (unsigned handle, L4::Ipc::Small_buf slot,
                                      L4::Ipc::Snd_fpage &token));
    L4_INLINE_RPC(l4_ret_t, clone_view, (unsigned handle, unsigned token, L4::Ipc::Small_buf slot,
                                        L4::Ipc::Snd_fpage &view));
    using Rpcs = L4::Typeid::Rpcs<buffer_t, request_t, mapping_t, delegate_t, clone_view_t>;
};
}
