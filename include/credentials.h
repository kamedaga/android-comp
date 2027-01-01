#pragma once
#include "../capcomp/include/process_ids.h"
#include <cstring>
#include <l4/sys/capability>
#include <l4/sys/cxx/ipc_iface>
#include <l4/sys/cxx/ipc_types>

namespace Capcomp {
enum class Group_op : unsigned { Membership, Inspect, Child, Member, Create, Remove, Move };
enum Group_flags : unsigned { Populated = 1, Can_move = 2 };
// ソケット生成時の所属は、生成元の終了後も最後の FD が閉じるまで参照する。
enum Socket_group_op : unsigned { Hold_group = 256, Lookup_group, Release_group };
struct Group_path { char text[192]; };
// system_server が指定したアプリ名。Launcher がアプリ専用ストレージの範囲を決める。
struct App_name { char text[192]; };
enum class App_domain : unsigned { Default, Platform, Privileged };

struct Identity {
    unsigned uid, pid;
    char context[128];
};

// 自分の識別子は発行窓口のgateで決まる。引数で指定できるのは通信相手だけ。
struct Launcher : L4::Kobject_t<Launcher, L4::Kobject, 0x5a68> {
    L4_INLINE_RPC(l4_ret_t, identify, (unsigned &owner));
    L4_INLINE_RPC(l4_ret_t, outgoing, (unsigned target, unsigned hardware, L4::Ipc::Small_buf slot,
                                      L4::Ipc::Snd_fpage &gate));
    L4_INLINE_RPC(l4_ret_t, incoming, (unsigned source, unsigned hardware, Identity &identity,
                                      L4::Ipc::Small_buf slot, L4::Ipc::Snd_fpage &gate));
    L4_INLINE_RPC(l4_ret_t, specialize, (unsigned group, unsigned id, App_name &app));
    L4_INLINE_RPC(l4_ret_t, self, (unsigned &pid, unsigned &uid));
    L4_INLINE_RPC(l4_ret_t, group, (unsigned op, Group_path const &path, unsigned arg,
                                   Group_path &reply, unsigned &flags));
    L4_INLINE_RPC(l4_ret_t, hook, (unsigned command, Group_path const &path, unsigned type,
                                  unsigned id, unsigned &result));
    L4_INLINE_RPC(l4_ret_t, allocate_id, (Id_kind kind, unsigned &id));
    L4_INLINE_RPC(l4_ret_t, retire_id, (unsigned id));
    using Rpcs = L4::Typeid::Rpcs<identify_t, outgoing_t, incoming_t, specialize_t, self_t, group_t, hook_t,
                                 allocate_id_t, retire_id_t>;
};

// system_serverの起動要求と親Zygoteの応答を照合する。子のLauncher窓口からは呼べない。
struct App_issuer : L4::Kobject_t<App_issuer, L4::Kobject, 0x5a6a> {
    L4_INLINE_RPC(l4_ret_t, prepare, (unsigned uid, unsigned gid, App_domain domain, App_name const &app, unsigned &ticket));
    L4_INLINE_RPC(l4_ret_t, finish, (unsigned ticket, unsigned pid));
    using Rpcs = L4::Typeid::Rpcs<prepare_t, finish_t>;
};

// Launcher が子へ直接配置した初期オブジェクト。親に返すのは名前だけ。
struct Spawn_reply {
    unsigned owner, uid;
    uint16_t inherit_suspend, signal_manager;
    unsigned count;
    struct Entry { char name[16]; } caps[27];

    // Native_task の標準 allocator と同じスロットを使い、他の名前は標準領域の後に置く。
    static unsigned slot_for(char const *name, unsigned index)
    {
        return !std::strcmp(name, "linux_memory") ? 0x11000 : 0x14000 + index * L4_CAP_OFFSET;
    }
};
static_assert(sizeof(Spawn_reply) <= 448);
constexpr l4_addr_t Child_utcb = 0xb3000000;

// 子Taskを生成できるのは、この窓口を別途受け取った親だけ。
struct Spawner : L4::Kobject_t<Spawner, L4::Kobject, 0x5a69> {
    L4_INLINE_RPC(l4_ret_t, spawn, (unsigned pid, Spawn_reply &reply, L4::Ipc::Small_buf slot,
                                   L4::Ipc::Snd_fpage &task));
    L4_INLINE_RPC(l4_ret_t, reap, (unsigned owner));
    using Rpcs = L4::Typeid::Rpcs<spawn_t, reap_t>;
};
}
