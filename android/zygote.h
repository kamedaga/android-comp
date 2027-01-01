#pragma once
#include "../include/credentials.h"
#include "socket_namespace.h"
#include <string>

namespace Capcomp {
// 通常のZygote接続は要求と応答が交互に流れる。複数のwrite/readに分かれても接続単位で追う。
struct Zygote_command final : Stream_protocol {
    explicit Zygote_command(L4::Cap<App_issuer> cap) : issuer(cap) {}
    ~Zygote_command();
    long send(Socket_pair::Ring const &ring, unsigned char const *data, size_t size) override;
    long receive(Socket_pair::Ring const &ring, unsigned char const *data, size_t size) override;

private:
    long argument();
    L4::Cap<App_issuer> issuer;
    std::string line;
    App_name app{};
    App_domain domain = App_domain::Default;
    bool options = true, has_seinfo = false;
    unsigned remaining = 0, index = 0;
    unsigned uid = 0, gid = 0, ticket = 0;
    unsigned pid = 0, received = 0;
    bool launch = false;
};
}
