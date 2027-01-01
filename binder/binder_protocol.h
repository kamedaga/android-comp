#pragma once

#include "binder_priority.h"

namespace Capcomp::Binder {
// binder-comp.so 同士の L4 IPC。ゲストとやり取りする Linux ABI は binder_abi.h に置く。
constexpr long Watch_protocol = 0x5a64, Clear_protocol = 0x5a65;
constexpr long Transaction_protocol = 0x5a60;
constexpr long Transfer_protocol = 0x5a6c;
constexpr long Objects_protocol = 0x5a62;
constexpr long Introduce_protocol = 0x5a67;
constexpr long Files_protocol = 0x5a63;
constexpr unsigned Header_words = 3;
constexpr long More_caps_protocol = 0x5a6b;
constexpr long Channel_setup_protocol = 0x5a6d;
constexpr long Channel_grow_protocol = 0x5a6e;
constexpr long Fast_sync_protocol = 0x5a6f;
constexpr long Fast_reply_protocol = 0x5a70;
constexpr long Fast_dead_protocol = 0x5a71;
constexpr long Fast_doorbell_protocol = 0x5a72;
constexpr long Channel_bind_node_protocol = 0x5a73;
constexpr long Channel_bind_object_protocol = 0x5a74;
constexpr long Channel_bind_fd_protocol = 0x5a75;
constexpr long Channel_rebind_protocol = 0x5a76;
constexpr long Failed_reply_protocol = 0x5a77;
constexpr uint64_t Channel_base = 0x4243484e00000000ULL;
constexpr size_t Fast_reply_inline_limit = (L4_UTCB_GENERIC_DATA_SIZE - 3) * sizeof(l4_umword_t);
constexpr uint64_t Fast_rebind = 1ULL << 60;
constexpr uint64_t Fast_has_meta = 1ULL << 61;
constexpr uint32_t Fast_retry_code = 0xffffffffU;
constexpr size_t Max_fast_meta = 4;

// 1オブジェクトを1ワードで渡す。下位からoffset 32、種別 4、slot 8、世代 20ビット。
struct Fast_meta {
    enum Kind : uint32_t { Object = 0, Fd = 1 };
    static constexpr uint32_t Generation_mask = (1U << 20) - 1;

    uint32_t offset;
    Kind kind;
    uint32_t slot;
    uint32_t generation;

    static constexpr Fast_meta decode(uint64_t word)
    {
        return {uint32_t(word), Kind((word >> 32) & 0xf), uint32_t((word >> 36) & 0xff), uint32_t(word >> 44)};
    }

    static constexpr uint64_t encode(uint32_t offset, Kind kind, uint32_t slot, uint32_t generation = 0)
    {
        return offset | (uint64_t(kind) << 32) | (uint64_t(slot) << 36)
             | (uint64_t(generation & Generation_mask) << 44);
    }
};

// word 0の上位は経路数と、先頭のgateで直接返信を受け付ける印。
constexpr uint64_t Direct_reply = 1ULL << 63;
constexpr uint64_t Wake_label = 0x4252504c00000000ULL;
constexpr uint64_t Continued = 1ULL << 62;
constexpr uint64_t External_data = 1ULL << 63;
// Binder は分割 IPC を使えるため単一メッセージの FD 上限とは分ける。
constexpr size_t Binder_max_fds = 16;
constexpr unsigned Context_label = 4;
constexpr uint64_t Credential_base = 0x42494e4400000000ULL;

inline unsigned payload_words(size_t bytes)
{
    return (bytes + sizeof(l4_umword_t) - 1) / sizeof(l4_umword_t);
}

// fdの個数はParcelを読んだ後に分かるため、複製前に必要な最大領域を予約する。
inline size_t external_bytes(size_t size, size_t count)
{
    auto words = payload_words(size) + count + Fd_words * Binder_max_fds;
    return (words * sizeof(l4_umword_t) + Page_size - 1) & ~(Page_size - 1);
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
    std::shared_ptr<Local_dataspace> transfer;
    std::vector<unsigned char> incoming;
    Binder_holds pins;
    std::vector<Binder_holds::Reference> local;
    void capture()
    {
        if (l4_msgtag_has_error(tag))
            return;
        size_t n = std::min<size_t>(words.size(), l4_msgtag_words(tag) + 2 * l4_msgtag_items(tag));
        if (n)
            std::memcpy(words.data(), l4_utcb_mr()->mr, n * sizeof(l4_umword_t));
    }
    bool staged() const { return l4_msgtag_label(tag) == Transfer_protocol; }
    bool plain() const { return staged() || l4_msgtag_label(tag) == Transaction_protocol; }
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
        if (l4_msgtag_has_error(tag) || (!extended() && !plain())
            || wc < header() || wc + 2 * items > words.size() || items > Max_transfer_caps || total_items() > Binder_max_items
            || size() > Buffer_limit || (external() && !size()) || count() > Binder_max_objects
            || fd_count() > Binder_max_fds || (fd_count() && !count())
            || (staged() && (!size() || size() > Transfer_cache::Limit || (words[1] & Clear_buf)))
            || wc != header() + (external() || staged() ? 0 : body_words())
            || (words[1] & ~uint64_t(Transaction_flags | Priority_mask))
            || ((words[1] & One_way) && (words[1] & Priority_mask)))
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

struct Reply_out {
    l4_msgtag_t tag = l4_msgtag(0, 0, 0, 0);
    l4_umword_t words[8]{};
    size_t count = 0;
    bool wake = true;
    uint32_t reply_tid = 0;
};
}
