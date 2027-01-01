use netstack3::base::{Mark, MarkDomain};
use netstack3::core_stack::device::{
    DeviceId, EthernetCreationProperties, EthernetLinkDevice, MaxEthernetFrameSize,
};
use netstack3::core_stack::device::{EthernetDeviceId, RecvEthernetFrameMeta};
use netstack3::ip::device::{IpDeviceConfigurationUpdate, Ipv4DeviceConfigurationUpdate};
use netstack3::ip::{Entry, Generation, Metric, RoutableIpAddr, RoutePreference};
use netstack3::net_types::{
    SpecifiedAddr, UnicastAddr,
    ethernet::Mac,
    ip::{AddrSubnet, Ipv4, Ipv4Addr, Mtu, Subnet},
};
use netstack3::{HostBindingsCtx, host::sockets::SocketQueue, net_types::ZonedAddr, packet::Buf};
use netstack3::{HostDeviceIdentifier, HostDeviceState, RawMetric, Stack};
type Eth = EthernetDeviceId<HostBindingsCtx>;
fn node(id: u8) -> (Stack, Eth) {
    let mut stack = Stack::new();
    let eth = stack.api().device::<EthernetLinkDevice>().add_device(
        HostDeviceIdentifier::new("eth0"),
        EthernetCreationProperties {
            mac: UnicastAddr::new(Mac::new([2, 0, 0, 0, 0, id])).unwrap(),
            max_frame_size: MaxEthernetFrameSize::from_mtu(Mtu::new(1500)).unwrap(),
            tx_offload_spec: Default::default(),
        },
        RawMetric(100),
        HostDeviceState,
        Default::default(),
    );
    let device: DeviceId<_> = eth.clone().into();
    stack
        .api()
        .device_ip::<Ipv4>()
        .update_configuration(
            &device,
            Ipv4DeviceConfigurationUpdate {
                ip_config: IpDeviceConfigurationUpdate {
                    ip_enabled: Some(true),
                    ..Default::default()
                },
                ..Default::default()
            },
        )
        .unwrap();
    let source = Ipv4Addr::new([192, 0, 2, id]);
    stack
        .api()
        .device_ip::<Ipv4>()
        .add_ip_addr_subnet(&device, AddrSubnet::new(source, 24).unwrap())
        .unwrap();
    let mut routes = stack.api().routes::<Ipv4>();
    let table = routes.main_table_id();
    let remote = RoutableIpAddr::new(Ipv4Addr::new([198, 51, 100, 23])).unwrap();
    assert!(
        routes
            .resolve_route(Some(remote), &Default::default())
            .is_err()
    );
    let mk = |ip, n, gateway| Entry {
        device: device.clone(),
        subnet: Subnet::new(Ipv4Addr::new(ip), n).unwrap(),
        gateway,
        metric: Metric::ExplicitMetric(RawMetric(100)),
        route_preference: RoutePreference::Medium,
    };
    let local = mk([192, 0, 2, 0], 24, None);
    let default = mk([0; 4], 0, SpecifiedAddr::new(Ipv4Addr::new([192, 0, 2, 1])));
    routes.set_routes(
        &table,
        vec![
            local.with_generation(Generation::initial()),
            default.with_generation(Generation::initial().next()),
        ],
    );
    let mut entries: Vec<Entry<Ipv4Addr, DeviceId<netstack3::HostBindingsCtx>>> = vec![];
    routes.collect_routes_into::<Entry<Ipv4Addr, DeviceId<netstack3::HostBindingsCtx>>, _>(
        &table,
        &mut entries,
    );
    assert_eq!(entries.len(), 2);
    println!("installed {} routes", entries.len());
    let chosen = routes
        .resolve_route(Some(remote), &Default::default())
        .unwrap();
    println!("resolved {:?}", chosen);
    use netstack3::base::{MarkMatcher, MarkMatchers};
    use netstack3::ip::{RouteResolveOptions, Rule, RuleAction, RuleMatcher};
    let mut deny = RuleMatcher::match_all_packets();
    deny.mark_matchers = MarkMatchers::new([
        (
            MarkDomain::Mark1,
            MarkMatcher::Marked {
                mask: 0xffff,
                start: 42,
                end: 42,
                invert: false,
            },
        ),
        (
            MarkDomain::Mark2,
            MarkMatcher::Marked {
                mask: u32::MAX,
                start: 10000,
                end: 10999,
                invert: false,
            },
        ),
    ]);
    routes.set_rules(vec![
        Rule {
            matcher: deny,
            action: RuleAction::Unreachable,
        },
        Rule {
            matcher: RuleMatcher::match_all_packets(),
            action: RuleAction::Lookup(table),
        },
    ]);
    for (mark, uid, allowed) in [
        (0x1002a, 10123, false),
        (42, 11000, true),
        (43, 10123, true),
    ] {
        let mut opts = RouteResolveOptions::default();
        *opts.marks.get_mut(MarkDomain::Mark1) = Mark(Some(mark));
        *opts.marks.get_mut(MarkDomain::Mark2) = Mark(Some(uid));
        assert_eq!(routes.resolve_route(Some(remote), &opts).is_ok(), allowed);
    }
    println!("mark mask and synthetic UID range routing OK");
    (stack, eth)
}
fn forward(from: &mut Stack, to: &mut Stack, dev: &Eth) {
    let _ = from.poll();
    for frame in from.take_sent_frames() {
        to.api().device::<EthernetLinkDevice>().receive_frame(
            RecvEthernetFrameMeta {
                device_id: dev.clone(),
                parsing_context: Default::default(),
            },
            Buf::new(frame.data, ..),
        );
    }
}
pub fn run() {
    let (mut a, ea) = node(2);
    let (mut b, eb) = node(3);
    let inbox = SocketQueue::default();
    let r = b
        .api()
        .udp::<Ipv4>()
        .create_with(inbox.clone(), Default::default());
    let s = a.api().udp::<Ipv4>().create();
    let port = std::num::NonZeroU16::new(30000).unwrap();
    b.api().udp::<Ipv4>().listen(&r, None, Some(port)).unwrap();
    let addr = SpecifiedAddr::new(Ipv4Addr::new([192, 0, 2, 3])).unwrap();
    a.api()
        .udp::<Ipv4>()
        .set_mark(&s, MarkDomain::Mark1, Mark(Some(42)));
    a.api()
        .udp::<Ipv4>()
        .set_mark(&s, MarkDomain::Mark2, Mark(Some(10123)));
    let send = |a: &mut Stack| {
        a.api().udp::<Ipv4>().send_to(
            &s,
            Some(ZonedAddr::Unzoned(addr)),
            port.into(),
            Buf::new(vec![1u8; 1200], ..),
        )
    };
    let err = send(&mut a).unwrap_err();
    println!("UDP denied by rule: {:?}", err);
    a.api()
        .udp::<Ipv4>()
        .set_mark(&s, MarkDomain::Mark1, Mark(Some(43)));
    let data = vec![7u8; 1200];
    a.api()
        .udp::<Ipv4>()
        .send_to(
            &s,
            Some(ZonedAddr::Unzoned(addr)),
            port.into(),
            Buf::new(data.clone(), ..),
        )
        .unwrap();
    for _ in 0..8 {
        forward(&mut a, &mut b, &eb);
        forward(&mut b, &mut a, &ea);
    }
    assert_eq!(inbox.pop().unwrap().body, data);
    println!("UDP 1200 bytes OK");
    let listener = b.api().tcp::<Ipv4>().create(Default::default());
    b.api()
        .tcp::<Ipv4>()
        .bind(&listener, None, Some(port))
        .unwrap();
    b.api()
        .tcp::<Ipv4>()
        .listen(&listener, std::num::NonZeroUsize::new(8).unwrap())
        .unwrap();
    let buf = netstack3::host::tcp::HostTcpBuffers::default();
    let client = a.api().tcp::<Ipv4>().create(buf.clone());
    a.api()
        .tcp::<Ipv4>()
        .connect(&client, Some(ZonedAddr::Unzoned(addr)), port)
        .unwrap();
    for _ in 0..5 {
        forward(&mut a, &mut b, &eb);
        forward(&mut b, &mut a, &ea);
    }
    let (server, _, rb) = b.api().tcp::<Ipv4>().accept(&listener).unwrap();
    let cb = buf.take_buffers().unwrap();
    println!("TCP handshake OK");
    let payload: Vec<u8> = (0..131072).map(|n| (n % 251) as u8).collect();
    cb.send.write(&payload);
    let mut read = vec![0; payload.len()];
    let mut n = 0;
    for _ in 0..2000 {
        a.api().tcp::<Ipv4>().do_send(&client);
        forward(&mut a, &mut b, &eb);
        let len = rb.receive.read(&mut read[n..]);
        if len > 0 {
            n += len;
            b.api().tcp::<Ipv4>().on_receive_buffer_read(&server);
        }
        forward(&mut b, &mut a, &ea);
        if n == payload.len() {
            break;
        }
        if len == 0 {
            std::thread::sleep(std::time::Duration::from_millis(1));
        }
    }
    assert_eq!(n, payload.len());
    assert!(payload == read);
    println!("TCP {} bytes OK", n);
    rb.send.write(b"reply");
    b.api().tcp::<Ipv4>().do_send(&server);
    for _ in 0..5 {
        forward(&mut b, &mut a, &ea);
        forward(&mut a, &mut b, &eb);
    }
    assert_eq!(cb.receive.read(&mut read), 5);
    assert_eq!(&read[..5], b"reply");
    println!("TCP reply OK");
}
