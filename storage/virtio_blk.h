#pragma once

#include "split_ring.h"
#include <memory>
#include <l4/l4virtio/virtio_block.h>
#include <pf2fs/filesystem.hpp>
#include <condition_variable>
#include <mutex>

// One modern PCI device, owned for the lifetime of the storage task.
// The main thread handles INTx. Filesystem threads submit independently.
class Virtio_blk final : public pf2fs::BlockDevice
{
public:
  Virtio_blk();
  [[noreturn]] void serve_irqs();
  uint64_t blocks() const override { return capacity; }
  bool writable() const override { return !read_only; }
  bool supports_parallel_writes() const override { return writable(); }
  pf2fs::Result<void> read(uint32_t, std::span<pf2fs::Block>) const override;
  pf2fs::Result<void> write(uint32_t, std::span<pf2fs::Block const>) const override;
  pf2fs::Result<void> write_pages(uint32_t, std::span<pf2fs::Block const *const>) const override;
  pf2fs::Result<void> flush() const override;

private:
  unsigned slots;
  struct Ring : Virtio::Split_ring {
    l4virtio_block_header_t *header;
    uint8_t *status, *data;
    size_t status_offset, data_offset;
  };
  enum State { Free, Reserved, Pending, Completed };
  struct Slot {
    State state = Free;
    uint32_t expected;
    std::condition_variable done;
  };

  L4Re::Util::Unique_cap<L4Re::Dma_space> dma;
  L4Re::Util::Unique_cap<L4Re::Dataspace> memory;
  L4Re::Util::Unique_cap<L4::Icu> icu;
  Virtio::Pci_irq irq;
  Ring ring;
  L4Re::Dma_space::Dma_addr base;
  uint64_t capacity;
  bool read_only;
  volatile uint16_t *notify;
  mutable std::mutex mutex;
  mutable std::condition_variable available;
  std::unique_ptr<Slot[]> requests;
  mutable bool failed = false;
  mutable uint16_t sent = 0;
  uint16_t seen = 0;

  void setup_ring(L4::Cap<L4vbus::Vbus> bus, Virtio::Pci &pci, volatile Virtio::Common &cfg);
  void complete();
  void fail(char const *reason) const;
  pf2fs::Result<unsigned> reserve() const;
  pf2fs::Result<void> submit(unsigned slot, uint32_t op, uint64_t sector, unsigned bytes) const;
  void release(unsigned slot) const;
  template <class T> pf2fs::Result<void> transfer(uint32_t start, std::span<T> blocks) const;
};
