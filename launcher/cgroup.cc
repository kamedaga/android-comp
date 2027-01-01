#include "registry.h"
#include "../network/program.h"

namespace Android_launcher {
namespace {
// 自動生成するAndroidの枝は生存中のTaskから導く。明示的なmkdirだけを別に保持する。
std::set<std::string> groups{"/", "/apps", "/system"};

// 各フックに単一プログラムを接続する。所属の変更と同じロックで参照する。
std::map<std::string, std::map<unsigned, unsigned>> hooks;

std::string assigned_group(Capcomp::Identity const &id)
{
    return (id.uid < 10000 ? "/system/uid_" : "/apps/uid_") + std::to_string(id.uid)
        + "/pid_" + std::to_string(id.pid);
}

bool descendant(std::string const &name, std::string const &parent)
{
    return parent == "/" || name == parent ||
           (name.size() > parent.size() && name[parent.size()] == '/' &&
            name.compare(0, parent.size(), parent) == 0);
}

// UID/PID単位で自動生成した枝にも接続できる。最後のTaskが消えたら設定も破棄する。
bool group_exists(std::string const &path)
{
    if (groups.count(path)) return true;
    for (auto const &entry : principals)
        if (descendant(entry.second->group, path) ||
            descendant(assigned_group(entry.second->identity), path)) return true;
    return false;
}

} // namespace

l4_ret_t Principal::op_group(Launcher::Rights, unsigned op, Capcomp::Group_path const &request,
                            unsigned arg, Capcomp::Group_path &reply, unsigned &flags)
{
    using Op = Capcomp::Group_op;
    std::lock_guard<std::mutex> guard(registry_lock);
    reply = {};
    flags = 0;
    if (phase == Pending) return -L4_EPERM;
    auto action = Op(op);
    auto copy = [&](std::string const &s) {
        memcpy(reply.text, s.c_str(), s.size() + 1);
        return 0;
    };
    auto by_pid = [&](unsigned pid) -> Principal * {
        if (!pid || pid == identity.pid)
            return this;
        if (manages_groups)
            for (auto const &p : principals)
                if (p.second->identity.pid == pid)
                    return p.second.get();
        return nullptr;
    };
    if (action == Op::Membership) {
        auto target = by_pid(arg);
        return target ? copy(target->group) : -ESRCH;
    }
    if (request.text[sizeof(request.text) - 1])
        return -ENAMETOOLONG;
    std::string path(request.text);
    if (path.empty() || path.front() != '/' || (path.size() > 1 && path.back() == '/') ||
        path.find("//") != path.npos || (path + "/").find("/./") != path.npos ||
        (path + "/").find("/../") != path.npos)
        return -EINVAL;

    // 一般Taskには自分の所属先と移動先までの枝だけを見せる。
    std::set<std::string> visible;
    auto add = [&](std::string s) {
        while (s != "/" && visible.insert(s).second)
            s.resize(std::max<size_t>(1, s.rfind('/')));
        visible.insert("/");
    };
    Principal *assigned = nullptr;
    for (auto const &p : principals) {
        if (p.second->group_manager == owner) {
            auto group = assigned_group(p.second->identity);
            add(group);
            if (path == group) assigned = p.second.get();
        }
        if (!manages_groups && p.first != owner)
            continue;
        add(assigned_group(p.second->identity));
        add(p.second->group);
        if (descendant(p.second->group, path))
            flags |= Capcomp::Populated;
    }
    for (auto const &s : groups)
        if (manages_groups || s == "/apps" || s == "/system")
            add(s);

    bool can_move = manages_groups || assigned || (phase != Ready && path == assigned_group(identity));
    if (can_move)
        flags |= Capcomp::Can_move;
    if (action == Op::Create) {
        if (visible.count(path))
            return -EEXIST;
        if (!manages_groups)
            return -EPERM;
        auto slash = path.rfind('/');
        if (!visible.count(path.substr(0, slash ? slash : 1)))
            return -ENOENT;
        if (path.compare(slash + 1, 7, "cgroup.") == 0)
            return -EINVAL;
        groups.insert(path);
        return 0;
    }
    if (!visible.count(path))
        return -ENOENT;
    switch (action) {
    case Op::Inspect:
        return 0;
    case Op::Child:
        for (auto const &s : visible)
            if (s != path && s.substr(0, std::max<size_t>(1, s.rfind('/'))) == path && !arg--)
                return copy(s.substr(s.rfind('/') + 1));
        return 0;
    case Op::Member:
        for (auto const &p : principals)
            if ((manages_groups || p.first == owner) && p.second->group == path && !arg--)
                return copy(std::to_string(p.second->identity.pid));
        return 0;
    case Op::Move: {
        // 予約の発行元にも、当該 PID をその UID/PID の枝に移す操作だけを認める。
        if (assigned && assigned->identity.pid == arg) {
            assigned->group = path;
            return 0;
        }
        if (assigned && !manages_groups) return -EPERM;
        if (!can_move || (!manages_groups && arg && arg != identity.pid))
            return -EPERM;
        auto target = by_pid(arg);
        if (!target)
            return -ESRCH;
        target->group = path;
        return 0;
    }
    case Op::Remove:
        if (!manages_groups || path == "/" || path == "/apps" || path == "/system" || !groups.count(path))
            return -EPERM;
        if (flags & Capcomp::Populated)
            return -EBUSY;
        for (auto const &s : visible)
            if (s != path && descendant(s, path))
                return -EBUSY;
        hooks.erase(path);
        groups.erase(path);
        return 0;
    default:
        return -EINVAL;
    }
}

l4_ret_t Principal::op_hook(Launcher::Rights, unsigned command, Capcomp::Group_path const &request,
                           unsigned type, unsigned id, unsigned &result)
{
    std::lock_guard<std::mutex> guard(registry_lock);
    result = 0;
    if (request.text[sizeof(request.text) - 1])
        return -EINVAL;
    std::string path(request.text);
    if (command == Capcomp::Lookup_group || command == Capcomp::Release_group) {
        auto it = socket_groups.find(id);
        if (it == socket_groups.end()) return -ENOENT;
        if (command == Capcomp::Release_group) {
            socket_groups.erase(it);
            return 0;
        }
        path = it->second;
        command = 0;
    } else if (command == 0 || command == Capcomp::Hold_group) {
        // 通信先は自分に対して発行されたgateの送信元についてだけ所属を照会できる。
        auto peer = principals.find(id);
        if (peer == principals.end() || !peer->second->outgoing.count(owner))
            return -EPERM;
        path = peer->second->group;
        if (command == Capcomp::Hold_group) {
            if (identity.uid != 1051 || std::strcmp(identity.context, "u:r:netd:s0"))
                return -EPERM;
            if (!next_group_ref) return -EOVERFLOW;
            result = next_group_ref++;
            socket_groups.emplace(result, path);
            return 0;
        }
    } else {
        if (!manages_groups)
            return -EPERM;
        if (!group_exists(path))
            return -ENOENT;
    }
    if (command == 8) {
        if (!id || id > std::size(Capcomp::hooks) || type > 34 ||
            Capcomp::hooks[id - 1].type != type) return -EINVAL;
        hooks[path][type] = id;
        return 0;
    }
    if (command == 9) {
        auto group_it = hooks.find(path);
        if (group_it == hooks.end() || !group_it->second.erase(type))
            return -ENOENT;
        return 0;
    }
    if (command && command != 16)
        return -EINVAL;
    for (;;) {
        auto it = hooks.find(path);
        if (it != hooks.end() && it->second.count(type)) {
            result = it->second.at(type);
            return 0;
        }
        if (path == "/" || (command && !id))
            return 0;
        path.resize(std::max<size_t>(1, path.rfind('/')));
    }
}

void prune_hooks()
{
    for (auto hook = hooks.begin(); hook != hooks.end();) {
        if (!group_exists(hook->first)) hook = hooks.erase(hook);
        else ++hook;
    }
}
}
