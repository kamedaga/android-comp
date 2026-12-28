#pragma once
#include "policy.h"
#include <map>

// lwIPのfdはサーバー全体で共有されるため、送信元ごとに別の番号で公開する。
class Transport {
    struct Socket { int fd; unsigned domain, type; };
    std::map<unsigned, Socket> sockets;
    unsigned next = 1;
    int install(Socket socket, Inet_message &out);
    int check(unsigned type, struct Context &ctx) const;
public:
    unsigned uid, owner;
    int allow_create(unsigned &allowed) const;
    ~Transport();
    int request(Inet_message const &in, Inet_message &out);
};
