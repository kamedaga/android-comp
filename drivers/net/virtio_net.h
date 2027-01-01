#pragma once

#include "../split_ring.h"
#include <vector>
#include <l4/l4virtio/virtio_net.h>
#include <cstddef>

// The driver owns the DMA storage. Buffers are loaned only until the callback
// returns. A full transmit queue leaves the next frame with its producer.
class Virtio_net final
{
public:
    using Receive = void (*)(void *, uint8_t const *, size_t);
    using Transmit = size_t (*)(void *, uint8_t *, size_t);

    explicit Virtio_net(L4::Registry_iface *registry = nullptr, L4::Epiface *handler = nullptr);
    Virtio_net(Virtio_net const &) = delete;
    ~Virtio_net();
    uint8_t const *mac() const { return address; }
    unsigned mtu() const { return link_mtu; }
    bool linked() const;
    void receive(void *ctx, Receive consume);
    void transmit(void *ctx, Transmit produce);
    void wait(uint64_t usec);
    void acknowledge();

private:
    l4_size_t dma_bytes;
    struct Queue : Virtio::Split_ring {
        size_t offset, stride;
        uint8_t *buffers;
        uint8_t *buffer(unsigned id) { return buffers + id * stride; }
        volatile uint16_t *notify = nullptr;
        std::vector<uint8_t> pending;
        uint16_t seen = 0, sent = 0;
        unsigned count = 0;
        void publish(unsigned id, unsigned size);
        bool take(unsigned &id, unsigned &size);
    };
    L4Re::Util::Unique_cap<L4Re::Dma_space> dma;
    L4Re::Util::Unique_cap<L4Re::Dataspace> memory;
    L4Re::Util::Unique_cap<L4::Icu> icu;
    Virtio::Pci_irq irq;
    L4::Registry_iface *registry;
    L4::Epiface *handler;
    volatile Virtio::Common *cfg;
    volatile l4virtio_net_config_t const *config;
    uint8_t address[6];
    unsigned link_mtu = 1500;
    bool status_feature;
    Queue rx, tx;
    std::vector<uint16_t> available;
    unsigned free_count = 0;
    l4_addr_t mapping = 0;
    L4Re::Dma_space::Dma_addr base;
};
