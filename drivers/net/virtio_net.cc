#include "virtio_net.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>

using namespace Virtio;

void require(bool ok, char const *message)
{
    if (!ok) {
        std::fprintf(stderr, "virtio-net: %s\n", message);
        std::abort();
    }
}

namespace {
constexpr unsigned mac_bit = 1u << L4VIRTIO_NET_F_MAC;
constexpr unsigned status_bit = 1u << L4VIRTIO_NET_F_STATUS;
constexpr unsigned mtu_bit = 1u << L4VIRTIO_NET_F_MTU;
constexpr unsigned header = sizeof(l4virtio_net_header_t);
static_assert(header == 12);
}

struct Virtio_net::Ring {
    struct Descriptor {
        uint64_t address;
        uint32_t length;
        uint16_t flags, next;
    };
    struct Completion { uint32_t id, length; };
    alignas(16) Descriptor desc[depth];
    struct {
        uint16_t flags, index, ids[depth], used_event;
    } avail;
    struct {
        uint16_t flags, index;
        Completion entries[depth];
        uint16_t avail_event;
    } used;
    alignas(64) uint8_t buffers[depth][2048];
};

void Virtio_net::Queue::publish(unsigned id, unsigned size)
{
    require(!pending[id] && count < depth, "descriptor reused while owned by device");
    pending[id] = true;
    ++count;
    ring->desc[id].length = size;
    ring->avail.ids[sent % depth] = id;
    __atomic_store_n(&ring->avail.index, ++sent, __ATOMIC_RELEASE);
}

bool Virtio_net::Queue::take(unsigned &id, unsigned &size)
{
    auto used = __atomic_load_n(&ring->used.index, __ATOMIC_ACQUIRE);
    if (seen == used)
        return false;
    require(uint16_t(used - seen) <= count, "invalid used index");
    auto completion = ring->used.entries[seen++ % depth];
    id = completion.id;
    size = completion.length;
    require(id < depth && pending[id], "unexpected completion");
    require(size <= ring->desc[id].length, "invalid completion length");
    pending[id] = false;
    --count;
    return true;
}

Virtio_net::Virtio_net(L4::Registry_iface *registry, L4::Epiface *handler)
: registry(registry), handler(handler)
{
    auto env = L4Re::Env::env();
    auto bus = L4Re::chkcap(env->get_cap<L4vbus::Vbus>("vbus"));
    auto root = bus->root();
    Pci pci;
    l4vbus_device_t info;
    unsigned id;
    do {
        require(root.next_device(&pci, L4VBUS_MAX_DEPTH, &info) >= 0, "missing modern NIC");
    } while (pci.cfg_read(0, &id, 32) || id != 0x10411af4);

    cfg = &pci.initialize(info, mac_bit | status_bit | mtu_bit);
    require(pci.low_features & mac_bit, "missing MAC");
    status_feature = pci.low_features & status_bit;
    unsigned bytes = (pci.low_features & mtu_bit) ? 12 : status_feature ? 8 : 6;
    config = reinterpret_cast<volatile l4virtio_net_config_t *>(pci.map(pci.device, bytes));
    uint8_t generation;
    do {
        generation = cfg->generation;
        for (unsigned i = 0; i < 6; ++i)
            address[i] = config->mac[i];
        if (pci.low_features & mtu_bit)
            link_mtu = config->mtu;
    } while (generation != cfg->generation);
    require(link_mtu >= 68 && link_mtu + 18 + header <= sizeof(Ring::buffers[0]), "unsupported MTU");

    dma = L4Re::chkcap(L4Re::Util::make_unique_cap<L4Re::Dma_space>());
    chksys(env->user_factory()->create(dma.get()), "create DMA space");
    chksys(bus->assign_dma_domain(pci.domain, L4VBUS_DMAD_BIND | L4VBUS_DMAD_L4RE_DMA_SPACE,
                                  dma.get()), "assign NIC DMA domain");
    memory = L4Re::chkcap(L4Re::Util::make_unique_cap<L4Re::Dataspace>());
    l4_size_t size = l4_round_page(2 * sizeof(Ring));
    chksys(env->mem_alloc()->alloc(size, memory.get(),
           L4Re::Mem_alloc::Continuous | L4Re::Mem_alloc::Pinned), "allocate NIC rings");
    auto ds = L4::Ipc::make_cap_rw(memory.get());
    chksys(env->rm()->attach(&mapping, size, L4Re::Rm::F::Search_addr | L4Re::Rm::F::RW, ds),
           "map NIC rings");
    chksys(dma->map(ds, 0, &size, L4Re::Dma_space::Attributes::None,
                   L4Re::Dma_space::Bidirectional, &base), "map NIC DMA");
    require(size == l4_round_page(2 * sizeof(Ring)), "short DMA map");

    for (unsigned index = 0; index < 2; ++index) {
        auto &q = index ? tx : rx;
        q.ring = ::new (reinterpret_cast<void *>(mapping + index * sizeof(Ring))) Ring{};
        auto addr = base + index * sizeof(Ring);
        cfg->select = index;
        require(cfg->size >= depth && !cfg->enable, "queue unavailable");
        cfg->size = depth;
        set_address(cfg->desc, addr + offsetof(Ring, desc));
        set_address(cfg->driver, addr + offsetof(Ring, avail));
        set_address(cfg->device, addr + offsetof(Ring, used));
        q.notify = pci.notification(cfg->notify_offset);
        for (unsigned i = 0; i < depth; ++i) {
            auto &d = q.ring->desc[i];
            d.address = addr + offsetof(Ring, buffers) + i * sizeof(Ring::buffers[0]);
            if (index)
                available[free_count++] = i;
            else {
                d.flags = 2; // VIRTQ_DESC_F_WRITE
                q.publish(i, sizeof(Ring::buffers[0]));
            }
        }
        cfg->enable = 1;
    }
    icu = get_icu(root);
    auto line = irq.bind(pci, icu.get(), 0x80000000UL, registry, handler);
    cfg->status = Pci::Ack | Pci::Driver | Pci::Features_ok | Pci::Ready;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *rx.notify = 0;
    printf("virtio-net: MTU %u IRQ %u link %s\n", link_mtu, line, linked() ? "up" : "down");
}

Virtio_net::~Virtio_net()
{
    cfg->status = 0;
    while (cfg->status)
        l4_sleep(1);
    if (registry) registry->unregister_obj(handler, false);
    dma->unmap(base, l4_round_page(2 * sizeof(Ring)), L4Re::Dma_space::Attributes::None,
               L4Re::Dma_space::Bidirectional);
    L4Re::Env::env()->rm()->detach(mapping, nullptr, L4Re::Env::env()->task());
}

bool Virtio_net::linked() const
{
    return !status_feature || (config->status & 1);
}

void Virtio_net::receive(void *ctx, Receive consume)
{
    unsigned id, length;
    auto before = rx.sent;
    for (unsigned n = 0; n < depth && rx.take(id, length); ++n) {
        auto &buf = rx.ring->buffers[id];
        if (length >= header + 14 && length <= header + link_mtu + 18)
            consume(ctx, buf + header, length - header);
        rx.publish(id, sizeof(buf));
    }
    if (before != rx.sent) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        *rx.notify = 0;
    }
}

void Virtio_net::transmit(void *ctx, Transmit produce)
{
    unsigned id, length;
    while (tx.take(id, length))
        available[free_count++] = id;
    auto before = tx.sent;
    while (free_count) {
        id = available[free_count - 1];
        auto &buf = tx.ring->buffers[id];
        size_t len = produce(ctx, buf + header, sizeof(buf) - header);
        if (!len)
            break;
        require(len <= sizeof(buf) - header, "oversize frame");
        --free_count;
        std::memset(buf, 0, header);
        tx.publish(id, header + len);
    }
    if (before != tx.sent) {
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        *tx.notify = 1;
    }
}

void Virtio_net::acknowledge()
{
    irq.acknowledge();
    irq.unmask();
}

void Virtio_net::wait(uint64_t usec)
{
    auto timeout = l4_timeout(L4_IPC_TIMEOUT_0, l4_timeout_from_us(usec));
    auto tag = l4_ipc_receive(irq.cap(), l4_utcb(), timeout);
    unsigned error = l4_ipc_error(tag, l4_utcb());
    if (error == L4_IPC_RETIMEOUT)
        return;
    require(!error, "IRQ receive failed");
    acknowledge();
}
