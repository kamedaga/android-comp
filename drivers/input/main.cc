#include <input_protocol.h>
#include "../virtio_pci.h"
#include <l4/re/util/unique_cap>
#include <l4/sys/irq>
#include <cstdio>
#include <ctime>
#include <new>

using namespace Virtio;
using namespace Input;
using L4Re::chkcap;
using L4Re::chksys;

void require(bool ok, char const *reason)
{
    if (!ok) {
        printf("Input failed: %s\n", reason);
        l4_sleep_forever();
    }
}

namespace {
template<typename T> auto allocate()
{
    return chkcap(L4Re::Util::make_unique_cap<T>());
}

void *attach(L4::Cap<L4Re::Dataspace> ds, unsigned size)
{
    l4_addr_t address = 0;
    using F = L4Re::Rm::F;
    chksys(L4Re::Env::env()->rm()->attach(&address, size, F::Search_addr | F::RW,
                                         L4::Ipc::make_cap_rw(ds)), "Map input buffer");
    return reinterpret_cast<void *>(address);
}

struct Queue {
    static constexpr unsigned Count = 64;
    struct Descriptor { uint64_t address; uint32_t size; uint16_t flags, next; };
    struct Result { uint32_t id, size; };
    alignas(16) Descriptor desc[Count];
    struct { uint16_t flags, index, ring[Count]; } avail;
    struct { uint16_t flags, index; Result ring[Count]; } used;
    Event events[Count];

    void setup(volatile Common &cfg, unsigned index, uint64_t base)
    {
        cfg.select = index;
        require(!cfg.enable && cfg.size >= Count, "Invalid input queue");
        cfg.size = Count;
        set_address(cfg.desc, base + offsetof(Queue, desc));
        set_address(cfg.driver, base + offsetof(Queue, avail));
        set_address(cfg.device, base + offsetof(Queue, used));
        // statusqはLED等の出力専用なので、受信用バッファを積まない。
        if (!index) {
            for (unsigned i = 0; i < Count; ++i) {
                desc[i] = {base + offsetof(Queue, events) + i * sizeof(Event), sizeof(Event), 2, 0};
                avail.ring[i] = i;
            }
            __atomic_store_n(&avail.index, Count, __ATOMIC_RELEASE);
        }
        cfg.enable = 1;
    }
};

struct Device {
    L4Re::Util::Unique_cap<L4Re::Dataspace> memory = allocate<L4Re::Dataspace>();
    L4Re::Util::Unique_cap<L4::Irq> irq = allocate<L4::Irq>();
    L4::Cap<L4::Irq> wake;
    volatile uint8_t *isr;
    volatile uint16_t *notify;
    Queue *queue;
    Ring *ring;
    uint16_t consumed = 0;
    unsigned line, kind;
    bool via_icu;
    L4::Cap<L4::Icu> icu;

    void unmask()
    {
        auto tag = via_icu ? icu->unmask(line) : irq->unmask();
        chksys(l4_ipc_error(tag, l4_utcb()), "Unmask input IRQ");
    }

    void start(Pci const &pci, volatile Common &cfg, L4::Cap<L4Re::Dma_space> dma,
               L4::Cap<L4::Icu> controller, Ring *rings, unsigned label)
    {
        auto env = L4Re::Env::env();
        auto config = reinterpret_cast<volatile uint8_t *>(pci.map(pci.device, 136));
        auto select = reinterpret_cast<volatile uint16_t *>(config);
        // PCIの列挙順に依存せずEV_ABSの有無でタブレットを識別する。
        *select = 0x11 | (Abs << 8);
        kind = config[2] ? Touch : Keyboard;
        ring = &rings[kind];
        wake = chkcap(env->get_cap<L4::Irq>(kind == Touch ? "touch_irq" : "key_irq"));
        if (kind == Touch)
            ring->keys[Btn_touch / 8] = 1 << (Btn_touch % 8);
        else {
            *select = 0x11 | (Key << 8);
            unsigned size = config[2];
            require(size && size <= sizeof(ring->keys), "Invalid keyboard bitmap");
            for (unsigned i = 0; i < size; ++i)
                ring->keys[i] = config[8 + i];
        }
        isr = reinterpret_cast<volatile uint8_t *>(pci.map(pci.isr, 1));
        auto bytes = l4_round_page(2 * sizeof(Queue));
        chksys(env->mem_alloc()->alloc(bytes, memory.get(), L4Re::Mem_alloc::Continuous
                                      | L4Re::Mem_alloc::Pinned), "Allocate input queues");
        queue = new (attach(memory.get(), bytes)) Queue[2]{};
        L4Re::Dma_space::Dma_addr base;
        l4_size_t mapped = bytes;
        chksys(dma->map(L4::Ipc::make_cap_rw(memory.get()), 0, &mapped,
                        L4Re::Dma_space::Attributes::None, L4Re::Dma_space::Bidirectional, &base),
               "Map input DMA");
        require(mapped == bytes, "Short DMA mapping");
        queue[0].setup(cfg, 0, base);
        notify = pci.notification(cfg.notify_offset);
        queue[1].setup(cfg, 1, base + sizeof(Queue));

        unsigned char trigger, polarity;
        icu = controller;
        line = chksys(pci.irq_enable(&trigger, &polarity), "Route input IRQ");
        chksys(l4_error(env->factory()->create(irq.get())), "Create input IRQ");
        via_icu = chksys(l4_error(icu->bind(line, irq.get())), "Bind input IRQ");
        chksys(l4_error(irq->bind_thread(L4::Ipc::make_cap(env->main_thread(), L4_CAP_FPAGE_RWS),
                                         label)), "Attach input IRQ");
        unmask();
        cfg.status = Pci::Ack | Pci::Driver | Pci::Features_ok | Pci::Ready;
        *notify = 0;
        printf("Virtio input: %s IRQ %u\n", kind == Touch ? "tablet" : "keyboard", line);
    }

    void publish(Event event)
    {
        if (kind == Touch && event.type == Key && event.code == Btn_left)
            event.code = Btn_touch;
        if (event.type == Key && event.code < sizeof(ring->keys) * 8) {
            auto mask = 1u << (event.code % 8);
            if (!(ring->keys[event.code / 8] & mask)) return;
            auto &state = ring->pressed[event.code / 8];
            state = event.value ? state | mask : state & ~mask;
        } else if (kind == Touch && event.type == Abs && event.code < 2)
            ring->position[event.code] = event.value;
        else if (event.type != Syn || event.code != 0)
            return;

        timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        auto index = ring->written;
        __atomic_store_n(&ring->written, index + 1, __ATOMIC_SEQ_CST);
        ring->records[index % Ring::Count] = {now.tv_sec, now.tv_nsec / 1000, event};
        // 座標と接触状態を一つのフレームとしてEventHubへ届ける。
        if (event.type == Syn) {
            __atomic_store_n(&ring->committed, index + 1, __ATOMIC_RELEASE);
            wake->trigger();
        }
    }

    void handle()
    {
        (void)*isr;
        auto &q = *queue;
        uint16_t next = q.avail.index;
        while (consumed != __atomic_load_n(&q.used.index, __ATOMIC_ACQUIRE)) {
            auto result = q.used.ring[consumed++ % Queue::Count];
            require(result.id < Queue::Count && result.size == sizeof(Event), "Invalid input event");
            publish(q.events[result.id]);
            q.avail.ring[next++ % Queue::Count] = result.id;
        }
        __atomic_store_n(&q.avail.index, next, __ATOMIC_SEQ_CST);
        *notify = 0;
        unmask();
    }
};
}

int main()
{
    auto env = L4Re::Env::env();
    auto bus = chkcap(env->get_cap<L4vbus::Vbus>("vbus"));
    auto root = bus->root();
    L4vbus::Icu controller;
    auto icu = allocate<L4::Icu>();
    chksys(root.device_by_hid(&controller, "L40009"), "Find input ICU");
    chksys(controller.vicu(icu.get()), "Get input ICU");
    auto ds = chkcap(env->get_cap<L4Re::Dataspace>("input_events"));
    auto rings = new (attach(ds, Devices * 8192)) Ring[Devices]{};
    auto dma = allocate<L4Re::Dma_space>();
    chksys(env->user_factory()->create(dma.get()), "Create input DMA space");
    Device devices[Devices];
    Pci pci;
    l4vbus_device_t info;
    unsigned long domain = 0;
    unsigned count = 0;
    while (count < Devices && root.next_device(&pci, L4VBUS_MAX_DEPTH, &info) >= 0) {
        unsigned id;
        if (pci.cfg_read(0, &id, 32) || id != 0x10521af4) continue;
        auto &cfg = pci.initialize(info, 0);
        if (!count || pci.domain != domain) {
            domain = pci.domain;
            chksys(bus->assign_dma_domain(domain, L4VBUS_DMAD_BIND | L4VBUS_DMAD_L4RE_DMA_SPACE,
                                          dma.get()), "Assign input DMA domain");
        }
        devices[count].start(pci, cfg, dma.get(), icu.get(), rings, (count + 1) << 2);
        ++count;
    }
    require(count == Devices && devices[0].kind != devices[1].kind, "Expected tablet and keyboard");
    for (;;) {
        l4_umword_t label;
        auto tag = l4_ipc_wait(l4_utcb(), &label, L4_IPC_NEVER);
        if (!l4_msgtag_has_error(tag) && label >= 4 && label <= Devices * 4)
            devices[(label >> 2) - 1].handle();
    }
}
