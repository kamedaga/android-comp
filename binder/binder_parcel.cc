#include "binder_ipc.h"
#include <cerrno>

namespace Capcomp::Binder {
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
    if (fds.parent >= i || (fds.offset & 3)) return false;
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

// 変換の不要な本文だけが対象。確保中や別の呼出しで使用中なら従来の転送に戻す。
static bool stage_payload(Thread_state &thread, Binder_device &device, Transaction const &transaction,
                          std::vector<Gate> const &caps, Message &message)
{
    auto size = transaction.data_size;
    if (!size || size > Transfer_cache::Limit || transaction.offsets_size || (transaction.flags & Clear_buf))
        return false;
    bool reply = caps.empty();
    if (reply) {
        message.transfer = device.threads.at(thread.tid).stack.back().transfer.lock();
        if (!message.transfer || message.transfer->size < size)
            return false;
    } else {
        bool sync = !(transaction.flags & One_way);
        if (caps.size() != (sync ? 3U : 1U))
            return false;
        auto ref = device.objects.reference(transaction.target);
        if (!ref || !ref->has_strong())
            return false;
        message.transfer = device.transfers.prepare(*ref, thread.process->address_space->memory, size, sync);
        if (!message.transfer)
            return false;
    }
    // 受信側は要求をguest領域にコピーしてから返信に同じ領域を使う。
    // この領域の内容をオブジェクトやfdのメタデータとして解釈しない。
    if (!Guest_access(*thread.process->address_space).copy_in(message.transfer->data, transaction.data, size)) {
        message.transfer.reset();
        return false;
    }
    message.words[0] = transaction.code;
    message.words[1] = transaction.flags;
    message.words[2] = size | (reply ? 0 : External_data);
    message.tag = l4_msgtag(Transfer_protocol, Header_words, caps.size() + !reply, 0);
    auto items = message.words.data() + Header_words;
    for (size_t i = 0; i < caps.size(); ++i) {
        items[2*i] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        items[2*i+1] = caps[i].fpage(i == 1 ? L4_CAP_FPAGE_RS : L4_CAP_FPAGE_R).raw;
    }
    if (!reply) {
        items[2*caps.size()] = l4_map_obj_control(0, L4_MAP_ITEM_MAP);
        items[2*caps.size()+1] = message.transfer->cap.get().fpage(
            transaction.flags & One_way ? L4_CAP_FPAGE_R : L4_CAP_FPAGE_RW).raw;
    }
    return true;
}

long encode(Thread_state &thread, Binder_device &device, Transaction const &transaction,
            std::vector<Gate> caps, Message &message, size_t extra, uint32_t destination)
{
    auto &space = *thread.process->address_space;
    size_t count = transaction.offsets_size / sizeof(uint64_t);
    if (transaction.offsets_size % sizeof(uint64_t) || count > transaction.data_size / sizeof(Flat_object)
        || transaction.data_size > Buffer_limit || (transaction.flags & ~uint32_t(Transaction_flags)))
        return -EOPNOTSUPP;
    if ((transaction.data_size && !Guest_access(space).input(transaction.data, transaction.data_size))
        || (count && !Guest_access(space).input(transaction.offsets, transaction.offsets_size)))
        return -EFAULT;
    size_t cursor = payload_words(transaction.data_size) * 8;
    if ((extra & 7) || extra > Buffer_limit - cursor || (extra && !count))
        return -EINVAL;
    size_t bytes_total = extra ? cursor + extra : transaction.data_size;
    // 直接返信のときは返信権限の確認用に1項目を残す。
    size_t items_needed = std::max<size_t>(1, caps.size());
    if (Header_words + 2 * items_needed + payload_words(bytes_total) > message.words.size()
        && stage_payload(thread, device, transaction, caps, message))
        return 0;
    // 受領したoffsetとpayloadを一度だけコピーし、型の検査と変換で同じ内容を使う。
    // 小さい要求では従来どおりUTCB内に収める。objectがある場合は変換用の領域も見積もる。
    std::array<unsigned char, sizeof(message.words)> small{};
    auto payload = small.data();
    auto allocate_payload = [&](size_t fds) -> long {
        if (!space.memory.is_valid())
            return -EACCES;
        size_t bytes = external_bytes(bytes_total, count, fds);
        message.outgoing = std::make_unique<Local_dataspace>();
        if (message.outgoing->allocate(bytes, space.memory) < 0)
            return -ENOMEM;
        payload = message.outgoing->data;
        return 0;
    };
    // FD 配列の個数は変換時に確定する。ゲストの本文を再読せずに
    // Dataspace を必要な長さで確保する。オブジェクトがなければ直接コピーする。
    std::vector<unsigned char> scratch;
    if (bytes_total > small.size()) {
        if (count) {
            scratch.resize(bytes_total);
            payload = scratch.data();
        } else {
            long error = allocate_payload(0);
            if (error < 0) return error;
        }
    }
    std::vector<uint64_t> offsets(count);
    {
        Guest_access access(space);
        if (!access.copy_in(payload, transaction.data, transaction.data_size)
            || !access.copy_in(offsets.data(), transaction.offsets, transaction.offsets_size))
            return -EFAULT;
    }
    Transferred_fds files;
    // 返信先と強参照はfdを運ぶ。RだけのgateではFiascoが通知用IRQのSを落とし、
    // 受信側がepoll用のThreadにbindできない。gate自体の管理権は渡さない。
    std::vector<bool> transfer_s(caps.size() + 2 * count);
    if (caps.size() >= 2)
        transfer_s[1] = true;
    std::vector<bool> returning(count);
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
            if (n > bytes_total / sizeof(uint32_t) - files.size()) return -EMSGSIZE;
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
            if (!Guest_access(space).copy_in(payload + cursor, obj.data, obj.length))
                return -EFAULT;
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
            if (files.size() == bytes_total / sizeof(uint32_t))
                return -EMSGSIZE;
            files.push_back(file);
            break;
        }
        default: return -EOPNOTSUPP;
        }
    }
    if (extra && cursor != bytes_total) return -EINVAL;
    Files_guard descriptors_guard(!files.empty());
    total += fd_cap_count(files);
    unsigned words = Header_words + !!count + !files.empty() + count + Fd_words * files.size();
    if (total <= Max_transfer_caps && words + 2 * total + payload_words(bytes_total) <= message.words.size())
        words += payload_words(bytes_total);
    else {
        // 複数の共有メモリを渡すとCapabilityだけでUTCBがほぼ埋まる。
        // オフセット表とfd情報も本文に続けて同じDataspaceに置く。
        words = Header_words + !!count + !files.empty();
        if (!transaction.data_size)
            return -EMSGSIZE;
        if (!message.outgoing) {
            auto source = payload;
            long error = allocate_payload(files.size());
            if (error < 0)
                return error;
            std::memcpy(payload, source, bytes_total);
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

bool decode(Process_state &process, Fd_table &table, Binder_device &device,
            Message &message, unsigned credentials, Transaction &transaction, bool accepts_fds, size_t context_size)
{
    if (!message.valid(credentials) || (message.fd_count() && !accepts_fds)
        || !device.buffer || message.size() > device.buffer->size
        || !message.receive_data(device.objects) || !valid_offsets(message))
        return false;
    size_t index = credentials;
    auto fail = [&] {
        if (device.objects.release_buffer(device.objects.incoming))
            device.refresh(device.notices);
        return false;
    };
    std::vector<size_t> fd_offsets;
    std::vector<bool> borrowed(message.fd_count());
    for (size_t i = 0; i < message.count(); ++i) {
        auto address = message.data() + message.offsets()[i];
        Flat_object object;
        std::memcpy(&object, address, sizeof(object));
        if (object.type == Binder_ptr) continue;
        if (object.type == Binder_fda) {
            size_t start, n;
            if (!fd_array(message.data(), message.parcel_size(), message.offsets(), i, start, n)
                || n > message.fd_count() - fd_offsets.size()) return fail();
            for (size_t j = 0; j < n; ++j) {
                borrowed[fd_offsets.size()] = true;
                fd_offsets.push_back(start + j * 4);
            }
            continue;
        }
        if (object.type == Binder_fd) {
            if (fd_offsets.size() == message.fd_count() || object.pointer != fd_offsets.size() || object.cookie)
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
    Files_guard descriptors_guard(!fd_offsets.empty());
    Transferred_fds files;
    std::vector<unsigned> descriptors(message.fd_count());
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
                       index, files, Fd_transport::Delegated, device.objects.owner) < 0)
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
        if (borrowed[i]) {
            if (auto slot = device.find_slot(transaction.data))
                slot->borrowed.push_back(table.token(descriptors[i]));
        }
    }
    return true;
}

bool receive_reply(Process_state &process, Fd_table &table, Binder_device &device,
                   Message &message, unsigned credentials, Call &call)
{
    if (call.result || (message.words[1] & (One_way | Priority_mask)))
        return false;
    call.response.flags = message.words[1];
    if (message.staged()) {
        if (message.external() || !call.transfer || message.size() > call.transfer->size
            || message.total_items() != credentials)
            return false;
        call.result = device.store(*process.address_space, call.response, call.transfer->data,
                                   message.size(), nullptr, 0, 0) ? Br_reply : Br_failed;
    } else
        call.result = decode(process, table, device, message, credentials, call.response, call.accepts_fds)
                    ? Br_reply : Br_failed;
    return true;
}
}
