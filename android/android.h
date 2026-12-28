#pragma once
#include "extension.h"
#include "socket_namespace.h"

namespace Capcomp {
void initialize_sockets(Thread_state &, Environment *);
long android_socket(Thread_state &, Registers &);
char const *network_metadata(Thread_state &, std::string const &, Linux_stat &);
long android_xattr(Thread_state &, Registers &);
long android_stat(Thread_state &, std::string const &, Linux_stat &);
long network_stat(Thread_state &, std::string const &, Linux_stat &);
long network_change(Thread_state &, Registers &);
long network_open(Thread_state &, Registers const &, std::string const &);
long android_connect(Thread_state &, Registers &);
long android_open(Thread_state &, Registers &);
long android_statfs(Thread_state &, Registers &);
long android_mount(Thread_state &, Registers &);
long open_selinux(Thread_state &, std::string const &, unsigned flags);
extern bool compact_android_log;
long write_android_log(L4::Cap<L4::Vcon>, Io_vector const *, size_t, size_t);
}
