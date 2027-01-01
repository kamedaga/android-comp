#include "zygote.h"
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string_view>

namespace Capcomp {
namespace {
// plat_seapp_contextsでは署名に基づくseinfoがprivapp属性より優先される。
App_domain app_domain(std::string_view info)
{
    if (info.substr(0, info.find(':')) == "platform") return App_domain::Platform;
    for (auto end = info.find(':'); end != info.npos; end = info.find(':')) {
        info.remove_prefix(end + 1);
        if (info.substr(0, info.find(':')) == "privapp") return App_domain::Privileged;
    }
    return App_domain::Default;
}

bool number(std::string_view text, unsigned &value)
{
    value = 0;
    for (char ch : text) {
        unsigned digit = ch - '0';
        if (digit > 9 || value > (UINT32_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    return !text.empty();
}
}

Zygote_command::~Zygote_command()
{
    if (ticket) issuer->finish(ticket, 0);
}

long Zygote_command::argument()
{
    if (!remaining) {
        index = 0;
        launch = false;
        app = {};
        options = true;
        has_seinfo = false;
        domain = App_domain::Default;
        if (!number(line, remaining) || !remaining || remaining > 65535) return -EINVAL;
        return 0;
    }

    // ZygoteProcess.startViaZygoteの先頭3引数で起動要求とUID・GIDを判定する。
    std::string_view arg(line);
    if (!index) launch = arg == "--runtime-args";
    if (launch && index == 1 && (arg.substr(0, 9) != "--setuid=" || !number(arg.substr(9), uid)))
        return -EINVAL;
    if (launch && index == 2 && (arg.substr(0, 9) != "--setgid=" || !number(arg.substr(9), gid)))
        return -EINVAL;
    // クラス名以降はアプリ自身の引数なので起動属性として読まない。
    if (arg == "--" || arg.substr(0, 2) != "--") options = false;
    if (launch && options && arg == "--invoke-with") return -EOPNOTSUPP;
    constexpr std::string_view seinfo = "--seinfo=";
    if (launch && options && arg.substr(0, seinfo.size()) == seinfo) {
        if (has_seinfo) return -EINVAL;
        has_seinfo = true;
        domain = app_domain(arg.substr(seinfo.size()));
    }
    constexpr std::string_view package = "--package-name=";
    if (launch && options && arg.substr(0, package.size()) == package) {
        auto name = arg.substr(package.size());
        if (name.size() < sizeof(app.text))
            std::memcpy(app.text, name.data(), name.size());
    }
    ++index;
    if (--remaining || !launch) return 0;
    if (index < 3) return -EINVAL;
    received = pid = 0;
    unsigned request = 0;
    long result = issuer->prepare(uid, gid, domain, app, request);
    if (result < 0)
        std::printf("[capcomp-zygote] Reservation failed uid=%u gid=%u error=%ld\n", uid, gid, result);
    else
        ticket = request;
    return result;
}

long Zygote_command::send(Socket_pair::Ring const &ring, unsigned char const *data, size_t size)
{
    for (size_t i = 0; i < size; ++i) {
        if (ticket) return -EBUSY;
        char ch = data[ring.offset(ring.written + i)];
        if (ch == '\n') {
            long result = argument();
            line.clear();
            if (result < 0) return result;
        } else if (line.size() < sizeof(app.text) + 16)
            line += ch;
    }
    return 0;
}

long Zygote_command::receive(Socket_pair::Ring const &ring, unsigned char const *data, size_t size)
{
    if (!ticket) return 0;
    // JavaのDataOutputStreamが書くbig endianのPIDとwrapperフラグ。
    for (size_t i = 0; i < size; ++i) {
        unsigned byte = data[ring.offset(ring.read + i)];
        if (received++ < 4) {
            pid = (pid << 8) | byte;
            continue;
        }
        bool valid = !byte && pid && pid <= INT32_MAX;
        long result = issuer->finish(ticket, valid ? pid : 0);
        ticket = 0;
        // fork失敗時の負のPIDはAndroid自身に処理させる。
        return valid ? result : 0;
    }
    return 0;
}
}
