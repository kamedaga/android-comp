#pragma once
#include "map_api.h"
#include <l4/sys/cxx/ipc_epiface>
#include <map>
#include <string>
#include <cerrno>

namespace Capcomp {
bool program_lengths(unsigned program, unsigned &jit, unsigned &translated);
unsigned match_program(unsigned length, unsigned offset, unsigned candidates, Instructions const &code);

// pinはローダー終了後も残す。公開名の切り替えはサーバーの1回のIPCで完結する。
struct Pin_service : L4::Epiface_t<Pin_service, Pins> {
    std::map<std::string, Pin> entries;

    // Map操作とプログラム実行は同じRegistry_serverで直列に処理する。
    // この要求を受け取った時点で、切替え前に開始した処理は終了している。
    l4_ret_t op_synchronize(Pins::Rights) { return 0; }

    l4_ret_t op_lengths(Pins::Rights, unsigned program, unsigned &jit, unsigned &translated)
    {
        return program_lengths(program, jit, translated) ? 0 : -EINVAL;
    }

    l4_ret_t op_match(Pins::Rights rights, unsigned length, unsigned offset, unsigned candidates,
                      Instructions const &code, unsigned &matches)
    {
        if (!(rights & L4_CAP_FPAGE_W)) return -EPERM;
        matches = match_program(length, offset, candidates, code);
        return matches ? 0 : -EINVAL;
    }

    l4_ret_t op_change(Pins::Rights rights, unsigned op, Pin_name const &name,
                       Pin_name const &dest, Pin const &value, Pin &out)
    {
        out = {};
        if (name.text[sizeof(name.text)-1] || dest.text[sizeof(dest.text)-1]) return -EINVAL;
        if (op != 7 && !(rights & L4_CAP_FPAGE_W)) return -EPERM;
        if (op == 6) {
            if (entries.size() >= 128) return -ENOSPC;
            return entries.emplace(name.text, value).second ? 0 : -EEXIST;
        }
        auto it = entries.find(name.text);
        if (it == entries.end()) return -ENOENT;
        auto &pin = it->second;
        switch (op) {
        case 7: out = pin; break;
        case 90: pin.mode = value.mode; break;
        case 92:
            if (value.uid != ~0U) pin.uid = value.uid;
            if (value.gid != ~0U) pin.gid = value.gid;
            break;
        case 316:
            if (entries.count(dest.text)) return -EEXIST;
            [[fallthrough]];
        case 82:
            if (it->first != dest.text) {
                entries[dest.text] = pin;
                entries.erase(it);
                printf("netd: pinned %s\n", dest.text);
            }
            break;
        case 87: entries.erase(it); break;
        default: return -EINVAL;
        }
        return 0;
    }
};
}
