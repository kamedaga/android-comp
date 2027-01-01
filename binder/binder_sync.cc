#include "binder_ipc.h"
#include <cerrno>

namespace Capcomp::Binder {
// 高速パス専用の軽量UTCB退避バッファ（504Bのゼロ初期化やvector生成を行わない）。
struct Fast_msg {
    l4_msgtag_t tag;
    l4_umword_t label;
    l4_umword_t words[L4_UTCB_GENERIC_DATA_SIZE];
    void capture()
    {
        if (l4_msgtag_has_error(tag))
            return;
        size_t n = std::min<size_t>(L4_UTCB_GENERIC_DATA_SIZE,
            l4_msgtag_words(tag) + 2 * l4_msgtag_items(tag));
        if (n)
            std::memcpy(words, l4_utcb_mr()->mr, n * sizeof(l4_umword_t));
    }
};

static void send_fast_dead(std::shared_ptr<Server_channel> ch, uint32_t result, uint64_t seq)
{
    auto reply_cap = ch->reply_gate.get().cap();
    auto fallback_cap = ch->fallback_gate.get().cap();
    unlock_state();
    auto tag = l4_msgtag(Fast_dead_protocol, 2, 0, 0);
    auto mr = l4_utcb_mr()->mr;
    mr[0] = result;
    mr[1] = seq;
    auto r = l4_ipc_send(reply_cap, l4_utcb(), tag, l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_0));
    if (l4_ipc_error(r, l4_utcb()) == L4_IPC_SETIMEOUT && fallback_cap != L4_INVALID_CAP) {
        mr[0] = result;
        mr[1] = seq;
        l4_ipc_call(fallback_cap, l4_utcb(), tag,
                    l4_timeout(l4_timeout_from_us(5000000), L4_IPC_TIMEOUT_NEVER));
    }
    lock_state();
}

void abort_thread_requests(Binder_device &device, Looper &state)
{
    auto pending = std::move(state.stack);
    state.stack.clear();
    for (auto &req : pending) {
        if (req.channel_id != UINT32_MAX) {
            if (auto ch = find_server_channel_by_id(device, req.channel_id, req.channel_gen))
                send_fast_dead(ch, Br_dead, req.fast_seq);
        }
    }
}

static Fast_sync_status handle_fast_sync_words(Process_state &process, Fd_table &table,
                                               Binder_device &device,
                                               l4_msgtag_t tag, l4_umword_t const *words,
                                               Request &req, Server_channel *&out_ch)
{
    out_ch = nullptr;
    unsigned wc = l4_msgtag_words(tag);
    unsigned ic = l4_msgtag_items(tag);
    if (wc < 3 || ic != 2 || wc + 2 * ic > L4_UTCB_GENERIC_DATA_SIZE)
        return Fast_sync_status::Failed;
    auto const *items = words + wc;
    L4::Ipc::Snd_fpage ch_item(items[0], items[1]);
    L4::Ipc::Snd_fpage node_item(items[2], items[3]);
    if (!ch_item.id_received() || !node_item.id_received())
        return Fast_sync_status::Failed;
    auto *ch = find_server_channel(device, ch_item.data() & ~3ULL);
    if (!ch)
        return Fast_sync_status::Failed;
    out_ch = ch;
    uint64_t node_label = node_item.data() & ~3ULL;
    auto *node = device.objects.node_at(node_label);
    if (!node && !(device.manager && node_label == Context_label))
        return Fast_sync_status::Failed;
    auto *cred = find_credential(device, ch->credential_label);
    if (!cred)
        return Fast_sync_status::Failed;
    uint32_t code = uint32_t(words[0]);
    uint32_t packed = uint32_t(words[0] >> 32);
    uint32_t flags = packed & ~Priority_mask;
    uint64_t seq = words[1];
    bool staged = (words[2] & External_data) != 0;
    bool has_meta = (words[2] & Fast_has_meta) != 0;
    size_t size = words[2] & ~(External_data | Fast_has_meta);
    if ((flags & One_way) || (flags & Clear_buf) || (flags & ~Transaction_flags) || size > Fast_sync_limit)
        return Fast_sync_status::Failed;
    unsigned data_word_off = 3;
    uint32_t meta_count = 0;
    if (has_meta) {
        if (wc < 4)
            return Fast_sync_status::Failed;
        meta_count = uint32_t(words[3]);
        if (!meta_count || meta_count > Max_fast_meta || wc < 4 + meta_count)
            return Fast_sync_status::Failed;
        data_word_off = 4 + meta_count;
    }
    void const *data_ptr = nullptr;
    if (staged) {
        if (wc != data_word_off || !ch->sync_ds || !ch->sync_ds->data || size > ch->sync_ds->size)
            return Fast_sync_status::Failed;
        data_ptr = ch->sync_ds->data;
    } else {
        size_t max_inline = (L4_UTCB_GENERIC_DATA_SIZE - data_word_off - 4) * sizeof(l4_umword_t);
        if (size > max_inline || wc != data_word_off + payload_words(size))
            return Fast_sync_status::Failed;
        data_ptr = words + data_word_off;
    }
    unsigned node_flags = node ? node->flags : device.manager_flags;
    size_t context_size = 0;
    if (node_flags & Security_context) {
        if (cred->context.empty())
            return Fast_sync_status::Failed;
        context_size = cred->context.size() + 1;
    }

    uint64_t offsets[Max_fast_meta]{};
    Fast_meta::Kind kinds[Max_fast_meta]{};
    uint32_t slots[Max_fast_meta]{};
    size_t fd_count = 0;
    if (has_meta) {
        size_t end = 0;
        for (uint32_t i = 0; i < meta_count; ++i) {
            auto [off, kind, slot, gen] = Fast_meta::decode(words[4 + i]);
            if ((off & 3) || off < end || off > size || sizeof(Flat_object) > size - off)
                return Fast_sync_status::Failed;
            end = off + sizeof(Flat_object);
            offsets[i] = off;
            kinds[i] = kind;
            slots[i] = slot;
            if (kind == Fast_meta::Object) {
                if (slot >= ch->bound_imports.size())
                    return Fast_sync_status::Retry;
                auto const &b = ch->bound_imports[slot];
                auto *ref = device.objects.reference(b.handle);
                if (!ref || !ref->has_strong() || ref->generation != b.generation || ref->owner != b.owner)
                    return Fast_sync_status::Retry;
            } else if (kind == Fast_meta::Fd) {
                if (!(node_flags & Binder_accept_fds))
                    return Fast_sync_status::Failed;
                if (slot >= ch->bound_fds.size() || !ch->bound_fds[slot].desc
                    || (ch->bound_fds[slot].generation & Fast_meta::Generation_mask) != gen)
                    return Fast_sync_status::Retry;
                ++fd_count;
            } else {
                return Fast_sync_status::Failed;
            }
        }
    }

    std::array<unsigned, Max_fast_meta> descriptors{};
    Files_guard descriptors_guard(fd_count != 0);
    if (fd_count && !table.find_free_fds(descriptors.data(), fd_count))
        return Fast_sync_status::Failed;

    if (has_meta) {
        for (uint32_t i = 0; i < meta_count; ++i) {
            if (kinds[i] == Fast_meta::Object) {
                uint32_t handle = ch->bound_imports[slots[i]].handle;
                auto *ref = device.objects.reference(handle);
                ++ref->buffer_strong;
                device.objects.incoming.refs.push_back({handle - 1, true});
            }
        }
    }

    req.node = node_label;
    req.fast_seq = seq;
    req.channel_id = ch->id;
    req.channel_gen = ch->generation;
    req.data.target = node ? node->pointer : device.node;
    req.data.cookie = node ? node->cookie : device.cookie;
    req.data.code = code;
    req.caller_nice = request_priority(packed, node_flags);
    req.data.flags = flags;
    req.data.sender_pid = cred->pid;
    req.data.sender_uid = cred->uid;
    if (!device.store(*process.address_space, req.data, data_ptr, size,
                      meta_count ? offsets : nullptr, meta_count, context_size)) {
        if (device.objects.release_buffer(device.objects.incoming))
            device.refresh(device.notices);
        return Fast_sync_status::Failed;
    }
    if (has_meta) {
        auto *dst = device.alias.data + (req.data.data - device.address);
        size_t fd_i = 0;
        for (uint32_t i = 0; i < meta_count; ++i) {
            if (kinds[i] == Fast_meta::Object) {
                Flat_object obj;
                std::memcpy(&obj, dst + offsets[i], sizeof(obj));
                obj.type = Binder_remote;
                obj.pointer = ch->bound_imports[slots[i]].handle;
                obj.cookie = 0;
                std::memcpy(dst + offsets[i], &obj, sizeof(obj));
            } else {
                auto const &cached = ch->bound_fds[slots[i]].desc;
                unsigned fd_num = descriptors[fd_i++];
                table.replace(fd_num, cached, true);
                Flat_object obj{};
                obj.type = Binder_fd;
                obj.pointer = fd_num;
                std::memcpy(dst + offsets[i], &obj, sizeof(obj));
            }
        }
    }
    if (context_size) {
        size_t offset = payload_words(size) * 8 + meta_count * sizeof(uint64_t);
        req.secctx = req.data.data + offset;
        std::memcpy(device.alias.data + (req.secctx - device.address), cred->context.c_str(), context_size);
    }
    return Fast_sync_status::Ok;
}

Fast_sync_status handle_fast_sync_request(Process_state &process, Fd_table &table,
                                          Binder_device &device,
                                          Message const &message, Request &req, Server_channel *&out_ch)
{
    return handle_fast_sync_words(process, table, device, message.tag, message.words.data(), req, out_ch);
}

static bool handle_fast_reply_words(Process_state &process, Binder_device &device,
                                    l4_msgtag_t tag, l4_umword_t const *words, Call &call)
{
    if (!call.fast || call.result)
        return false;
    auto proto = l4_msgtag_label(tag);
    unsigned wc = l4_msgtag_words(tag);
    unsigned ic = l4_msgtag_items(tag);
    if (ic != 0)
        return false;
    if (proto == Fast_dead_protocol) {
        if (wc != 2 || words[1] != call.seq)
            return false;
        uint32_t code = uint32_t(words[0]);
        call.result = code == Fast_retry_code ? Fast_retry_code
                    : code == Br_dead ? Br_dead : Br_failed;
        return true;
    }
    if (proto != Fast_reply_protocol || wc < 3 || words[1] != call.seq)
        return false;
    uint32_t flags = uint32_t(words[0]);
    bool staged = (words[2] & External_data) != 0;
    if ((words[2] & Fast_rebind) && call.channel)
        call.channel->needs_rebind = true;
    size_t size = words[2] & ~(External_data | Fast_rebind);
    if ((flags & One_way) || (flags & ~Transaction_flags) || size > Fast_sync_limit)
        return false;
    void const *data_ptr = nullptr;
    if (staged) {
        if (wc != 3 || !call.channel || !call.channel->sync_ds || !call.channel->sync_ds->data
            || size > call.channel->sync_ds->size)
            return false;
        data_ptr = call.channel->sync_ds->data;
    } else {
        if (size > Fast_reply_inline_limit || wc != 3 + payload_words(size))
            return false;
        data_ptr = words + 3;
    }
    call.response.flags = flags;
    call.result = device.store(*process.address_space, call.response, data_ptr, size, nullptr, 0, 0)
                ? Br_reply : Br_failed;
    return true;
}

bool handle_fast_reply_message(Process_state &process, Binder_device &device,
                               Message const &message, Call &call)
{
    return handle_fast_reply_words(process, device, message.tag, message.words.data(), call);
}

static void process_direct_reply_wait(Thread_state &thread, Binder_device &device, Looper &state, Fast_msg const &msg)
{
    if (l4_msgtag_has_error(msg.tag)) {
        state.proof.reset();
        return;
    }
    if (msg.label == Wake_label) {
        state.interrupt->unmask();
        return;
    }
    auto proto = l4_msgtag_label(msg.tag);
    uint64_t lbl = msg.label & ~3ULL;
    auto &call = state.calls.back();
    if (call.fast && lbl == call.label && (proto == Fast_reply_protocol || proto == Fast_dead_protocol)) {
        handle_fast_reply_words(*thread.process, device, msg.tag, msg.words, call);
        return;
    }
    if (lbl == state.label && proto == Fast_doorbell_protocol) {
        device.wake_if_waiters(thread.tid);
        if (l4_msgtag_items(msg.tag) == 1 && l4_msgtag_words(msg.tag) + 2 <= L4_UTCB_GENERIC_DATA_SIZE) {
            auto const *it = msg.words + l4_msgtag_words(msg.tag);
            if (L4::Ipc::Snd_fpage(it[0], it[1]).cap_received())
                state.proof.reset();
        }
        return;
    }
    if (lbl == state.label && proto == Fast_sync_protocol) {
        Request req;
        Server_channel *ch = nullptr;
        auto st = handle_fast_sync_words(*thread.process, *thread.files, device, msg.tag, msg.words, req, ch);
        if (st == Fast_sync_status::Ok) {
            device.queue.push_back(std::move(req));
            device.wake_if_waiters(thread.tid);
        } else if (ch && l4_msgtag_words(msg.tag) >= 2) {
            send_fast_dead(device.server_channels[ch->id],
                           st == Fast_sync_status::Retry ? Fast_retry_code : Br_failed, msg.words[1]);
        }
        return;
    }
    Message message;
    message.tag = msg.tag;
    message.label = msg.label;
    size_t n = std::min<size_t>(message.words.size(), l4_msgtag_words(msg.tag) + 2 * l4_msgtag_items(msg.tag));
    if (n)
        std::memcpy(message.words.data(), msg.words, n * sizeof(l4_umword_t));
    long status = -L4_EACCESS;
    if (message.plain() && message.valid(1)
        && message.total_items() == 1) {
        L4::Ipc::Snd_fpage item(message.items()[0], message.items()[1]);
        if (item.id_received()) {
            // 同じthreadでも別のBinderデバイスの応答を待っている場合がある。
            if (lbl != state.label || (item.data() & ~3ULL) != call.label)
                status = -L4_EAGAIN;
            else if (receive_reply(*thread.process, *thread.files, device, message, 1, call))
                status = 0;
        }
    }
    if (status)
        state.proof.reset();
    l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(status, 0, 0, 0),
                 l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_NEVER));
}

// 経路gateはネストした呼出先も持ち得る。今回の返信gateが自Taskの
// local IDとして返された場合だけ、オブジェクトのない返信を直接受け取る。
void wait_reply(Thread_state &thread, Binder_device &device, Looper &state)
{
    if (!state.proof.is_valid()) {
        state.proof = L4Re::Util::make_unique_cap<void>();
        if (!state.proof.is_valid())
            return (void)device.work.wait(thread);
    }
    struct Receive {
        Looper &state;
        Fast_msg msg;
    } r{state, {}};
    device.work.wait_ipc(thread, state.interrupt.get().cap(), [](void *arg) {
        auto &r = *static_cast<Receive *>(arg);
        auto br = l4_utcb_br();
        auto bdr = br->bdr, first = br->br[0], second = br->br[1];
        br->bdr = 0;
        br->br[0] = r.state.proof.get().cap() | L4_RCV_ITEM_SINGLE_CAP | L4_RCV_ITEM_LOCAL_ID;
        br->br[1] = 0;
        r.msg.tag = l4_ipc_wait(l4_utcb(), &r.msg.label, L4_IPC_NEVER);
        r.msg.capture();
        br->bdr = bdr;
        br->br[0] = first;
        br->br[1] = second;
    }, &r);
    process_direct_reply_wait(thread, device, state, r.msg);
}

static bool process_direct_request_msg(Thread_state &thread, Binder_device &device,
                                       unsigned fd, Looper &state, Fast_msg const &msg)
{
    if (msg.label == Wake_label) {
        state.interrupt->unmask();
        return false;
    }
    auto proto = l4_msgtag_label(msg.tag);
    uint64_t lbl = msg.label & ~3ULL;
    auto check_unwanted_caps = [&]() {
        unsigned wc = l4_msgtag_words(msg.tag), ic = l4_msgtag_items(msg.tag);
        if (wc + 2 * ic > L4_UTCB_GENERIC_DATA_SIZE) {
            state.scratch0.reset();
            state.scratch1.reset();
            return;
        }
        auto const *items = msg.words + wc;
        if (ic >= 1 && L4::Ipc::Snd_fpage(items[0], items[1]).cap_received())
            state.scratch0.reset();
        if (ic >= 2 && L4::Ipc::Snd_fpage(items[2], items[3]).cap_received())
            state.scratch1.reset();
    };
    if (lbl == state.label && proto == Fast_doorbell_protocol) {
        check_unwanted_caps();
        return false;
    }
    if (lbl == state.label && proto == Fast_sync_protocol) {
        check_unwanted_caps();
        bool fd_ok = thread.files->refers_to(fd, &device) && !thread.process->exited;
        Request req;
        Server_channel *ch = nullptr;
        auto st = (fd_ok && state.direct_wait())
            ? handle_fast_sync_words(*thread.process, *thread.files, device, msg.tag, msg.words, req, ch)
            : Fast_sync_status::Failed;
        if (st == Fast_sync_status::Ok) {
            deliver_request(device, thread.tid, state, std::move(req), true);
            return true;
        }
        if (ch && l4_msgtag_words(msg.tag) >= 2)
            send_fast_dead(device.server_channels[ch->id],
                           st == Fast_sync_status::Retry ? Fast_retry_code : (fd_ok ? Br_failed : Br_dead),
                           msg.words[1]);
        return false;
    }
    check_unwanted_caps();
    // 旧direct_reply等で待機先が一致しない場合は受信スレッドへ差し戻す。
    if (proto == Transaction_protocol || proto == Transfer_protocol) {
        l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(-L4_EAGAIN, 0, 0, 0),
                     l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_NEVER));
    }
    return false;
}

bool poll_direct_request(Thread_state &thread, Binder_device &device, unsigned fd, Looper &state)
{
    if (!state.scratch0.is_valid()) {
        state.scratch0 = L4Re::Util::make_unique_cap<void>();
        if (!state.scratch0.is_valid())
            return false;
    }
    if (!state.scratch1.is_valid()) {
        state.scratch1 = L4Re::Util::make_unique_cap<void>();
        if (!state.scratch1.is_valid())
            return false;
    }
    Fast_msg msg;
    l4_umword_t err = 0;
    auto cap0 = state.scratch0.get().cap() | L4_RCV_ITEM_SINGLE_CAP | L4_RCV_ITEM_LOCAL_ID;
    auto cap1 = state.scratch1.get().cap() | L4_RCV_ITEM_SINGLE_CAP | L4_RCV_ITEM_LOCAL_ID;
    // 複数ワーカー稼働時は他ワーカーの並列性を確保するためmutexを外して即時受信する。
    bool release_lock = device.threads.size() > 1;
    if (release_lock)
        unlock_state();
    auto br = l4_utcb_br();
    auto bdr = br->bdr, b0 = br->br[0], b1 = br->br[1], b2 = br->br[2];
    br->bdr = 0;
    br->br[0] = cap0;
    br->br[1] = cap1;
    br->br[2] = 0;
    msg.tag = l4_ipc_wait(l4_utcb(), &msg.label, L4_IPC_BOTH_TIMEOUT_0);
    if (l4_msgtag_has_error(msg.tag))
        err = l4_utcb_tcr()->error;
    else
        msg.capture();
    br->bdr = bdr;
    br->br[0] = b0;
    br->br[1] = b1;
    br->br[2] = b2;
    if (release_lock)
        lock_state();
    if (l4_msgtag_has_error(msg.tag)) {
        if ((err & L4_IPC_ERROR_MASK) != L4_IPC_RETIMEOUT) {
            state.scratch0.reset();
            state.scratch1.reset();
        }
        return false;
    }
    return process_direct_request_msg(thread, device, fd, state, msg);
}

void wait_request(Thread_state &thread, Binder_device &device, unsigned fd, Looper &state)
{
    if (!state.scratch0.is_valid()) {
        state.scratch0 = L4Re::Util::make_unique_cap<void>();
        if (!state.scratch0.is_valid())
            return (void)device.work.wait(thread);
    }
    if (!state.scratch1.is_valid()) {
        state.scratch1 = L4Re::Util::make_unique_cap<void>();
        if (!state.scratch1.is_valid())
            return (void)device.work.wait(thread);
    }
    // 待機直前に共有リングの起床フラグを立て、取りこぼしを防ぐ。
    if (rings_have_ready(device, true))
        return;
    struct Receive {
        Looper &state;
        Fast_msg msg;
    } r{state, {}};
    device.work.wait_ipc(thread, state.interrupt.get().cap(), [](void *arg) {
        auto &r = *static_cast<Receive *>(arg);
        auto br = l4_utcb_br();
        auto bdr = br->bdr, b0 = br->br[0], b1 = br->br[1], b2 = br->br[2];
        br->bdr = 0;
        br->br[0] = r.state.scratch0.get().cap() | L4_RCV_ITEM_SINGLE_CAP | L4_RCV_ITEM_LOCAL_ID;
        br->br[1] = r.state.scratch1.get().cap() | L4_RCV_ITEM_SINGLE_CAP | L4_RCV_ITEM_LOCAL_ID;
        br->br[2] = 0;
        r.msg.tag = l4_ipc_wait(l4_utcb(), &r.msg.label, L4_IPC_NEVER);
        r.msg.capture();
        br->bdr = bdr;
        br->br[0] = b0;
        br->br[1] = b1;
        br->br[2] = b2;
    }, &r);
    if (l4_msgtag_has_error(r.msg.tag)) {
        state.scratch0.reset();
        state.scratch1.reset();
        return;
    }
    process_direct_request_msg(thread, device, fd, state, r.msg);
}

// 成功時はデータワード数、通常転送に戻す場合は0、ゲストへ返すエラーは負値。
// チャネル登録の間はロックが外れるため、コピー後にもオブジェクトを再確認する。
static long prepare_sync_frame(Thread_state &thread, Binder_device &device, Client_channel &ch,
                               Transaction const &transaction, Gate &target, uint32_t handle,
                               size_t meta_count, l4_umword_t *frame)
{
    auto &space = *thread.process->address_space;
    size_t size = transaction.data_size;
    uint64_t meta_words[Max_fast_meta]{};
    uint64_t orig_offsets[Max_fast_meta]{};
    Flat_object orig_objs[Max_fast_meta]{};
    if (meta_count) {
        {
            Guest_access access(space);
            auto data = static_cast<unsigned char const *>(access.input(transaction.data, size));
            if (!size || !data || !access.copy_in(orig_offsets, transaction.offsets, transaction.offsets_size))
                return -EFAULT;
            size_t end = 0;
            for (size_t i = 0; i < meta_count; ++i) {
                uint64_t off = orig_offsets[i];
                if ((off & 3) || off < end || off > size || sizeof(Flat_object) > size - off)
                    return 0;
                end = off + sizeof(Flat_object);
                std::memcpy(&orig_objs[i], data + off, sizeof(Flat_object));
                if (orig_objs[i].type != Binder_local && orig_objs[i].type != Binder_fd)
                    return 0;
            }
        }
        for (size_t i = 0; i < meta_count; ++i) {
            if (orig_objs[i].type == Binder_local) {
                auto found = std::find_if(device.objects.nodes.begin(), device.objects.nodes.end(), [&](auto const &n) {
                    return n.pointer == orig_objs[i].pointer;
                });
                if (found == device.objects.nodes.end() || found->cookie != orig_objs[i].cookie
                    || !found->strong_announced || !found->weak_announced
                    || !found->strong.cap.is_valid() || !found->weak.cap.is_valid())
                    return 0;
                uint32_t slot = 0;
                if (!ensure_channel_bound_object(device, ch, target, handle, *found, slot))
                    return 0;
                meta_words[i] = Fast_meta::encode(orig_offsets[i], Fast_meta::Object, slot);
            } else {
                if (orig_objs[i].pointer > UINT32_MAX)
                    return 0;
                Files_guard files;
                auto file = thread.files->share(uint32_t(orig_objs[i].pointer));
                if (!file)
                    return -EBADF;
                uint32_t slot = 0, gen = 0;
                if (!ensure_channel_bound_fd(thread, device, ch, target, handle, file, slot, gen))
                    return 0;
                meta_words[i] = Fast_meta::encode(orig_offsets[i], Fast_meta::Fd, slot, gen);
            }
        }
    }

    unsigned data_word_off = meta_count ? unsigned(4 + meta_count) : 3U;
    size_t max_inline = (L4_UTCB_GENERIC_DATA_SIZE - data_word_off - 4) * sizeof(l4_umword_t);
    bool staged = size > max_inline;
    if (staged && !ensure_channel_sync_ds(device, ch, target, handle))
        return 0;
    // 接続・拡張中はロックが外れる。コピー直前に送信元のマッピングを調べる。
    if (ch.broken)
        return 0;

    unsigned pwords = staged ? 0 : payload_words(size);
    unsigned wc = data_word_off + pwords;
    frame[0] = uint64_t(transaction.code) | (uint64_t(transaction.flags | caller_priority(thread)) << 32);
    frame[2] = size | (staged ? External_data : 0) | (meta_count ? Fast_has_meta : 0);
    if (meta_count) {
        frame[3] = meta_count;
        for (size_t i = 0; i < meta_count; ++i)
            frame[4 + i] = meta_words[i];
    }
    unsigned char *payload_dst = staged
        ? ch.sync_ds->data
        : reinterpret_cast<unsigned char *>(frame + data_word_off);
    if (size) {
        if (!staged && (size & 7))
            frame[data_word_off + pwords - 1] = 0;
        if (staged && !meta_count && size >= Page_size && space.execution_threads > 1) {
            auto buffer = ch.sync_ds;
            {
                Target_pin pin(device, handle);
                if (!copy_sync_payload(space, *buffer, transaction))
                    return -EFAULT;
            }
            if (ch.broken || ch.sync_busy || ch.sync_ds != buffer
                || !recheck_target(device, handle, ch.owner, target))
                return 0;
        } else if (!Guest_access(space).copy_in(payload_dst, transaction.data, size))
            return -EFAULT;
        // ロック解放中にゲスト側がオブジェクト内容を書き換えていないか確認する。
        for (size_t i = 0; i < meta_count; ++i) {
            Flat_object now_obj;
            std::memcpy(&now_obj, payload_dst + orig_offsets[i], sizeof(now_obj));
            if (std::memcmp(&now_obj, &orig_objs[i], sizeof(now_obj)) != 0)
                return 0;
        }
    }
    frame[wc] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
    frame[wc + 1] = ch.server_channel_gate.get().fpage(L4_CAP_FPAGE_R).raw;
    frame[wc + 2] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
    frame[wc + 3] = target.fpage(L4_CAP_FPAGE_R).raw;
    return wc;
}

long try_fast_sync(Thread_state &thread, Binder_device &device, Looper &state,
                   Transaction const &transaction, Gate target, Gate credential,
                   uint32_t owner, uint32_t handle, bool can_wait, bool &handled)
{
    handled = false;
    size_t meta_count = transaction.offsets_size / sizeof(uint64_t);
    if (!state.stack.empty() || !state.calls.empty()
        || (transaction.offsets_size % sizeof(uint64_t)) || meta_count > Max_fast_meta
        || (meta_count && !can_wait)
        || (transaction.flags & Clear_buf) || (transaction.flags & ~uint32_t(Transaction_flags))
        || transaction.data_size > Fast_sync_limit)
        return 0;
    auto ch = get_or_setup_channel(device, state, target, credential, owner, handle);
    if (!ch || ch->sync_busy || ch->broken)
        return 0;
    refresh_worker_cpu(device, state);
    if ((ch->needs_rebind || ch->client_cpu != state.cpu)
        && !rebind_channel_worker(device, *ch, target, handle))
        return 0;
    if (ch->sync_busy || ch->broken)
        return 0;

    l4_umword_t frame[L4_UTCB_GENERIC_DATA_SIZE];
    long words = prepare_sync_frame(thread, device, *ch, transaction, target, handle, meta_count, frame);
    if (words <= 0)
        return words;
    unsigned wc = words;

    Call call{};
    call.fast = true;
    static uint64_t next_call_seq = 1;
    call.seq = __atomic_fetch_add(&next_call_seq, 1, __ATOMIC_RELAXED);
    call.label = ch->reply_label;
    call.depth = 0;
    call.accepts_fds = (transaction.flags & Accept_fds) != 0;
    call.sending = false;
    call.channel = ch;
    ch->sync_busy = true;
    state.calls.push_back(std::move(call));

    frame[1] = state.calls.back().seq;
    size_t frame_words = wc + 4;
    auto send_tag = l4_msgtag(Fast_sync_protocol, wc, 2, 0);

    bool sent = false;
    if (can_wait && ch->server_worker_gate.is_valid()) {
        if (!state.proof.is_valid())
            state.proof = L4Re::Util::make_unique_cap<void>();
        if (state.proof.is_valid()) {
            // 一度でも直接待機ワーカーへ到達した接続は高負荷キュー待ちを許容し、
            // epoll待機サーバーのみ連続未達後にゼロ待ちへ切り替える。
            bool zero_probe = !ch->ever_direct && ch->miss_streak >= 3 && (ch->miss_streak & 63) != 0;
            l4_timeout_t send_to = zero_probe
                ? l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_NEVER)
                : ch->ever_direct
                ? l4_timeout(l4_timeout_from_us(1000), L4_IPC_TIMEOUT_NEVER)
                : l4_timeout(l4_timeout_from_us(200), L4_IPC_TIMEOUT_NEVER);
            struct Exchange {
                Looper &state;
                l4_cap_idx_t dest;
                l4_msgtag_t send_tag;
                l4_timeout_t timeout;
                l4_umword_t const *frame;
                size_t frame_words;
                Fast_msg reply;
                l4_umword_t error;
            } ex{state, ch->server_worker_gate.get().cap(), send_tag, send_to, frame, frame_words, {}, 0};
            {
                Target_pin pin(device, handle);
                device.work.wait_ipc(thread, state.interrupt.get().cap(), [](void *arg) {
                    auto &ex = *static_cast<Exchange *>(arg);
                    auto br = l4_utcb_br();
                    auto bdr = br->bdr, b0 = br->br[0], b1 = br->br[1];
                    br->bdr = 0;
                    br->br[0] = ex.state.proof.get().cap() | L4_RCV_ITEM_SINGLE_CAP | L4_RCV_ITEM_LOCAL_ID;
                    br->br[1] = 0;
                    std::memcpy(l4_utcb_mr()->mr, ex.frame, ex.frame_words * sizeof(l4_umword_t));
                    ex.reply.tag = l4_ipc_send_and_wait(ex.dest, l4_utcb(), ex.send_tag, &ex.reply.label,
                                                        ex.timeout);
                    if (l4_msgtag_has_error(ex.reply.tag))
                        ex.error = l4_utcb_tcr()->error;
                    else
                        ex.reply.capture();
                    br->bdr = bdr;
                    br->br[0] = b0;
                    br->br[1] = b1;
                }, &ex);
            }
            bool snd_err = l4_msgtag_has_error(ex.reply.tag) && ((ex.error & L4_IPC_ERROR_MASK) != 0)
                        && ((ex.error & 1) == 0);
            if (!snd_err) {
                sent = true;
                ch->ever_direct = true;
                ch->miss_streak = 0;
                if (ch->direct_streak < 255)
                    ++ch->direct_streak;
                process_direct_reply_wait(thread, device, state, ex.reply);
                if (meta_count) {
                    // 同期待ちの相手からこのスレッドへのコールバックが来たら、
                    // write_read の通常の配送ループに戻して先に処理する。
                    auto callback_pending = [&] {
                        return std::any_of(device.queue.begin(), device.queue.end(),
                                           [&](auto const &req) { return req.destination == thread.tid; });
                    };
                    while (!state.calls.empty() && state.calls.back().fast && !state.calls.back().result
                           && !thread.process->group_exiting && !signal_ready(thread) && !callback_pending())
                        wait_reply(thread, device, state);
                    if (!state.calls.empty() && state.calls.back().fast
                        && state.calls.back().result == Fast_retry_code) {
                        ch->sync_busy = false;
                        ch->bound_exports.clear();
                        ch->bound_fds.clear();
                        state.calls.pop_back();
                        return 0;
                    }
                }
            } else {
                auto code = ex.error & L4_IPC_ERROR_MASK;
                if (code == L4_IPC_ENOT_EXISTENT)
                    ch->server_worker_gate.reset();
                else if (code == L4_IPC_SETIMEOUT) {
                    ch->direct_streak = 0;
                    ch->miss_streak = ch->miss_streak == 255 ? 16 : uint8_t(ch->miss_streak + 1);
                    if (ch->miss_streak >= 4)
                        ch->ever_direct = false;
                }
            }
        }
    } else if (!can_wait && ch->server_worker_gate.is_valid()) {
        auto dest = ch->server_worker_gate.get().cap();
        l4_umword_t err;
        {
            Target_pin pin(device, handle);
            unlock_state();
            std::memcpy(l4_utcb_mr()->mr, frame, frame_words * sizeof(l4_umword_t));
            auto r = l4_ipc_send(dest, l4_utcb(), send_tag, l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_0));
            err = l4_ipc_error(r, l4_utcb());
            lock_state();
        }
        if (!err)
            sent = true;
        else if (err == L4_IPC_ENOT_EXISTENT)
            ch->server_worker_gate.reset();
    }

    if (!sent) {
        // Server workerがビジーまたはepoll待機中のため、Server Receiverへフォールバックする。
        auto target_cap = target.cap();
        long label_err;
        {
            Target_pin pin(device, handle);
            unlock_state();
            std::memcpy(l4_utcb_mr()->mr, frame, frame_words * sizeof(l4_umword_t));
            auto reply = l4_ipc_call(target_cap, l4_utcb(), send_tag,
                                     l4_timeout(l4_timeout_from_us(5000000), L4_IPC_TIMEOUT_NEVER));
            label_err = l4_msgtag_has_error(reply) ? -EPIPE : l4_msgtag_label(reply);
            lock_state();
        }
        if (label_err == -L4_EAGAIN && meta_count) {
            ch->sync_busy = false;
            ch->bound_exports.clear();
            ch->bound_fds.clear();
            if (!state.calls.empty() && state.calls.back().fast)
                state.calls.pop_back();
            return 0;
        }
        if (label_err != 0) {
            ch->sync_busy = false;
            if (!state.calls.empty() && state.calls.back().fast)
                state.calls.pop_back();
            handled = true;
            append(state.events, label_err == -EPIPE ? Br_dead : Br_failed);
            return 0;
        }
    }
    handled = true;
    return 0;
}
}
