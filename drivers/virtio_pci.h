#pragma once

#include <l4/re/env>
#include <l4/re/error_helper>
#include <l4/util/util.h>
#include <l4/vbus/vbus>
#include <l4/vbus/vbus_pci>
#include <cstdint>

void require(bool ok, char const *reason);

namespace Virtio {
using L4Re::chksys;
struct Common
{
  uint32_t device_select, device_features, driver_select, driver_features;
  uint16_t msix, queues;
  uint8_t status, generation;
  uint16_t select, size, vector, enable, notify_offset;
  uint32_t desc[2], driver[2], device[2];
};

struct Region
{
  unsigned bar, offset, length;
};

struct Pci : L4vbus::Pci_dev
{
  Region common{}, doorbell{}, isr{}, device{};
  unsigned multiplier = 0;
  unsigned long domain = ~0UL;
  unsigned low_features = 0, high_features = 0;
  enum { Ack = 1, Driver = 2, Ready = 4, Features_ok = 8 };

  unsigned read(unsigned reg, unsigned bits = 32) const
  {
    unsigned value = 0;
    chksys(cfg_read(reg, &value, bits), "Read PCI config");
    return value;
  }

  l4_addr_t map(Region r, unsigned bytes) const
  {
    require(r.bar < 6 && r.length >= bytes, "Invalid PCI region");
    unsigned reg = 0x10 + 4 * r.bar;
    unsigned low = read(reg);
    require(!(low & 1), "Expected memory BAR");
    uint64_t addr = low & ~15u;
    if ((low & 6) == 4)
      addr |= uint64_t(read(reg + 4)) << 32;
    addr += r.offset;
    l4_addr_t virt = 0;
    using F = L4Re::Rm::F;
    auto bus = L4::cap_reinterpret_cast<L4Re::Dataspace>(bus_cap());
    chksys(L4Re::Env::env()->rm()->attach(&virt, l4_round_page(bytes + (addr % L4_PAGESIZE)),
           F::Search_addr | F::RW | F::Cache_uncached, L4::Ipc::make_cap_rw(bus),
           l4_trunc_page(addr)), "Map PCI BAR");
    return virt + addr % L4_PAGESIZE;
  }

  volatile Common &initialize(l4vbus_device_t const &info, unsigned supported)
  {
    for (unsigned i = 0; i < info.num_resources; ++i) {
      l4vbus_resource_t res;
      chksys(get_resource(i, &res), "Read PCI resource");
      if (res.type == L4VBUS_RESOURCE_DMA_DOMAIN)
        domain = res.start;
    }

    // BAR番号と通知間隔はデバイスごとにPCI capabilityから求める。
    unsigned cap = read(0x34, 8);
    for (unsigned i = 0; cap && i < 48; ++i, cap = read(cap + 1, 8)) {
      if (read(cap, 8) != 9 || read(cap + 2, 8) < 16)
        continue;
      Region region{read(cap + 4, 8), read(cap + 8), read(cap + 12)};
      switch (read(cap + 3, 8)) {
      case 1: common = region; break;
      case 3: isr = region; break;
      case 4: device = region; break;
      case 2:
        require(read(cap + 2, 8) >= 20, "Short notify capability");
        doorbell = region;
        multiplier = read(cap + 16);
        break;
      }
    }
    chksys(cfg_write(4, read(4, 16) | 6, 16), "Enable PCI memory and DMA");
    auto &cfg = *reinterpret_cast<volatile Common *>(map(common, sizeof(Common)));
    cfg.status = 0;
    for (int i = 0; cfg.status; ++i) {
      require(i < 1000, "Device reset timeout");
      l4_sleep(1);
    }
    cfg.status = Ack;
    cfg.status = Ack | Driver;
    cfg.device_select = 0;
    low_features = cfg.device_features;
    cfg.device_select = 1;
    high_features = cfg.device_features;
    require(high_features & 1, "VIRTIO_F_VERSION_1 missing");
    cfg.driver_select = 0;
    cfg.driver_features = low_features & supported;
    cfg.driver_select = 1;
    cfg.driver_features = 1;
    cfg.status = Ack | Driver | Features_ok;
    require(cfg.status & Features_ok, "Feature negotiation failed");

    return cfg;
  }

  volatile uint16_t *notification(unsigned index) const
  {
    uint64_t offset = uint64_t(index) * multiplier;
    require(offset + 2 <= doorbell.length, "Notify offset outside BAR");
    return reinterpret_cast<volatile uint16_t *>(map(doorbell, offset + 2) + offset);
  }
};

inline void set_address(volatile uint32_t *reg, uint64_t address)
{
  reg[0] = address;
  reg[1] = address >> 32;
}
}
