#include "binder_device.h"
#include "../include/credentials.h"
#include "lifecycle.h"
#include "fd_transfer.h"
#include <l4/re/env>
#include <pthread-l4.h>
#include <cerrno>
#include <cstdio>
#include <charconv>

namespace Capcomp {
namespace Binder {
constexpr long Watch_protocol = 0x5a64, Clear_protocol = 0x5a65;
constexpr long Transaction_protocol = 0x5a60;
constexpr long Objects_protocol = 0x5a62;
constexpr long Introduce_protocol = 0x5a67;
constexpr long Files_protocol = 0x5a63;
constexpr unsigned Header_words = 3;
constexpr long More_caps_protocol = 0x5a6b;
constexpr uint64_t Continued = 1ULL << 62;
constexpr uint64_t External_data = 1ULL << 63;
constexpr unsigned Context_label = 4;
constexpr uint64_t Credential_base = 0x42494e4400000000ULL;
// 2種類のデバイスでhandleと受信gateのラベルが重複するため受信先も分ける。
struct Receiver {
    pthread_t thread{};
    L4::Cap<L4::Thread> cap;
    std::weak_ptr<Binder_device> current;
    bool stopping = false;
};
Receiver receivers[2];
uint64_t next_label = 0x4252504c00000000ULL;

L4::Cap<L4::Ipc_gate> context_client(bool hardware)
{
    return L4Re::Env::env()->get_cap<L4::Ipc_gate>(hardware ? "linux_hwbinder" : "linux_binder");
}

static L4::Cap<Launcher> launcher()
{
    return L4Re::Env::env()->get_cap<Launcher>("launcher");
}

// 委譲試験では発行窓口を使わず、渡された資格情報をそのまま使う。
static L4::Cap<L4::Ipc_gate> credential_client(uint32_t owner = 1)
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

static unsigned payload_words(size_t bytes)
{
    return (bytes + sizeof(l4_umword_t) - 1) / sizeof(l4_umword_t);
}

// fdの個数はParcelを読んだ後に分かるため、複製前に必要な最大領域を予約する。
static size_t external_bytes(size_t size, size_t count)
{
    auto words = payload_words(size) + count + Fd_words * Max_transferred_fds;
    return (words * sizeof(l4_umword_t) + Page_size - 1) & ~(Page_size - 1);
}

static long bind_credentials(Binder_device &device)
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

// 受信側のguestへ返すまでにUTCBの内容を退避する。mutex取得でもIPCが発生し得る。
struct Message {
    l4_msgtag_t tag{};
    l4_umword_t label = 0;
    std::array<l4_umword_t, L4_UTCB_GENERIC_DATA_SIZE> words{};
    // 1回で収まる場合は従来どおりwordsだけを使う。
    std::vector<l4_umword_t> all_items;
    // IPC完了までは送信元のfdが閉じられてもCapabilityを保持する。
    Transferred_fds sent_files;
    std::unique_ptr<Local_dataspace> outgoing;
    std::vector<unsigned char> incoming;
    Binder_holds pins;
    std::vector<Binder_holds::Reference> local;
    void capture() { std::memcpy(words.data(), l4_utcb_mr()->mr, sizeof(words)); }
    bool files() const { return l4_msgtag_label(tag) == Files_protocol; }
    bool extended() const { return files() || l4_msgtag_label(tag) == Objects_protocol; }
    unsigned header() const { return Header_words + extended() + files(); }
    size_t fd_count() const { return files() ? words[4] : 0; }
    bool external() const { return words[2] & External_data; }
    size_t size() const { return words[2] & ~External_data; }
    size_t body_words() const { return payload_words(size()) + count() + Fd_words * fd_count(); }
    size_t total_items() const { return all_items.empty() ? l4_msgtag_items(tag) : all_items.size() / 2; }
    size_t item_count() const { return total_items() - external(); }
    l4_umword_t *fd_words() { return offsets() + count(); }
    // 下位32ビットはオブジェクト数。SGのときだけ上位に元のParcel長を載せる。
    size_t count() const { return extended() ? uint32_t(words[3]) : 0; }
    size_t parcel_size() const { return extended() && words[3] >> 32 ? words[3] >> 32 : size(); }
    unsigned char *data()
    {
        if (external())
            return outgoing ? outgoing->data : incoming.data();
        return reinterpret_cast<unsigned char *>(words.data() + header());
    }
    uint64_t *offsets() { return reinterpret_cast<uint64_t *>(data()) + payload_words(size()); }
    l4_umword_t const *items() const
    {
        return all_items.empty() ? words.data() + l4_msgtag_words(tag) : all_items.data();
    }
    bool valid(unsigned credentials) const
    {
        unsigned wc = l4_msgtag_words(tag), items = l4_msgtag_items(tag);
        if (l4_msgtag_has_error(tag) || (!extended() && l4_msgtag_label(tag) != Transaction_protocol)
            || wc < header() || wc + 2 * items > words.size() || items > Max_transfer_caps || total_items() > Binder_max_items
            || size() > Buffer_limit || (external() && !size()) || count() > Binder_max_objects
            || fd_count() > Max_transferred_fds || (fd_count() && !count())
            || wc != header() + (external() ? 0 : body_words())
            || (words[1] & ~uint64_t(Transaction_flags)))
            return false;
        return total_items() >= credentials + external();
    }

    // 最後のitemだけがpayload用。相手が所有する内容を検査後に再読しないよう、
    // 受信側へ一度コピーしてからobjectの変換に進む。
    bool receive_data(Binder_objects &objects)
    {
        if (!external())
            return true;
        auto index = item_count();
        L4::Ipc::Snd_fpage item(items()[2*index], items()[2*index + 1]);
        if (!item.cap_received())
            return false;
        Local_dataspace source;
        source.cap = L4Re::Util::Unique_cap<L4Re::Dataspace>(L4::Cap<L4Re::Dataspace>(objects.slots[index].release().cap()));
        size_t bytes = external_bytes(size(), count());
        L4Re::Dataspace::Stats stats{};
        if (source.cap->info(&stats) < 0 || stats.size != bytes || source.attach(bytes, L4Re::Rm::F::R) < 0)
            return false;
        incoming.assign(source.data, source.data + body_words() * sizeof(l4_umword_t));
        return true;
    }
};

// HIDLの文字列・配列はParcel本体の外にある。送信時に本文の後ろへ詰め、
// 受信時に親バッファ中のポインタも含めて受信側の番地へ直す。
constexpr uint32_t Binder_ptr = 0x70742a85;
constexpr uint32_t Binder_fda = 0x66646185;
struct Fd_array {
    uint32_t type, pad;
    uint64_t count, parent, offset;
};
struct Buffer_object {
    uint32_t type, flags;
    uint64_t data, length, parent, offset;
};

// native_handle内のfd配列は親オブジェクトのコピーの中にある。
static bool fd_array(unsigned char const *data, size_t size, uint64_t const *offsets,
                     size_t i, size_t &start, size_t &count)
{
    if (sizeof(Fd_array) > size - offsets[i]) return false;
    Fd_array fds;
    std::memcpy(&fds, data + offsets[i], sizeof(fds));
    if (fds.parent >= i || fds.count > Max_transferred_fds || (fds.offset & 3)) return false;
    Buffer_object parent;
    if (sizeof(parent) > size - offsets[fds.parent]) return false;
    std::memcpy(&parent, data + offsets[fds.parent], sizeof(parent));
    if (parent.type != Binder_ptr || fds.offset > parent.length
        || fds.count > (parent.length - fds.offset) / sizeof(uint32_t)) return false;
    start = parent.data + fds.offset;
    count = fds.count;
    return true;
}

static bool valid_offsets(Message &message)
{
    size_t size = message.parcel_size();
    if (size > message.size()) return false;
    size_t end = 0, cursor = payload_words(size) * 8;
    for (size_t i = 0; i < message.count(); ++i) {
        uint64_t offset = message.offsets()[i];
        if ((offset & 3) || offset < end || offset > size
            || sizeof(Flat_object) > size - offset)
            return false;
        end = offset + sizeof(Flat_object);
        uint32_t type;
        std::memcpy(&type, message.data() + offset, sizeof(type));
        if (type == Binder_fda) {
            if (sizeof(Fd_array) > size - offset) return false;
            end = offset + sizeof(Fd_array);
            continue;
        }
        if (type != Binder_ptr) continue;
        if (sizeof(Buffer_object) > size - offset) return false;
        end = offset + sizeof(Buffer_object);
        Buffer_object obj;
        std::memcpy(&obj, message.data() + offset, sizeof(obj));
        if (obj.flags > 1 || cursor > message.size() || obj.data != cursor
            || obj.length > message.size() - cursor) return false;
        if (obj.flags) {
            if (obj.parent >= i) return false;
            Buffer_object parent;
            auto where = message.offsets()[obj.parent];
            if (sizeof(parent) > size - where) return false;
            std::memcpy(&parent, message.data() + where, sizeof(parent));
            if (parent.type != Binder_ptr || obj.offset > parent.length
                || sizeof(uint64_t) > parent.length - obj.offset) return false;
        }
        cursor += payload_words(obj.length) * 8;
    }
    return size == message.size() || cursor == message.size();
}

static void relocate_buffers(Message &message, unsigned char *out, uint64_t base)
{
    for (size_t i = 0; i < message.count(); ++i) {
        auto offset = message.offsets()[i];
        uint32_t type;
        std::memcpy(&type, out + offset, sizeof(type));
        if (type != Binder_ptr) continue;
        Buffer_object obj;
        std::memcpy(&obj, message.data() + offset, sizeof(obj));
        obj.data += base;
        std::memcpy(out + offset, &obj, sizeof(obj));
        if (obj.flags) {
            Buffer_object parent;
            std::memcpy(&parent, message.data() + message.offsets()[obj.parent], sizeof(parent));
            std::memcpy(out + parent.data + obj.offset, &obj.data, sizeof(obj.data));
        }
    }
}

static long encode(Thread_state &thread, Binder_device &device, Transaction const &transaction,
            std::vector<Gate> caps, Message &message, size_t extra, uint32_t destination = 0)
{
    auto &space = *thread.process->address_space;
    size_t count = transaction.offsets_size / sizeof(uint64_t);
    if (transaction.offsets_size % sizeof(uint64_t) || count > Binder_max_objects
        || transaction.data_size > Buffer_limit || (transaction.flags & ~uint32_t(Transaction_flags)))
        return -EOPNOTSUPP;
    if ((transaction.data_size && !space.readable(transaction.data, transaction.data_size))
        || (count && !space.readable(transaction.offsets, transaction.offsets_size)))
        return -EFAULT;
    size_t cursor = payload_words(transaction.data_size) * 8;
    if ((extra & 7) || extra > Buffer_limit - cursor || (extra && !count))
        return -EINVAL;
    size_t bytes_total = extra ? cursor + extra : transaction.data_size;
    // 受領したoffsetとpayloadを一度だけコピーし、型の検査と変換で同じ内容を使う。
    // 小さい要求では従来どおりUTCB内に収める。objectがある場合は変換用の領域も見積もる。
    std::array<unsigned char, sizeof(message.words)> small{};
    auto payload = small.data();
    auto allocate_payload = [&]() -> long {
        if (!space.memory.is_valid())
            return -EACCES;
        size_t bytes = external_bytes(bytes_total, count);
        message.outgoing = std::make_unique<Local_dataspace>();
        if (message.outgoing->allocate(bytes, space.memory) < 0)
            return -ENOMEM;
        payload = message.outgoing->data;
        return 0;
    };
    if (bytes_total > small.size()) {
        long error = allocate_payload();
        if (error < 0)
            return error;
    }
    std::array<uint64_t, Binder_max_objects> offsets{};
    if (transaction.data_size)
        std::memcpy(payload, reinterpret_cast<void const *>(transaction.data), transaction.data_size);
    if (count)
        std::memcpy(offsets.data(), reinterpret_cast<void const *>(transaction.offsets), transaction.offsets_size);
    Transferred_fds files;
    // 返信先と強参照はfdを運ぶ。RだけのgateではFiascoが通知用IRQのSを落とし、
    // 受信側がepoll用のThreadにbindできない。gate自体の管理権は渡さない。
    std::array<bool, Binder_max_items> transfer_s{};
    if (caps.size() >= 2)
        transfer_s[1] = true;
    std::array<bool, Binder_max_objects> returning{};
    size_t end = 0, total = caps.size();
    for (size_t i = 0; i < count; ++i) {
        uint64_t offset = offsets[i];
        if ((offset & 3) || offset < end || offset > transaction.data_size
            || sizeof(Flat_object) > transaction.data_size - offset)
            return -EINVAL;
        end = offset + sizeof(Flat_object);
        Flat_object object;
        std::memcpy(&object, payload + offset, sizeof(object));
        switch (object.type) {
        case Binder_fda: {
            size_t start, n;
            if (!fd_array(payload, transaction.data_size, offsets.data(), i, start, n)) return -EINVAL;
            if (n > Max_transferred_fds - files.size()) return -EMSGSIZE;
            end = offset + sizeof(Fd_array);
            for (size_t j = 0; j < n; ++j) {
                uint32_t fd;
                std::memcpy(&fd, payload + start + j * 4, 4);
                auto file = thread.files->share(fd);
                if (!file) return -EBADF;
                files.push_back(file);
            }
            break;
        }
        case Binder_ptr: {
            Buffer_object obj;
            if (sizeof(obj) > transaction.data_size - offset) return -EINVAL;
            end = offset + sizeof(obj);
            std::memcpy(&obj, payload + offset, sizeof(obj));
            if (cursor > bytes_total || obj.length > bytes_total - cursor) return -EINVAL;
            if (obj.length) {
                if (!space.readable(obj.data, obj.length)) return -EFAULT;
                std::memcpy(payload + cursor, reinterpret_cast<void const *>(obj.data), obj.length);
            }
            obj.data = cursor;
            cursor += payload_words(obj.length) * 8;
            std::memcpy(payload + offset, &obj, sizeof(obj));
            break;
        }
        case Binder_remote: {
            // 所有Taskへ戻す強参照なら、strong gateのlabelだけで元のnodeを識別できる。
            auto ref = object.pointer <= UINT32_MAX ? device.objects.reference(object.pointer) : nullptr;
            if (!ref || !ref->has_strong()) return -EINVAL;
            returning[i] = destination && ref->owner == destination;
            total += returning[i] ? 1 : 2;
            break;
        }
        case Binder_local: total += 2; break;
        case Binder_weak_local: case Binder_weak_remote: ++total; break;
        case Binder_fd: {
            uint32_t fd = object.pointer;
            auto file = thread.files->share(fd);
            if (!file)
                return -EBADF;
            if (files.size() == Max_transferred_fds)
                return -EMSGSIZE;
            files.push_back(file);
            break;
        }
        default: return -EOPNOTSUPP;
        }
    }
    if (extra && cursor != bytes_total) return -EINVAL;
    total += fd_cap_count(files);
    unsigned words = Header_words + !!count + !files.empty() + count + Fd_words * files.size();
    if (total <= Max_transfer_caps && words + 2 * total + payload_words(bytes_total) <= message.words.size())
        words += payload_words(bytes_total);
    else {
        // 複数の共有メモリを渡すとCapabilityだけでUTCBがほぼ埋まる。
        // オフセット表とfd情報も本文に続けて同じDataspaceに置く。
        words = Header_words + !!count + !files.empty();
        if (!transaction.data_size || total + 1 > Binder_max_items)
            return -EMSGSIZE;
        if (!message.outgoing) {
            long error = allocate_payload();
            if (error < 0)
                return error;
            std::memcpy(payload, small.data(), bytes_total);
        }
    }
    long protocol = !files.empty() ? Files_protocol : count ? Objects_protocol : Transaction_protocol;
    message.tag = l4_msgtag(protocol, words, 0, 0);
    message.words[0] = transaction.code;
    message.words[1] = transaction.flags;
    message.words[2] = bytes_total | (message.outgoing ? External_data : 0);
    if (count)
        message.words[3] = count | (extra ? transaction.data_size << 32 : 0);
    if (!files.empty())
        message.words[4] = files.size();
    if (!message.outgoing && transaction.data_size)
        std::memcpy(message.data(), payload, bytes_total);
    if (count)
        std::memcpy(message.offsets(), offsets.data(), transaction.offsets_size);
    long prepared = prepare_fd_transfer(files, space.memory, Fd_transport::Delegated);
    if (prepared < 0)
        return prepared;
    size_t fd_index = 0;
    for (size_t i = 0; i < count; ++i) {
        auto address = message.data() + message.offsets()[i];
        Flat_object object;
        std::memcpy(&object, address, sizeof(object));
        if (object.type == Binder_ptr) continue;
        if (object.type == Binder_fda) {
            Fd_array fds;
            std::memcpy(&fds, address, sizeof(fds));
            fd_index += fds.count;
            continue;
        }
        if (object.type == Binder_fd) {
            object.pointer = fd_index++;
            object.cookie = 0;
            std::memcpy(address, &object, sizeof(object));
            continue;
        }
        if (returning[i]) {
            auto ref = device.objects.reference(object.pointer);
            if (!ref || !ref->has_strong() || ref->owner != destination) return -EINVAL;
            caps.push_back(ref->strong_gate.get());
            message.pins.refs.push_back({object.pointer - 1, true});
            object.type = Binder_local;
            object.pointer = object.cookie = 0;
            std::memcpy(address, &object, sizeof(object));
            continue;
        }
        if (object.type == Binder_local || object.type == Binder_weak_local) {
            // Launcher経由なら通常のサービスも受信gateごとに送信元のSIDを取得できる。
            // 固定gateではmanager登録時にSIDを読み込んだ場合だけ利用できる。
            if ((object.flags & Security_context) && !(device.manager_flags & Security_context)
                && !launcher().is_valid())
                return -EOPNOTSUPP;
            long result = bind_credentials(device);
            if (result < 0)
                return result;
        }
        bool remote = object.type == Binder_remote || object.type == Binder_weak_remote;
        uint64_t handle = object.pointer;
        long result = device.objects.export_object(object, caps, message.local);
        if (result < 0)
            return result;
        if (object.type == Binder_remote)
            transfer_s[caps.size() - 1] = true;
        if (remote)
            message.pins.refs.push_back({handle - 1, object.type == Binder_remote});
        std::memcpy(address, &object, sizeof(object));
    }
    size_t item_count = total + bool(message.outgoing);
    if (item_count > Max_transfer_caps)
        message.all_items.resize(2 * item_count);
    else
        message.tag = l4_msgtag(protocol, words, item_count, 0);
    auto items = message.all_items.empty() ? message.words.data() + words : message.all_items.data();
    for (size_t i = 0; i < caps.size(); ++i) {
        items[2*i] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        items[2*i + 1] = caps[i].fpage(transfer_s[i] ? L4_CAP_FPAGE_RS : L4_CAP_FPAGE_R).raw;
    }
    if (!files.empty()) {
        encode_fds(message.fd_words(), files);
        write_fd_caps(items + 2 * caps.size(), files);
        message.sent_files = std::move(files);
    }
    if (message.outgoing) {
        // 本文はこの送信専用。全ての分割IPCに同じ読取り専用capを添える。
        items[2 * total] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        items[2 * total + 1] = message.outgoing->cap.get().fpage(L4_CAP_FPAGE_R).raw;
    }
    return 0;
}

static bool decode(Process_state &process, Fd_table &table, Binder_device &device,
                   Message &message, unsigned credentials, Transaction &transaction, bool accepts_fds, size_t context_size = 0)
{
    if (!message.valid(credentials) || (message.fd_count() && !accepts_fds)
        || !device.buffer || message.size() > device.buffer->size
        || !message.receive_data(device.objects) || !valid_offsets(message))
        return false;
    size_t index = credentials;
    auto fail = [&] {
        if (device.objects.release_buffer(device.objects.incoming))
            device.objects.refresh(device.notices);
        return false;
    };
    std::vector<size_t> fd_offsets;
    std::array<bool, Max_transferred_fds> borrowed{};
    for (size_t i = 0; i < message.count(); ++i) {
        auto address = message.data() + message.offsets()[i];
        Flat_object object;
        std::memcpy(&object, address, sizeof(object));
        if (object.type == Binder_ptr) continue;
        if (object.type == Binder_fda) {
            size_t start, n;
            if (!fd_array(message.data(), message.parcel_size(), message.offsets(), i, start, n)
                || n > Max_transferred_fds - fd_offsets.size()) return fail();
            for (size_t j = 0; j < n; ++j) {
                borrowed[fd_offsets.size()] = true;
                fd_offsets.push_back(start + j * 4);
            }
            continue;
        }
        if (object.type == Binder_fd) {
            if (fd_offsets.size() == Max_transferred_fds || object.pointer != fd_offsets.size() || object.cookie)
                return fail();
            fd_offsets.push_back(message.offsets()[i]);
            continue;
        }
        if (device.objects.import_object(object, message.items(), index, message.item_count()) < 0)
            return fail();
        std::memcpy(address, &object, sizeof(object));
    }
    if (fd_offsets.size() != message.fd_count())
        return fail();
    Transferred_fds files;
    std::array<unsigned, Max_transferred_fds> descriptors{};
    if (!fd_offsets.empty()) {
        size_t caps = fd_cap_count(message.fd_words(), fd_offsets.size());
        if (!caps || index + caps != message.item_count())
            return fail();
        for (size_t i = index; i < index + caps; ++i) {
            L4::Ipc::Snd_fpage item(message.items()[2*i], message.items()[2*i+1]);
            if (!item.cap_received())
                return fail();
        }
        if (!table.find_free_fds(descriptors.data(), fd_offsets.size()))
            return fail();
        if (decode_fds(message.fd_words(), fd_offsets.size(), device.objects.slots,
                       index, process.family, files, Fd_transport::Delegated, device.objects.owner) < 0)
            return fail();
        index += caps;
        for (size_t i = 0; i < fd_offsets.size(); ++i) {
            if (borrowed[i]) {
                std::memcpy(message.data() + fd_offsets[i], &descriptors[i], sizeof(uint32_t));
                continue;
            }
            Flat_object object{};
            object.type = Binder_fd;
            object.pointer = descriptors[i];
            std::memcpy(message.data() + fd_offsets[i], &object, sizeof(object));
        }
    }
    if (index != message.item_count()
        || !device.store(*process.address_space, transaction, message.data(), message.size(), message.offsets(), message.count(), context_size))
        return fail();
    relocate_buffers(message, device.alias.data + (transaction.data - device.address), transaction.data);
    transaction.data_size = message.parcel_size();
    // 受信bufferを確保できた場合だけfd表へ反映する。
    for (size_t i = 0; i < files.size(); ++i) {
        table.replace(descriptors[i], std::move(files[i]), true);
        if (borrowed[i])
            device.slots.at(transaction.data).borrowed.push_back(table.token(descriptors[i]));
    }
    return true;
}

// 返信・死亡監視用gateは相手側の最後の参照が消えると削除IRQが届く。
// 経路用gateは返信権限と分け、ネスト先に転送しても元のRPCには返信できない。
static long make_gate(Binder_device &device, Owned_gate &gate, uint64_t label, bool monitor)
{
    if (monitor) {
        long result = device.objects.enable_notifications();
        if (result < 0)
            return result;
    }
    auto cap = L4Re::Util::make_unique_del_cap<L4::Ipc_gate>();
    if (!cap.is_valid() || l4_error(L4Re::Env::env()->factory()->create_gate(cap.get(), device.objects.receiver, label)) < 0
        || (monitor && l4_error(cap->dec_refcnt(1)) < 0))
        return -ENOMEM;
    gate = std::move(cap);
    return 0;
}

static bool alive(Gate gate)
{
    return gate.is_valid() && l4_error(L4Re::Env::env()->task()->cap_valid(gate)) > 0;
}

static void check_deletions(Binder_device &device)
{
    device.objects.refresh(device.notices);
    for (auto &entry : device.threads)
        for (auto &call : entry.second.calls)
            if (!call.sending && !call.result && !alive(call.reply.get()))
                call.result = Br_dead;
    for (auto &entry : device.deaths) {
        auto &death = entry.second;
        if (!death.busy && !death.delivered && !death.clearing && !alive(death.sentinel.get())) {
            append(device.notices, Br_death);
            append(device.notices, death.cookie);
            death.delivered = true;
        }
    }
    device.wake();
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
        std::memcpy(mr, message.words.data(), sizeof(message.words));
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
    runtime_unlock();
    long result = send_frames(target, message);
    runtime_lock();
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

static Received_gate take(Binder_device &device, Message const &message, unsigned index)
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
    auto gate = take(device, message, 0);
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

static bool receive_message(Process_state &process, Fd_table &table, Binder_device &device, Message &message)
{
    uint64_t label = message.label & ~3ULL;
    if (l4_msgtag_label(message.tag) == Introduce_protocol)
        return introduce(device, message, label);
    if (l4_msgtag_label(message.tag) == Watch_protocol || l4_msgtag_label(message.tag) == Clear_protocol)
        return receive_watch(device, message, label);
    if (!message.valid(0))
        return false;
    for (auto &entry : device.threads) {
        auto &state = entry.second;
        if (state.calls.empty() || state.calls.back().label != label)
            continue;
        auto &call = state.calls.back();
        if (call.result || (message.words[1] & One_way))
            return false;
        call.response.flags = message.words[1];
        call.result = decode(process, table, device, message, 0, call.response, call.accepts_fds)
                    ? Br_reply : Br_failed;
        return true;
    }
    auto node = device.objects.node_at(label);
    if ((!node && !(device.manager && label == Context_label)) || !message.valid(1))
        return false;
    L4::Ipc::Snd_fpage item(message.items()[0], message.items()[1]);
    auto credential = std::find_if(device.credentials.begin(), device.credentials.end(),
        [&](auto const &entry) { return entry.label == (item.data() & ~3ULL); });
    if (!item.id_received() || credential == device.credentials.end())
        return false;
    Request request;
    request.node = label;
    auto &data = request.data;
    data.target = node ? node->pointer : device.node;
    data.cookie = node ? node->cookie : device.cookie;
    data.code = message.words[0];
    data.flags = message.words[1];
    data.sender_pid = data.flags & One_way ? 0 : credential->pid;
    data.sender_uid = credential->uid;
    unsigned index = 1;
    unsigned routes = message.words[0] >> 32;
    if (!(data.flags & One_way)) {
        request.reply = take(device, message, index++);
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
                auto gate = take(device, message, index);
                if (!gate.is_valid())
                    return false;
                request.route.push_back(std::move(gate));
            }
        }
    } else if (routes)
        return false;
    unsigned flags = node ? node->flags : device.manager_flags;
    auto &context = credential->context;
    size_t offset = payload_words(message.size()) * 8 + message.count() * 8;
    if (flags & Security_context) {
        // SIDは受信側のNamespaceと検証済みgateから決定する。送信側のpayloadには依存しない。
        if (context.empty())
            return false;
    }
    if (!decode(process, table, device, message, index, data, flags & Binder_accept_fds,
                flags & Security_context ? context.size() + 1 : 0))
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
static bool receive_frame(Process_state &process, Fd_table &files, Binder_device &device, Message &message)
{
    auto &pending = device.batches;
    bool more = l4_msgtag_label(message.tag) == More_caps_protocol;
    if (!more && (l4_msgtag_words(message.tag) < Header_words || !(message.words[2] & Continued)))
        return receive_message(process, files, device, message);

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
    bool ok = receive_message(process, files, device, message);
    std::printf("[capcomp-binder] Assembled transaction: code=%u bytes=%zu objects=%zu caps=%zu accepted=%d\n", unsigned(message.words[0]), message.size(), message.count(), message.total_items(), ok);
    slots.swap(it->slots);
    pending.erase(it);
    return ok;
}

static void *receive_loop(void *arg)
{
    auto &receiver = *static_cast<Receiver *>(arg);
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
        runtime_lock();
        if (receiver.stopping && message.label == 0) {
            runtime_unlock();
            return nullptr;
        }
        auto device = receiver.current.lock();
        // 送信元が分割途中で終了した場合も、次の取引を待たずに受領済みのcapを返す。
        if (device && !device->batches.empty()) {
            timespec now{};
            clock_gettime(CLOCK_MONOTONIC, &now);
            auto &pending = device->batches;
            while (!pending.empty() && pending.front().expires <= now.tv_sec)
                pending.erase(pending.begin());
        }
        if (l4_msgtag_has_error(message.tag)) {
            windows.release_received(message.tag, message.words.data());
        } else if (message.label == Binder_delete_label && device && device->objects.deletion_irq.is_valid()) {
            check_deletions(*device);
            device->objects.deletion_irq->unmask();
        } else {
            bool ok = false;
            if (device) {
                auto process = device->process.lock();
                auto files = device->files.lock();
                if (process && files && !process->exited) {
                    windows.slots.swap(device->objects.slots);
                    ok = receive_frame(*process, *files, *device, message);
                    windows.slots.swap(device->objects.slots);
                }
            }
            windows.release_received(message.tag, message.words.data());
            l4_ipc_reply(L4_INVALID_CAP, l4_utcb(), l4_msgtag(ok ? 0 : -L4_EACCESS, 0, 0, 0),
                         l4_timeout(L4_IPC_TIMEOUT_0, L4_IPC_TIMEOUT_NEVER));
            if (device)
                device->wake();
        }
        timeout = L4_IPC_NEVER;
        if (device && !device->batches.empty()) {
            timespec now{};
            clock_gettime(CLOCK_MONOTONIC, &now);
            auto us = (device->batches.front().expires - now.tv_sec) * 1000000L - now.tv_nsec / 1000;
            timeout = l4_timeout(L4_IPC_TIMEOUT_NEVER, l4_timeout_from_us(std::max(1L, us)));
        }
        device.reset();
        runtime_unlock();
    }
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

long transact(Thread_state &thread, Binder_device &device, Transaction const &transaction, size_t extra)
{
    auto target = context_client(device.hardware);
    const uint32_t handle = transaction.target;
    uint32_t owner = device.hardware ? 0 : 1;
    if (handle) {
        auto ref = device.objects.reference(handle);
        if (!ref || !ref->has_strong()) {
            append(device.threads[thread.tid].events, Br_failed);
            return 0;
        }
        target = ref->strong_gate.get();
        owner = ref->owner;
    }
    if (!target.is_valid())
        return -EACCES;
    if (!device.buffer || device.threads[thread.tid].awaiting())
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
                    append(device.threads[thread.tid].events, Br_failed);
                    return 0;
                }
                target = ref->strong_gate.get();
            }
            it = cache.find(owner);
        }
        credential = it->second.get();
    } else {
        credential = credential_client(owner);
        if (!credential.is_valid())
            return -EACCES;
    }
    auto &state = device.threads[thread.tid];
    std::vector<Gate> caps{credential};
    bool sync = !(transaction.flags & One_way);
    Call call{};
    if (sync) {
        if (!state.route.is_valid()) {
            state.label = next_label += 4;
            long result = make_gate(device, state.route, state.label, false);
            if (result < 0)
                return result;
        }
        call.label = next_label += 4;
        call.depth = state.stack.size();
        call.accepts_fds = transaction.flags & 0x10;
        long result = make_gate(device, call.reply, call.label, true);
        if (result < 0)
            return result;
        caps.push_back(call.reply.get());
        caps.push_back(state.route.get());
        if (!state.stack.empty())
            for (auto &gate : state.stack.back().route)
                caps.push_back(gate.get());
    }
    Message outgoing;
    long result = encode(thread, device, transaction, caps, outgoing, extra, owner);
    if (result < 0) {
        device.objects.refresh(state.events);
        return result;
    }
    if (sync) {
        outgoing.words[0] |= uint64_t(caps.size() - 2) << 32;
        state.calls.push_back(std::move(call));
    }
    if (uint32_t(transaction.target))
        outgoing.pins.refs.push_back({uint32_t(transaction.target) - 1, true});
    result = send_transaction(device, target, outgoing, state);
    if (transaction.offsets_size)
        device.objects.refresh(state.events);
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

long reply_transaction(Thread_state &thread, Binder_device &device, Transaction const &transaction, size_t extra)
{
    auto &state = device.threads[thread.tid];
    if (state.stack.empty() || state.awaiting() || (transaction.flags & One_way))
        return -EINVAL;
    Message outgoing;
    long result = encode(thread, device, transaction, {}, outgoing, extra);
    if (result < 0) {
        device.objects.refresh(state.events);
        return result;
    }
    auto &request = state.stack.back();
    if (outgoing.fd_count() && !(request.data.flags & 0x10)) {
        device.objects.refresh(state.events);
        return -EPERM;
    }
    result = send_transaction(device, request.reply.get(), outgoing, state);
    state.stack.pop_back();
    if (transaction.offsets_size)
        device.objects.refresh(state.events);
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
            long error = make_gate(device, death.sentinel, next_label += 4, true);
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

long start_receiver(std::shared_ptr<Binder_device> const &device)
{
    // ARTはHALを使用しない構成でも終了処理で/dev/hwbinderを開く。
    if (device->hardware && !context_client(true).is_valid() && !context_server(true).is_valid())
        return 0;
    auto &receiver = receivers[device->hardware];
    if (!receiver.current.expired())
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
    receiver.current = device;
    return 0;
}
}

using namespace Binder;

bool binder_available()
{
    return context_server().is_valid()
        || (context_client().is_valid() && (launcher().is_valid() || credential_client().is_valid()));
}

void binder_thread_exit(uint32_t tid)
{
    for (auto &receiver : receivers)
        if (auto device = receiver.current.lock())
            device->threads.erase(tid);
}

void finish_binder_receiver()
{
    for (auto &receiver : receivers) {
        if (!receiver.cap.is_valid()) continue;
        runtime_lock();
        receiver.stopping = true;
        runtime_unlock();
        l4_ipc_send(receiver.cap.cap(), l4_utcb(), l4_msgtag(0, 0, 0, 0), L4_IPC_NEVER);
        pthread_join(receiver.thread, nullptr);
    }
}
}
