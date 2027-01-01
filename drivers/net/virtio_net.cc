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

void Virtio_net::Queue::publish(unsigned id, unsigned size)
{
    require(!pending[id] && count < depth, "descriptor reused while owned by device");
    pending[id] = true;
    ++count;
    desc[id].length = size;
    ids[sent % depth] = id;
    __atomic_store_n(&avail->index, ++sent, __ATOMIC_RELEASE);
}

bool Virtio_net::Queue::take(unsigned &id, unsigned &size)
{
    auto completed = __atomic_load_n(&used->index, __ATOMIC_ACQUIRE);
    if (seen == completed)
        return false;
    require(uint16_t(completed - seen) <= count, "invalid used index");
    auto completion = entries[seen++ % depth];
    id = completion.id;
    size = completion.length;
    require(id < depth && pending[id], "unexpected completion");
    require(size <= desc[id].length, "invalid completion length");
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
    require(link_mtu >= 68, "unsupported MTU");

    dma = L4Re::chkcap(L4Re::Util::make_unique_cap<L4Re::Dma_space>());
    chksys(env->user_factory()->create(dma.get()), "create DMA space");
    chksys(bus->assign_dma_domain(pci.domain, L4VBUS_DMAD_BIND | L4VBUS_DMAD_L4RE_DMA_SPACE,
                                  dma.get()), "assign NIC DMA domain");
    memory = L4Re::chkcap(L4Re::Util::make_unique_cap<L4Re::Dataspace>());
    for (unsigned i = 0; i < 2; ++i) {
        cfg->select = i;
        require(!cfg->enable, "queue already enabled");
        (i ? tx : rx).layout(cfg->size);
    }
    for (;;) {
        dma_bytes = 0;
        for (auto q : {&rx, &tx}) {
            q->offset = dma_bytes;
            q->stride = (header + link_mtu + 18 + 63) & ~63U;
            dma_bytes += l4_round_page(q->payload + q->depth * q->stride);
        }
        auto error = env->mem_alloc()->alloc(dma_bytes, memory.get(),
                     L4Re::Mem_alloc::Continuous | L4Re::Mem_alloc::Pinned);
        if (error >= 0) break;
        if (rx.depth == 1 && tx.depth == 1) chksys(error, "allocate NIC rings");
        for (auto q : {&rx, &tx})
            if (q->depth > 1) q->layout(q->depth / 2);
    }
    l4_size_t size = dma_bytes;
    auto ds = L4::Ipc::make_cap_rw(memory.get());
    chksys(env->rm()->attach(&mapping, size, L4Re::Rm::F::Search_addr | L4Re::Rm::F::RW, ds),
           "map NIC rings");
    chksys(dma->map(ds, 0, &size, L4Re::Dma_space::Attributes::None,
                   L4Re::Dma_space::Bidirectional, &base), "map NIC DMA");
    require(size == dma_bytes, "short DMA map");

    for (unsigned index = 0; index < 2; ++index) {
        auto &q = index ? tx : rx;
        auto addr = base + q.offset;
        cfg->select = index;
        q.bind(*cfg, mapping + q.offset, addr);
        q.buffers = reinterpret_cast<uint8_t *>(mapping + q.offset + q.payload);
        q.pending.resize(q.depth);
        if (index) available.resize(q.depth);
        q.notify = pci.notification(cfg->notify_offset);
        for (unsigned i = 0; i < q.depth; ++i) {
            auto &d = q.desc[i];
            d.address = addr + q.payload + i * q.stride;
            if (index)
                available[free_count++] = i;
            else {
                d.flags = 2; // VIRTQ_DESC_F_WRITE
                q.publish(i, q.stride);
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
    dma->unmap(base, dma_bytes, L4Re::Dma_space::Attributes::None,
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
    for (unsigned n = 0; n < rx.depth && rx.take(id, length); ++n) {
        auto buf = rx.buffer(id);
        if (length >= header + 14 && length <= header + link_mtu + 18)
            consume(ctx, buf + header, length - header);
        rx.publish(id, rx.stride);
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
        auto buf = tx.buffer(id);
        size_t len = produce(ctx, buf + header, link_mtu + 18);
        if (!len)
            break;
        require(len <= link_mtu + 18, "oversize frame");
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
