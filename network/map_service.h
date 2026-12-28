#pragma once
#include "map_api.h"
#include "netd.h"
#include <l4/sys/cxx/ipc_epiface>
#include <cerrno>
#include <cstring>

namespace Capcomp {
struct Map_service : L4::Epiface_t<Map_service, Map_gate> {
    Map *map;

    l4_ret_t op_info(Map_gate::Rights rights, Map_info &info, unsigned &writable)
    {
        info = {map->kind, map->id, map->keys, map->values, map->limit, map->flags};
        writable = (rights & L4_CAP_FPAGE_W) != 0;
        return 0;
    }

    l4_ret_t op_lookup(Map_gate::Rights, Map_bytes const &key, Map_bytes &value)
    {
        if (map->kind == Ring) return -EOPNOTSUPP;
        auto data = map->lookup(key.data);
        if (!data)
            return -ENOENT;
        value = {};
        memcpy(value.data, data, map->values);
        return 0;
    }

    // fdのアクセスモードに加え、受信したgateの権限を操作ごとに確認する。
    l4_ret_t op_update(Map_gate::Rights rights, Map_bytes const &key, Map_bytes const &value, uint64_t flags)
    {
        if (map->kind == Ring) return -EOPNOTSUPP;
        if (!(rights & L4_CAP_FPAGE_W))
            return -EPERM;
        return map->update(key.data, value.data, flags);
    }

    l4_ret_t op_erase(Map_gate::Rights rights, Map_bytes const &key)
    {
        if (map->kind == Ring) return -EOPNOTSUPP;
        return rights & L4_CAP_FPAGE_W ? map->erase(key.data) : -EPERM;
    }

    l4_ret_t op_next(Map_gate::Rights, unsigned first, Map_bytes const &key, Map_bytes &next_key)
    {
        if (map->kind == Ring) return -EOPNOTSUPP;
        next_key = {};
        return map->next(first ? nullptr : key.data, next_key.data);
    }
};
}
