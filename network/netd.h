#pragma once
#include <ubpf.h>
#include <array>
#include <map>
#include <vector>
#include <cstdint>

enum Kind : uint32_t { Hash = 1, Array = 2, Lpm = 11, Ring = 27 };

struct Map {
    // CLATのキーは最大36バイト、値は56バイト。統計Mapのatomic加算用に値を8バイト境界に置く。
    using Key = std::array<uint8_t, 36>;
    using Value = std::array<uint64_t, 7>;
    char const *name;
    uint32_t kind, keys, values, limit, flags, id;
    std::map<Key, Value> rows;
    std::vector<uint8_t> ring;
    size_t head = 0, used = 0, pending = 0;

    Key key(void const *data) const;
    void *lookup(void const *data);
    int update(void const *data, void const *value, uint64_t flags);
    int erase(void const *data);
    int next(void const *data, void *out) const;
    void *reserve(size_t bytes);
    bool submit(void *record);
    size_t read(void *out, size_t size);
};

struct Context {
    // 先頭だけを__sk_buff等の引数として公開し、Helperには同じアドレスをcookieで渡す。
    uint32_t fields[64]{};
    uint32_t uid = 0, gid = 0, socket_uid = 0;
    uint64_t cookie = 0;
    uint8_t const *packet = nullptr;
    size_t length = 0, network = 0;
    Map *reservation = nullptr;
    bool called[133]{};
};

Map *find_map(char const *name);
bool load_netd(bool deferred);
bool network_selftest();
int serve_network(int argc, char **argv);
uint64_t run(char const *name, Context &context);
bool valid_helper(unsigned id, ubpf_vm const *);
uint64_t helper(uint64_t, uint64_t, uint64_t, uint64_t, uint64_t, unsigned, void *);
