#include "virtio_net.h"
#include <cstdio>
#include <cstdlib>

extern "C" void check_routes();
extern "C" void external_check(void *, uint8_t const *, unsigned, uint16_t);
extern "C" void netstack_receive(void *, uint8_t const *, size_t);
extern "C" size_t netstack_transmit(void *, uint8_t *, size_t);

extern "C" void exchange(void *driver, void *port, uint64_t usec)
{
    auto &device = *static_cast<Virtio_net *>(driver);
    device.transmit(port, netstack_transmit);
    device.wait(usec);
    device.receive(port, netstack_receive);
}

int main(int argc, char **argv)
{
    require(argc == 2, "echo port missing");
    check_routes();
    {
        Virtio_net device;
        require(device.linked(), "link down");
        external_check(&device, device.mac(), device.mtu(), std::strtoul(argv[1], nullptr, 10));
    }
    puts("netstack3: passed");
}
