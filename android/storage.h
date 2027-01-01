#pragma once
#include "extension.h"

namespace Capcomp {
void register_storage();
long storage_xattr(Thread_state &, Registers &, std::string const &path);
bool storage_enabled();
std::string profile_mirror(std::string const &name);

long prepare_external(std::string const &name, unsigned uid, unsigned gid, bool files);
bool use_app_storage(std::string const &package);
bool storage_path(std::string const &name);
long storage_open(Thread_state &, Registers const &, std::string const &name);
long storage_stat(std::string const &name, Linux_stat &stat, bool nofollow = false);
long storage_symlink(Thread_state &, Registers const &, std::string const &name);
long storage_space(Thread_state &, uint64_t address);
long storage_change(Thread_state &, Registers const &, std::string const &name);
}
