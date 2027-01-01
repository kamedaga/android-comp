use crate::interface::Device;
use netstack3::core_stack::device::{LoopbackCreationProperties, LoopbackDevice};
use netstack3::ip::device::{
    IpDeviceConfigurationUpdate, Ipv4DeviceConfigurationUpdate, Ipv6DeviceConfigurationUpdate,
};
use netstack3::ip::{Entry, Generation, Metric, RoutePreference};
use netstack3::net_types::ip::{AddrSubnet, Ip, Ipv4, Ipv6, Mtu};
use netstack3::{HostDeviceIdentifier, HostDeviceState, RawMetric, Stack};

pub fn loopback(stack: &mut Stack) -> Device {
    let id: Device = stack
        .api()
        .device::<LoopbackDevice>()
        .add_device(
            HostDeviceIdentifier::new("lo"),
            LoopbackCreationProperties {
                mtu: Mtu::new(65536),
            },
            RawMetric(0),
            HostDeviceState,
            Default::default(),
        )
        .into();
    macro_rules! setup {
        ($ip:ty, $config:ident) => {{
            let mut api = stack.api().device_ip::<$ip>();
            api.update_configuration(
                &id,
                $config {
                    ip_config: IpDeviceConfigurationUpdate {
                        ip_enabled: Some(true),
                        ..Default::default()
                    },
                    ..Default::default()
                },
            )
            .expect("loopback configuration");
            let subnet = <$ip>::LOOPBACK_SUBNET;
            api.add_ip_addr_subnet(
                &id,
                AddrSubnet::from_witness(<$ip>::LOOPBACK_ADDRESS, subnet.prefix()).unwrap(),
            )
            .expect("loopback address");
            let route = Entry {
                device: id.clone(),
                subnet,
                gateway: None,
                metric: Metric::ExplicitMetric(RawMetric(0)),
                route_preference: RoutePreference::Medium,
            };
            let mut routes = stack.api().routes::<$ip>();
            let table = routes.main_table_id();
            routes.set_routes(&table, vec![route.with_generation(Generation::initial())]);
        }};
    }
    setup!(Ipv4, Ipv4DeviceConfigurationUpdate);
    setup!(Ipv6, Ipv6DeviceConfigurationUpdate);
    id
}

use crate::interface::Ethernet;
use crate::socket::{Address, Socket};
use libc::{EAFNOSUPPORT, EINVAL};
use std::ptr;

#[repr(C, align(8))]
pub struct Message {
    pub op: u32,
    pub id: u32,
    pub arg: u32,
    pub flags: u32,
    pub len: u32,
    pub address_len: u32,
    pub address: [u8; 28],
    pub data: [u8; 320],
}
const _: () = assert!(size_of::<Message>() == 376);
impl Message {
    pub fn address(&self) -> Result<Address, i32> {
        let mut a = Address::default();
        if self.address_len < 2 {
            return Err(EINVAL);
        }
        a.family = u16::from_ne_bytes(self.address[..2].try_into().unwrap());
        a.port = u16::from_be_bytes(self.address[2..4].try_into().unwrap());
        match a.family {
            0 => (),
            2 if self.address_len >= 16 => a.bytes[..4].copy_from_slice(&self.address[4..8]),
            10 if self.address_len >= 24 => {
                a.bytes.copy_from_slice(&self.address[8..24]);
                if self.address_len >= 28 {
                    a.scope = u32::from_ne_bytes(self.address[24..28].try_into().unwrap());
                }
            }
            2 | 10 => return Err(EINVAL),
            _ => return Err(EAFNOSUPPORT),
        }
        Ok(a)
    }
    pub fn set_address(&mut self, a: Address) {
        self.address[..2].copy_from_slice(&a.family.to_ne_bytes());
        self.address[2..4].copy_from_slice(&a.port.to_be_bytes());
        if a.family == 2 {
            self.address[4..8].copy_from_slice(&a.bytes[..4]);
            self.address_len = 16;
        } else if a.family == 10 {
            self.address[8..24].copy_from_slice(&a.bytes);
            self.address[24..28].copy_from_slice(&a.scope.to_ne_bytes());
            self.address_len = 28;
        }
    }
}

pub trait Endpoint {
    fn cookie(&self) -> u64 {
        0
    }
    fn events(&mut self, stack: &mut Stack) -> u32;
    fn close(self: Box<Self>, stack: &mut Stack);
    fn request(
        &mut self,
        engine: &mut Engine,
        req: &Message,
        out: &mut Message,
        data: &mut [u8],
    ) -> Result<Option<Box<dyn Endpoint>>, i32>;
}
pub struct Handle(Box<dyn Endpoint>);

#[unsafe(no_mangle)]
pub extern "C" fn ns_cookie(handle: &Handle) -> u64 {
    handle.0.cookie()
}

#[cfg(all(target_os = "l4re", not(feature = "integration")))]
fn inspect(packet: netstack3::host::sockets::SocketPacket<'_>) -> bool {
    use netstack3::base::MarkDomain;
    unsafe extern "C" {
        fn netstack_filter(
            incoming: bool,
            index: u32,
            cookie: u64,
            mark: u32,
            data: *const u8,
            available: usize,
            size: usize,
        ) -> bool;
    }
    let index = match packet.device {
        Device::Loopback(_) => 1,
        Device::Ethernet(_) => 2,
        _ => return false,
    };
    let mark = packet.marks.get(MarkDomain::Mark1).0.unwrap_or(0);
    unsafe {
        netstack_filter(
            packet.incoming,
            index,
            packet.info.cookie.export_value(),
            mark,
            packet.bytes.as_ptr(),
            packet.bytes.len(),
            packet.size,
        )
    }
}

pub enum Link {
    Isolated(Stack),
    Ethernet(Ethernet),
}

pub struct Engine {
    pub network: crate::netlink::Network,
    pub link: Link,
}

impl Engine {
    pub fn stack(&mut self) -> &mut Stack {
        match &mut self.link {
            Link::Isolated(s) => s,
            Link::Ethernet(e) => &mut e.stack,
        }
    }
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn ns_start(mac: *const [u8; 6], mtu: u32) -> *mut Engine {
    let link = if mac.is_null() {
        Link::Isolated(Stack::new())
    } else {
        let Some(port) = Ethernet::new(unsafe { *mac }, mtu) else {
            return ptr::null_mut();
        };
        Link::Ethernet(port)
    };
    let mut link = link;
    let stack = match &mut link {
        Link::Isolated(s) => s,
        Link::Ethernet(e) => &mut e.stack,
    };
    #[cfg(all(target_os = "l4re", not(feature = "integration")))]
    stack.bindings_ctx().set_socket_filter(Some(inspect));
    Box::into_raw(Box::new(Engine {
        network: crate::netlink::Network::new(
            loopback(stack),
            unsafe { mac.as_ref().copied() },
            mtu,
        ),
        link,
    }))
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ns_stop(engine: *mut Engine) {
    drop(unsafe { Box::from_raw(engine) });
}
#[unsafe(no_mangle)]
pub extern "C" fn ns_port(engine: &mut Engine) -> *mut Ethernet {
    match &mut engine.link {
        Link::Ethernet(e) => e,
        _ => ptr::null_mut(),
    }
}
#[unsafe(no_mangle)]
pub extern "C" fn ns_poll(engine: &mut Engine) -> u64 {
    let wait = match &mut engine.link {
        Link::Ethernet(e) => e.poll(),
        Link::Isolated(s) => s.poll().next_deadline.map(|when| {
            when.into_std()
                .saturating_duration_since(s.now().into_std())
        }),
    };
    let _ = engine.stack().take_events();
    let _ = engine.stack().take_socket_errors();
    wait.map_or(u64::MAX, |d| d.as_micros().try_into().unwrap_or(u64::MAX))
}
#[unsafe(no_mangle)]
pub extern "C" fn ns_socket(
    engine: &mut Engine,
    domain: u32,
    kind: u32,
    uid: u32,
    pid: u32,
    protocol: u32,
) -> *mut Handle {
    let stack = engine.stack();
    let ep: Box<dyn Endpoint> = match domain {
        2 => Box::new(Socket::<Ipv4>::new(stack, kind == 1, uid)),
        10 => Box::new(Socket::<Ipv6>::new(stack, kind == 1, uid)),
        16 => Box::new(engine.network.open(uid, pid)),
        17 => Box::new(crate::packet::Packet::new(
            engine,
            kind == 3,
            u16::from_be(protocol as u16),
        )),
        _ => return ptr::null_mut(),
    };
    Box::into_raw(Box::new(Handle(ep)))
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ns_close(engine: &mut Engine, socket: *mut Handle) {
    let handle = unsafe { Box::from_raw(socket) };
    handle.0.close(engine.stack());
}
#[unsafe(no_mangle)]
pub extern "C" fn ns_events(engine: &mut Engine, handle: &mut Handle) -> u32 {
    handle.0.events(engine.stack())
}
#[unsafe(no_mangle)]
pub unsafe extern "C" fn ns_request(
    engine: &mut Engine,
    handle: &mut Handle,
    req: &Message,
    out: &mut Message,
    window: *mut u8,
    accepted: &mut *mut Handle,
) -> i32 {
    const WINDOW: usize = 65536;
    let filter = req.op == 54 && req.arg == 1 && req.flags == 26;
    let len = if matches!(req.op, 44 | 45) || filter {
        req.len as usize
    } else {
        0
    };
    if len > WINDOW || (len != 0 && window.is_null()) {
        return -EINVAL;
    }
    // The shared dataspace is writable by another task. Rust slices only
    // reference server-owned memory, including while the stack parses a packet.
    let mut data = vec![0; len];
    if (req.op == 44 || filter) && len != 0 {
        unsafe { ptr::copy_nonoverlapping(window, data.as_mut_ptr(), len) };
    }
    match handle.0.request(engine, req, out, &mut data) {
        Ok(child) => {
            if req.op == 45 && len != 0 {
                unsafe {
                    ptr::copy_nonoverlapping(
                        data.as_ptr(),
                        window.add(WINDOW),
                        len.min(out.len as usize),
                    )
                };
            }
            if let Some(child) = child {
                *accepted = Box::into_raw(Box::new(Handle(child)));
            }
            0
        }
        Err(errno) => -errno,
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn ns_carrier(engine: &mut Engine, online: bool) {
    engine.network.carrier(online);
}
