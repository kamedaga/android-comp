#pragma once
#include "extension.h"
#include "socket_namespace.h"

namespace Capcomp {
void register_inet();
void initialize_sockets(Thread_state &, Environment *);
long android_socket(Thread_state &, Registers &);
char const *network_metadata(Thread_state &, std::string const &, Linux_stat &);
long android_xattr(Thread_state &, Registers &);
long android_stat(Thread_state &, std::string const &, Linux_stat &, bool nofollow);
long network_stat(Thread_state &, std::string const &, Linux_stat &);
long android_change(Thread_state &, Registers &);
long network_change(Thread_state &, Registers &, std::string const &);
long network_open(Thread_state &, Registers const &, std::string const &);
long android_bind(Thread_state &, Registers &);
long android_connect(Thread_state &, Registers &);
long android_open(Thread_state &, Registers &);
long android_statfs(Thread_state &, Registers &);
bool external_storage_source(std::string const &path);
long open_camera_sensor(Thread_state &, unsigned flags);
long open_volume(Thread_state &, unsigned flags);
long android_mount(Thread_state &, Registers &);
long open_selinux(Thread_state &, std::string const &, unsigned flags);
enum class Log_mode : uint64_t { Full, Compact, Boot };
extern Log_mode android_log_mode;
long open_kmsg(Thread_state &, unsigned flags);
long write_android_log(L4::Cap<L4::Vcon>, Io_vector const *, size_t, size_t);
}
