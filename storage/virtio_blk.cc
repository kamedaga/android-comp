#include "virtio_blk.h"
#include <l4/l4virtio/virtio_block.h>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <type_traits>

using namespace Virtio;
using namespace pf2fs;

void require(bool ok, char const *reason)
{
  if (!ok) {
    printf("f2fs-storage failed: %s\n", reason);
    std::exit(EXIT_FAILURE);
  }
}

namespace
{
constexpr unsigned depth = 32;
constexpr unsigned chunk = 128 * 1024;
constexpr unsigned sectors_per_block = block_size / 512;
constexpr unsigned chain = 3; // header, optional data, device status
enum { Next = 1, Device_write = 2 };
} // namespace

struct Virtio_blk::Ring {
  static_assert(slots * chain <= depth);
  struct Desc {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
  };
  struct Used {
    uint32_t id, length;
  };
  alignas(16) Desc desc[depth];
  struct {
    uint16_t flags, index, ring[depth];
  } avail;
  struct {
    uint16_t flags, index;
    Used ring[depth];
  } used;
  l4virtio_block_header_t header[slots];
  uint8_t status[slots];
  alignas(16) uint8_t data[slots][chunk];
};

Virtio_blk::Virtio_blk()
{
  auto bus = L4Re::chkcap(L4Re::Env::env()->get_cap<L4vbus::Vbus>("vbus"));
  auto root = bus->root();
  Pci pci;
  l4vbus_device_t info;
  unsigned id;
  do {
    require(root.next_device(&pci, L4VBUS_MAX_DEPTH, &info) >= 0,
            "no modern virtio-blk PCI device");
  } while (pci.cfg_read(0, &id, 32) || id != 0x10421af4);

  constexpr unsigned flush_bit = 1u << L4VIRTIO_BLOCK_F_FLUSH;
  constexpr unsigned ro_bit = 1u << L4VIRTIO_BLOCK_F_RO;
  auto &cfg = pci.initialize(info, flush_bit | ro_bit);
  read_only = pci.low_features & ro_bit;
  require(read_only || (pci.low_features & flush_bit), "writable disk requires FLUSH");
  auto *sectors = reinterpret_cast<volatile uint64_t *>(pci.map(pci.device, 8));
  uint8_t generation;
  uint64_t count;
  do {
    generation = cfg.generation;
    count = *sectors;
  } while (generation != cfg.generation);
  capacity = count / sectors_per_block;
  require(capacity && capacity <= UINT32_MAX && count % sectors_per_block == 0,
          "unsupported disk capacity");

  setup_ring(bus, pci, cfg);
  icu = get_icu(root);
  unsigned line = irq.bind(pci, icu.get(), 0x80000000UL);
  cfg.status = Pci::Ack | Pci::Driver | Pci::Features_ok | Pci::Ready;
  printf("virtio-blk: %llu blocks, %s, IRQ %u\n", (unsigned long long)capacity,
         read_only ? "ro" : "rw", line);
}

void Virtio_blk::setup_ring(L4::Cap<L4vbus::Vbus> bus, Pci &pci, volatile Common &cfg)
{
  auto env = L4Re::Env::env();
  dma = L4Re::chkcap(L4Re::Util::make_unique_cap<L4Re::Dma_space>());
  chksys(env->user_factory()->create(dma.get()), "dma");
  chksys(
      bus->assign_dma_domain(pci.domain, L4VBUS_DMAD_BIND | L4VBUS_DMAD_L4RE_DMA_SPACE, dma.get()),
      "dma domain");
  memory = L4Re::chkcap(L4Re::Util::make_unique_cap<L4Re::Dataspace>());
  l4_size_t size = l4_round_page(sizeof(Ring));
  chksys(env->mem_alloc()->alloc(size, memory.get(),
                                 L4Re::Mem_alloc::Continuous | L4Re::Mem_alloc::Pinned),
         "allocate ring");
  auto ds = L4::Ipc::make_cap_rw(memory.get());
  l4_addr_t addr = 0;
  chksys(env->rm()->attach(&addr, size, L4Re::Rm::F::Search_addr | L4Re::Rm::F::RW, ds),
         "map ring");
  chksys(dma->map(ds, 0, &size, L4Re::Dma_space::Attributes::None, L4Re::Dma_space::Bidirectional,
                  &base),
         "map dma");
  require(size == l4_round_page(sizeof(Ring)), "short DMA map");
  ring = ::new (reinterpret_cast<void *>(addr)) Ring{};
  cfg.select = 0;
  require(cfg.size >= depth && !cfg.enable, "queue size");
  cfg.size = depth;
  set_address(cfg.desc, base + offsetof(Ring, desc));
  set_address(cfg.driver, base + offsetof(Ring, avail));
  set_address(cfg.device, base + offsetof(Ring, used));
  notify = pci.notification(cfg.notify_offset);
  cfg.enable = 1;
}

// Never recycle DMA storage after losing track of an outstanding request.
void Virtio_blk::fail(char const *reason) const
{
  failed = true;
  printf("f2fs-storage failed: %s\n", reason);
  for (auto &request : requests)
    request.done.notify_one();
  available.notify_all();
}

[[noreturn]] void Virtio_blk::serve_irqs()
{
  for (;;) {
    auto tag = l4_ipc_receive(irq.cap(), l4_utcb(), L4_IPC_NEVER);
    if (l4_ipc_error(tag, l4_utcb())) {
      std::lock_guard lock(mutex);
      fail("receive block IRQ");
      break;
    }
    irq.acknowledge();
    irq.unmask();
    std::lock_guard lock(mutex);
    complete();
    if (failed)
      break;
  }
  l4_sleep_forever();
}

void Virtio_blk::complete()
{
  while (__atomic_load_n(&ring->used.index, __ATOMIC_ACQUIRE) != seen) {
    auto used = ring->used.ring[seen++ % depth];
    unsigned i = used.id / chain;
    if (i >= slots || used.id % chain || requests[i].state != Pending)
      return fail("unexpected used descriptor");
    auto &slot = requests[i];
    if (used.length > slot.expected || !used.length)
      return fail("invalid completion length");
    if (used.length != slot.expected)
      ring->status[i] = L4VIRTIO_BLOCK_S_IOERR;
    slot.state = Completed;
    slot.done.notify_one();
  }
}

Result<unsigned> Virtio_blk::reserve() const
{
  std::unique_lock lock(mutex);
  while (!failed) {
    for (unsigned i = 0; i < slots; ++i) {
      if (requests[i].state == Free) {
        requests[i].state = Reserved;
        return i;
      }
    }
    available.wait(lock);
  }
  return std::unexpected(std::errc::no_such_device);
}

void Virtio_blk::release(unsigned i) const
{
  std::lock_guard lock(mutex);
  if (failed)
    return;
  requests[i].state = Free;
  available.notify_one();
}

Result<void> Virtio_blk::submit(unsigned i, uint32_t op, uint64_t sector, unsigned bytes) const
{
  uint16_t head = i * chain;
  uint16_t data = head + 1;
  uint16_t status = head + 2;
  bool input = op == L4VIRTIO_BLOCK_T_IN;
  ring->header[i] = {op, 0, sector};
  ring->status[i] = 0xff;
  ring->desc[head] = {base + offsetof(Ring, header) + sizeof(ring->header[i]) * i,
                      sizeof(ring->header[i]), Next, bytes ? data : status};
  ring->desc[data] = {base + offsetof(Ring, data) + chunk * i, bytes,
                      uint16_t(input ? Next | Device_write : Next), status};
  ring->desc[status] = {base + offsetof(Ring, status) + i, 1, Device_write, 0};

  std::unique_lock lock(mutex);
  if (failed)
    return std::unexpected(std::errc::no_such_device);
  auto &slot = requests[i];
  slot.expected = 1 + (input ? bytes : 0);
  slot.state = Pending;
  ring->avail.ring[sent % depth] = head;
  // Publish descriptors and data before ringing the PCI doorbell.
  __atomic_store_n(&ring->avail.index, ++sent, __ATOMIC_SEQ_CST);
  *notify = 0;
  if (!slot.done.wait_for(lock, std::chrono::seconds(30),
                          [&] { return failed || slot.state == Completed; }))
    fail("block request timed out");
  if (failed)
    return std::unexpected(std::errc::no_such_device);
  if (ring->status[i] != L4VIRTIO_BLOCK_S_OK)
    return std::unexpected(std::errc::io_error);
  return {};
}

template <class T> Result<void> Virtio_blk::transfer(uint32_t start, std::span<T> blocks) const
{
  constexpr bool input = std::is_same_v<T, Block>;
  if (!input && read_only)
    return std::unexpected(std::errc::read_only_file_system);
  if (start > capacity || blocks.size() > capacity - start)
    return std::unexpected(std::errc::invalid_argument);

  while (!blocks.empty()) {
    auto slot = reserve();
    if (!slot)
      return std::unexpected(slot.error());
    auto *data = ring->data[*slot];
    size_t count = std::min(blocks.size(), chunk / block_size);
    unsigned bytes = count * block_size;
    // A reserved slot is private to the caller, including during both copies.
    if constexpr (std::is_pointer_v<T>) {
      for (size_t i = 0; i < count; ++i)
        std::memcpy(data + block_size * i, blocks[i], block_size);
    } else if constexpr (!input) {
      std::memcpy(data, blocks.data(), bytes);
    }
    auto result = submit(*slot, input ? L4VIRTIO_BLOCK_T_IN : L4VIRTIO_BLOCK_T_OUT,
                         uint64_t(start) * sectors_per_block, bytes);
    if constexpr (input) {
      if (result)
        std::memcpy(blocks.data(), data, bytes);
    }
    release(*slot);
    if (!result)
      return result;
    start += count;
    blocks = blocks.subspan(count);
  }
  return {};
}

Result<void> Virtio_blk::read(uint32_t start, std::span<Block> blocks) const
{
  return transfer(start, blocks);
}

Result<void> Virtio_blk::write(uint32_t start, std::span<Block const> blocks) const
{
  return transfer(start, blocks);
}

Result<void> Virtio_blk::write_pages(uint32_t start, std::span<Block const *const> pages) const
{
  return transfer(start, pages);
}

Result<void> Virtio_blk::flush() const
{
  if (read_only)
    return std::unexpected(std::errc::read_only_file_system);
  auto slot = reserve();
  if (!slot)
    return std::unexpected(slot.error());
  auto result = submit(*slot, L4VIRTIO_BLOCK_T_FLUSH, 0, 0);
  release(*slot);
  return result;
}
