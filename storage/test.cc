#include "virtio_blk.h"
#include "ports/host/platform.h"
#include <sys/stat.h>
#include <barrier>
#include <cstdio>
#include <thread>

using namespace pf2fs;

namespace
{
template <typename T> T take(Result<T> result, char const *operation)
{
  if (!result) {
    printf("%s: error=%d\n", operation, int(result.error()));
    require(false, operation);
  }
  return *std::move(result);
}

std::vector<uint8_t> pattern(unsigned i)
{
  std::vector<uint8_t> data(1024 * 1024 + 73);
  for (size_t j = 0; j < data.size(); ++j)
    data[j] = uint8_t((j + j / 4096 + i * 13) % 251);
  return data;
}

void parallel_files(Filesystem &fs, bool create, bool recovered)
{
  constexpr unsigned workers = 4;
  std::barrier gate(workers);
  std::vector<std::thread> threads;
  for (unsigned i = 0; i < workers; ++i) {
    threads.emplace_back([&, i] {
      auto path = "/probe" + std::to_string(i) + ".dat";
      auto data = pattern(i);
      if (recovered && i == 0)
        data[7] = 255;
      auto file = create ? take(fs.create(path, S_IFREG | 0600), "create")
                         : take(fs.lookup(path), "lookup");
      gate.arrive_and_wait();
      if (create) {
        require(take(fs.write(file, 0, data), "write") == data.size(), "write size");
        take(fs.sync(file), "sync");
      } else {
        std::vector<uint8_t> actual(data.size());
        require(file.stat().size == data.size() &&
                    take(fs.read(file, 0, actual), "read") == data.size() && actual == data,
                "file contents");
      }
    });
  }
  for (auto &thread : threads)
    thread.join();
}

// The host advances the same scratch disk through clean reboot, Linux,
// a power cut after fsync and roll-forward recovery.
char const *exercise(Virtio_blk &disk)
{
  Block block{};
  require(!disk.read(disk.blocks(), {&block, 1}), "out-of-range read");
  require(!disk.write(disk.blocks(), {&block, 1}), "out-of-range write");
  auto fs = take(Filesystem::mount(disk), "mount");
  printf("storage test CPUs=%u recovered=%zu\n", fs::CpuCount(), fs.recovered_inodes());
  auto first = fs.lookup("/probe0.dat");
  auto linux_file = fs.lookup("/linux.dat");
  if (!first) {
    require(first.error() == std::errc::no_such_file_or_directory && !linux_file, "first boot");
    parallel_files(fs, true, false);
    take(fs.checkpoint(), "checkpoint");
    return "create";
  }

  bool recovered = fs.recovered_inodes() != 0;
  parallel_files(fs, false, recovered);
  if (!linux_file) {
    require(linux_file.error() == std::errc::no_such_file_or_directory && !recovered, "reboot");
    return "reboot";
  }
  std::array<uint8_t, 16> buf{};
  require(take(fs.read(*linux_file, 0, buf), "linux read") == 11 &&
              !memcmp(buf.data(), "linux-write", 11),
          "Linux contents");
  if (recovered)
    return "recovery";

  uint8_t marker = 255;
  require(take(fs.write(*first, 7, {&marker, 1}), "overwrite") == 1, "overwrite size");
  take(fs.sync(*first), "fsync");
  puts("storage test: crash point");
  fflush(stdout);
  l4_sleep_forever();
}
} // namespace

int main()
{
  Virtio_blk disk;
  std::thread worker([&] {
    auto stage = exercise(disk);
    printf("storage test: %s passed\n", stage);
  });
  disk.serve_irqs();
}
