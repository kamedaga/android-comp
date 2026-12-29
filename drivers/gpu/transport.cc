#include "transport.h"
#include <gpu_protocol.h>
#include <l4/sys/kip.h>
#include <cstdio>
#include <cstring>
#include <new>

using L4Re::chksys;

void require(bool ok, char const *reason)
{
  if (!ok) {
    printf("GPU failed: %s\n", reason);
    l4_sleep_forever();
  }
}

using namespace Virtio;

// 一度に一要求だけ送り、完了後に同じ記述子とバッファを再利用する。
struct Transport::Queue
{
  static constexpr unsigned count = 8;
  struct Descriptor { uint64_t address; uint32_t size; uint16_t flags, next; };
  struct Result { uint32_t id, size; };
  alignas(16) Descriptor desc[count];
  struct { uint16_t flags, index, ring[count]; } avail;
  struct { uint16_t flags, index; Result ring[count]; } used;
  uint8_t request[Gpu_ipc::Command_bytes + 32], response[4096];
};

Transport::Transport(unsigned buffer_bytes)
{
  auto env = L4Re::Env::env();
  auto bus = L4Re::chkcap(env->get_cap<L4vbus::Vbus>("vbus"));
  auto root = bus->root();
  Pci pci;
  l4vbus_device_t info;
  unsigned id;
  do {
    chksys(root.next_device(&pci, L4VBUS_MAX_DEPTH, &info), "Find virtio-gpu");
  } while (pci.cfg_read(0, &id, 32) || id != 0x10501af4);

  auto &cfg = pci.initialize(info, 1);
  virgl = pci.low_features & 1;
  printf("GPU PCI 1af4:1050 features=0x%08x%08x virgl=%u\n",
         pci.high_features, pci.low_features, virgl);

  // キューと転送領域を連続確保し、後者だけをリソースの裏付けに使う。
  auto queue_bytes = l4_round_page(sizeof(Queue));
  dma = L4Re::chkcap(L4Re::Util::make_unique_cap<L4Re::Dma_space>());
  chksys(env->user_factory()->create(dma.get()), "Create DMA space");
  chksys(bus->assign_dma_domain(pci.domain, L4VBUS_DMAD_BIND | L4VBUS_DMAD_L4RE_DMA_SPACE,
                                dma.get()), "Assign DMA domain");
  memory = L4Re::chkcap(L4Re::Util::make_unique_cap<L4Re::Dataspace>());
  auto size = l4_round_page(buffer_bytes) + queue_bytes;
  chksys(env->mem_alloc()->alloc(size, memory.get(), L4Re::Mem_alloc::Continuous
                                  | L4Re::Mem_alloc::Pinned), "Allocate DMA buffer");
  l4_addr_t address = 0;
  auto ds = L4::Ipc::make_cap_rw(memory.get());
  chksys(env->rm()->attach(&address, size, L4Re::Rm::F::Search_addr | L4Re::Rm::F::RW,
                           ds), "Attach DMA buffer");
  base = map_dma(memory.get(), size);
  buffer_address = base + queue_bytes;
  buffer = reinterpret_cast<void *>(address + queue_bytes);
  queue = new (reinterpret_cast<void *>(address)) Queue{};
  cfg.select = 0;
  require(cfg.size >= Queue::count && !cfg.enable, "Invalid control queue");
  cfg.size = Queue::count;
  set_address(cfg.desc, base + offsetof(Queue, desc));
  set_address(cfg.driver, base + offsetof(Queue, avail));
  set_address(cfg.device, base + offsetof(Queue, used));
  notify = pci.notification(cfg.notify_offset);
  cfg.enable = 1;

  icu = get_icu(root);
  irq.bind(pci, icu.get(), Irq_label);
  cfg.status = Pci::Ack | Pci::Driver | Pci::Features_ok | Pci::Ready;
}

void Transport::acknowledge_irq()
{
  irq.acknowledge();
  irq.unmask();
}

uint64_t Transport::map_dma(L4::Cap<L4Re::Dataspace> ds, unsigned bytes)
{
  uint64_t address;
  require(try_map_dma(ds, bytes, address), "Map DMA buffer");
  return address;
}

bool Transport::try_map_dma(L4::Cap<L4Re::Dataspace> ds, unsigned bytes, uint64_t &address)
{
  l4_size_t mapped = bytes;
  L4Re::Dma_space::Dma_addr io;
  if (dma->map(L4::Ipc::make_cap_rw(ds), 0, &mapped, L4Re::Dma_space::Attributes::None,
               L4Re::Dma_space::Bidirectional, &io) < 0)
    return false;
  if (mapped != bytes) {
    unmap_dma(io, mapped);
    return false;
  }
  address = io;
  return true;
}

bool Transport::unmap_dma(uint64_t address, unsigned bytes)
{
  return dma->unmap(address, bytes) >= 0;
}

unsigned Transport::submit(void const *request, unsigned size, void *reply, unsigned capacity)
{
  auto &q = *queue;
  require(size <= sizeof q.request && capacity <= sizeof q.response, "Oversized command");
  memcpy(q.request, request, size);
  enum { Next = 1, Write = 2 };
  q.desc[0] = {base + offsetof(Queue, request), size, Next, 1};
  q.desc[1] = {base + offsetof(Queue, response), capacity, Write, 0};
  unsigned slot = index % Queue::count;
  q.avail.ring[slot] = 0;
  // DMA先から記述子、公開インデックス、通知の順で見えるようにする。
  __atomic_store_n(&q.avail.index, ++index, __ATOMIC_SEQ_CST);
  *notify = 0;
  // 遅延した割り込みでも起きるため、完了は常に used.index で判定する。
  // 処理中のクライアント以外の要求を受け取らないよう、GPU IRQ だけを待つ。
  auto deadline = l4_kip_clock(l4re_kip()) + 2000000;
  while (__atomic_load_n(&q.used.index, __ATOMIC_ACQUIRE) != index) {
    auto now = l4_kip_clock(l4re_kip());
    if (now >= deadline) {
      require(__atomic_load_n(&q.used.index, __ATOMIC_ACQUIRE) == index, "Control queue timeout");
      break;
    }
    auto timeout = l4_timeout(L4_IPC_TIMEOUT_NEVER, l4_timeout_from_us(deadline - now));
    auto tag = l4_ipc_receive(irq.cap(), l4_utcb(), timeout);
    auto error = l4_ipc_error(tag, l4_utcb());
    if (error == L4_IPC_RETIMEOUT)
      continue;
    require(!error, "Receive GPU IRQ");
    acknowledge_irq();
  }
  auto result = q.used.ring[slot];
  require(!result.id && result.size <= capacity, "Invalid control response");
  memcpy(reply, q.response, result.size);
  return result.size;
}
