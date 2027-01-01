#pragma once

#include "../split_ring.h"

void require(bool ok, char const *reason);

class Transport
{
  struct Queue;
  L4Re::Util::Unique_cap<L4Re::Dma_space> dma;
  L4Re::Util::Unique_cap<L4Re::Dataspace> memory;
  L4Re::Util::Unique_cap<L4::Icu> icu;
  Virtio::Pci_irq irq;
  Virtio::Split_ring ring;
  Queue *queue;
  uint64_t base;
  volatile uint16_t *notify;
  uint16_t index = 0;

public:
  static constexpr l4_umword_t Irq_label = 0x80000000UL;
  void acknowledge_irq();
  explicit Transport(unsigned buffer_bytes);
  uint64_t map_dma(L4::Cap<L4Re::Dataspace> memory, unsigned bytes);
  bool try_map_dma(L4::Cap<L4Re::Dataspace> memory, unsigned bytes, uint64_t &address);
  bool unmap_dma(uint64_t address, unsigned bytes);
  bool virgl;
  void *buffer;
  uint64_t buffer_address;
  unsigned submit(void const *request, unsigned size, void *reply, unsigned capacity);
};
