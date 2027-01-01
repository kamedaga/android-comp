#include "ports/host/platform.h"
#include <bit>
#include <l4/re/env>
#include <l4/sys/scheduler>

namespace fs
{
unsigned CpuCount()
{
  auto scheduler = L4Re::Env::env()->scheduler();
  l4_umword_t limit = 0;
  unsigned count = 0;
  // cpu_max はオンライン数ではなく、CPU 番号の上限。
  for (l4_umword_t offset = 0;; offset += L4_MWORD_BITS) {
    auto cpus = l4_sched_cpu_set(offset, 0);
    if (l4_error(scheduler->info(&limit, &cpus)))
      return 1;
    count += std::popcount(cpus.map);
    if (limit <= offset + L4_MWORD_BITS)
      return std::max(1u, count);
  }
}
} // namespace fs
