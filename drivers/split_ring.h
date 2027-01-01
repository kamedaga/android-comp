#pragma once
#include "virtio_pci.h"
#include <cstring>

namespace Virtio {
// Only the split ring and payload live in DMA memory. Keep pointers and
// geometry private to the driver. Reserve both event-index words.
struct Split_ring {
    struct Descriptor {
        uint64_t address;
        uint32_t length;
        uint16_t flags, next;
    };
    struct Completion { uint32_t id, length; };
    struct Header { uint16_t flags, index; };

    unsigned depth = 0;
    size_t driver, device, payload;
    Descriptor *desc;
    Header *avail, *used;
    uint16_t *ids;
    Completion *entries;

    void layout(unsigned n)
    {
        require(n && n <= 32768 && !(n & (n - 1)), "invalid split queue size");
        depth = n;
        driver = n * sizeof(Descriptor);
        device = (driver + sizeof(Header) + (n + 1) * sizeof(uint16_t) + 3) & ~size_t(3);
        payload = (device + sizeof(Header) + n * sizeof(Completion) + 2 + 63) & ~size_t(63);
    }

    void bind(volatile Common &cfg, l4_addr_t address, uint64_t dma)
    {
        std::memset(reinterpret_cast<void *>(address), 0, payload);
        desc = reinterpret_cast<Descriptor *>(address);
        avail = reinterpret_cast<Header *>(address + driver);
        ids = reinterpret_cast<uint16_t *>(avail + 1);
        used = reinterpret_cast<Header *>(address + device);
        entries = reinterpret_cast<Completion *>(used + 1);
        cfg.size = depth;
        set_address(cfg.desc, dma);
        set_address(cfg.driver, dma + driver);
        set_address(cfg.device, dma + device);
    }
};
}
