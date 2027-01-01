#include "binder_device.h"
#include <l4/re/env>
#include <algorithm>
#include <atomic>
#include <cerrno>

namespace Capcomp {
namespace {
constexpr uint64_t Node_base = 0x424e4f4400000000ULL;
// 各デバイスのロックは独立しているが、ゲートのラベルはタスク全体で一意にする。
std::atomic<uint64_t> next_node{Node_base};
// 複数アプリのウィンドウとサービスを同時に保持する。表は使用した分だけ伸ばす。
constexpr size_t Max_handles = 4096;

constexpr uint32_t Br_increfs = 0x80107207, Br_acquire = 0x80107208;
constexpr uint32_t Br_release = 0x80107209, Br_decrefs = 0x8010720a;

bool cap_alive(L4::Cap<void> cap)
{
    return cap.is_valid() && l4_error(L4Re::Env::env()->task()->cap_valid(cap)) > 0;
}

bool same_gate(L4::Cap<L4::Ipc_gate> first, L4::Cap<L4::Ipc_gate> second)
{
    return l4_error(L4Re::Env::env()->task()->cap_equal(first, second)) > 0;
}

long create_gate(Binder_node::Gate &gate, L4::Cap<L4::Thread> receiver, uint64_t label)
{
    if (gate.pin())
        return 0;
    gate.cap = L4Re::Util::make_unique_del_cap<L4::Ipc_gate>();
    if (!gate.cap.is_valid())
        return -ENOMEM;
    auto factory = L4Re::Env::env()->factory();
    if (l4_error(factory->create_gate(gate.cap.get(), receiver, label)) < 0) {
        gate.cap.reset();
        return -ENOMEM;
    }
    // 新規 gate は作成時の参照を最初の転送完了まで保持する。
    gate.pinned = true;
    return 0;
}

long initialize_deletion_irq(Binder_objects &objects)
{
    if (objects.deletion_irq.is_valid())
        return 0;
    auto irq = L4Re::Util::make_unique_del_cap<L4::Irq>();
    if (!irq.is_valid())
        return -ENOMEM;
    auto factory = L4Re::Env::env()->factory();
    if (l4_error(factory->create(irq.get())) < 0
        || l4_error(irq->bind_thread(L4::Ipc::make_cap(objects.receiver, L4_CAP_FPAGE_RS), Binder_delete_label)) < 0
        || l4_error(objects.receiver->register_del_irq(irq.get())) < 0
        || l4_ipc_error(irq->unmask(), l4_utcb()))
        return -EIO;
    objects.deletion_irq = std::move(irq);
    return 0;
}

void append_event(std::vector<unsigned char> &returned, uint32_t command, Binder_node const &node)
{
    auto append = [&](auto value) {
        auto bytes = reinterpret_cast<unsigned char const *>(&value);
        returned.insert(returned.end(), bytes, bytes + sizeof(value));
    };
    append(command);
    append(node.pointer);
    append(node.cookie);
}

L4Re::Util::Unique_cap<L4::Ipc_gate> take_gate(Binder_objects &objects, size_t index)
{
    return L4Re::Util::Unique_cap<L4::Ipc_gate>(L4::Cap<L4::Ipc_gate>(objects.slots[index].release().cap()));
}
}

// 通常は所有側の参照を除外し、最後の受領側 cap の解放を削除 IRQ で検出する。
// 再転送中にその cap が消えても gate が失効しないように、送信前に所有側の
// 参照を戻す。同じ gate の並行送信は publishing が 0 になるまで 1 参照を共有する。
bool Binder_node::Gate::pin()
{
    if (pinned)
        return true;
    if (!cap.is_valid())
        return false;
    if (l4_error(cap->dec_refcnt(-1)) < 0 || l4_mword_t(l4_utcb_mr()->mr[0]) <= 1) {
        cap.reset();
        return false;
    }
    pinned = true;
    return true;
}

bool Binder_node::Gate::referenced()
{
    bool live;
    if (pinned) {
        pinned = false;
        live = l4_error(cap->dec_refcnt(1)) >= 0 && l4_mword_t(l4_utcb_mr()->mr[0]) > 0;
    } else
        live = cap_alive(cap.get());
    if (!live)
        cap.reset();
    return live;
}

void Binder_ref::collect()
{
    if (!has_strong()) {
        transfer.reset();
        if (strong_gate.is_valid()) {
            strong_gate.reset();
            ++generation;
        }
    }
    if (!has_weak()) {
        weak_gate.reset();
        owner = 0;
    }
}

Binder_ref *Binder_objects::reference(uint32_t handle)
{
    if (!handle || handle > refs.size() || !refs[handle - 1].has_weak())
        return nullptr;
    return &refs[handle - 1];
}

Binder_node *Binder_objects::node_at(uint64_t label)
{
    for (auto &node : nodes)
        if (node.label == label)
            return &node;
    return nullptr;
}

long Binder_objects::change_ref(uint32_t handle, bool strong, bool increment)
{
    auto ref = reference(handle);
    if (!ref || (strong && !ref->has_strong()))
        return -EINVAL;
    auto &count = strong ? ref->strong : ref->weak;
    if (increment) {
        if (count == UINT32_MAX)
            return -EOVERFLOW;
        ++count;
    } else {
        if (!count)
            return -EINVAL;
        --count;
        ref->collect();
    }
    return 0;
}

long Binder_objects::acknowledge(uint64_t pointer, uint64_t cookie, bool strong)
{
    for (auto &node : nodes)
        if (node.pointer == pointer && node.cookie == cookie) {
            auto &pending = strong ? node.strong_pending : node.weak_pending;
            if (!pending)
                return -EINVAL;
            pending = false;
            return 0;
        }
    return -EINVAL;
}

long Binder_objects::export_object(Binder_flat_object &object, std::vector<L4::Cap<L4::Ipc_gate>> &caps,
                                   std::vector<Binder_holds::Reference> &local)
{
    bool strong = object.type == Binder_local || object.type == Binder_remote;
    if (object.type == Binder_local || object.type == Binder_weak_local) {
        if (!owner || !receiver.is_valid())
            return -EOPNOTSUPP;
        long result = initialize_deletion_irq(*this);
        if (result < 0)
            return result;
        auto found = std::find_if(nodes.begin(), nodes.end(), [&](auto const &node) {
            return node.pointer == object.pointer;
        });
        if (found == nodes.end()) {
            if (nodes.size() >= Max_handles)
                return -ENOSPC;
            auto label = next_node.load(std::memory_order_relaxed);
            do {
                if (label > UINT64_MAX - 8)
                    return -ENOSPC;
            } while (!next_node.compare_exchange_weak(label, label + 8, std::memory_order_relaxed));
            nodes.push_back({label, object.pointer, object.cookie, {}, {}});
            found = nodes.end() - 1;
            found->flags = object.flags;
        } else if (found->cookie != object.cookie)
            return -EINVAL;
        // weak gateはnodeの存在、strong gateはtransactionの呼出権限を表す。
        result = create_gate(found->weak, receiver, found->label + 4);
        if (result >= 0 && strong)
            result = create_gate(found->strong, receiver, found->label);
        if (result < 0)
            return result;
        caps.push_back(found->weak.cap.get());
        if (strong)
            caps.push_back(found->strong.cap.get());
        local.push_back({found->label, strong});
        object.pointer = owner;
    } else if (object.type == Binder_remote || object.type == Binder_weak_remote) {
        if (object.pointer > UINT32_MAX)
            return -EINVAL;
        auto ref = reference(uint32_t(object.pointer));
        if (!ref || (strong && !ref->has_strong()))
            return -EINVAL;
        caps.push_back(ref->weak_gate.get());
        if (strong)
            caps.push_back(ref->strong_gate.get());
        object.pointer = ref->owner;
    } else
        return -EOPNOTSUPP;
    // 通信形式ではpointerを配送先の資格情報を選ぶためのowner番号として扱う。
    object.type = strong ? Binder_remote : Binder_weak_remote;
    object.cookie = 0;
    return 0;
}

long Binder_objects::import_object(Binder_flat_object &object, l4_umword_t const *items, size_t &index, size_t count)
{
    if (object.type == Binder_local) {
        // 送信者の示す番号やポインタは使わず、カーネルが返した自Taskのgateを照合する。
        if (index >= count || object.pointer || object.cookie) return -EINVAL;
        L4::Ipc::Snd_fpage item(items[2 * index], items[2 * index + 1]);
        ++index;
        auto node = item.id_received() ? node_at(item.data() & ~3ULL) : nullptr;
        if (!node) return -EINVAL;
        ++node->buffer_strong;
        incoming.nodes.push_back({node->label, true});
        object.pointer = node->pointer;
        object.cookie = node->cookie;
        return 0;
    }
    bool strong = object.type == Binder_remote;
    if ((!strong && object.type != Binder_weak_remote) || !object.pointer || object.pointer > UINT32_MAX
        || object.cookie || index + (strong ? 2 : 1) > count)
        return -EINVAL;
    L4::Ipc::Snd_fpage weak(items[2 * index], items[2 * index + 1]);
    size_t weak_index = index++;
    L4::Ipc::Snd_fpage strong_item;
    size_t strong_index = index;
    if (strong) {
        strong_item = L4::Ipc::Snd_fpage(items[2 * index], items[2 * index + 1]);
        ++index;
    }
    if (weak.id_received()) {
        uint64_t label = weak.data() & ~3ULL;
        auto node = label >= Node_base + 4 ? node_at(label - 4) : nullptr;
        if (!node || object.pointer != owner || (strong && (!strong_item.id_received()
            || (strong_item.data() & ~3ULL) != node->label)))
            return -EINVAL;
        if (strong)
            ++node->buffer_strong;
        else
            ++node->buffer_weak;
        incoming.nodes.push_back({node->label, strong});
        object.type = strong ? Binder_local : Binder_weak_local;
        object.pointer = node->pointer;
        object.cookie = node->cookie;
        return 0;
    }
    if (!weak.cap_received() || (strong && !strong_item.cap_received()))
        return -EINVAL;

    auto weak_gate = take_gate(*this, weak_index);
    auto strong_gate = strong ? take_gate(*this, strong_index) : L4Re::Util::Unique_cap<L4::Ipc_gate>();
    if (!cap_alive(weak_gate.get()) || (strong && !cap_alive(strong_gate.get())))
        return -EINVAL;
    size_t handle = 0;
    while (handle < refs.size()) {
        auto &ref = refs[handle];
        if (ref.has_weak() && same_gate(ref.weak_gate.get(), weak_gate.get()))
            break;
        ++handle;
    }
    if (handle == refs.size()) {
        handle = 0;
        while (handle < refs.size() && refs[handle].has_weak())
            ++handle;
        if (handle >= Max_handles)
            return -ENOSPC;
        if (handle == refs.size())
            refs.emplace_back();
        refs[handle].weak_gate = std::move(weak_gate);
        refs[handle].owner = object.pointer;
    }
    auto &ref = refs[handle];
    // 同じweak gateへの参照は同じhandleにまとめ、既に持つstrong gateと矛盾する転送は拒否する。
    if (ref.owner != object.pointer || (strong && ref.has_strong()
        && !same_gate(ref.strong_gate.get(), strong_gate.get())))
        return -EINVAL;
    if (strong) {
        if (!ref.has_strong()) {
            ref.strong_gate = std::move(strong_gate);
            ++ref.generation;
        }
        ++ref.buffer_strong;
    } else
        ++ref.buffer_weak;
    incoming.refs.push_back({handle, strong});
    object.pointer = handle + 1;
    object.cookie = 0;
    return 0;
}

long Binder_objects::prepare_receive()
{
    slots.resize(Max_transfer_caps);
    for (auto &slot : slots) {
        if (!slot.is_valid())
            slot = L4Re::Util::make_unique_cap<void>();
        if (!slot.is_valid())
            return -ENOMEM;
    }
    return 0;
}

void Binder_objects::receive_windows()
{
    auto br = l4_utcb_br();
    br->bdr = 0;
    for (size_t i = 0; i < slots.size(); ++i)
        br->br[i] = slots[i].get().cap() | L4_RCV_ITEM_SINGLE_CAP | L4_RCV_ITEM_LOCAL_ID;
    br->br[slots.size()] = 0;
}

void Binder_objects::release_received(l4_msgtag_t tag, l4_umword_t const *words)
{
    if (l4_msgtag_has_error(tag) || l4_msgtag_items(tag) > slots.size()
        || l4_msgtag_words(tag) + 2 * l4_msgtag_items(tag) > L4_UTCB_GENERIC_DATA_SIZE) {
        for (auto &slot : slots)
            slot.reset();
        return;
    }
    unsigned first = l4_msgtag_words(tag);
    for (unsigned i = 0; i < l4_msgtag_items(tag); ++i) {
        L4::Ipc::Snd_fpage item(words[first + 2*i], words[first + 2*i + 1]);
        if (item.cap_received())
            slots[i].reset();
    }
}

long Binder_objects::enable_notifications()
{
    return initialize_deletion_irq(*this);
}

bool Binder_objects::release_buffer(Binder_holds &holds)
{
    for (auto entry : holds.refs) {
        auto &ref = refs[entry.id];
        --(entry.strong ? ref.buffer_strong : ref.buffer_weak);
        ref.collect();
    }
    bool local = !holds.nodes.empty();
    for (auto entry : holds.nodes)
        if (auto node = node_at(entry.id))
            --(entry.strong ? node->buffer_strong : node->buffer_weak);
    holds = {};
    return local;
}

void Binder_node::announce(bool acquire, std::vector<unsigned char> &events)
{
    if (!weak_announced) {
        weak_announced = weak_pending = true;
        append_event(events, Br_increfs, *this);
    }
    if (acquire && !strong_announced) {
        strong_announced = strong_pending = true;
        append_event(events, Br_acquire, *this);
    }
}

void Binder_device::refresh(Binder::Events &returned)
{
    // IPC中の未公開gateは、まだ相手側の参照数に反映されていない。
    if (objects.publishing)
        return;
    release_pending = false;
    auto &nodes = objects.nodes;
    for (auto &node : nodes) {
        bool strong = node.strong.referenced() || node.buffer_strong;
        // 送信直後に最後のhandleを閉じても、受理済みのonewayの宛先は
        // BC_FREE_BUFFERまで生かす。通常はgateの参照があるので走査しない。
        if (!strong && node.strong_announced && pending_oneway(node.label)) {
            strong = true;
            release_pending = true;
        }
        bool weak = node.weak.referenced() || node.buffer_weak || strong;
        if (weak)
            node.announce(strong, returned);
        if (!strong && node.strong_announced && !node.strong_pending) {
            node.strong_announced = false;
            append_event(returned, Br_release, node);
        }
        if (!weak && !node.strong_announced && node.weak_announced && !node.weak_pending) {
            node.weak_announced = false;
            append_event(returned, Br_decrefs, node);
        }
    }
    nodes.erase(std::remove_if(nodes.begin(), nodes.end(), [](auto const &node) {
        return !node.strong.cap.is_valid() && !node.weak.cap.is_valid()
            && !node.strong_announced && !node.weak_announced;
    }), nodes.end());
}
}
