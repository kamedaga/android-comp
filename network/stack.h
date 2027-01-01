#pragma once
#include "policy.h"
#include <cstdint>
#include <cstddef>

struct Engine;
struct Handle;
static_assert(sizeof(Inet_message) == 376 && offsetof(Inet_message, data) == 52);
static_assert(Inet_window == 65536);

// The network server thread exclusively owns the stack and all socket handles.
extern "C" {
Engine *ns_start(uint8_t const *mac, unsigned mtu);
void ns_stop(Engine *);
void *ns_port(Engine *);
uint64_t ns_poll(Engine *);
Handle *ns_socket(Engine *, unsigned domain, unsigned type, unsigned uid, unsigned pid, unsigned protocol);
void ns_carrier(Engine *, bool);
int ns_sysctl(Engine *, unsigned uid, Inet_message const *, Inet_message *);
int ns_ifreq(Engine *, unsigned uid, Inet_message const *, Inet_message *);
uint64_t ns_cookie(Handle const *);
void ns_close(Engine *, Handle *);
unsigned ns_events(Engine *, Handle *);
int ns_request(Engine *, Handle *, Inet_message const *, Inet_message *, unsigned char *, Handle **);
void netstack_receive(void *, uint8_t const *, size_t);
size_t netstack_transmit(void *, uint8_t *, size_t);
}
