#pragma once
#include "guest.h"

namespace Capcomp {
inline bool cgroup_path(std::string const &name)
{
    return name == "sys/fs/cgroup" || name.compare(0, 14, "sys/fs/cgroup/") == 0;
}

long cgroup_membership(Thread_state &, std::string const &name, std::string &text);
std::shared_ptr<File_ops> restore_cgroup_directory(std::string const &name);
long cgroup_mode(std::string const &name);
long change_cgroup(std::string const &name, bool remove);
long open_cgroup(Thread_state &thread, std::string const &name, unsigned flags);
long write_cgroup(Thread_state &thread, File_description &file, Registers const &r);
long read_cgroup(Thread_state &thread, File_description &file, Registers const &r);
}
