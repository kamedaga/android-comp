#include "binder_ipc.h"
#include <l4/re/env>
#include <l4/sys/thread.h>
#include <pthread-l4.h>
#include <cerrno>

namespace Capcomp::Binder {
uint64_t allocate_label()
{
    static uint64_t next = Wake_label;
    return __atomic_add_fetch(&next, 4, __ATOMIC_RELAXED); // 下位2ビットはgateの権限表示用。
}

// 返信・死亡監視用gateは相手側の最後の参照が消えると削除IRQが届く。
// 経路用gateは返信権限と分け、ネスト先に転送しても元のRPCには返信できない。
long make_gate(Binder_device &device, Owned_gate &gate, uint64_t label, bool monitor,
               L4::Cap<L4::Thread> target)
{
    if (monitor) {
        long result = device.objects.enable_notifications();
        if (result < 0)
            return result;
    }
    if (!target.is_valid())
        target = device.objects.receiver;
    auto cap = L4Re::Util::make_unique_del_cap<L4::Ipc_gate>();
    if (!cap.is_valid() || l4_error(L4Re::Env::env()->factory()->create_gate(cap.get(), target, label)) < 0
        || (monitor && l4_error(cap->dec_refcnt(1)) < 0))
        return -ENOMEM;
    gate = std::move(cap);
    return 0;
}

long make_route(Binder_device &device, Looper &state)
{
    state.label = allocate_label();
    auto me = L4::Cap<L4::Thread>(pthread_l4_cap(pthread_self()));
    auto irq = L4Re::Util::make_unique_del_cap<L4::Irq>();
    if (irq.is_valid()
        && l4_error(L4Re::Env::env()->factory()->create(irq.get())) >= 0
        && l4_error(irq->bind_thread(L4::Ipc::make_cap(me, L4_CAP_FPAGE_RS), Wake_label)) >= 0
        && !l4_ipc_error(irq->unmask(), l4_utcb())
        && make_gate(device, state.route, state.label, false, me) == 0) {
        state.interrupt = std::move(irq);
        return 0;
    }
    return make_gate(device, state.route, state.label, false);
}

bool alive(Gate gate)
{
    return gate.is_valid() && l4_error(L4Re::Env::env()->task()->cap_valid(gate)) > 0;
}

// 未送信または別の待機先から明示的に差し戻された場合だけ専用受信スレッドに切り替える。
// 受理後のエラーで再送すると同じ返信を二度届ける可能性がある。
static long try_reply(Request const &request, Message const &message)
{
    unsigned n = l4_msgtag_words(message.tag);
    if (!request.direct || !message.plain()
        || message.total_items() || n + 2 > message.words.size())
        return -EAGAIN;
    unlock_state();
    auto mr = l4_utcb_mr()->mr;
    std::copy_n(message.words.data(), n, mr);
    mr[n] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
    mr[n + 1] = request.reply.get().fpage(L4_CAP_FPAGE_R).raw;
    auto tag = l4_ipc_call(request.route.front().get().cap(), l4_utcb(),
                           l4_msgtag(l4_msgtag_label(message.tag), n, 1, 0),
                           l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_NEVER));
    auto error = l4_ipc_error(tag, l4_utcb());
    lock_state();
    if (error == L4_IPC_SETIMEOUT || (!error && l4_msgtag_label(tag) == -L4_EAGAIN))
        return -EAGAIN;
    return error || l4_msgtag_label(tag) ? -EPIPE : 0;
}

// 途中の応答は受領確認だけ。最後のIPCで初めて元のtransactionを届ける。
static long send_frames(Gate target, Message const &message)
{
    auto mr = l4_utcb_mr()->mr;
    auto call = [&](l4_msgtag_t tag) -> long {
        auto reply = l4_ipc_call(target.cap(), l4_utcb(), tag,
                                 l4_timeout(l4_timeout_from_us(5000000), L4_IPC_TIMEOUT_NEVER));
        return l4_msgtag_has_error(reply) ? -EPIPE : l4_msgtag_label(reply) ? -EINVAL : 0;
    };
    if (message.all_items.empty()) {
        size_t n = std::min<size_t>(message.words.size(),
            l4_msgtag_words(message.tag) + 2 * l4_msgtag_items(message.tag));
        if (n)
            std::memcpy(mr, message.words.data(), n * sizeof(l4_umword_t));
        return call(message.tag);
    }

    constexpr size_t batch = Max_transfer_caps - 1;
    size_t first = 0;
    auto payload = message.items() + 2 * message.item_count();
    while (message.item_count() - first > batch) {
        mr[0] = first;
        std::copy_n(message.items() + 2 * first, 2 * batch, mr + 1);
        std::copy_n(payload, 2, mr + 1 + 2 * batch);
        long result = call(l4_msgtag(More_caps_protocol, 1, Max_transfer_caps, 0));
        if (result < 0) return result;
        first += batch;
    }
    size_t count = message.total_items() - first;
    std::copy_n(message.words.data(), message.header(), mr);
    mr[2] |= Continued;
    std::copy_n(message.items() + 2 * first, 2 * count, mr + message.header());
    return call(l4_msgtag(l4_msgtag_label(message.tag), message.header(), count, 0));
}

// 暗黙の返信権限は次のIPC受信で上書きされる。受付だけをここで返し、
// 実際のBC_REPLYには呼出元が渡した専用gateを使う。
static long send_message(Binder_device &device, Gate target, Message &message)
{
    // mutex解放中に別threadがBC_RELEASEしても、送信するselectorを再利用させない。
    auto &objects = device.objects;
    for (auto pin : message.pins.refs) {
        auto &ref = objects.refs[pin.id];
        ++(pin.strong ? ref.buffer_strong : ref.buffer_weak);
    }
    objects.publishing += !message.local.empty();
    unlock_state();
    long result = send_frames(target, message);
    lock_state();
    objects.publishing -= !message.local.empty();
    objects.release_buffer(message.pins);
    return result;
}

static long send_transaction(Binder_device &device, Gate target, Message &message, Looper &sender)
{
    // 送信中に別スレッドがIPCを始めても、参照取得は公開したスレッドの完了通知より先に返す。
    // libbinderは完了後にParcelが保持していた最後のローカル参照を手放せる。
    for (auto pin : message.local)
        device.objects.node_at(pin.id)->announce(pin.strong, sender.events);
    return send_message(device, target, message);
}

// 初回だけ受信側に束縛を依頼する。相手の応答待ちでLauncherを止めない。
static long connect(Binder_device &device, Gate target, unsigned owner, uint32_t handle)
{
    auto gate = L4Re::Util::make_unique_cap<L4::Ipc_gate>();
    if (!gate.is_valid())
        return -ENOMEM;
    L4::Ipc::Snd_fpage item;
    if (launcher()->outgoing(owner, device.hardware, L4::Ipc::Small_buf(gate.get().cap()), item) < 0
        || !item.cap_received())
        return -EACCES;
    Message hello;
    hello.tag = l4_msgtag(Introduce_protocol, 1, 0, 0);
    hello.words[0] = device.objects.owner;
    if (handle)
        hello.pins.refs.push_back({handle - 1, true});
    long result = send_message(device, target, hello);
    if (result >= 0)
        device.outgoing_credentials.emplace(owner, std::move(gate));
    return result;
}

bool recheck_target(Binder_device &device, uint32_t handle, uint32_t owner, Gate &target)
{
    if (!handle)
        return true;
    auto *ref = device.objects.reference(handle);
    if (!ref || !ref->has_strong() || ref->owner != owner)
        return false;
    target = ref->strong_gate.get();
    return target.is_valid();
}

long transact(Thread_state &thread, Binder_device &device, Transaction const &transaction, size_t extra, bool can_wait)
{
    auto target = context_client(device.hardware);
    const uint32_t handle = transaction.target;
    uint32_t owner = device.hardware ? 0 : 1;
    uint64_t ref_gen = 0;
    auto &state = device.looper(thread.tid);
    if (handle) {
        auto ref = device.objects.reference(handle);
        if (!ref || !ref->has_strong()) {
            append(state.events, Br_failed);
            return 0;
        }
        target = ref->strong_gate.get();
        owner = ref->owner;
        ref_gen = ref->generation;
    }
    if (!target.is_valid())
        return -EACCES;
    if (!device.buffer || state.awaiting())
        return -EBUSY;

    Gate credential;
    if (launcher().is_valid()) {
        auto &cache = device.outgoing_credentials;
        auto it = cache.find(owner);
        if (it == cache.end()) {
            long error = connect(device, target, owner, handle);
            if (error < 0)
                return error;
            // 初回の通知中はロックを解放する。解放済みのhandleで送信しない。
            if (handle) {
                auto ref = device.objects.reference(handle);
                if (!ref || !ref->has_strong() || ref->owner != owner) {
                    append(state.events, Br_failed);
                    return 0;
                }
                target = ref->strong_gate.get();
                ref_gen = ref->generation;
            }
            it = cache.find(owner);
        }
        credential = it->second.get();
    } else {
        credential = credential_client(owner);
        if (!credential.is_valid())
            return -EACCES;
    }
    bool sync = !(transaction.flags & One_way);
    if (!extra) {
        bool handled = false;
        long fast_res = sync
            ? try_fast_sync(thread, device, state, transaction, target, credential, owner, handle, can_wait, handled)
            : try_fast_oneway(thread, device, state, transaction, target, credential, owner, handle, ref_gen, handled);
        if (fast_res < 0 || handled)
            return fast_res;
        if (!recheck_target(device, handle, owner, target)) {
            append(state.events, Br_failed);
            return 0;
        }
    }

    std::vector<Gate> caps{credential};
    Call call{};
    if (sync) {
        if (!state.route.is_valid()) {
            long result = make_route(device, state);
            if (result < 0)
                return result;
        }
        call.label = allocate_label();
        call.depth = state.stack.size();
        call.accepts_fds = transaction.flags & Accept_fds;
        long result = make_gate(device, call.reply, call.label, true);
        if (result < 0)
            return result;
        caps.push_back(call.reply.get());
        caps.push_back(state.route.get());
        if (!state.stack.empty()) {
            auto &parent = state.stack.back();
            if (parent.channel_id != UINT32_MAX) {
                if (auto ch = find_server_channel_by_id(device, parent.channel_id, parent.channel_gen))
                    if (ch->route_gate.is_valid())
                        caps.push_back(ch->route_gate.get());
            } else {
                for (auto &gate : parent.route)
                    caps.push_back(gate.get());
            }
        }
    }
    Message outgoing;
    long result = encode(thread, device, transaction, caps, outgoing, extra, owner);
    if (result < 0) {
        device.refresh(state.events);
        // 送信不能な Parcel は消費して失敗を通知する。ioctl にエラーを
        // 返すと libbinder が送信済みのコマンドまで再送してしまう。
        if (result == -EMSGSIZE || result == -EOPNOTSUPP) {
            append(state.events, Br_failed);
            return 0;
        }
        return result;
    }
    if (sync) {
        outgoing.words[1] |= caller_priority(thread);
        outgoing.words[0] |= uint64_t(caps.size() - 2) << 32;
        if (state.direct_reply())
            outgoing.words[0] |= Direct_reply;
        call.transfer = outgoing.transfer;
        state.calls.push_back(std::move(call));
    }
    if (uint32_t(transaction.target))
        outgoing.pins.refs.push_back({uint32_t(transaction.target) - 1, true});
    result = send_transaction(device, target, outgoing, state);
    if (transaction.offsets_size)
        device.refresh(state.events);
    if (sync) {
        auto &pending = state.calls.back();
        pending.sending = false;
        if (result >= 0 && !pending.result && !alive(pending.reply.get()))
            pending.result = Br_dead;
        if (result < 0)
            state.calls.pop_back();
    }
    if (result < 0 || !sync)
        append(state.events, result == -EPIPE ? Br_dead : result < 0 ? Br_failed : Br_complete);
    return 0;
}

// 通常の同期RPCは返信用と経路用のgateを1つずつ受け取る。
// 同じRPCの2つだけを外し、ネスト等で経路数が異なる場合は個別に解放する。
static void release_reply_gates(Request &request)
{
    if (request.route.size() == 1) {
        auto &route = request.route.front();
        l4_fpage_t pages[] = {request.reply.get().fpage(), route.get().fpage()};
        auto task = L4Re::Env::env()->task();
        if (l4_error(task->unmap_batch(pages, 2, L4_FP_ALL_SPACES)) >= 0) {
            // unmap済みのため、再度unmapせずにスロットだけを返す。
            L4Re::Util::cap_alloc.free(request.reply.release(), L4_INVALID_CAP);
            L4Re::Util::cap_alloc.free(route.release(), L4_INVALID_CAP);
            return;
        }
    }
    request.reply.reset();
    request.route.clear();
}

long reply_transaction(Thread_state &thread, Binder_device &device, Transaction const &transaction, size_t extra)
{
    auto &state = device.looper(thread.tid);
    if (state.stack.empty() || state.awaiting() || (transaction.flags & One_way))
        return -EINVAL;
    refresh_worker_cpu(device, state);
    auto &request = state.stack.back();
    if (request.channel_id != UINT32_MAX) {
        auto ch = find_server_channel_by_id(device, request.channel_id, request.channel_gen);
        if (!ch) {
            finish_request(thread, state);
            append(state.events, Br_dead);
            return 0;
        }
        auto &space = *thread.process->address_space;
        size_t size = transaction.data_size;
        bool plain_fast = !extra && !transaction.offsets_size && !(transaction.flags & Clear_buf)
                       && !(transaction.flags & ~uint32_t(Transaction_flags))
                       && size <= Fast_sync_limit;
        bool staged = size > Fast_reply_inline_limit;
        if (plain_fast && (!staged || (ch->sync_ds && ch->sync_ds->data && size <= ch->sync_ds->size))) {
            if (staged && size >= Page_size && space.execution_threads > 1) {
                auto buffer = ch->sync_ds;
                if (!copy_sync_payload(space, *buffer, transaction))
                    return -EFAULT;
                if (find_server_channel_by_id(device, request.channel_id, request.channel_gen) != ch
                    || ch->sync_ds != buffer) {
                    finish_request(thread, state);
                    append(state.events, Br_dead);
                    return 0;
                }
            } else if (staged && !Guest_access(space).copy_in(ch->sync_ds->data, transaction.data, size))
                return -EFAULT;
            uint64_t seq = request.fast_seq;
            auto reply_cap = ch->reply_gate.get().cap();
            auto fallback_cap = ch->fallback_gate.get().cap();
            unsigned pwords = staged ? 0 : payload_words(size);
            unsigned wc = 3 + pwords;
            l4_umword_t frame[L4_UTCB_GENERIC_DATA_SIZE];
            bool rebind = ch->pool_gen != device.worker_pool_gen;
            frame[0] = transaction.flags;
            frame[1] = seq;
            frame[2] = size | (staged ? External_data : 0) | (rebind ? Fast_rebind : 0);
            if (!staged && size) {
                if (size & 7)
                    frame[2 + pwords] = 0;
                if (!Guest_access(space).copy_in(frame + 3, transaction.data, size))
                    return -EFAULT;
            }
            finish_request(thread, state);
            unlock_state();
            auto mr = l4_utcb_mr()->mr;
            std::memcpy(mr, frame, wc * sizeof(l4_umword_t));
            auto tag = l4_msgtag(Fast_reply_protocol, wc, 0, 0);
            auto r = l4_ipc_send(reply_cap, l4_utcb(), tag, l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_0));
            auto err = l4_ipc_error(r, l4_utcb());
            long res = 0;
            if (err == L4_IPC_SETIMEOUT) {
                std::memcpy(mr, frame, wc * sizeof(l4_umword_t));
                auto fb = l4_ipc_call(fallback_cap, l4_utcb(), tag,
                                      l4_timeout(l4_timeout_from_us(5000000), L4_IPC_TIMEOUT_NEVER));
                res = l4_msgtag_has_error(fb) ? -EPIPE : l4_msgtag_label(fb) ? -EINVAL : 0;
            } else if (err) {
                res = -EPIPE;
            }
            lock_state();
            append(state.events, res < 0 ? Br_dead : Br_complete);
            return 0;
        }
        // オブジェクト・FD・64KiB超の返信はfallback_gate経由で通常エンコードする。
    }

    Message outgoing;
    long result = encode(thread, device, transaction, {}, outgoing, extra);
    if (result < 0 || (outgoing.fd_count() && !(request.data.flags & Accept_fds))) {
        // 返信できない場合も BC_REPLY は消費する。ioctl 自体を失敗させると
        // libbinder が同じバッファの BC_FREE_BUFFER まで再送してしまう。
        outgoing = Message{};
        outgoing.tag = l4_msgtag(Failed_reply_protocol, 1, 0, 0);
        outgoing.words[0] = request.fast_seq;
    }
    if (request.channel_id != UINT32_MAX) {
        auto ch = find_server_channel_by_id(device, request.channel_id, request.channel_gen);
        if (!ch) {
            finish_request(thread, state);
            append(state.events, Br_dead);
            return 0;
        }
        auto fallback = ch->fallback_gate.get();
        finish_request(thread, state);
        result = send_transaction(device, fallback, outgoing, state);
        if (transaction.offsets_size)
            device.refresh(state.events);
        append(state.events, result < 0 ? Br_dead : Br_complete);
        return 0;
    }

    result = try_reply(request, outgoing);
    if (result == -EAGAIN)
        result = send_transaction(device, request.reply.get(), outgoing, state);
    // gateの最終参照を外す間も次の要求を受信できるようにする。
    auto retired = std::move(request);
    finish_request(thread, state);
    unlock_state();
    release_reply_gates(retired);
    lock_state();
    if (transaction.offsets_size)
        device.refresh(state.events);
    append(state.events, result < 0 ? Br_dead : Br_complete);
    return 0;
}

long death_command(Binder_device &device, uint32_t command, uint32_t handle, uint64_t cookie)
{
    auto &deaths = device.deaths;
    auto it = deaths.find(handle);
    if (command == Bc_done) {
        it = std::find_if(deaths.begin(), deaths.end(), [&](auto const &entry) {
            return entry.second.cookie == cookie && entry.second.delivered && !entry.second.acknowledged;
        });
        if (it == deaths.end())
            return -EINVAL;
        it->second.acknowledged = true;
        if (!it->second.clearing)
            return 0;
    } else {
        auto ref = device.objects.reference(handle);
        Gate target = ref ? ref->weak_gate.get() : handle ? Gate() : context_client(device.hardware);
        if (!target.is_valid())
            return -EINVAL;
        if (command == Bc_watch) {
            if (it != deaths.end())
                return -EBUSY;
            Death death{};
            death.cookie = cookie;
            long error = make_gate(device, death.sentinel, allocate_label(), true);
            if (error < 0)
                return error;
            it = deaths.emplace(handle, std::move(death)).first;
        } else {
            if (it == deaths.end() || it->second.busy || it->second.cookie != cookie || it->second.clearing)
                return -EINVAL;
            it->second.clearing = true;
            if (it->second.delivered && !it->second.acknowledged)
                return 0;
        }
        if (!it->second.delivered) {
            Message message;
            message.tag = l4_msgtag(command == Bc_watch ? Watch_protocol : Clear_protocol, 0, 1, 0);
            message.words[0] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
            message.words[1] = it->second.sentinel.get().fpage(L4_CAP_FPAGE_R).raw;
            if (handle)
                message.pins.refs.push_back({handle - 1, false});
            it->second.busy = true;
            long result = send_message(device, target, message);
            it->second.busy = false;
            if (command == Bc_watch) {
                if (result < 0)
                    it->second.sentinel.reset();
                check_deletions(device);
                return 0;
            }
        }
    }
    append(device.notices, Br_cleared);
    append(device.notices, cookie);
    deaths.erase(it);
    device.wake();
    return 0;
}
}
