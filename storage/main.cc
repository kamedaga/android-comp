#include "virtio_blk.h"
#include "server.h"
#include <cstdio>
#include <cstdlib>
#include <thread>

int main()
{
  Virtio_blk disk;
  // Pci_irq はメインスレッドに届く。マウント中の I/O もそこで完了させる。
  std::thread worker([&] {
    auto filesystem = pf2fs::Filesystem::mount(disk);
    if (!filesystem) {
      printf("f2fs-storage failed: mount error=%d\n", int(filesystem.error()));
      std::exit(EXIT_FAILURE);
    }
    serve_storage(*filesystem);
  });
  disk.serve_irqs();
}
