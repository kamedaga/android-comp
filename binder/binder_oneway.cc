#include "binder_ipc.h"
#include <cerrno>

namespace Capcomp::Binder {
uint64_t published_head(Server_channel const &ch)
{
    auto *hdr = reinterpret_cast<Ring_header *>(ch.ring_ds->data);
    return __atomic_load_n(&hdr->head, __ATOMIC_ACQUIRE);
}

static bool peek_ring(Server_channel &ch, uint64_t head, Ring_entry &entry,
                      uint32_t &entry_bytes, uint32_t &data_off)
{
    if (!ch.active || ch.ring_broken || !ch.ring_ds || !ch.ring_ds->data || ch.ring_cap < sizeof(Ring_entry))
        return false;
    auto *hdr = reinterpret_cast<Ring_header *>(ch.ring_ds->data);
    for (;;) {
        uint64_t avail = head - ch.ring_tail;
        if (!avail)
            return false;
        if (avail > ch.ring_cap || avail < sizeof(Ring_entry)) {
            ch.ring_broken = true;
            return false;
        }
        uint32_t off = ch.ring_tail % ch.ring_cap;
        uint32_t rem = ch.ring_cap - off;
        if (rem < sizeof(Ring_entry)) {
            ch.ring_broken = true;
            return false;
        }
        std::memcpy(&entry, ch.ring_ds->data + Ring_data_offset + off, sizeof(entry));
        if (entry.size == Ring_skip_size) {
            if (avail < rem) {
                ch.ring_broken = true;
                return false;
            }
            ch.ring_tail += rem;
            __atomic_store_n(&hdr->tail, ch.ring_tail, __ATOMIC_RELEASE);
            continue;
        }
        if (entry.size > Fast_sync_limit || !(entry.flags & One_way)
            || (entry.flags & ~Transaction_flags) || (entry.flags & Clear_buf)
            || entry.node_slot >= ch.bound_nodes.size()) {
            ch.ring_broken = true;
            return false;
        }
        entry_bytes = uint32_t(sizeof(Ring_entry) + ((entry.size + 15) & ~size_t(15)));
        if (entry_bytes > rem || entry_bytes > avail) {
            ch.ring_broken = true;
            return false;
        }
        data_off = uint32_t(Ring_data_offset + off + sizeof(Ring_entry));
        return true;
    }
}

static void consume_ring(Server_channel &ch, uint32_t entry_bytes)
{
    auto *hdr = reinterpret_cast<Ring_header *>(ch.ring_ds->data);
    ch.ring_tail += entry_bytes;
    __atomic_store_n(&hdr->tail, ch.ring_tail, __ATOMIC_RELEASE);
}

static bool build_ring_request(Process_state &process, Binder_device &device, Server_channel &ch,
                               Ring_entry const &entry, uint32_t data_off, Request &req)
{
    uint64_t node_label = ch.bound_nodes[entry.node_slot];
    auto *node = device.objects.node_at(node_label);
    if (!node && !(device.manager && node_label == Context_label))
        return false;
    auto *cred = find_credential(device, ch.credential_label);
    if (!cred)
        return false;
    unsigned node_flags = node ? node->flags : device.manager_flags;
    size_t context_size = 0;
    if (node_flags & Security_context) {
        if (cred->context.empty())
            return false;
        context_size = cred->context.size() + 1;
    }
    req.node = node_label;
    req.data.target = node ? node->pointer : device.node;
    req.data.cookie = node ? node->cookie : device.cookie;
    req.data.code = entry.code;
    req.data.flags = entry.flags;
    req.data.sender_pid = 0;
    req.data.sender_uid = cred->uid;
    if (!device.store(*process.address_space, req.data, ch.ring_ds->data + data_off,
                      entry.size, nullptr, 0, context_size)) {
        // 空きがない間はreadableにせず、BC_FREE_BUFFERで再試行する。
        ch.needs_buffer = device.rings_blocked = true;
        return false;
    }
    if (context_size) {
        size_t offset = payload_words(entry.size) * 8;
        req.secctx = req.data.data + offset;
        std::memcpy(device.alias.data + (req.secctx - device.address), cred->context.c_str(), context_size);
    }
    return true;
}

// 呼出時点で公開済みの範囲だけを移す。送信側が追記を続けても待たない。
// 格納できなかった項目はtailを進めずに残す。
bool drain_channel_ring_to_queue(Process_state &process, Binder_device &device,
                                 Server_channel &ch, size_t max_items)
{
    const auto end = published_head(ch);
    Ring_entry entry;
    uint32_t entry_bytes, data_off;
    while (ch.ring_tail != end && max_items-- && peek_ring(ch, end, entry, entry_bytes, data_off)) {
        Request req;
        if (!build_ring_request(process, device, ch, entry, data_off, req))
            return false;
        consume_ring(ch, entry_bytes);
        device.queue.push_back(std::move(req));
    }
    return !ch.ring_broken && ch.ring_tail == end;
}

bool bound_to(Server_channel const &ch, uint64_t node)
{
    return std::find(ch.bound_nodes.begin(), ch.bound_nodes.end(), node) != ch.bound_nodes.end();
}

// 通常経路に切り替わるとき、同じnodeの未読onewayを追い越さない。
bool drain_before_enqueue(Process_state &process, Binder_device &device, uint64_t oneway_node)
{
    for (auto &ch : device.server_channels) {
        if (!ch || !ch->active || !ch->ring_ds || (oneway_node && !bound_to(*ch, oneway_node)))
            continue;
        // 同期要求は別nodeの空き待ちを妨げない。先行onewayは入る分まで移す。
        if (!drain_channel_ring_to_queue(process, device, *ch) && oneway_node)
            return false;
    }
    return true;
}

bool deliver_from_rings(Process_state &process, Binder_device &device, uint32_t tid, Looper &state)
{
    for (auto &ch : device.server_channels) {
        if (!ch || !ch->active || !ch->ring_ds || ch->ring_broken || ch->needs_buffer)
            continue;
        Ring_entry entry;
        uint32_t entry_bytes = 0, data_off = 0;
        while (peek_ring(*ch, published_head(*ch), entry, entry_bytes, data_off)) {
            uint64_t node_label = ch->bound_nodes[entry.node_slot];
            auto *node = device.objects.node_at(node_label);
            if (!node && !(device.manager && node_label == Context_label)) {
                consume_ring(*ch, entry_bytes);
                continue;
            }
            if (device.has_active_oneway(node_label)) {
                auto *hdr = reinterpret_cast<Ring_header *>(ch->ring_ds->data);
                uint64_t h = __atomic_load_n(&hdr->head, __ATOMIC_ACQUIRE);
                if (h - (ch->ring_tail + entry_bytes) > 0 && device.queue.size() < 64) {
                    drain_channel_ring_to_queue(process, device, *ch, 16);
                }
                break;
            }
            Request req;
            if (!build_ring_request(process, device, *ch, entry, data_off, req))
                break;
            consume_ring(*ch, entry_bytes);
            deliver_request(device, tid, state, std::move(req), true);
            return true;
        }
    }
    return false;
}

static bool any_ring_entry_available(Binder_device &device)
{
    for (auto &ch : device.server_channels) {
        if (!ch || !ch->active || !ch->ring_ds || ch->ring_broken || ch->needs_buffer)
            continue;
        Ring_entry entry;
        uint32_t entry_bytes = 0, data_off = 0;
        if (peek_ring(*ch, published_head(*ch), entry, entry_bytes, data_off)) {
            uint64_t node_label = ch->bound_nodes[entry.node_slot];
            if (!device.has_active_oneway(node_label))
                return true;
        }
    }
    return false;
}

// 通知の消費は送信側がリングごとに行う。他の待機者の起床予約は消さない。
static void arm_rings(Binder_device &device)
{
    for (auto &ch : device.server_channels) {
        if (!ch || !ch->active || !ch->ring_ds || !ch->ring_ds->data || ch->ring_broken)
            continue;
        auto *hdr = reinterpret_cast<Ring_header *>(ch->ring_ds->data);
        __atomic_store_n(&hdr->server_sleeping, 1, __ATOMIC_SEQ_CST);
    }
}

bool rings_have_ready(Binder_device &device, bool arm_sleep)
{
    if (any_ring_entry_available(device))
        return true;
    if (!arm_sleep)
        return false;
    arm_rings(device);
    return any_ring_entry_available(device);
}

long try_fast_oneway(Thread_state &thread, Binder_device &device, Looper &state,
                     Transaction const &transaction, Gate target, Gate credential,
                     uint32_t owner, uint32_t handle, uint64_t ref_gen, bool &handled)
{
    handled = false;
    if (transaction.offsets_size || (transaction.flags & Clear_buf)
        || (transaction.flags & ~uint32_t(Transaction_flags))
        || transaction.data_size > Fast_sync_limit)
        return 0;
    auto &space = *thread.process->address_space;
    auto ch = get_or_setup_channel(device, state, target, credential, owner, handle);
    if (!ch || ch->broken)
        return 0;
    if (!ensure_channel_ring_ds(device, *ch, target, handle, transaction.data_size))
        return 0;
    uint32_t node_slot = 0;
    if (!ensure_channel_bound_node(device, *ch, target, handle, ref_gen, node_slot))
        return 0;

    auto *hdr = reinterpret_cast<Ring_header *>(ch->ring_ds->data);
    if (ch->broken || __atomic_load_n(&hdr->consumer_closed, __ATOMIC_ACQUIRE)) {
        ch->broken = true;
        return 0;
    }
    size_t size = transaction.data_size;
    uint32_t entry_bytes = uint32_t(sizeof(Ring_entry) + ((size + 15) & ~size_t(15)));
    uint64_t tail = __atomic_load_n(&hdr->tail, __ATOMIC_ACQUIRE);
    uint64_t used = ch->ring_head - tail;
    if (used > ch->ring_cap) {
        ch->broken = true;
        return 0;
    }
    uint32_t off = ch->ring_head % ch->ring_cap;
    uint32_t rem = ch->ring_cap - off;
    bool need_skip = rem < entry_bytes;
    uint32_t total_needed = (need_skip ? rem : 0) + entry_bytes;
    if (ch->ring_cap - used < total_needed)
        return 0;

    auto *ring_data = ch->ring_ds->data + Ring_data_offset;
    {
        Guest_access access(space);
        auto data = access.input(transaction.data, size);
        if (size && !data)
            return -EFAULT;
        if (need_skip) {
            Ring_entry skip{0, 0, Ring_skip_size, 0};
            std::memcpy(ring_data + off, &skip, sizeof(skip));
            ch->ring_head += rem;
            off = 0;
        }
        Ring_entry entry{transaction.code, transaction.flags, uint32_t(size), node_slot};
        std::memcpy(ring_data + off, &entry, sizeof(entry));
        if (size)
            std::memcpy(ring_data + off + sizeof(entry), data, size);
    }
    ch->ring_head += entry_bytes;
    __atomic_store_n(&hdr->head, ch->ring_head, __ATOMIC_SEQ_CST);

    if (__atomic_load_n(&hdr->server_sleeping, __ATOMIC_SEQ_CST) != 0) {
        if (__atomic_exchange_n(&hdr->server_sleeping, 0, __ATOMIC_ACQ_REL) != 0) {
            auto ch_gate = ch->server_channel_gate.get();
            auto wk_cap = ch->server_worker_gate.is_valid() ? ch->server_worker_gate.get().cap() : L4_INVALID_CAP;
            auto target_cap = target.cap();
            {
                Target_pin pin(device, handle);
                unlock_state();
                auto mr = l4_utcb_mr()->mr;
                mr[0] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
                mr[1] = ch_gate.fpage(L4_CAP_FPAGE_R).raw;
                auto tag = l4_msgtag(Fast_doorbell_protocol, 0, 1, 0);
                bool rang = false;
                if (wk_cap != L4_INVALID_CAP) {
                    auto r = l4_ipc_send(wk_cap, l4_utcb(), tag, l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_0));
                    auto err = l4_ipc_error(r, l4_utcb());
                    if (!err)
                        rang = true;
                    else if (err == L4_IPC_ENOT_EXISTENT)
                        wk_cap = L4_INVALID_CAP;
                }
                if (!rang) {
                    mr[0] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
                    mr[1] = ch_gate.fpage(L4_CAP_FPAGE_R).raw;
                    l4_ipc_call(target_cap, l4_utcb(), tag,
                                l4_timeout(l4_timeout_from_us(5000000), L4_IPC_TIMEOUT_NEVER));
                }
                lock_state();
            }
            if (wk_cap == L4_INVALID_CAP && ch->server_worker_gate.is_valid())
                ch->server_worker_gate.reset();
        }
    }
    append(state.events, Br_complete);
    handled = true;
    return 0;
}
}

namespace Capcomp {
using namespace Binder;

bool Binder_device::pending_oneway(uint64_t label) const
{
    if (has_active_oneway(label))
        return true;
    for (auto const &req : queue)
        if (req.node == label && (req.data.flags & One_way))
            return true;
    for (auto const &ch : server_channels)
        if (ch && ch->active && ch->ring_ds && !ch->ring_broken
            && bound_to(*ch, label) && ch->ring_tail != published_head(*ch))
            return true;
    return false;
}
}
