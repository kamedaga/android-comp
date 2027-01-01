use crate::engine::{Endpoint, Message};
// Linux guest ABI. These values are missing from the L4Re libc bindings.
const SO_MARK: i32 = 36;
const SO_PROTOCOL: i32 = 38;
const SO_DOMAIN: i32 = 39;
use libc::*;
use netstack3::base::{Mark, MarkDomain, TcpSocketState as State, socket::ShutdownType};
use netstack3::core_stack::device::WeakDeviceId;
use netstack3::host::{
    HostConnectionBuffers, HostTcpBuffers,
    sockets::{ReceivedUdp, SocketQueue},
};
use netstack3::net_types::{
    SpecifiedAddr, ZonedAddr,
    ip::{Ip, IpAddress, Ipv4, Ipv4Addr, Ipv6, Ipv6Addr},
};
use netstack3::{HostBindingsCtx, IpExt, Stack, packet::Buf};
use netstack3::{datagram, tcp, udp};
use std::collections::VecDeque;
use std::num::{NonZeroU16, NonZeroUsize};

type Weak = WeakDeviceId<HostBindingsCtx>;
type Result<T> = std::result::Result<T, i32>;

#[repr(C)]
#[derive(Default)]
pub struct Address {
    pub family: u16,
    pub port: u16,
    pub bytes: [u8; 16],
    pub scope: u32,
}
impl Address {
    pub fn new<A: IpAddress>(ip: A, port: u16) -> Self {
        let bytes = ip.bytes();
        let mut addr = Self {
            family: if bytes.len() == 4 { 2 } else { 10 },
            port,
            ..Default::default()
        };
        addr.bytes[..bytes.len()].copy_from_slice(bytes);
        addr
    }
}

pub trait Family: IpExt {
    fn ip(addr: &Address) -> Result<Self::Addr>;
}
impl Family for Ipv4 {
    fn ip(addr: &Address) -> Result<Ipv4Addr> {
        if addr.family != 2 {
            return Err(EAFNOSUPPORT);
        }
        Ok(Ipv4Addr::new(addr.bytes[..4].try_into().unwrap()))
    }
}
impl Family for Ipv6 {
    fn ip(addr: &Address) -> Result<Ipv6Addr> {
        if addr.family != 10 {
            return Err(EAFNOSUPPORT);
        }
        Ok(Ipv6Addr::from_bytes(addr.bytes))
    }
}

fn err(e: tcp::ConnectionError) -> i32 {
    use tcp::ConnectionError::*;
    match e {
        ConnectionRefused | PortUnreachable => ECONNREFUSED,
        ConnectionReset => ECONNRESET,
        TimedOut => ETIMEDOUT,
        HostUnreachable | DestinationHostDown | SourceRouteFailed | SourceHostIsolated => {
            EHOSTUNREACH
        }
        NetworkUnreachable => ENETUNREACH,
        PermissionDenied => EACCES,
        Aborted => ECONNABORTED,
        _ => EPROTO,
    }
}

fn shutdown(how: u32) -> Result<ShutdownType> {
    match how {
        0 => Ok(ShutdownType::Receive),
        1 => Ok(ShutdownType::Send),
        2 => Ok(ShutdownType::SendAndReceive),
        _ => Err(EINVAL),
    }
}

pub struct Stream<I: Family> {
    id: tcp::TcpSocketId<I, Weak, HostBindingsCtx>,
    buffers: HostTcpBuffers,
    conn: Option<HostConnectionBuffers>,
    connecting: bool,
    error: i32,
    read_closed: bool,
    write_closed: bool,
}
pub struct Datagram<I: Family> {
    id: udp::UdpSocketId<I, Weak, HostBindingsCtx>,
    queue: SocketQueue<ReceivedUdp<I>>,
    packets: VecDeque<ReceivedUdp<I>>,
    used: usize,
    limit: usize,
    read_closed: bool,
    write_closed: bool,
}
pub enum Socket<I: Family> {
    Tcp(Stream<I>),
    Udp(Datagram<I>),
}

// The upstream core provides distinct context implementations for v4 and v6.
mod v4 {
    type I = super::Ipv4;
    include!("family.rs");
}
mod v6 {
    type I = super::Ipv6;
    include!("family.rs");
}

#[test]
fn tcp_handshake() {
    let mut stack = Stack::new();
    let _lo = crate::engine::loopback(&mut stack);
    let server = Socket::<Ipv4>::new(&mut stack, true, 0);
    server
        .bind(&mut stack, &Address::new(*Ipv4::LOOPBACK_ADDRESS, 0))
        .unwrap();
    let addr = server.address(&mut stack, false).unwrap();
    server.listen(&mut stack, 1).unwrap();
    let mut client = Socket::<Ipv4>::new(&mut stack, true, 1000);
    assert_eq!(client.connect(&mut stack, &addr), Err(EINPROGRESS));
    stack.poll();
    assert_eq!(client.events(&mut stack), 4);
    let mut remote = Address::default();
    let mut child = server.accept(&mut stack, &mut remote).unwrap();
    assert_eq!(client.send(&mut stack, None, b"hello"), Ok(5));
    stack.poll();
    let mut bytes = [0; 5];
    assert_eq!(child.receive(&mut stack, &mut remote, &mut bytes, 0), Ok(5));
    assert_eq!(&bytes, b"hello");
    client.close(&mut stack);
    stack.poll();
    assert_eq!(child.receive(&mut stack, &mut remote, &mut bytes, 0), Ok(0));
    child.close(&mut stack);
    server.close(&mut stack);
    stack.poll();
}

fn charge<I: Family>(packet: &ReceivedUdp<I>) -> usize {
    std::mem::size_of::<ReceivedUdp<I>>() + packet.body.len()
}
impl<I: Family> Datagram<I> {
    // Include metadata so even empty datagrams have a bounded footprint.
    fn drain(&mut self) {
        while let Some(packet) = self.queue.pop() {
            let cost = charge(&packet);
            if self.used + cost <= self.limit && !self.read_closed {
                self.used += cost;
                self.packets.push_back(packet);
            }
        }
    }
}
