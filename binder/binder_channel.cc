#include "binder_ipc.h"
#include <l4/re/env>
#include <l4/sys/thread.h>
#include <l4/sys/kip.h>
#include <pthread-l4.h>
#include <cerrno>

namespace Capcomp::Binder {
static uint32_t current_cpu_id()
{
#if defined(__x86_64__) || defined(__i386__)
    unsigned eax = 1, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "+d"(edx));
    return ebx >> 24;
#else
    return UINT32_MAX;
#endif
}

// Registration can outlive several migrations. Invalidate existing routes
// when a worker observes a different CPU. Rebinding is done by the caller.
void refresh_worker_cpu(Binder_device &device, Looper &state)
{
    // CPUID exits to the VMM under KVM. Locality is a hint, so sample once
    // per millisecond per looper, shared by its client and server paths.
    auto now = l4_kip_clock(l4re_kip());
    if (now < state.next_cpu_sample) return;
    state.next_cpu_sample = now + 1000;
    auto cpu = current_cpu_id();
    if (state.cpu != cpu) {
        state.cpu = cpu;
        if (state.entered) ++device.worker_pool_gen;
    }
}

void ensure_worker_direct(Binder_device &device, Looper &state, uint32_t tid)
{
    bool had_direct = state.route.is_valid() && state.interrupt.is_valid();
    refresh_worker_cpu(device, state);
    if (!state.route.is_valid())
        make_route(device, state);
    if (state.route.is_valid() && state.interrupt.is_valid()) {
        if (!device.primary_worker_tid)
            device.primary_worker_tid = tid;
        if (!had_direct)
            ++device.worker_pool_gen;
    }
}

Server_channel *find_server_channel(Binder_device &device, uint64_t label)
{
    if (label < Channel_base || ((label - Channel_base) & 3))
        return nullptr;
    uint64_t key = (label - Channel_base) >> 2;
    size_t id = key % Server_channel::Max_channels;
    if (id >= device.server_channels.size())
        return nullptr;
    auto *ch = device.server_channels[id].get();
    return ch && ch->active && ch->generation == key / Server_channel::Max_channels ? ch : nullptr;
}

std::shared_ptr<Server_channel> find_server_channel_by_id(Binder_device &device, uint32_t id, uint32_t gen)
{
    if (id >= device.server_channels.size() || !device.server_channels[id])
        return nullptr;
    auto const &ch = device.server_channels[id];
    return ch->active && ch->generation == gen ? ch : nullptr;
}

void close_server_channels(Binder_device &device)
{
    for (auto &ch : device.server_channels) {
        if (ch && ch->ring_ds && ch->ring_ds->data) {
            auto *hdr = reinterpret_cast<Ring_header *>(ch->ring_ds->data);
            __atomic_store_n(&hdr->consumer_closed, 1, __ATOMIC_RELEASE);
        }
    }
    device.server_channels.clear();
}

static Gate pick_channel_worker(Binder_device &device, Server_channel &ch)
{
    // Re-evaluate only this channel. Never invalidate a different client's
    // route to make a local worker appear idle.
    Gate best;
    unsigned min_load = UINT32_MAX;
    bool local = false;
    ch.pool_gen = device.worker_pool_gen;
    ch.worker_tid = 0;
    for (auto &entry : device.threads) {
        auto &worker = entry.second;
        if (!worker.entered || !worker.route.is_valid() || !worker.interrupt.is_valid()) continue;
        unsigned load = 0;
        for (auto const &other : device.server_channels)
            if (other && other.get() != &ch && other->active && other->worker_tid == entry.first)
                ++load;
        bool same = ch.client_cpu != UINT32_MAX && worker.cpu == ch.client_cpu;
        if (load > min_load || (load == min_load && (local || !same))) continue;
        min_load = load;
        local = same;
        ch.worker_tid = entry.first;
        best = worker.route.get();
    }
    return best;
}

static bool handle_channel_setup(Binder_device &device, Message const &message, uint64_t label, Reply_out &out)
{
    out.wake = false;
    unsigned wc = l4_msgtag_words(message.tag);
    unsigned ic = l4_msgtag_items(message.tag);
    if (wc != 1 || ic != 4 || wc + 2 * ic > message.words.size())
        return false;
    if (!device.objects.node_at(label) && !(device.manager && label == Context_label))
        return false;
    auto const *items = message.words.data() + wc;
    L4::Ipc::Snd_fpage cred_item(items[0], items[1]);
    if (!cred_item.id_received())
        return false;
    auto *cred = find_credential(device, cred_item.data() & ~3ULL);
    if (!cred)
        return false;
    auto reply_gate = take_gate(device, message, 1);
    auto fallback_gate = take_gate(device, message, 2);
    auto route_gate = take_gate(device, message, 3);
    if (!reply_gate.is_valid() || !fallback_gate.is_valid() || !route_gate.is_valid())
        return false;
    size_t slot_id = device.server_channels.size();
    for (size_t i = 0; i < device.server_channels.size(); ++i) {
        auto &ch = device.server_channels[i];
        // 送信スレッドが終了しても、受付済みのonewayは読み終えるまで保持する。
        if (!ch || !ch->active || (!alive(ch->reply_gate.get())
            && (!ch->ring_ds || ch->ring_broken || ch->ring_tail == published_head(*ch)))) {
            slot_id = i;
            break;
        }
    }
    if (slot_id == device.server_channels.size()) {
        if (slot_id >= Server_channel::Max_channels)
            return false;
        device.server_channels.emplace_back();
    }
    // 返信中にスロットが再利用されても送信中のgateは別の接続に切り替えない。
    device.server_channels[slot_id] = std::make_shared<Server_channel>();
    auto &ch = *device.server_channels[slot_id];
    ch.id = uint32_t(slot_id);
    static uint32_t next_channel_gen = 1;
    ch.generation = __atomic_fetch_add(&next_channel_gen, 1, __ATOMIC_RELAXED);
    ch.client_pid = cred->pid;
    ch.client_cpu = uint32_t(message.words[0]);
    ch.credential_label = cred->label;
    uint64_t ch_label = Channel_base + 4ULL * (uint64_t(ch.generation) * Server_channel::Max_channels + slot_id);
    if (make_gate(device, ch.gate, ch_label, false) < 0)
        return false;
    ch.reply_gate = std::move(reply_gate);
    ch.fallback_gate = std::move(fallback_gate);
    ch.route_gate = std::move(route_gate);
    ch.active = true;

    Gate worker_gate = pick_channel_worker(device, ch);
    unsigned reply_items = worker_gate.is_valid() ? 2 : 1;
    out.tag = l4_msgtag(0, 1, reply_items, 0);
    out.words[0] = ch.id;
    out.words[1] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
    out.words[2] = ch.gate.get().fpage(L4_CAP_FPAGE_R).raw;
    if (worker_gate.is_valid()) {
        out.words[3] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        out.words[4] = worker_gate.fpage(L4_CAP_FPAGE_R).raw;
    }
    out.count = 1 + 2 * reply_items;
    return true;
}

static bool handle_channel_grow(Process_state &process, Binder_device &device, Message const &message, Reply_out &out)
{
    out.wake = false;
    unsigned wc = l4_msgtag_words(message.tag);
    unsigned ic = l4_msgtag_items(message.tag);
    if (wc != 2 || ic != 2 || wc + 2 * ic > message.words.size())
        return false;
    auto const *items = message.words.data() + wc;
    L4::Ipc::Snd_fpage ch_item(items[0], items[1]);
    L4::Ipc::Snd_fpage ds_item(items[2], items[3]);
    if (!ch_item.id_received() || !ds_item.cap_received())
        return false;
    auto *ch = find_server_channel(device, ch_item.data() & ~3ULL);
    if (!ch)
        return false;
    uint64_t kind = message.words[0];
    size_t req_size = message.words[1];
    auto ds = std::make_shared<Local_dataspace>();
    ds->cap = L4Re::Util::Unique_cap<L4Re::Dataspace>(
        L4::Cap<L4Re::Dataspace>(device.objects.slots[1].release().cap()));
    L4Re::Dataspace::Stats stats{};
    if (ds->cap->info(&stats) < 0 || !stats.flags.w() || stats.size < req_size)
        return false;
    if (kind == 0) {
        if (!req_size || stats.size > Fast_sync_limit)
            return false;
        if (ds->attach(stats.size, L4Re::Rm::F::RW) < 0)
            return false;
        ch->sync_ds = std::move(ds);
        return true;
    }
    if (kind == 1) {
        if (stats.size < Fast_ring_initial || stats.size > Fast_ring_large)
            return false;
        if (ds->attach(stats.size, L4Re::Rm::F::RW) < 0)
            return false;
        // 古いリングの未読分を捨てない。空きがなければ旧マッピングを維持する。
        if (ch->ring_ds) {
            out.wake = true;
            if (!drain_channel_ring_to_queue(process, device, *ch))
                return false;
        }
        ch->ring_ds = std::move(ds);
        ch->ring_tail = 0;
        ch->ring_cap = uint32_t((stats.size - Ring_data_offset) & ~size_t(15));
        ch->ring_broken = false;
        if (!device.queue.empty())
            out.wake = true;
        return true;
    }
    return false;
}

static bool handle_channel_bind_node(Binder_device &device, Message const &message, Reply_out &out)
{
    out.wake = false;
    unsigned wc = l4_msgtag_words(message.tag);
    unsigned ic = l4_msgtag_items(message.tag);
    if (wc != 0 || ic != 2 || 2 * ic > message.words.size())
        return false;
    auto const *items = message.words.data();
    L4::Ipc::Snd_fpage ch_item(items[0], items[1]);
    L4::Ipc::Snd_fpage node_item(items[2], items[3]);
    if (!ch_item.id_received() || !node_item.id_received())
        return false;
    auto *ch = find_server_channel(device, ch_item.data() & ~3ULL);
    if (!ch)
        return false;
    uint64_t node_label = node_item.data() & ~3ULL;
    if (!device.objects.node_at(node_label) && !(device.manager && node_label == Context_label))
        return false;
    // 一つのnodeを独立した複数リングで受けると、送信順を復元できない。
    // 別の送信スレッドは通常経路で直前のリングと順序を合わせる。
    for (auto const &other : device.server_channels)
        if (other && other.get() != ch && other->active && bound_to(*other, node_label))
            return false;
    uint32_t slot = ch->bound_count;
    for (uint32_t i = 0; i < ch->bound_count; ++i)
        if (ch->bound_nodes[i] == node_label) {
            slot = i;
            break;
        }
    if (slot == ch->bound_count) {
        if (ch->bound_count >= Server_channel::Max_bound_nodes)
            return false;
        ch->bound_nodes[ch->bound_count++] = node_label;
    }
    out.tag = l4_msgtag(0, 1, 0, 0);
    out.words[0] = slot;
    out.count = 1;
    return true;
}

static bool handle_channel_bind_object(Binder_device &device, Message const &message, Reply_out &out)
{
    out.wake = false;
    unsigned wc = l4_msgtag_words(message.tag);
    unsigned ic = l4_msgtag_items(message.tag);
    if (wc != 1 || ic != 3 || wc + 2 * ic > message.words.size())
        return false;
    auto const *items = message.words.data() + wc;
    L4::Ipc::Snd_fpage ch_item(items[0], items[1]);
    if (!ch_item.id_received())
        return false;
    auto *ch = find_server_channel(device, ch_item.data() & ~3ULL);
    if (!ch)
        return false;
    uint64_t owner = message.words[0];
    if (!owner || owner > UINT32_MAX)
        return false;
    Flat_object obj{};
    obj.type = Binder_remote;
    obj.pointer = owner;
    size_t idx = 1;
    if (device.objects.import_object(obj, items, idx, ic) < 0) {
        if (device.objects.release_buffer(device.objects.incoming))
            device.refresh(device.notices);
        return false;
    }
    uint32_t handle = uint32_t(obj.pointer);
    if (device.objects.release_buffer(device.objects.incoming))
        device.refresh(device.notices);
    // チャネル側で追加参照を保持せず、既にサーバーが強参照を持つ登録済みオブジェクトだけをキャッシュする。
    auto *ref = device.objects.reference(handle);
    if (!ref || !ref->has_strong())
        return false;
    uint32_t slot = ch->bound_import_count;
    uint32_t reusable = UINT32_MAX;
    for (uint32_t i = 0; i < ch->bound_import_count; ++i) {
        auto const &b = ch->bound_imports[i];
        if (b.handle == handle && b.generation == ref->generation && b.owner == ref->owner) {
            slot = i;
            break;
        }
        auto *r = device.objects.reference(b.handle);
        if (reusable == UINT32_MAX && (!r || !r->has_strong() || r->generation != b.generation || r->owner != b.owner))
            reusable = i;
    }
    if (slot == ch->bound_import_count) {
        if (reusable != UINT32_MAX)
            slot = reusable;
        else if (ch->bound_import_count < Server_channel::Max_bound_imports)
            slot = ch->bound_import_count++;
        else
            return false;
    }
    ch->bound_imports[slot] = {handle, ref->generation, ref->owner};
    out.tag = l4_msgtag(0, 1, 0, 0);
    out.words[0] = slot;
    out.count = 1;
    return true;
}

static bool handle_channel_bind_fd(Process_state &process, Binder_device &device, Message const &message, Reply_out &out)
{
    out.wake = false;
    unsigned wc = l4_msgtag_words(message.tag);
    unsigned ic = l4_msgtag_items(message.tag);
    if (wc != 1 + Fd_words || ic < 2 || wc + 2 * ic > message.words.size())
        return false;
    auto const *items = message.words.data() + wc;
    L4::Ipc::Snd_fpage ch_item(items[0], items[1]);
    if (!ch_item.id_received())
        return false;
    auto *ch = find_server_channel(device, ch_item.data() & ~3ULL);
    if (!ch || message.words[0] > ch->bound_fds.size())
        return false;
    uint32_t slot = message.words[0];
    if (slot == ch->bound_fds.size() && slot >= Server_channel::Base_fds) {
        // 新規登録時だけ集計する。チャネル解放・再利用時に別のカウンタを保つ必要はない。
        size_t used = 0;
        for (auto const &other : device.server_channels)
            if (other && other->bound_fds.size() > Server_channel::Base_fds)
                used += other->bound_fds.size() - Server_channel::Base_fds;
        if (used >= Server_channel::Extra_fds)
            return false;
    }
    auto const *fd_words = message.words.data() + 1;
    if ((fd_words[0] & 0xff) != unsigned(File_object::Kind::Memfd))
        return false;
    size_t caps = fd_cap_count(fd_words, 1);
    if (!caps || 1 + caps != ic)
        return false;
    for (size_t i = 1; i < ic; ++i)
        if (!L4::Ipc::Snd_fpage(items[2 * i], items[2 * i + 1]).cap_received())
            return false;
    Transferred_fds files;
    Files_guard descriptors_guard;
    if (decode_fds(fd_words, 1, device.objects.slots, 1, process.family, files,
                   Fd_transport::Delegated, device.objects.owner) < 0 || files.size() != 1)
        return false;
    if (slot == ch->bound_fds.size())
        ch->bound_fds.emplace_back();
    ch->bound_fds[slot].desc = std::move(files[0]);
    uint32_t gen = ++ch->bound_fds[slot].generation;
    out.tag = l4_msgtag(0, 1, 0, 0);
    out.words[0] = slot | (uint64_t(gen) << 32);
    out.count = 1;
    return true;
}

static bool handle_channel_rebind(Binder_device &device, Message const &message, Reply_out &out)
{
    out.wake = false;
    unsigned wc = l4_msgtag_words(message.tag);
    unsigned ic = l4_msgtag_items(message.tag);
    if (wc != 1 || ic != 1 || wc + 2 * ic > message.words.size())
        return false;
    L4::Ipc::Snd_fpage ch_item(message.words[1], message.words[2]);
    if (!ch_item.id_received())
        return false;
    auto *ch = find_server_channel(device, ch_item.data() & ~3ULL);
    if (!ch)
        return false;
    ch->client_cpu = uint32_t(message.words[0]);
    ch->worker_tid = 0;
    Gate best = pick_channel_worker(device, *ch);
    if (best.is_valid()) {
        out.tag = l4_msgtag(0, 0, 1, 0);
        out.words[0] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        out.words[1] = best.fpage(L4_CAP_FPAGE_R).raw;
        out.count = 2;
    } else {
        out.tag = l4_msgtag(0, 0, 0, 0);
        out.count = 0;
    }
    return true;
}

bool receive_channel_control(Process_state &process, Binder_device &device, Message const &message, Reply_out &out)
{
    switch (l4_msgtag_label(message.tag)) {
    case Channel_setup_protocol:
        return handle_channel_setup(device, message, message.label & ~3ULL, out);
    case Channel_grow_protocol:
        return handle_channel_grow(process, device, message, out);
    case Channel_bind_node_protocol:
        return handle_channel_bind_node(device, message, out);
    case Channel_bind_object_protocol:
        return handle_channel_bind_object(device, message, out);
    case Channel_bind_fd_protocol:
        return handle_channel_bind_fd(process, device, message, out);
    case Channel_rebind_protocol:
        return handle_channel_rebind(device, message, out);
    default:
        return false;
    }
}

std::shared_ptr<Client_channel> get_or_setup_channel(
    Binder_device &device, Looper &state, Gate &target, Gate credential, uint32_t owner, uint32_t handle)
{
    for (auto const &ch : state.channels) {
        if (ch->owner == owner && ch->credential == credential.cap() && !ch->broken)
            return ch;
    }
    if (!state.route.is_valid() && make_route(device, state) < 0)
        return {};
    if (!state.interrupt.is_valid())
        return {};

    auto ch = std::make_shared<Client_channel>();
    ch->owner = owner;
    ch->credential = credential.cap();
    ch->reply_label = allocate_label();
    auto me = L4::Cap<L4::Thread>(pthread_l4_cap(pthread_self()));
    if (make_gate(device, ch->reply_gate, ch->reply_label, false, me) < 0
        || make_gate(device, ch->fallback_gate, ch->reply_label, true) < 0)
        return {};

    auto recv_ch = L4Re::Util::make_unique_cap<L4::Ipc_gate>();
    auto recv_wk = L4Re::Util::make_unique_cap<L4::Ipc_gate>();
    if (!recv_ch.is_valid() || !recv_wk.is_valid())
        return {};

    constexpr unsigned ic = 4;
    l4_umword_t req_words[1 + 2 * ic];
    refresh_worker_cpu(device, state);
    ch->client_cpu = state.cpu;
    req_words[0] = ch->client_cpu;
    req_words[1] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
    req_words[2] = credential.fpage(L4_CAP_FPAGE_R).raw;
    req_words[3] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
    req_words[4] = ch->reply_gate.get().fpage(L4_CAP_FPAGE_R).raw;
    req_words[5] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
    req_words[6] = ch->fallback_gate.get().fpage(L4_CAP_FPAGE_RS).raw;
    req_words[7] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
    req_words[8] = state.route.get().fpage(L4_CAP_FPAGE_R).raw;

    auto target_cap = target.cap();
    l4_umword_t r_items[4]{};
    bool ok;
    unsigned r_ic;
    {
        Target_pin pin(device, handle);
        unlock_state();
        auto br = l4_utcb_br();
        auto bdr = br->bdr, b0 = br->br[0], b1 = br->br[1], b2 = br->br[2];
        br->bdr = 0;
        br->br[0] = recv_ch.get().cap() | L4_RCV_ITEM_SINGLE_CAP;
        br->br[1] = recv_wk.get().cap() | L4_RCV_ITEM_SINGLE_CAP;
        br->br[2] = 0;
        auto mr = l4_utcb_mr()->mr;
        std::memcpy(mr, req_words, (1 + 2 * ic) * sizeof(l4_umword_t));
        auto reply = l4_ipc_call(target_cap, l4_utcb(), l4_msgtag(Channel_setup_protocol, 1, ic, 0),
                                 l4_timeout(l4_timeout_from_us(5000000), L4_IPC_TIMEOUT_NEVER));
        ok = !l4_msgtag_has_error(reply) && l4_msgtag_label(reply) == 0 && l4_msgtag_items(reply) >= 1;
        r_ic = ok ? l4_msgtag_items(reply) : 0;
        if (ok) {
            unsigned r_wc = l4_msgtag_words(reply);
            if (r_wc + 2 * r_ic <= L4_UTCB_GENERIC_DATA_SIZE)
                std::memcpy(r_items, mr + r_wc, std::min<unsigned>(r_ic, 2) * 2 * sizeof(l4_umword_t));
            else
                ok = false;
        }
        br->bdr = bdr;
        br->br[0] = b0;
        br->br[1] = b1;
        br->br[2] = b2;
        lock_state();
    }
    if (!ok || !L4::Ipc::Snd_fpage(r_items[0], r_items[1]).cap_received()
        || !alive(ch->fallback_gate.get()))
        return {};
    ch->server_channel_gate = std::move(recv_ch);
    if (r_ic >= 2 && L4::Ipc::Snd_fpage(r_items[2], r_items[3]).cap_received())
        ch->server_worker_gate = std::move(recv_wk);
    if (!recheck_target(device, handle, owner, target))
        return {};
    state.channels.erase(std::remove_if(state.channels.begin(), state.channels.end(), [&](auto const &c) {
        return c->broken || (c->owner == owner && c->credential == credential.cap());
    }), state.channels.end());
    if (state.channels.size() >= 16)
        state.channels.erase(state.channels.begin());
    state.channels.push_back(ch);
    return ch;
}

static bool send_channel_grow(Binder_device &device, Client_channel &ch, Gate &target,
                              uint32_t handle, uint64_t kind, std::shared_ptr<Local_dataspace> const &ds)
{
    auto target_cap = target.cap();
    auto ch_gate = ch.server_channel_gate.get();
    auto ds_cap = ds->cap.get();
    size_t ds_size = ds->size;
    bool ok;
    {
        Target_pin pin(device, handle);
        unlock_state();
        auto mr = l4_utcb_mr()->mr;
        mr[0] = kind;
        mr[1] = ds_size;
        mr[2] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        mr[3] = ch_gate.fpage(L4_CAP_FPAGE_R).raw;
        mr[4] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        mr[5] = ds_cap.fpage(L4_CAP_FPAGE_RW).raw;
        auto reply = l4_ipc_call(target_cap, l4_utcb(), l4_msgtag(Channel_grow_protocol, 2, 2, 0),
                                 l4_timeout(l4_timeout_from_us(5000000), L4_IPC_TIMEOUT_NEVER));
        ok = !l4_msgtag_has_error(reply) && l4_msgtag_label(reply) == 0;
        lock_state();
    }
    return ok && recheck_target(device, handle, ch.owner, target);
}

bool ensure_channel_sync_ds(Binder_device &device, Client_channel &ch,
                            Gate &target, uint32_t handle)
{
    if (ch.sync_ds && ch.sync_ds->data)
        return true;
    auto allocator = L4Re::Env::env()->get_cap<L4Re::Mem_alloc>("binder_memory");
    if (!allocator.is_valid())
        return false;
    auto ds = std::make_shared<Local_dataspace>();
    if (ds->allocate(Fast_sync_limit, allocator) < 0)
        return false;
    if (!send_channel_grow(device, ch, target, handle, 0, ds))
        return false;
    ch.sync_ds = std::move(ds);
    return true;
}

bool ensure_channel_ring_ds(Binder_device &device, Client_channel &ch,
                            Gate &target, uint32_t handle, size_t msg_size)
{
    size_t needed = msg_size <= 256 ? Fast_ring_initial
                  : msg_size <= 4096 ? Fast_ring_medium
                  : Fast_ring_large;
    if (ch.ring_ds && ch.ring_ds->data && ch.ring_ds->size >= needed)
        return true;
    auto allocator = L4Re::Env::env()->get_cap<L4Re::Mem_alloc>("binder_memory");
    if (!allocator.is_valid())
        return false;
    auto ds = std::make_shared<Local_dataspace>();
    if (ds->allocate(needed, allocator) < 0)
        return ch.ring_ds && ch.ring_ds->data;
    auto *hdr = reinterpret_cast<Ring_header *>(ds->data);
    std::memset(hdr, 0, Ring_data_offset);
    hdr->magic = Ring_magic;
    hdr->capacity = uint32_t((needed - Ring_data_offset) & ~size_t(15));
    hdr->server_sleeping = 1;
    if (!send_channel_grow(device, ch, target, handle, 1, ds))
        return false;
    ch.ring_ds = std::move(ds);
    ch.ring_head = 0;
    ch.ring_cap = uint32_t((needed - Ring_data_offset) & ~size_t(15));
    return true;
}

bool ensure_channel_bound_node(Binder_device &device, Client_channel &ch, Gate &target,
                               uint32_t handle, uint64_t ref_gen, uint32_t &out_slot)
{
    for (auto const &b : ch.bound_nodes)
        if (b.handle == handle && b.generation == ref_gen) {
            out_slot = b.slot;
            return true;
        }
    auto target_cap = target.cap();
    auto ch_gate = ch.server_channel_gate.get();
    bool ok;
    uint32_t slot;
    {
        Target_pin pin(device, handle);
        unlock_state();
        auto mr = l4_utcb_mr()->mr;
        mr[0] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        mr[1] = ch_gate.fpage(L4_CAP_FPAGE_R).raw;
        mr[2] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        mr[3] = target.fpage(L4_CAP_FPAGE_R).raw;
        auto reply = l4_ipc_call(target_cap, l4_utcb(), l4_msgtag(Channel_bind_node_protocol, 0, 2, 0),
                                 l4_timeout(l4_timeout_from_us(5000000), L4_IPC_TIMEOUT_NEVER));
        ok = !l4_msgtag_has_error(reply) && l4_msgtag_label(reply) == 0 && l4_msgtag_words(reply) == 1;
        slot = ok ? uint32_t(mr[0]) : UINT32_MAX;
        lock_state();
    }
    if (!ok || slot >= Server_channel::Max_bound_nodes || !recheck_target(device, handle, ch.owner, target))
        return false;
    ch.bound_nodes.erase(std::remove_if(ch.bound_nodes.begin(), ch.bound_nodes.end(), [&](auto const &b) {
        return b.handle == handle;
    }), ch.bound_nodes.end());
    ch.bound_nodes.push_back({handle, ref_gen, slot});
    out_slot = slot;
    return true;
}

bool ensure_channel_bound_object(Binder_device &device, Client_channel &ch, Gate &target,
                                 uint32_t handle, Binder_node &node, uint32_t &out_slot)
{
    for (auto const &b : ch.bound_exports)
        if (b.node_label == node.label) {
            out_slot = b.slot;
            return true;
        }
    if (!device.objects.owner || !node.weak.pin())
        return false;
    if (!node.strong.pin()) {
        device.refresh(device.notices);
        return false;
    }
    auto target_cap = target.cap();
    auto ch_gate = ch.server_channel_gate.get();
    auto weak_cap = node.weak.cap.get();
    auto strong_cap = node.strong.cap.get();
    uint64_t node_label = node.label;
    uint32_t local_owner = device.objects.owner;
    bool ok;
    uint32_t slot;
    {
        Target_pin pin(device, handle);
        ++device.objects.publishing;
        unlock_state();
        auto mr = l4_utcb_mr()->mr;
        mr[0] = local_owner;
        mr[1] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        mr[2] = ch_gate.fpage(L4_CAP_FPAGE_R).raw;
        mr[3] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        mr[4] = weak_cap.fpage(L4_CAP_FPAGE_R).raw;
        mr[5] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        mr[6] = strong_cap.fpage(L4_CAP_FPAGE_RS).raw;
        auto reply = l4_ipc_call(target_cap, l4_utcb(), l4_msgtag(Channel_bind_object_protocol, 1, 3, 0),
                                 l4_timeout(l4_timeout_from_us(5000000), L4_IPC_TIMEOUT_NEVER));
        ok = !l4_msgtag_has_error(reply) && l4_msgtag_label(reply) == 0 && l4_msgtag_words(reply) == 1;
        slot = ok ? uint32_t(mr[0]) : UINT32_MAX;
        lock_state();
        --device.objects.publishing;
        device.refresh(device.notices);
    }
    if (!ok || slot >= Server_channel::Max_bound_imports || !recheck_target(device, handle, ch.owner, target))
        return false;
    ch.bound_exports.erase(std::remove_if(ch.bound_exports.begin(), ch.bound_exports.end(), [&](auto const &b) {
        return b.node_label == node_label || b.slot == slot;
    }), ch.bound_exports.end());
    ch.bound_exports.push_back({node_label, slot});
    out_slot = slot;
    return true;
}

bool ensure_channel_bound_fd(Thread_state &thread, Binder_device &device, Client_channel &ch,
                             Gate &target, uint32_t handle, std::shared_ptr<File_description> const &file,
                             uint32_t &out_slot, uint32_t &out_gen)
{
    auto const &obj = *file->object;
    if (obj.kind != File_object::Kind::Memfd || obj.ram_attrs || obj.ops || obj.unix_socket || !obj.shared_backing)
        return false;
    Transferred_fds one{file};
    if (!file->shared_offset || !obj.shared_backing->memfd_published) {
        if (prepare_fd_transfer(one, thread.process->address_space->memory, Fd_transport::Delegated) < 0)
            return false;
    }
    l4_umword_t cap_items[2 * Max_transfer_caps];
    size_t caps = fd_cap_count(one);
    if (!caps || 1 + caps > Max_transfer_caps)
        return false;
    write_fd_caps(cap_items, one);
    bool read_only = (cap_items[1] & L4_CAP_FPAGE_W) == 0;

    // ベクタの添字が受信側のslot。生きている別のFDは追い出さず、
    // 上限を超えた分だけ通常転送する。FD番号の再利用は同一視しない。
    uint32_t reuse_slot = ch.bound_fds.size();
    for (uint32_t i = 0; i < ch.bound_fds.size(); ++i) {
        auto const &entry = ch.bound_fds[i];
        auto locked = entry.file.lock();
        if (locked == file) {
            if (entry.read_only == read_only) {
                out_slot = i;
                out_gen = entry.generation;
                return true;
            }
            reuse_slot = i;
            break;
        }
        if (!locked && reuse_slot == ch.bound_fds.size())
            reuse_slot = i;
    }
    if (reuse_slot >= Server_channel::Max_bound_fds)
        return false;

    l4_umword_t fd_words[Fd_words];
    encode_fds(fd_words, one);
    auto target_cap = target.cap();
    auto ch_gate = ch.server_channel_gate.get();
    bool ok;
    uint64_t packed;
    {
        Target_pin pin(device, handle);
        unlock_state();
        auto mr = l4_utcb_mr()->mr;
        mr[0] = reuse_slot;
        std::memcpy(mr + 1, fd_words, sizeof(fd_words));
        unsigned wc = 1 + Fd_words;
        mr[wc] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        mr[wc + 1] = ch_gate.fpage(L4_CAP_FPAGE_R).raw;
        std::memcpy(mr + wc + 2, cap_items, 2 * caps * sizeof(l4_umword_t));
        auto reply = l4_ipc_call(target_cap, l4_utcb(), l4_msgtag(Channel_bind_fd_protocol, wc, 1 + caps, 0),
                                 l4_timeout(l4_timeout_from_us(5000000), L4_IPC_TIMEOUT_NEVER));
        ok = !l4_msgtag_has_error(reply) && l4_msgtag_label(reply) == 0 && l4_msgtag_words(reply) == 1;
        packed = ok ? mr[0] : 0;
        lock_state();
    }
    uint32_t slot = uint32_t(packed);
    uint32_t gen = uint32_t(packed >> 32);
    if (!ok || slot != reuse_slot || !recheck_target(device, handle, ch.owner, target))
        return false;
    if (slot == ch.bound_fds.size())
        ch.bound_fds.emplace_back();
    ch.bound_fds[slot] = {file, read_only, gen};
    out_slot = slot;
    out_gen = gen;
    return true;
}

bool rebind_channel_worker(Binder_device &device, Client_channel &ch, Gate &target, uint32_t handle)
{
    auto cpu = current_cpu_id();
    auto recv_wk = L4Re::Util::make_unique_cap<L4::Ipc_gate>();
    if (!recv_wk.is_valid())
        return false;
    auto target_cap = target.cap();
    auto ch_gate = ch.server_channel_gate.get();
    l4_umword_t r_items[2]{};
    bool ok;
    unsigned r_ic;
    {
        Target_pin pin(device, handle);
        unlock_state();
        auto br = l4_utcb_br();
        auto bdr = br->bdr, b0 = br->br[0], b1 = br->br[1];
        br->bdr = 0;
        br->br[0] = recv_wk.get().cap() | L4_RCV_ITEM_SINGLE_CAP;
        br->br[1] = 0;
        auto mr = l4_utcb_mr()->mr;
        mr[0] = cpu;
        mr[1] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        mr[2] = ch_gate.fpage(L4_CAP_FPAGE_R).raw;
        auto reply = l4_ipc_call(target_cap, l4_utcb(), l4_msgtag(Channel_rebind_protocol, 1, 1, 0),
                                 l4_timeout(l4_timeout_from_us(5000000), L4_IPC_TIMEOUT_NEVER));
        ok = !l4_msgtag_has_error(reply) && l4_msgtag_label(reply) == 0;
        r_ic = ok ? l4_msgtag_items(reply) : 0;
        if (ok && r_ic >= 1) {
            unsigned r_wc = l4_msgtag_words(reply);
            if (r_wc + 2 <= L4_UTCB_GENERIC_DATA_SIZE)
                std::memcpy(r_items, mr + r_wc, 2 * sizeof(l4_umword_t));
            else
                ok = false;
        }
        br->bdr = bdr;
        br->br[0] = b0;
        br->br[1] = b1;
        lock_state();
    }
    if (!ok || !recheck_target(device, handle, ch.owner, target))
        return false;
    ch.needs_rebind = false;
    ch.client_cpu = cpu;
    if (r_ic >= 1 && L4::Ipc::Snd_fpage(r_items[0], r_items[1]).cap_received())
        ch.server_worker_gate = std::move(recv_wk);
    else
        ch.server_worker_gate.reset();
    ch.direct_streak = 0;
    ch.miss_streak = 0;
    return true;
}
}
