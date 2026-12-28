#pragma once
#include "extension.h"
#include <optional>

namespace Capcomp {
struct Fs_context;
constexpr uint64_t Compact_log = 1;
constexpr unsigned Uid_shift = 32;
struct Process_state;
void configure_identity(Thread_state &, bool child);
std::optional<unsigned> assigned_uid(Process_state const &);
Guest_setup &android_setup();
int launcher_option(int argc, char **argv, bool &verbose);
void configure_launcher(Thread_state &, Environment *);
long android_clone(Thread_state &, Registers &);
long android_set_ids(Thread_state &, Registers &);
void init_app_dirs(Fs_context &, std::string const &package, unsigned uid);
}
