#include "properties.h"
#include "execution.h"
#include "memfd.h"
#include <l4/re/env>
#include <l4/sys/semaphore>
#include <cerrno>
#include <cstring>
#include <sched.h>
#include <string_view>

namespace Capcomp {
namespace {
// Bionicの単一ファイル形式。Taskごとに写像先が異なるため参照はdata先頭からの相対値。
struct Node {
    uint32_t length, property, left, right, children;
};
struct Property {
    uint32_t serial;
    char value[92];
};
constexpr uint32_t Property_magic = 0x504f5250;
struct Area {
    uint32_t used, serial, magic, version, reserved[28];
    unsigned char data[128 * 1024 - 128];

    uint32_t append(size_t header, std::string_view name)
    {
        size_t bytes = (header + name.size() + 1 + 3) & ~size_t(3);
        if (used > sizeof(data) || bytes > sizeof(data) - used)
            return 0;
        uint32_t offset = used;
        used += bytes;
        std::memcpy(data + offset + header, name.data(), name.size());
        return offset;
    }

    // 初期化後はTask間でも排他してから更新する。
    bool set(std::string_view name, std::string_view value)
    {
        Node *node = reinterpret_cast<Node *>(data);
        auto rest = name;
        for (;;) {
            auto end = rest.find('.');
            auto part = rest.substr(0, end);
            if (part.empty())
                return false;
            // 各階層の兄弟はBionicと同じく長さ順、同長なら辞書順に並べる。
            auto link = &node->children;
            for (;;) {
                if (!*link) {
                    auto offset = append(sizeof(Node), part);
                    if (!offset)
                        return false;
                    node = reinterpret_cast<Node *>(data + offset);
                    node->length = part.size();
                    __atomic_store_n(link, offset, __ATOMIC_RELEASE);
                    break;
                }
                node = reinterpret_cast<Node *>(data + *link);
                int order = int(part.size()) - int(node->length);
                if (!order)
                    order = std::memcmp(part.data(), node + 1, part.size());
                if (!order)
                    break;
                link = order < 0 ? &node->left : &node->right;
            }
            if (end == rest.npos)
                break;
            rest.remove_prefix(end + 1);
        }
        uint32_t offset = node->property;
        if (!offset)
            offset = append(sizeof(Property), name);
        if (!offset)
            return false;
        auto prop = reinterpret_cast<Property *>(data + offset);
        uint32_t previous = prop->serial;
        if (node->property) {
            // 更新中の読者はroot直後の退避値を参照し、serialの変化で再試行する。
            std::memcpy(data + sizeof(Node), prop->value, sizeof(prop->value));
            __atomic_store_n(&prop->serial, previous | 1, __ATOMIC_RELEASE);
        }
        std::memcpy(prop->value, value.data(), value.size());
        prop->value[value.size()] = 0;
        uint32_t next = (value.size() << 24) | ((previous + 2) & 0xffffff);
        __atomic_store_n(&prop->serial, next, __ATOMIC_RELEASE);
        __atomic_store_n(&node->property, offset, __ATOMIC_RELEASE);
        __atomic_add_fetch(&serial, 1, __ATOMIC_RELEASE);
        return true;
    }
};
static_assert(sizeof(Area) == 128 * 1024);

std::unique_ptr<Local_dataspace> writer;
std::vector<L4::Cap<L4::Semaphore>> readers;

void notify_readers()
{
    for (auto reader : readers)
        if (l4_ipc_error(reader->up(), l4_utcb()))
            fail("Cannot notify property reader");
}

uint32_t word(char const *p)
{
    uint32_t result;
    std::memcpy(&result, p, sizeof(result));
    return result;
}

// BionicのPROP_MSG_SETPROP2は1接続に1要求。長さは終端NULを含まない。
uint32_t update(std::string_view request)
{
    if (request.size() < 12)
        return 0x0008;
    if (word(request.data()) != 0x20001)
        return 0x001b;
    size_t length = word(request.data() + 4);
    if (length > request.size() - 12)
        return 0x0008;
    auto name = request.substr(8, length);
    auto value = request.substr(12 + length);
    if (value.size() != word(request.data() + 8 + length) || value.size() >= sizeof(Property::value)
        || value.find('\0') != value.npos)
        return 0x0014;
    constexpr char valid[] = "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
    if (name.empty() || name.front() == '.' || name.back() == '.' || name.find("..") != name.npos
        || name.find_first_not_of(valid) != name.npos)
        return 0x0010;
    if (name.substr(0, 3) == "ro.")
        return 0x000b;
    // Only servicemanager holds this capability. Control requests are not
    // properties and must never enter the shared property area.
    if (name == "ctl.interface_start" && value == "aidl/artd") {
        auto start = L4Re::Env::env()->get_cap<L4::Semaphore>("start_artd");
        if (!start.is_valid()) return 0x0018;
        return l4_ipc_error(start->up(), l4_utcb()) ? 0x0024 : 0;
    }
    if (name.substr(0, 4) == "ctl.")
        return 0x0018;
    auto area = reinterpret_cast<Area *>(writer->data);
    // Bionicが使わない予約語で更新を直列化する。相手が終了しても無限に待たない。
    for (unsigned retries = 0; __atomic_exchange_n(&area->reserved[0], 1U, __ATOMIC_ACQUIRE); ++retries) {
        if (retries == 1000)
            return 0x0024;
        sched_yield();
    }
    bool ok = area->set(name, value);
    __atomic_store_n(&area->reserved[0], 0U, __ATOMIC_RELEASE);
    if (!ok)
        return 0x0024;
    notify_readers();
    if (name == "sys.boot_completed" && value == "1") {
        auto ready = L4Re::Env::env()->get_cap<L4::Semaphore>("boot_complete");
        if (ready.is_valid()) ready->up();
    }
    if (name == "logd.ready" && value == "true") {
        auto ready = L4Re::Env::env()->get_cap<L4::Semaphore>("log_ready");
        if (ready.is_valid())
            ready->up();
    }
    return 0;
}
}

long prepare_property_mapping(File_object &file)
{
    if (file.size != sizeof(Area)) return -EINVAL;
    long result = shared_rom_backing(file, L4::Cap<L4Re::Mem_alloc>());
    if (result < 0) return result == -L4_ENOMEM ? -ENOMEM : -EIO;
    auto env = L4Re::Env::env();
    auto changed = env->get_cap<L4::Semaphore>("prop_changed");
    auto &notification = file.shared_backing->change_notification;
    if (!changed.is_valid() || notification.is_valid()) return 0;

    // mmap後にFDが閉じても、待機用のcapは共有領域の寿命まで保持する。
    auto slot = L4Re::Util::make_unique_cap<L4::Semaphore>();
    if (!slot.is_valid()) return -ENOMEM;
    auto task = env->task();
    if (l4_error(task->map(task, changed.fpage(L4_CAP_FPAGE_RS), slot.get().snd_base())) < 0)
        return -EIO;
    notification = std::move(slot);
    return 0;
}

void initialize_properties(File_namespace &files)
{
    auto env = L4Re::Env::env();
    auto boot = env->get_cap<L4::Semaphore>("wait_for_boot");
    if (boot.is_valid() && l4_error(boot->down(L4_IPC_NEVER)) < 0)
        fail("Cannot wait for boot completion");
    auto source = env->get_cap<L4Re::Dataspace>("prop_writer");
    bool initialize = source.is_valid();
    if (!initialize)
        source = env->get_cap<L4Re::Dataspace>("prop_update");
    // 更新側のHALも起動直後には初期化が完了していない場合がある。
    auto ready = env->get_cap<L4::Semaphore>("prop_changed");
    if (!source.is_valid()) {
        if (!ready.is_valid())
            return;
        // 再起動した読者には初期通知が残っていない。公開済みの領域なら待たずに使う。
        std::shared_ptr<File_object> file;
        if (lookup_file(files, "/dev/__properties__", file) < 0 || file->size != sizeof(Area))
            fail("Cannot open property area");
        auto area = reinterpret_cast<Area const *>(file->data);
        while (__atomic_load_n(&area->magic, __ATOMIC_ACQUIRE) != Property_magic)
            if (l4_error(ready->down(L4_IPC_NEVER)) < 0)
                fail("Cannot wait for property area");
        return;
    }
    writer = std::make_unique<Local_dataspace>();
    auto task = env->task();
    if (!writer->cap.is_valid()
        || l4_error(task->map(task, source.fpage(L4_CAP_FPAGE_RW), writer->cap.get().snd_base())) < 0
        || writer->attach(sizeof(Area), L4Re::Rm::F::RW) < 0)
        fail("Cannot initialize property area");
    auto area = reinterpret_cast<Area *>(writer->data);
    for (unsigned i = 0;; ++i) {
        auto name = "prop_notify" + std::to_string(i);
        auto reader = env->get_cap<L4::Semaphore>(name.c_str());
        if (!reader.is_valid())
            break;
        readers.push_back(reader);
    }
    if (!initialize) {
        while (__atomic_load_n(&area->magic, __ATOMIC_ACQUIRE) != Property_magic)
            if (!ready.is_valid() || l4_error(ready->down(L4_IPC_NEVER)) < 0)
                fail("Cannot wait for property area");
        return;
    }
    std::memset(area, 0, sizeof(*area));
    area->used = sizeof(Node) + sizeof(Property::value);
    area->version = 0xfc6ed0ab;
    area->set("ro.property_service.version", "2");
    // Frameworkの版とABIは起動構成で公開された値を使う。共有領域を通知する前に確定させる。
    std::shared_ptr<File_object> config;
    if (!lookup_file(files, "/system/build.prop", config) && config->size) {
        std::string_view text(reinterpret_cast<char const *>(config->data), config->size);
        while (!text.empty()) {
            auto line = text.substr(0, text.find('\n'));
            text.remove_prefix(line.size() + (line.size() < text.size()));
            size_t split = line.find('=');
            if (split == line.npos || !split || line.front() == '#')
                continue;
            auto value = line.substr(split + 1);
            if (value.size() >= sizeof(Property::value) || !area->set(line.substr(0, split), value))
                fail("Invalid or oversized initial Android property");
        }
    }
    if (env->get_cap<L4::Semaphore>("log_ready").is_valid())
        area->set("ro.logd.auditd", "false");
    // 初期値を全て書き終えた時点で、後から起動するTaskにも公開する。
    __atomic_store_n(&area->magic, Property_magic, __ATOMIC_RELEASE);
    notify_readers();
}

struct Property_connection final : Unix_service {
    std::string reply;
    size_t offset = 0;
    bool updating = false;
    unsigned events() const override { return updating ? 0 : reply.empty() ? 4 : 1; }
    long transfer(Io_vector const *, size_t, size_t, bool) override;
};

std::shared_ptr<Unix_service> property_service()
{
    return writer ? std::make_shared<Property_connection>() : nullptr;
}

long Property_connection::transfer(Io_vector const *vectors, size_t count, size_t total, bool write)
{
    if (write) {
        if (updating || !reply.empty())
            return -EPIPE;
        if (total > 4096)
            return -EMSGSIZE;
        std::string request;
        for (size_t i = 0; i < count; ++i)
            if (vectors[i].size)
                request.append(reinterpret_cast<char const *>(vectors[i].base), vectors[i].size);
        // 接続の状態だけをruntime下で変更し、値の排他には共有Areaのlockを使う。
        updating = true;
        uint32_t result;
        {
            State_release unlock;
            result = update(request);
        }
        updating = false;
        reply.assign(reinterpret_cast<char const *>(&result), sizeof(result));
        return total;
    }
    if (reply.empty())
        return -EAGAIN;
    size_t copied = 0;
    for (size_t i = 0; i < count && offset < reply.size(); ++i) {
        size_t n = std::min<size_t>(vectors[i].size, reply.size() - offset);
        if (n)
            std::memcpy(reinterpret_cast<void *>(vectors[i].base), reply.data() + offset, n);
        copied += n;
        offset += n;
    }
    return copied;
}
}
