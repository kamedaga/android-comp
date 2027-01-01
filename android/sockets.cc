#include "android.h"
#include "properties.h"
#include "zygote.h"
#include "lifecycle.h"
#include "syscalls.h"
#include <l4/re/env>
#include <string_view>

namespace Capcomp {
namespace {
struct Log_connection final : Unix_service {
    explicit Log_connection(L4::Cap<L4::Vcon> log) : log(log) {}
    L4::Cap<L4::Vcon> log;
    unsigned events() const override { return 4; }
    long transfer(Io_vector const *vectors, size_t count, size_t total, bool write) override
    {
        return write ? write_android_log(log, vectors, count, total) : -EAGAIN;
    }
};

std::shared_ptr<Unix_service> local_service(std::string const &path, unsigned type)
{
    if (type == Socket_stream && path == "/dev/socket/property_service")
        return property_service();
    if (type == Socket_dgram && path == "/dev/socket/logdw") {
        auto log = L4Re::Env::env()->get_cap<L4::Vcon>("android_log");
        if (log.is_valid()) return std::make_shared<Log_connection>(log);
    }
    return {};
}

bool webview_socket(std::string const &path)
{
    constexpr std::string_view webview = "com.android.internal.os.WebViewZygoteInit/";
    return !path.empty() && !path[0] && std::string_view(path).substr(1, webview.size()) == webview;
}

L4::Cap<L4Re::Namespace> socket_directory(std::string const &path)
{
    if (webview_socket(path))
        return L4Re::Env::env()->get_cap<L4Re::Namespace>("webview_sockets");
    if (path == "/dev/socket/fwmarkd" || path == "/dev/socket/dnsproxyd")
        return L4Re::Env::env()->get_cap<L4Re::Namespace>("net_sockets");
    if (path == "/dev/socket/lmkd")
        return L4Re::Env::env()->get_cap<L4Re::Namespace>("lmkd_sockets");
    return L4::Cap<L4Re::Namespace>();
}

void control_socket(Thread_state &thread, Environment &environment, std::string_view spec)
{
    auto split = spec.find(':');
    if (split == spec.npos) fail("Expected socket type:name");
    auto type = spec.substr(0, split);
    std::string name(spec.substr(split + 1));
    std::string path = "/dev/socket/" + name;
    if (name.empty() || name.find('/') != name.npos || name.find('=') != name.npos
        || path.size() >= Unix_path_bytes)
        fail("Invalid Android socket name");
    Registers r{};
    r.rdi = 1;
    if (type == "stream") r.rsi = Socket_stream;
    else if (type == "seqpacket") r.rsi = Socket_seqpacket;
    else if (type == "dgram") r.rsi = Socket_dgram;
    else fail("Invalid Android socket type");
    long fd = create_unix_socket(thread, r);
    if (fd < 0) fail("Cannot create Android control socket", fd);
    auto socket = thread.files->get(fd)->object->unix_socket;
    socket->passcred = socket->type == Socket_seqpacket;
    socket->detach_on_fork = true;
    long result = publish_socket(thread, socket, {path}, socket_directory(path));
    if (result < 0) fail("Cannot bind Android control socket", result);
    environment.push_back("ANDROID_SOCKET_" + name + "=" + std::to_string(fd));
}
}

void initialize_sockets(Thread_state &thread, Environment *environment)
{
    if (!environment) {
        auto &files = *thread.files;
        for (unsigned i = files.next_open(); i < Nr_open; i = files.next_open(i + 1)) {
            auto &object = *files.get(i)->object;
            auto endpoint = object.unix_socket;
            if (endpoint && !object.socket && !endpoint->peer.empty() && !endpoint->service)
                endpoint->service = local_service(endpoint->peer.bytes, endpoint->type);
        }
        return;
    }
    // 公開時に受信スレッドの開始を待つ。wait_state_change はロックを保持して呼ぶ。
    lock_state();
    Environment guest;
    constexpr std::string_view prefix = "CAPCOMP_SOCKET=";
    for (auto &entry : *environment) {
        std::string_view option(entry);
        if (option.substr(0, prefix.size()) == prefix)
            control_socket(thread, guest, option.substr(prefix.size()));
        else if (entry == "CAPCOMP_COMPACT_LOG=1")
            android_log_mode = Log_mode::Compact;
        else
            guest.push_back(std::move(entry));
    }
    environment->swap(guest);
    unlock_state();
}

long android_bind(Thread_state &thread, Registers &r)
{
    long result = linux_syscall(thread, r);
    if (!result && thread.process->identity.uid.effective == 1053) {
        auto fd = thread.files->get(r.rdi);
        auto socket = fd ? fd->object->unix_socket : nullptr;
        if (socket && webview_socket(socket->address.bytes)) socket->detach_on_fork = true;
    }
    return result;
}

long android_connect(Thread_state &thread, Registers &r)
{
    // netlink等はLinuxの通常のディスパッチに戻す。
    auto fd = thread.files->get(r.rdi);
    if (!fd || !fd->object->unix_socket) return linux_syscall(thread, r);
    std::shared_ptr<File_description> file;
    Unix_address address;
    long result = prepare_connect(thread, r, file, address);
    if (result < 0 || address.empty()) return result;
    auto endpoint = file->object->unix_socket;
    if (auto service = local_service(address.bytes, endpoint->type)) {
        endpoint->destination.reset();
        endpoint->service = std::move(service);
        endpoint->peer = std::move(address);
        return 0;
    }
    auto names = socket_directory(address.bytes);
    result = connect_peer(thread, file, std::move(address), names);
    bool web = webview_socket(endpoint->peer.bytes);
    if (!result && endpoint->type == Socket_stream && (web || endpoint->peer.bytes == "/dev/socket/zygote")) {
        auto issuer = L4Re::Env::env()->get_cap<App_issuer>(web ? "web_issuer" : "app_issuer");
        if (issuer.is_valid()) endpoint->protocol = std::make_unique<Zygote_command>(issuer);
    }
    return result;
}
}
