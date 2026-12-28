#pragma once

#include "fd_transfer.h"
#include <l4/sys/irq>
#include <l4/sys/ipc.h>

namespace Capcomp {

struct Binder_flat_object {
    uint32_t type, flags;
    uint64_t pointer, cookie;
};
static_assert(sizeof(Binder_flat_object) == 24, "Linux amd64 flat_binder_object ABI");

constexpr uint32_t Binder_local = 0x73622a85, Binder_weak_local = 0x77622a85;
constexpr uint32_t Binder_remote = 0x73682a85, Binder_weak_remote = 0x77682a85;
constexpr uint32_t Binder_fd = 0x66642a85, Binder_accept_fds = 0x100;
// 画面更新は多数のレイヤーを一括で渡す。参照表は本文と一緒に送れるので、
// 1回のIPCの上限ではなく、分割転送を結合した後の上限に合わせる。
constexpr size_t Binder_max_items = 128;
constexpr size_t Binder_max_objects = Binder_max_items;
constexpr uint64_t Binder_delete_label = 0x4244454c00000000ULL;

struct Binder_node {
    struct Gate {
        L4Re::Util::Unique_del_cap<L4::Ipc_gate> cap;
        bool published = false;
    };
    uint64_t label, pointer, cookie;
    Gate strong, weak;
    bool strong_announced = false, weak_announced = false;
    bool strong_pending = false, weak_pending = false;
    unsigned buffer_strong = 0, buffer_weak = 0;
    uint32_t flags = 0;
    void announce(bool acquire, std::vector<unsigned char> &events);
};

struct Binder_ref {
    L4Re::Util::Unique_cap<L4::Ipc_gate> weak_gate, strong_gate;
    uint32_t owner = 0;
    uint32_t strong = 0, weak = 0;
    unsigned buffer_strong = 0, buffer_weak = 0;
    bool has_strong() const { return strong || buffer_strong; }
    bool has_weak() const { return weak || buffer_weak || has_strong(); }
    void collect();
};

// 複数のtransactionを同時に保持しても、解放するのは当該bufferの分だけ。
struct Binder_holds {
    struct Reference { uint64_t id; bool strong; };
    std::vector<Reference> refs, nodes;
};

struct Binder_objects {
    // strongとweakの寿命を分けるため、nodeには独立した二つのgateを使う。
    uint32_t owner = 0;
    L4::Cap<L4::Thread> receiver;
    L4Re::Util::Unique_del_cap<L4::Irq> deletion_irq;
    std::vector<Binder_node> nodes;
    std::vector<Binder_ref> refs;
    Binder_holds incoming;
    unsigned publishing = 0;
    std::vector<L4Re::Util::Unique_cap<void>> slots;

    Binder_ref *reference(uint32_t handle);
    Binder_node *node_at(uint64_t label);
    long change_ref(uint32_t handle, bool strong, bool increment);
    long acknowledge(uint64_t pointer, uint64_t cookie, bool strong);
    long export_object(Binder_flat_object &object, std::vector<L4::Cap<L4::Ipc_gate>> &caps,
                       std::vector<Binder_holds::Reference> &local);
    long import_object(Binder_flat_object &object, l4_umword_t const *items, size_t &index, size_t count);
    long prepare_receive();
    void receive_windows();
    void release_received(l4_msgtag_t tag, l4_umword_t const *words);
    bool release_buffer(Binder_holds &holds);
    long enable_notifications();
    void refresh(std::vector<unsigned char> &returned);
};

}
