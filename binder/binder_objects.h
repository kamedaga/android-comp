#pragma once

#include "binder_abi.h"
#include "fd_transfer.h"
#include <l4/sys/irq>
#include <l4/sys/ipc.h>

namespace Capcomp {

// 画面遷移では 64 参照だけで 128 個の gate を運ぶ。本文と認証用の
// 権限も必要なので、分割転送の上限を Parcel のオブジェクト数と分ける。
constexpr size_t Binder_max_objects = 128;
constexpr size_t Binder_max_items = 2 * Binder_max_objects + Max_transfer_caps;
constexpr uint64_t Binder_delete_label = 0x4244454c00000000ULL;

struct Binder_node {
    struct Gate {
        L4Re::Util::Unique_del_cap<L4::Ipc_gate> cap;
        bool pinned = false;
        bool pin();
        bool referenced();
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
    uint64_t generation = 0;
    std::weak_ptr<Local_dataspace> transfer;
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
};

}
