#include "xtables.h"
#include <l4/re/env>
#include <cstring>
#include <cerrno>
#include <cstdio>

namespace Capcomp {
namespace {
// iptables-legacyのamd64 ABI。IPv6では固定ヘッダとtarget_offsetの位置が異なる。
struct Info {
    char name[32];
    unsigned hooks, entry[5], underflow[5], count, size;
};
struct Replace {
    char name[32];
    unsigned hooks, count, size, entry[5], underflow[5], counters;
    uintptr_t previous;
};
static_assert(sizeof(Info) == 84 && sizeof(Replace) == 96);
struct Table {
    Info info;
    alignas(8) unsigned char rules[96 * 1024];
};
constexpr unsigned Bytes = 1024 * 1024;
static_assert(sizeof(Table) * 10 <= Bytes);
constexpr struct { char const *name; unsigned hooks; } tables[] = {
    {"filter", 14}, {"raw", 9}, {"mangle", 31}, {"nat", 27}, {"security", 14}
};

template<class T> T get(unsigned char const *p)
{
    T v;
    memcpy(&v, p, sizeof(v));
    return v;
}

void initialize(Table &table, unsigned index, bool ipv6)
{
    auto &info = table.info;
    strcpy(info.name, tables[index].name);
    info.hooks = tables[index].hooks;
    unsigned header = ipv6 ? 168 : 112;
    unsigned offset = ipv6 ? 140 : 88;
    // 各組込みチェーンには既定ポリシーを1件置き、末尾にERRORを置く。
    for (unsigned hook = 0; hook <= 5; ++hook) {
        if (hook != 5) {
            if (!(info.hooks & (1u << hook))) continue;
            info.entry[hook] = info.underflow[hook] = info.size;
        }
        auto *p = table.rules + info.size;
        uint16_t target = hook == 5 ? 64 : 40, size = header + target;
        uint16_t start = header;
        memcpy(p + offset, &start, 2);
        memcpy(p + offset + 2, &size, 2);
        memcpy(p + header, &target, 2);
        if (hook == 5) {
            memcpy(p + header + 2, "ERROR", 6);
            memcpy(p + header + 32, "ERROR", 6);
        } else {
            int accept = -2;
            memcpy(p + header + 32, &accept, 4);
        }
        ++info.count;
        info.size += size;
    }
}

bool valid(Info const &info, unsigned char const *rules, bool ipv6)
{
    unsigned offset = ipv6 ? 140 : 88, header = ipv6 ? 168 : 112;
    unsigned pos = 0;
    for (unsigned i = 0; i < info.count; ++i) {
        if (info.size - pos < header) return false;
        unsigned target = get<uint16_t>(rules + pos + offset);
        unsigned size = get<uint16_t>(rules + pos + offset + 2);
        if (target < header || size < target + 32 || size % 8 || size > info.size - pos)
            return false;
        pos += size;
    }
    return pos && pos == info.size;
}
}

// netdとrestoreの子Taskだけに渡した共有領域で制御面のテーブルを保持する。
// lwIPのパケットへの適用は別処理。ここではRAWパケットの送受信を許可しない。
long xtables_option(Thread_state &thread, Registers const &r, bool ipv6)
{
    if (r.rax != 54 && r.rax != 55) return -EOPNOTSUPP;
    if (r.rsi != (ipv6 ? 41u : 0u)) return -ENOPROTOOPT;
    auto &space = *thread.process->address_space;
    Guest_access access(space);
    bool read = r.rax == 55;
    unsigned length = r.r8;
    if (read && (!access.output(r.r8, sizeof(length)) || !access.load(r.r8, length)))
        return -EFAULT;
    auto data = static_cast<unsigned char const *>(access.input(r.r10, length));
    auto output = read ? static_cast<unsigned char *>(access.output(r.r10, length)) : nullptr;
    if (!data || (read && !output)) return -EFAULT;
    if (read && (r.rdx == (ipv6 ? 68u : 66u) || r.rdx == (ipv6 ? 69u : 67u))) {
        if (length != 30 || !memchr(data, 0, 29)) return -EINVAL;
        // netdのルール保存に対応する拡張とABI版だけを通知する。
        constexpr struct { char const *name; unsigned revision; } extensions[] = {
            {"CONNMARK", 2}, {"MARK", 2}, {"NFLOG", 0}, {"REJECT", 0}, {"TCPMSS", 0},
            {"bpf", 1}, {"connmark", 1}, {"conntrack", 3}, {"mark", 1}, {"policy", 0},
            {"tcp", 0}, {"u32", 0}, {"quota2", 3}
        };
        for (auto const &ext : extensions)
            if (!strcmp(reinterpret_cast<char const *>(data), ext.name))
                return data[29] == ext.revision ? 0 : -EPROTONOSUPPORT;
        return -ENOENT;
    }
    if (length < 32 || !memchr(data, 0, 32)) return -EINVAL;
    unsigned i = 0;
    while (i < 5 && strcmp(reinterpret_cast<char const *>(data), tables[i].name)) ++i;
    if (i == 5) return -ENOENT;
    static Local_dataspace page;
    if (!page.data) {
        auto env = L4Re::Env::env();
        auto cap = env->get_cap<L4Re::Dataspace>("xtables");
        if (!cap.is_valid() || l4_error(env->task()->map(env->task(), cap.fpage(L4_CAP_FPAGE_RW),
                page.cap.get().snd_base())) < 0 || page.attach(Bytes, L4Re::Rm::F::RW) < 0) return -EACCES;
    }
    auto &table = reinterpret_cast<Table *>(page.data)[i + (ipv6 ? 5 : 0)];
    if (!table.info.count) initialize(table, i, ipv6);
    auto info = table.info;
    if (info.size > sizeof(table.rules) || info.count > info.size / 112) return -EINVAL;
    if (read && r.rdx == 64 && length == sizeof(info)) {
        memcpy(output, &info, length);
        return 0;
    }
    if (read && r.rdx == 65 && length >= 40) {
        if (get<unsigned>(data + 32) != info.size || length != 40 + info.size) return -EAGAIN;
        memcpy(output + 40, table.rules, info.size);
        return 0;
    }
    if (!read && r.rdx == 64 && length >= sizeof(Replace)) {
        auto replacement = get<Replace>(data);
        Info next = info;
        next.hooks = replacement.hooks;
        next.count = replacement.count;
        next.size = replacement.size;
        memcpy(next.entry, replacement.entry, sizeof(next.entry));
        memcpy(next.underflow, replacement.underflow, sizeof(next.underflow));
        if (next.size != length - sizeof(Replace) || next.size > sizeof(table.rules) ||
            next.hooks != info.hooks || !valid(next, data + sizeof(Replace), ipv6)) return -EINVAL;
        if (replacement.counters != info.count) return -EAGAIN;
        auto old = static_cast<unsigned char *>(access.output(replacement.previous, 16 * info.count));
        if (!old) return -EFAULT;
        unsigned offset = ipv6 ? 140 : 88;
        for (unsigned j = 0, pos = 0; j < info.count; ++j) {
            if (pos + (ipv6 ? 168 : 112) > info.size) return -EINVAL;
            memcpy(old + j * 16, table.rules + pos + (ipv6 ? 152 : 96), 16);
            pos += get<uint16_t>(table.rules + pos + offset + 2);
        }
        memcpy(table.rules, data + sizeof(Replace), next.size);
        table.info = next;
        return 0;
    }
    if (!read && r.rdx == 65 && length == 40 + info.count * 16 && get<unsigned>(data + 32) == info.count) {
        for (unsigned j = 0, pos = 0; j < info.count; ++j) {
            if (pos + (ipv6 ? 168 : 112) > info.size) return -EINVAL;
            auto counters = table.rules + pos + (ipv6 ? 152 : 96);
            for (unsigned k : {0u, 8u}) {
                auto sum = get<uint64_t>(counters + k) + get<uint64_t>(data + 40 + j * 16 + k);
                memcpy(counters + k, &sum, 8);
            }
            pos += get<uint16_t>(table.rules + pos + (ipv6 ? 142 : 90));
        }
        return 0;
    }
    printf("xtables: unsupported op=%lu option=%lu length=%u\n", r.rax, r.rdx, length);
    return -ENOPROTOOPT;
}
}
