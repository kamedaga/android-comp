#include "netd.h"
#include <cerrno>
#include <cstring>

static uint32_t word(void const *ptr)
{
    uint32_t n;
    memcpy(&n, ptr, sizeof(n));
    return n;
}

Map::Key Map::key(void const *data) const
{
    Key k{};
    memcpy(k.data(), data, keys);
    if (kind == Lpm) {
        // prefixlenはホスト順、アドレスはネットワーク順。末尾の差で別キーにしない。
        unsigned bits = word(data);
        for (unsigned i = 4; i < keys; ++i) {
            unsigned keep = std::min(bits, 8u);
            k[i] &= 0xffu << (8 - keep);
            bits -= keep;
        }
    }
    return k;
}

void *Map::lookup(void const *data)
{
    if (kind == Ring)
        return nullptr;
    if (kind == Array)
        return word(data) < limit ? rows[key(data)].data() : nullptr;
    auto k = key(data);
    if (kind == Lpm) {
        unsigned bits = word(data);
        if (bits > 8 * (keys - 4))
            return nullptr;
        for (;;) {
            auto entry = rows.find(k);
            if (entry != rows.end())
                return entry->second.data();
            if (!bits)
                return nullptr;
            --bits;
            memcpy(k.data(), &bits, sizeof(bits));
            k[4 + bits / 8] &= ~(0x80 >> (bits % 8));
        }
    }
    auto entry = rows.find(k);
    return entry == rows.end() ? nullptr : entry->second.data();
}

int Map::update(void const *data, void const *value, uint64_t flags)
{
    if (kind == Ring || flags > 2 || (kind == Lpm && word(data) > 8 * (keys - 4)))
        return -EINVAL;
    if (kind == Array && word(data) >= limit)
        return -E2BIG;
    auto k = key(data);
    bool exists = kind == Array || rows.count(k);
    if (flags == 1 && exists)
        return -EEXIST;
    if (flags == 2 && !exists)
        return -ENOENT;
    if (!exists && rows.size() >= limit)
        return -E2BIG;
    memmove(rows[k].data(), value, values);
    return 0;
}

int Map::erase(void const *data)
{
    if (kind == Array || kind == Ring || (kind == Lpm && word(data) > 8 * (keys - 4)))
        return -EINVAL;
    return rows.erase(key(data)) ? 0 : -ENOENT;
}

// 単一Task内で同期実行するため予約は同時に1件。折り返すレコードにも連続領域を返す。
void *Map::reserve(size_t bytes)
{
    if (kind != Ring || pending || !bytes || bytes > limit)
        return nullptr;
    size_t span = (bytes + 15) & ~size_t(7);
    if (span >= limit - used)
        return nullptr;
    ring.resize(limit * 2);
    pending = span;
    auto start = ring.data() + (head + used) % limit;
    uint32_t length = bytes;
    memcpy(start, &length, sizeof(length));
    return start + 8;
}

bool Map::submit(void *record)
{
    if (!pending || record != ring.data() + (head + used) % limit + 8)
        return false;
    size_t end = (head + used) % limit + pending;
    if (end > limit)
        memcpy(ring.data(), ring.data() + limit, end - limit);
    used += pending;
    pending = 0;
    return true;
}

size_t Map::read(void *out, size_t size)
{
    if (!used)
        return 0;
    auto start = ring.data() + head;
    size_t bytes = word(start);
    if (size < bytes)
        return 0;
    memcpy(out, start + 8, bytes);
    size_t span = (bytes + 15) & ~size_t(7);
    head = (head + span) % limit;
    used -= span;
    return bytes;
}

int Map::next(void const *data, void *out) const
{
    if (kind == Array) {
        uint32_t index = data && word(data) < limit ? word(data) + 1 : 0;
        if (index == limit)
            return -ENOENT;
        memcpy(out, &index, sizeof(index));
        return 0;
    }
    // Linuxは指定キーが削除済みなら最初のキーから再開する。
    auto it = data ? rows.find(key(data)) : rows.end();
    if (it == rows.end())
        it = rows.begin();
    else
        ++it;
    if (it == rows.end())
        return -ENOENT;
    memcpy(out, it->first.data(), keys);
    return 0;
}
