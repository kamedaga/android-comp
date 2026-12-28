#pragma once
#include <l4/sys/cxx/ipc_iface>
#include <l4/sys/capability>
#include <cstdint>

namespace Capcomp {
// netd.oの全キー・値がUTCBに収まる。ゲストのポインタはTask間で渡さない。
struct Map_bytes { uint8_t data[56]; };

struct Map_info { unsigned type, id, keys, values, limit, flags; };

struct Map_gate : L4::Kobject_t<Map_gate, L4::Kobject, 0x5a72> {
    L4_INLINE_RPC(l4_ret_t, info, (Map_info &info, unsigned &writable));
    L4_INLINE_RPC(l4_ret_t, lookup, (Map_bytes const &key, Map_bytes &value));
    L4_INLINE_RPC(l4_ret_t, update, (Map_bytes const &key, Map_bytes const &value, uint64_t flags));
    L4_INLINE_RPC(l4_ret_t, erase, (Map_bytes const &key));
    L4_INLINE_RPC(l4_ret_t, next, (unsigned first, Map_bytes const &key, Map_bytes &next_key));
    using Rpcs = L4::Typeid::Rpcs<info_t, lookup_t, update_t, erase_t, next_t>;
};

struct Pin_name { char text[112]; };
struct Pin {
    unsigned map, program, mode, uid, gid;
};
struct Instructions { uint64_t words[40]; };
struct Pins : L4::Kobject_t<Pins, L4::Kobject, 0x5a73> {
    L4_INLINE_RPC(l4_ret_t, change, (unsigned op, Pin_name const &name, Pin_name const &dest,
                                    Pin const &value, Pin &out));
    L4_INLINE_RPC(l4_ret_t, match, (unsigned length, unsigned offset, unsigned candidates,
                                   Instructions const &code, unsigned &matches));
    L4_INLINE_RPC(l4_ret_t, lengths, (unsigned program, unsigned &jit, unsigned &translated));
    L4_INLINE_RPC(l4_ret_t, synchronize, ());
    using Rpcs = L4::Typeid::Rpcs<change_t, match_t, lengths_t, synchronize_t>;
};
}
