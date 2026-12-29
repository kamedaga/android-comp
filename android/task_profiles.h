#pragma once
#include "guest.h"

namespace Capcomp {
void initialize_profiles(Thread_state &);
long profile_stat(std::string const &, Linux_stat &);
long profile_open(Thread_state &, std::string const &, unsigned);
long profile_proc(Thread_state &, std::string const &, std::string &);
long profile_priority(Thread_state &, Registers &);
}
