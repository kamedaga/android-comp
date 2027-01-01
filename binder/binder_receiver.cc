#include "binder_ipc.h"
#include <l4/re/env>
#include <l4/sys/thread.h>
#include <pthread-l4.h>
#include <cerrno>
#include <charconv>
#include <cstdio>

namespace Capcomp::Binder {
// 2種類のデバイスでhandleと受信gateのラベルが重複するため受信先も分ける。
struct Receiver {
    pthread_t thread{};
    L4::Cap<L4::Thread> cap;
    std::mutex binding;
    std::weak_ptr<Binder_device> current;
    bool stopping = false;

    std::shared_ptr<Binder_device> pin()
    {
        std::lock_guard lock(binding);
        return current.lock();
    }
};
static Receiver receivers[2];

L4::Cap<L4::Ipc_gate> context_client(bool hardware)
{
    return L4Re::Env::env()->get_cap<L4::Ipc_gate>(hardware ? "linux_hwbinder" : "linux_binder");
}

L4::Cap<Launcher> launcher()
{
    return L4Re::Env::env()->get_cap<Launcher>("launcher");
}

// 委譲試験では発行窓口を使わず、渡された資格情報をそのまま使う。
L4::Cap<L4::Ipc_gate> credential_client(uint32_t owner)
{
    auto env = L4Re::Env::env();
    if (owner == 1)
        return env->get_cap<L4::Ipc_gate>("binder_identity");
    char name[16];
    std::snprintf(name, sizeof(name), "bto_%u", owner);
    return env->get_cap<L4::Ipc_gate>(name);
}
static L4::Cap<L4::Ipc_gate> context_server(bool hardware = false)
{
    return L4Re::Env::env()->get_cap<L4::Ipc_gate>(hardware ? "hwbinder_mgr" : "binder_mgr");
}

long bind_credentials(Binder_device &device)
{
    if (device.objects.owner)
        return 0;
    device.credentials.clear();
    if (!device.objects.receiver.is_valid())
        return -EIO;

    if (auto issuer = launcher(); issuer.is_valid())
        return issuer->identify(device.objects.owner);

    // 固定gateを渡す委譲試験用。
    // owner番号は相手Task向けの資格情報を選ぶために使い、認可は受信gateのlabelで行う。
    uint32_t owner = 0;
    auto env = L4Re::Env::env();
    for (auto entry = env->initial_caps(); entry && entry->flags != ~0UL; ++entry) {
        char name[17]{};
        std::memcpy(name, entry->name, sizeof(entry->name));
        if (std::memcmp(name, "bcred_", 6))
            continue;
        // bcred_UID_PID または bcred_OWNER_UID_PID。各数値の桁あふれも拒否する。
        unsigned fields[3]{};
        unsigned count = 0;
        auto last = name + std::strlen(name);
        for (char const *cursor = name + 6; ; ) {
            if (count == 3) return -EINVAL;
            auto field = std::from_chars(cursor, last, fields[count++]);
            if (field.ec != std::errc{}) return -EINVAL;
            if (field.ptr == last) break;
            if (*field.ptr != '_') return -EINVAL;
            cursor = field.ptr + 1;
        }
        if (count < 2) return -EINVAL;
        unsigned id = count == 3 ? fields[0] : 1, uid = fields[count - 2], pid = fields[count - 1];
        if (!pid || pid > INT32_MAX || !id || (owner && owner != id))
            return -EINVAL;
        owner = id;
        uint64_t label = Credential_base + 4 * device.credentials.size();
        auto gate = L4::Cap<L4::Ipc_gate>(entry->cap);
        long result = l4_error(gate->bind_thread(L4::Ipc::make_cap(device.objects.receiver, L4_CAP_FPAGE_RS), label));
        if (result < 0)
            return -EIO;
        device.credentials.push_back({label, uid, pid, {}});
    }
    if (device.credentials.empty())
        return -EACCES;
    device.objects.owner = owner;
    return 0;
}

long bind_manager(Binder_device &device, File_namespace &root, Flat_object const &object)
{
    auto context = context_server(device.hardware);
    if (!context.is_valid())
        return -EACCES;
    if (device.manager)
        return -EBUSY;
    long result = bind_credentials(device);
    if (result < 0)
        return result;
    // 固定gateではSIDを起動用の表から取得する。動的発行時にはLauncherから受け取る。
    // 未設定ならlibbinderが通常のBINDER_SET_CONTEXT_MGRへフォールバックできる。
    if (object.flags & Security_context) {
        for (auto &credential : device.credentials) {
            char path[64];
            std::snprintf(path, sizeof(path), "proc/%u/attr/current", credential.pid);
            std::shared_ptr<File_object> file;
            if (lookup_file(root, path, file) < 0 || !file->size || file->size >= 512
                || std::memchr(file->data, 0, file->size))
                return -EOPNOTSUPP;
            credential.context.assign(reinterpret_cast<char const *>(file->data), file->size);
        }
    }
    if (l4_error(context->bind_thread(L4::Ipc::make_cap(device.objects.receiver, L4_CAP_FPAGE_RS), Context_label)) < 0)
        return -EIO;
    device.node = object.pointer;
    device.cookie = object.cookie;
    device.manager_flags = object.flags;
    device.manager = true;
    return 0;
}

Credential const *find_credential(Binder_device const &device, uint64_t label)
{
    for (auto const &c : device.credentials)
        if (c.label == label)
            return &c;
    return nullptr;
}

void check_deletions(Binder_device &device)
{
    auto before = device.notices.size();
    bool completed = false;
    device.refresh(device.notices);
    for (auto &entry : device.threads) {
        // 受付の完了したチャネルだけを監視する。別スレッドの接続失敗で
        // 既存の呼出しまで監視を失わないよう、fallback_gateの寿命に合わせる。
        for (auto &ch : entry.second.channels)
            if (!ch->broken && !alive(ch->fallback_gate.get()))
                ch->broken = true;
        for (auto &call : entry.second.calls) {
            if (call.sending || call.result)
                continue;
            if (call.fast ? !alive(call.channel->fallback_gate.get()) : !alive(call.reply.get())) {
                call.result = Br_dead;
                completed = true;
            }
        }
    }
    for (auto &entry : device.deaths) {
        auto &death = entry.second;
        if (!death.busy && !death.delivered && !death.clearing && !alive(death.sentinel.get())) {
            append(device.notices, Br_death);
            append(device.notices, death.cookie);
            death.delivered = true;
        }
    }
    // 通常の返信gate破棄でもIRQが届く。新たに読めるものがなければ通知しない。
    if (completed || before != device.notices.size())
        device.wake();
}

Received_gate take_gate(Binder_device &device, Message const &message, unsigned index)
{
    if (index >= message.total_items())
        return {};
    auto items = message.items() + 2 * index;
    if (!L4::Ipc::Snd_fpage(items[0], items[1]).cap_received())
        return {};
    return Received_gate(Gate(device.objects.slots[index].release().cap()));
}

static bool receive_watch(Binder_device &device, Message const &message, uint64_t label)
{
    if (l4_msgtag_words(message.tag) || l4_msgtag_items(message.tag) != 1
        || (!(device.manager && label == Context_label) && !device.objects.node_at(label - 4)))
        return false;
    auto gate = take_gate(device, message, 0);
    if (!gate.is_valid())
        return false;
    auto &list = device.sentinels;
    list.erase(std::remove_if(list.begin(), list.end(), [&](auto &item) {
        return !alive(item.get()) || l4_error(L4Re::Env::env()->task()->cap_equal(item.get(), gate.get())) > 0;
    }), list.end());
    if (l4_msgtag_label(message.tag) == Watch_protocol) {
        if (list.size() >= 1024)
            return false;
        list.push_back(std::move(gate));
    }
    return true;
}

// 通知のsourceは検索キーにすぎない。自Task宛てに発行済みのgateだけを
// Launcherから受け取り、以後のtransactionでカーネルが返すlocal IDを検証する。
static bool introduce(Binder_device &device, Message const &message, uint64_t label)
{
    auto issuer = launcher();
    if (!issuer.is_valid() || l4_msgtag_words(message.tag) != 1 || l4_msgtag_items(message.tag)
        || !message.words[0] || message.words[0] > UINT32_MAX
        || (!(device.manager && label == Context_label) && !device.objects.node_at(label)))
        return false;
    unsigned source = message.words[0];
    uint64_t id = Credential_base + 4ULL * source;
    for (auto const &entry : device.credentials)
        if (entry.label == id)
            return true;

    auto gate = L4Re::Util::make_unique_cap<L4::Ipc_gate>();
    if (!gate.is_valid())
        return false;
    Identity info{};
    L4::Ipc::Snd_fpage item;
    if (issuer->incoming(source, device.hardware, info, L4::Ipc::Small_buf(gate.get().cap()), item) < 0
        || !item.cap_received()
        || l4_error(gate->bind_thread(L4::Ipc::make_cap(device.objects.receiver, L4_CAP_FPAGE_RS), id)) < 0)
        return false;
    device.credentials.push_back({id, info.uid, info.pid, info.context});
    return true;
}

static bool receive_message(Process_state &process, Fd_table &table, Binder_device &device,
                            Message &message, Reply_out &out)
{
    uint64_t label = message.label & ~3ULL;
    auto proto = l4_msgtag_label(message.tag);
    if (proto == Introduce_protocol) {
        out.wake = false;
        return introduce(device, message, label);
    }
    if (proto == Watch_protocol || proto == Clear_protocol) {
        out.wake = false;
        return receive_watch(device, message, label);
    }
    if (proto == Fast_doorbell_protocol) {
        if (l4_msgtag_words(message.tag) != 0 || l4_msgtag_items(message.tag) != 1)
            return false;
        L4::Ipc::Snd_fpage ch_item(message.words[0], message.words[1]);
        if (!ch_item.id_received() || !find_server_channel(device, ch_item.data() & ~3ULL))
            return false;
        out.wake = true;
        return true;
    }
    if (proto == Failed_reply_protocol) {
        if (l4_msgtag_items(message.tag) || l4_msgtag_words(message.tag) != 1)
            return false;
        for (auto &[tid, state] : device.threads) {
            if (state.calls.empty()) continue;
            auto &call = state.calls.back();
            if (call.label != label || call.result || (call.fast && message.words[0] != call.seq))
                continue;
            call.result = Br_failed;
            out.reply_tid = tid;
            return true;
        }
        return false;
    }
    if (proto == Fast_reply_protocol || proto == Fast_dead_protocol) {
        for (auto &entry : device.threads) {
            auto &state = entry.second;
            if (state.calls.empty() || !state.calls.back().fast || state.calls.back().label != label)
                continue;
            out.reply_tid = entry.first;
            return handle_fast_reply_message(process, device, message, state.calls.back());
        }
        return false;
    }
    if (proto == Fast_sync_protocol) {
        drain_before_enqueue(process, device);
        Request req;
        Server_channel *ch = nullptr;
        auto st = handle_fast_sync_request(process, table, device, message, req, ch);
        if (st == Fast_sync_status::Retry) {
            out.tag = l4_msgtag(-L4_EAGAIN, 0, 0, 0);
            out.wake = false;
            return true;
        }
        if (st != Fast_sync_status::Ok)
            return false;
        device.queue.push_back(std::move(req));
        return true;
    }

    if (!message.plain() && !message.extended())
        return receive_channel_control(process, device, message, out);
    if (!message.valid(0))
        return false;
    for (auto &entry : device.threads) {
        auto &state = entry.second;
        if (state.calls.empty() || state.calls.back().label != label)
            continue;
        out.reply_tid = entry.first;
        return receive_reply(process, table, device, message, 0, state.calls.back());
    }
    auto node = device.objects.node_at(label);
    if ((!node && !(device.manager && label == Context_label)) || !message.valid(1))
        return false;
    L4::Ipc::Snd_fpage item(message.items()[0], message.items()[1]);
    auto credential = find_credential(device, item.data() & ~3ULL);
    if (!item.id_received() || !credential)
        return false;
    Request request;
    request.node = label;
    auto &data = request.data;
    data.target = node ? node->pointer : device.node;
    data.cookie = node ? node->cookie : device.cookie;
    data.code = message.words[0];
    data.flags = message.words[1] & Transaction_flags;
    data.sender_pid = data.flags & One_way ? 0 : credential->pid;
    data.sender_uid = credential->uid;
    unsigned index = 1;
    unsigned routes = (message.words[0] & ~Direct_reply) >> 32;
    if (!(data.flags & One_way)) {
        request.reply = take_gate(device, message, index++);
        if (!request.reply.is_valid() || !routes || routes > Binder_max_items - 2)
            return false;
        // 呼出経路のうち自Taskに戻ったgateだけがlocal IDになる。
        // 直近の呼出元から順に調べ、待機中の同じguest threadへ戻す。
        for (unsigned i = 0; i < routes; ++i, ++index) {
            if (index >= message.item_count())
                return false;
            auto words = message.items() + 2 * index;
            L4::Ipc::Snd_fpage route(words[0], words[1]);
            if (route.id_received()) {
                if (!request.destination)
                    for (auto &entry : device.threads)
                        if (entry.second.label == (route.data() & ~3ULL) && entry.second.awaiting())
                            request.destination = entry.first;
            } else {
                auto gate = take_gate(device, message, index);
                if (!gate.is_valid())
                    return false;
                if (!i && (message.words[0] & Direct_reply))
                    request.direct = true;
                request.route.push_back(std::move(gate));
            }
        }
    } else if (routes)
        return false;
    if (!drain_before_enqueue(process, device, (data.flags & One_way) ? label : 0))
        return false;
    unsigned flags = node ? node->flags : device.manager_flags;
    request.caller_nice = request_priority(message.words[1], flags);
    auto &context = credential->context;
    size_t offset = payload_words(message.size()) * 8 + message.count() * 8;
    if (flags & Security_context) {
        // SIDは受信側のNamespaceと検証済みgateから決定する。送信側のpayloadには依存しない。
        if (context.empty())
            return false;
    }
    size_t context_size = flags & Security_context ? context.size() + 1 : 0;
    if (message.staged()) {
        if (!message.external() || message.item_count() != index)
            return false;
        auto words = message.items() + index * 2;
        if (!L4::Ipc::Snd_fpage(words[0], words[1]).cap_received())
            return false;
        auto buffer = device.transfers.map(device.objects.slots[index], message.size(), !(data.flags & One_way));
        if (!buffer || !device.store(*process.address_space, data, buffer->data,
                                     message.size(), nullptr, 0, context_size))
            return false;
        // 別の要求で写像が置き換わったときはBC_REPLYで通常の送信に戻す。
        request.transfer = buffer;
    } else if (!decode(process, table, device, message, index, data, flags & Binder_accept_fds, context_size))
        return false;
    if (flags & Security_context) {
        request.secctx = data.data + offset;
        std::memcpy(device.alias.data + (request.secctx - device.address), context.c_str(), context.size() + 1);
    }
    device.queue.push_back(std::move(request));
    return true;
}

// 送信元が指定した数値だけでは別の送信と混ざり得る。宛先gateと本文の
// Dataspaceが両方同じ場合に限り、カーネルが返したlocal IDも含めて連結する。
static bool receive_frame(Process_state &process, Fd_table &files, Binder_device &device,
                          Message &message, Reply_out &out)
{
    auto &pending = device.batches;
    bool more = l4_msgtag_label(message.tag) == More_caps_protocol;
    if (!more && (l4_msgtag_words(message.tag) < Header_words || !(message.words[2] & Continued)))
        return receive_message(process, files, device, message, out);

    unsigned count = l4_msgtag_items(message.tag);
    if (more) {
        if (l4_msgtag_words(message.tag) != 1 || count != Max_transfer_caps) return false;
    } else {
        message.words[2] &= ~Continued;
        if (!message.valid(1) || !message.external()) return false;
    }
    auto key = message.items() + 2 * (count - 1);
    if (!L4::Ipc::Snd_fpage(key[0], key[1]).cap_received()) return false;
    auto &slots = device.objects.slots;
    auto payload = slots[count - 1].get();
    auto it = std::find_if(pending.begin(), pending.end(), [&](auto &p) {
        return p.label == message.label
            && l4_error(L4Re::Env::env()->task()->cap_equal(p.payload.get(), payload)) > 0;
    });
    if (it == pending.end()) {
        if (!more || message.words[0] || pending.size() >= 8) return false;
        timespec now{};
        clock_gettime(CLOCK_MONOTONIC, &now);
        pending.push_back({message.label, now.tv_sec + 10, std::move(slots[count - 1]), {}, {}});
        it = pending.end() - 1;
    }
    if ((more && message.words[0] != it->slots.size()) || it->slots.size() + count > Binder_max_items) {
        pending.erase(it);
        return false;
    }
    size_t n = count - more;
    it->items.insert(it->items.end(), message.items(), message.items() + 2 * n);
    for (size_t i = 0; i < n; ++i) it->slots.push_back(std::move(slots[i]));
    if (more) return true;

    // 元の受信枠を復元してから次のIPCを待つ。変換に失敗した場合も残ったcapを破棄する。
    message.all_items = std::move(it->items);
    slots.swap(it->slots);
    bool ok = receive_message(process, files, device, message, out);
    std::printf("[capcomp-binder] Assembled transaction: code=%u bytes=%zu objects=%zu caps=%zu accepted=%d\n", unsigned(message.words[0]), message.size(), message.count(), message.total_items(), ok);
    slots.swap(it->slots);
    pending.erase(it);
    return ok;
}

static void *receive_loop(void *arg)
{
    auto &receiver = *static_cast<Receiver *>(arg);
    lock_state(State_domain::Idle);
    // fdを閉じてもIPC待機がdeviceの寿命を延ばさないよう、受信枠だけを独立して保持する。
    Binder_objects windows;
    auto timeout = L4_IPC_NEVER;
    for (;;) {
        if (windows.prepare_receive() < 0) {
            // 受信枠が尽きても停止要求は受けられるようにする。
            l4_utcb_br()->bdr = 0;
            l4_utcb_br()->br[0] = 0;
        } else
            windows.receive_windows();
        Message message;
        message.tag = l4_ipc_wait(l4_utcb(), &message.label, timeout);
        message.capture();
        if (message.label == 0 && __atomic_load_n(&receiver.stopping, __ATOMIC_ACQUIRE))
            return nullptr;
        auto device = receiver.pin();
        if (!device) {
            windows.release_received(message.tag, message.words.data());
            if (!l4_msgtag_has_error(message.tag))
                l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(-L4_EACCESS, 0, 0, 0),
                             l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_NEVER));
            timeout = L4_IPC_NEVER;
        } else {
            Device_scope owner(device->mutex);
            // 送信元が分割途中で終了した場合も、次の取引を待たずに受領済みのcapを返す。
            if (!device->batches.empty()) {
                timespec now{};
                clock_gettime(CLOCK_MONOTONIC, &now);
                auto &pending = device->batches;
                while (!pending.empty() && pending.front().expires <= now.tv_sec)
                    pending.erase(pending.begin());
            }
            if (l4_msgtag_has_error(message.tag)) {
                windows.release_received(message.tag, message.words.data());
            } else if (message.label == Binder_delete_label && device->objects.deletion_irq.is_valid()) {
                check_deletions(*device);
                device->objects.deletion_irq->unmask();
            } else {
                bool ok = false;
                Reply_out out;
                {
                    auto process = device->process.lock();
                    auto files = device->files.lock();
                    if (process && files && !process->exited) {
                        windows.slots.swap(device->objects.slots);
                        ok = receive_frame(*process, *files, *device, message, out);
                        windows.slots.swap(device->objects.slots);
                    }
                }
                windows.release_received(message.tag, message.words.data());
                if (ok && out.count)
                    std::memcpy(l4_utcb_mr()->mr, out.words, out.count * sizeof(l4_umword_t));
                l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), ok ? out.tag : l4_msgtag(-L4_EACCESS, 0, 0, 0),
                             l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_NEVER));
                // 同期返信は対応する呼出元だけが消費できる。デバイス全体の通知や
                // epollの可読通知は、通常要求と同じく取りこぼさない。
                if (out.wake && ok && out.reply_tid && device->notices.empty()) {
                    device->readiness.notify(Ready_read);
                    device->work.notify_thread(out.reply_tid);
                } else if (out.wake) {
                    bool need_all = !device->notices.empty();
                    if (!need_all) {
                        for (auto const &req : device->queue)
                            if (req.destination) {
                                need_all = true;
                                break;
                            }
                    }
                    if (!need_all) {
                        for (auto const &entry : device->threads)
                            if (entry.second.awaiting() && entry.second.calls.back().result) {
                                need_all = true;
                                break;
                            }
                    }
                    if (need_all)
                        device->wake();
                    else if (!device->queue.empty() || rings_have_ready(*device, false))
                        device->wake_if_waiters();
                }
            }
            timeout = L4_IPC_NEVER;
            if (!device->batches.empty()) {
                timespec now{};
                clock_gettime(CLOCK_MONOTONIC, &now);
                auto us = (device->batches.front().expires - now.tv_sec) * 1000000L - now.tv_nsec / 1000;
                timeout = l4_timeout(L4_IPC_TIMEOUT_NEVER, l4_timeout_from_us(std::max(1L, us)));
            }
        }
    }
}

long start_receiver(std::shared_ptr<Binder_device> const &device)
{
    // ARTはHALを使用しない構成でも終了処理で/dev/hwbinderを開く。
    if (device->hardware && !context_client(true).is_valid() && !context_server(true).is_valid())
        return 0;
    auto &receiver = receivers[device->hardware];
    if (receiver.pin())
        return -EBUSY;
    if (!receiver.cap.is_valid()) {
        long error = create_native_thread(&receiver.thread, receive_loop, &receiver);
        if (error < 0)
            return error;
        receiver.cap = L4::Cap<L4::Thread>(pthread_l4_cap(receiver.thread));
    }
    device->objects.receiver = receiver.cap;
    if (launcher().is_valid() && bind_credentials(*device) < 0)
        return -EACCES;
    std::lock_guard lock(receiver.binding);
    receiver.current = device;
    return 0;
}
}

namespace Capcomp {
using namespace Binder;

bool binder_available()
{
    return context_server().is_valid()
        || (context_client().is_valid() && (launcher().is_valid() || credential_client().is_valid()));
}

void binder_thread_exit(uint32_t tid)
{
    for (auto &receiver : receivers)
        if (auto device = receiver.pin()) {
            auto it = device->threads.find(tid);
            if (it != device->threads.end()) {
                abort_thread_requests(*device, it->second);
                device->erase_looper(tid);
            }
        }
}

void finish_binder_receiver()
{
    for (auto &receiver : receivers) {
        if (!receiver.cap.is_valid()) continue;
        __atomic_store_n(&receiver.stopping, true, __ATOMIC_RELEASE);
        l4_ipc_send(receiver.cap.cap(), l4_utcb(), l4_msgtag(0, 0, 0, 0), L4_IPC_NEVER);
        pthread_join(receiver.thread, nullptr);
    }
}
}
