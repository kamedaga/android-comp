#pragma once
#include "guest.h"
#include "../network/map_api.h"
#include <l4/re/util/unique_cap>
#include <fcntl.h>
#include <vector>
#include <string>

namespace Capcomp {
L4Re::Util::Unique_cap<Pins> android_registry();
bool android_pin(std::string const &, Pin &);
struct Bpf_map final : File_ops {
    inline static char tag;
    Bpf_map() : File_ops(&tag) {}
    long mode() const override { return 0600; }
    unsigned fs_type() const override { return 0x09041934; }
    long fork_cap(unsigned flags, File_cap &cap) const override;
    L4Re::Util::Unique_cap<Map_gate> gate;
    Map_info info{};
    unsigned program = 0, program_type = 0, candidates = 0;
    std::vector<Map_bytes> array;
    std::vector<uint8_t> btf;
    short lock = F_UNLCK;
};
long bpf_call(Thread_state &, Registers const &);
long bpf_fcntl(Thread_state &, Registers &);
long bpf_path(Thread_state &, Registers const &, std::string const &);
std::shared_ptr<File_ops> restore_map(l4_cap_idx_t slot);
}
