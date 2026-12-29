#include "android.h"
#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <charconv>
#include <string_view>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <tuple>

namespace Capcomp {
namespace {
// 規則ファイルとaccessの要求は同じ4フィールドを使う。
struct Rule {
    using Key = std::tuple<std::string, std::string, unsigned>;
    Key key;
    unsigned mask;

    bool parse(std::string_view line)
    {
        if (!line.empty() && line.back() == '\0') line.remove_suffix(1);
        auto word = [&]() {
            constexpr char whitespace[] = " \t\r\n";
            auto begin = line.find_first_not_of(whitespace);
            if (begin == line.npos) return std::string_view{};
            line.remove_prefix(begin);
            auto token = line.substr(0, line.find_first_of(whitespace));
            line.remove_prefix(token.size());
            return token;
        };
        auto number = [&](unsigned &value, int base) {
            auto token = word();
            if (base == 16 && token.substr(0, 2) == "0x") token.remove_prefix(2);
            if (token.empty()) return false;
            auto end = token.data() + token.size();
            auto result = std::from_chars(token.data(), end, value, base);
            return result.ec == std::errc{} && result.ptr == end;
        };
        auto source = word();
        auto target = word();
        unsigned cls;
        if (source.empty() || source.size() >= 128 || target.empty() || target.size() >= 128
            || !number(cls, 10) || !number(mask, 16) || !word().empty())
            return false;
        key = {std::string(source), std::string(target), cls};
        return true;
    }
};

struct Rule_set {
    std::map<Rule::Key, unsigned> masks;
    bool load(File_object const &rules)
    {
        std::string_view text(reinterpret_cast<char const *>(rules.data), rules.size);
        while (!text.empty()) {
            auto line = text.substr(0, text.find('\n'));
            Rule rule;
            if (!rule.parse(line)) return false;
            masks[std::move(rule.key)] |= rule.mask;
            text.remove_prefix(line.size() + (line.size() < text.size()));
        }
        return true;
    }
};

// Filesロック内。名前空間の検索は毎回行い、同じ不変ファイルを開いたときだけ
// 解析済みの規則を再利用する。元のファイルはキャッシュから追い出せるようにする。
std::shared_ptr<Rule_set const> parse_rules(std::shared_ptr<File_object> const &file, bool immutable)
{
    static std::weak_ptr<File_object> source;
    static std::shared_ptr<Rule_set const> cached;
    if (immutable && source.lock() == file)
        return cached;
    auto rules = std::make_shared<Rule_set>();
    if (!rules->load(*file))
        return {};
    if (immutable) {
        source = file;
        cached = rules;
    }
    return rules;
}

struct Access final : File_ops {
    std::shared_ptr<Rule_set const> rules;
    // 判定結果と読取り位置はopenごとに独立させる。
    std::string decision;
    size_t offset = 0;

    long read(Thread_state &thread, Registers const &r) override
    {
        size_t bytes = std::min<size_t>(r.rdx, decision.size() - offset);
        if (!bytes) return 0;
        if (!Guest_access(*thread.process->address_space).copy_out(r.rsi, decision.data() + offset, bytes))
            return -EFAULT;
        offset += bytes;
        return bytes;
    }

    long write(Thread_state &thread, Registers const &r) override;
};

long Access::write(Thread_state &thread, Registers const &r)
{
    if (!r.rdx || r.rdx >= 512)
        return -EINVAL;
    char request[512];
    if (!Guest_access(*thread.process->address_space).copy_in(request, r.rsi, r.rdx))
        return -EFAULT;
    Rule rule;
    if (!rule.parse({request, r.rdx})) return -EINVAL;
    auto it = rules->masks.find(rule.key);
    unsigned allowed = it == rules->masks.end() ? 0 : it->second;
    // 読み返す形式はallowed, decided, auditallow, auditdeny, seqno, flags。
    char reply[80];
    std::snprintf(reply, sizeof(reply), "%x ffffffff 0 ffffffff 1 0\n", allowed);
    decision = reply;
    offset = 0;
    return r.rdx;
}

struct Attribute final : File_ops {
    std::shared_ptr<File_object> current;

    long write(Thread_state &thread, Registers const &r) override
    {
        auto &space = *thread.process->address_space;
        if (current) {
            if (r.rdx != current->size && r.rdx != current->size + 1) return -EPERM;
            Guest_access access(space);
            auto text = static_cast<char const *>(access.input(r.rsi, r.rdx));
            if (!text) return -EFAULT;
            if (std::memcmp(text, current->data, current->size) || (r.rdx > current->size && text[current->size]))
                return -EPERM;
            return r.rdx;
        }
        if (thread.process->identity.uid.effective) return -EPERM;
        if (r.rdx > Page_size) return -E2BIG;
        Guest_access access(space);
        std::string_view label;
        if (r.rdx) {
            auto text = static_cast<char const *>(access.input(r.rsi, r.rdx));
            if (!text) return -EFAULT;
            label = {text, r.rdx};
        }
        if (!label.empty() && label.back() == '\0') label.remove_suffix(1);
        if (label.find('\0') != label.npos || (!label.empty() && label.compare(0, 11, "u:object_r:")))
            return -EINVAL;
        if (label.empty()) {
            thread.creation_xattr = {};
        } else {
            thread.creation_xattr = {"security.selinux", std::string(label)};
            thread.creation_xattr.second.push_back('\0');
        }
        return r.rdx;
    }
};
}

long open_selinux(Thread_state &thread, std::string const &name, unsigned flags)
{
    auto &root = *thread.filesystem->root;
    auto file = std::make_shared<File_object>();
    file->kind = File_object::Kind::External;
    if (!name.compare(0, 5, "proc/")) {
        auto attr = std::make_shared<Attribute>();
        if (name.substr(name.rfind('/') + 1) == "current") {
            long result = lookup_file(root, "proc/thread-self/attr/current", attr->current);
            if (result < 0) return result;
        }
        file->ops = attr;
    } else {
        bool directory = name != "sys/fs/selinux/access";
        if (directory ? !(flags & O_DIRECTORY) : (flags & O_ACCMODE) != O_RDWR)
            return -EACCES;
        std::shared_ptr<File_object> rules;
        long result = lookup_file(root, "sys/fs/selinux/access", rules);
        if (result < 0) return result;
        if (directory) {
            file->kind = File_object::Kind::Directory;
            file->path = name;
            file->directory_entries = {"add", "find", "list"};
        } else {
            auto access = std::make_shared<Access>();
            access->rules = parse_rules(rules, root.immutable);
            if (!access->rules) return -EINVAL;
            file->ops = access;
        }
    }
    auto description = std::make_shared<File_description>();
    description->object = std::move(file);
    description->flags = flags & O_ACCMODE;
    return thread.files->install(std::move(description), flags & O_CLOEXEC);
}
}
