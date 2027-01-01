// Integration fixture for QEMU's isolated user network. All addresses, ports
// and traffic below belong to this test, never to the Android startup path.
use crate::interface::{Ethernet, Route4};
use netstack3::host::{HostTcpBuffers, sockets::SocketQueue};
use netstack3::ip::{Metric, RoutePreference};
use netstack3::net_types::{
    SpecifiedAddr, ZonedAddr,
    ip::{AddrSubnet, Ipv4, Ipv4Addr, Subnet},
};
use netstack3::{RawMetric, packet::Buf};
use std::{
    ffi::c_void,
    num::NonZeroU16,
    time::{Duration, Instant},
};

unsafe extern "C" {
    fn exchange(nic: *mut c_void, port: *mut c_void, timeout_us: u64);
}

fn echo(port: &mut Ethernet, nic: *mut c_void, service: NonZeroU16) {
    let remote = SpecifiedAddr::new(Ipv4Addr::new([10, 0, 2, 2])).unwrap();
    let inbox = SocketQueue::default();
    let udp = port
        .stack
        .api()
        .udp::<Ipv4>()
        .create_with(inbox.clone(), Default::default());
    let packet: Vec<_> = (0..1400).map(|n| (n % 251) as u8).collect();
    port.stack
        .api()
        .udp::<Ipv4>()
        .send_to(
            &udp,
            Some(ZonedAddr::Unzoned(remote)),
            service.into(),
            Buf::new(packet.clone(), ..),
        )
        .unwrap();
    let tx = HostTcpBuffers::default();
    let tcp = port.stack.api().tcp::<Ipv4>().create(tx.clone());
    port.stack
        .api()
        .tcp::<Ipv4>()
        .connect(&tcp, Some(ZonedAddr::Unzoned(remote)), service)
        .unwrap();
    let end = Instant::now() + Duration::from_secs(8);
    let mut datagram = false;
    let mut connected = None;
    let payload: Vec<_> = (0..524288).map(|n| (n % 241) as u8).collect();
    let mut reply = vec![0; payload.len()];
    let mut read = 0;
    loop {
        let timeout = port
            .poll()
            .unwrap_or(Duration::MAX)
            .min(end.saturating_duration_since(Instant::now()));
        assert!(
            Instant::now() < end,
            "external echo timed out, UDP={datagram}, TCP={read}"
        );
        unsafe {
            exchange(
                nic,
                std::ptr::from_mut(port).cast(),
                timeout.as_micros() as u64,
            )
        };
        if let Some(received) = inbox.pop() {
            assert_eq!(packet, received.body);
            println!("virtio-net: UDP {} bytes echoed", packet.len());
            datagram = true;
        }
        if let Some(pair) = tx.take_buffers() {
            pair.send.write(&payload);
            connected = Some(pair);
        }
        if let Some(pair) = &connected {
            let mut api = port.stack.api().tcp::<Ipv4>();
            api.do_send(&tcp);
            let n = pair.receive.read(&mut reply[read..]);
            if n != 0 {
                read += n;
                api.on_receive_buffer_read(&tcp);
            }
        }
        if datagram && read == payload.len() {
            assert!(reply == payload);
            println!("virtio-net: TCP {} bytes echoed", read);
            break;
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn external_check(
    nic: *mut c_void,
    mac: *const [u8; 6],
    mtu: u32,
    service: u16,
) {
    let mut port = Ethernet::new(unsafe { *mac }, mtu).unwrap();
    port.set_ipv4(true).unwrap();
    port.add_v4_address(AddrSubnet::new(Ipv4Addr::new([10, 0, 2, 15]), 24).unwrap())
        .unwrap();
    let route = |addr, prefix, gateway| Route4 {
        subnet: Subnet::new(Ipv4Addr::new(addr), prefix).unwrap(),
        device: port.id(),
        gateway,
        metric: Metric::ExplicitMetric(RawMetric(100)),
        route_preference: RoutePreference::Medium,
    };
    port.replace_v4_routes(vec![
        route([10, 0, 2, 0], 24, None),
        route([0; 4], 0, SpecifiedAddr::new(Ipv4Addr::new([10, 0, 2, 2]))),
    ]);
    echo(&mut port, nic, NonZeroU16::new(service).unwrap());
}
