#pragma once
#include "stack.h"
#include <map>
#include <memory>
#include <list>
#include <l4/sys/irq>
#include <l4/re/env>
#include <l4/re/util/unique_cap>

// Netstack3 のハンドルはネットワーク Task 内だけで保持する。
class Transport {
    struct Endpoint {
        Engine *stack;
        Handle *handle;
        unsigned domain, type, uid, gid;
        uint64_t cookie;
        Endpoint(Engine *stack, Handle *handle, unsigned domain, unsigned type,
                 unsigned uid, uint64_t cookie)
        : stack(stack), handle(handle), domain(domain), type(type), uid(uid), gid(uid), cookie(cookie) {}
        ~Endpoint();
    };
    // The socket is shared. Each holder has private I/O pages and a private IRQ.
    struct Socket {
        std::shared_ptr<Endpoint> endpoint;
        L4Re::Util::Unique_cap<L4::Irq> irq;
        unsigned events = 0;
        L4Re::Util::Unique_cap<L4Re::Dataspace> memory;
        unsigned char *data = nullptr;
        explicit Socket(std::shared_ptr<Endpoint> endpoint) : endpoint(std::move(endpoint)) {}
        Socket(Socket const &) = delete;
        ~Socket();
    };
    std::map<unsigned, Socket> sockets;
    struct Grant {
        L4Re::Util::Unique_cap<L4::Rcv_endpoint> weak;
        std::shared_ptr<Endpoint> endpoint;
    };
    static std::list<Grant> grants;
    unsigned next = 1;
    int attach(std::shared_ptr<Endpoint> endpoint, Inet_message &out);
    int install(Handle *handle, unsigned domain, unsigned type, Inet_message &out);
    int check(unsigned type, struct Context &ctx) const;
public:
    Engine *stack;
    unsigned uid, owner, pid;
    int allow_create(unsigned &allowed) const;
    int delegate(unsigned id, L4::Ipc::Snd_fpage &out);
    int acquire(L4::Cap<void> token, Inet_message &out);
    static void collect();
    void notify();
    int signal(unsigned id, L4Re::Util::Unique_cap<L4::Irq> irq);
    int buffer(unsigned id, L4::Ipc::Snd_fpage &memory);
    int request(Inet_message const &in, Inet_message &out);
};
