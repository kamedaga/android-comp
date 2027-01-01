// Linux rtnetlink wire format. All state is owned by one network namespace
// in android-network. Only reply queues and port IDs are per socket.
use crate::engine::{Endpoint, Engine, Message};
use crate::interface::Device;
use crate::routing::{Record, Routing};
use libc::*;
use netstack3::{
    Stack,
    net_types::ip::{Ipv4, Ipv6},
};
use std::{
    cell::RefCell,
    collections::VecDeque,
    rc::{Rc, Weak},
};

pub type Result<T> = std::result::Result<T, i32>;
pub const NEWLINK: u16 = 16;
pub const GETLINK: u16 = 18;
pub const SETLINK: u16 = 19;
pub const NEWADDR: u16 = 20;
pub const DELADDR: u16 = 21;
pub const GETADDR: u16 = 22;
pub const NEWROUTE: u16 = 24;
pub const DELROUTE: u16 = 25;
pub const GETROUTE: u16 = 26;
pub const NEWRULE: u16 = 32;
pub const DELRULE: u16 = 33;
pub const GETRULE: u16 = 34;
pub fn word(b: &[u8]) -> u32 {
    u32::from_ne_bytes(b[..4].try_into().unwrap())
}
fn short(b: &[u8]) -> u16 {
    u16::from_ne_bytes(b[..2].try_into().unwrap())
}
pub fn attr(out: &mut Vec<u8>, kind: u16, value: &[u8]) {
    out.extend_from_slice(&((4 + value.len()) as u16).to_ne_bytes());
    out.extend_from_slice(&kind.to_ne_bytes());
    out.extend_from_slice(value);
    out.resize(out.len().next_multiple_of(4), 0);
}

#[derive(Default)]
pub struct Attributes<'a>(Vec<(u16, &'a [u8])>);
impl<'a> Attributes<'a> {
    pub fn parse(mut data: &'a [u8]) -> Result<Self> {
        let mut attrs = Self::default();
        while !data.is_empty() {
            if data.len() < 4 {
                return Err(EINVAL);
            }
            let len = short(data) as usize;
            if !(4..=data.len()).contains(&len) {
                return Err(EINVAL);
            }
            attrs.0.push((short(&data[2..]) & 0x3fff, &data[4..len]));
            data = &data[len.next_multiple_of(4).min(data.len())..];
        }
        Ok(attrs)
    }
    pub fn get(&self, key: u16) -> Option<&'a [u8]> {
        self.0.iter().find(|(k, _)| *k == key).map(|(_, v)| *v)
    }
    pub fn number(&self, key: u16, default: u32) -> Result<u32> {
        match self.get(key) {
            Some(b) if b.len() == 4 => Ok(word(b)),
            None => Ok(default),
            _ => Err(EINVAL),
        }
    }
    pub fn name(&self, key: u16) -> Result<Option<String>> {
        self.get(key)
            .map(|b| {
                let name = b.strip_suffix(&[0]).unwrap_or(b);
                if name.len() >= 16 || name.contains(&0) {
                    return Err(EINVAL);
                }
                Ok(std::str::from_utf8(name).map_err(|_| EINVAL)?.to_owned())
            })
            .transpose()
    }
}

fn packet(kind: u16, flags: u16, seq: u32, pid: u32, body: &[u8]) -> Vec<u8> {
    let mut out = Vec::with_capacity(body.len() + 16);
    out.extend_from_slice(&((body.len() + 16) as u32).to_ne_bytes());
    out.extend_from_slice(&kind.to_ne_bytes());
    out.extend_from_slice(&flags.to_ne_bytes());
    out.extend_from_slice(&seq.to_ne_bytes());
    out.extend_from_slice(&pid.to_ne_bytes());
    out.extend_from_slice(body);
    out
}

#[derive(Default)]
struct Inbox {
    port: u32,
    groups: u32,
    limit: usize,
    passcred: bool,
    cap_ack: bool,
    used: usize,
    overrun: bool,
    messages: VecDeque<(u32, Vec<u8>)>,
}
impl Inbox {
    fn push(&mut self, group: u32, data: Vec<u8>) {
        if self.used + data.len() > self.limit {
            self.overrun = true;
            return;
        }
        self.used += data.len();
        self.messages.push_back((group, data));
    }
}

pub struct Network {
    pub config: crate::sysctl::Config,
    pub lo: Device,
    pub mac: Option<[u8; 6]>,
    pub mtu: u32,
    pub up: bool,
    pub carrier: bool,
    pub rows: Vec<Record>,
    pub v4: Routing<Ipv4>,
    pub v6: Routing<Ipv6>,
    clients: Vec<Weak<RefCell<Inbox>>>,
    next: u32,
}
impl Network {
    pub fn new(lo: Device, mac: Option<[u8; 6]>, mtu: u32) -> Self {
        Self {
            lo,
            config: Default::default(),
            mac,
            mtu,
            up: false,
            carrier: false,
            rows: Record::defaults(),
            v4: Default::default(),
            v6: Default::default(),
            clients: vec![],
            next: u32::MAX,
        }
    }
    pub fn open(&mut self, uid: u32, pid: u32) -> RouteSocket {
        self.clients.retain(|c| c.strong_count() > 0);
        let mut port = pid;
        while port == 0 || self.used(port) {
            port = self.next;
            self.next = self.next.wrapping_sub(1);
        }
        let inbox = Rc::new(RefCell::new(Inbox {
            port,
            limit: 212992,
            ..Default::default()
        }));
        self.clients.push(Rc::downgrade(&inbox));
        RouteSocket {
            inbox,
            admin: uid == 0 || uid == 1000 || uid == 1073,
        }
    }
    fn used(&self, port: u32) -> bool {
        self.clients
            .iter()
            .filter_map(Weak::upgrade)
            .any(|c| c.borrow().port == port)
    }
    pub fn multicast(&self, group: u32, kind: u16, body: &[u8]) {
        for c in self.clients.iter().filter_map(Weak::upgrade) {
            let mut inbox = c.borrow_mut();
            if inbox.groups & group != 0 {
                inbox.push(group, packet(kind, 0, 0, 0, body));
            }
        }
    }
    pub fn link(&self, index: u32) -> Vec<u8> {
        let local = index == 1;
        let carrier = local || self.carrier;
        let up = local || self.up;
        let mut out = vec![0, 0];
        out.extend_from_slice(&if local { 772u16 } else { 1u16 }.to_ne_bytes());
        out.extend_from_slice(&index.to_ne_bytes());
        let flags: u32 = if local { 8 } else { 0x1002 }
            | if up { 1 } else { 0 }
            | if up && carrier { 0x10040 } else { 0 };
        out.extend_from_slice(&flags.to_ne_bytes());
        out.extend_from_slice(&0u32.to_ne_bytes());
        attr(&mut out, 3, if local { b"lo\0" } else { b"eth0\0" });
        attr(
            &mut out,
            1,
            &if local {
                [0; 6]
            } else {
                self.mac.unwrap_or_default()
            },
        );
        attr(
            &mut out,
            4,
            &if local { 65536 } else { self.mtu }.to_ne_bytes(),
        );
        attr(
            &mut out,
            16,
            &[if local {
                0
            } else if up && carrier {
                6
            } else {
                2
            }],
        );
        attr(&mut out, 33, &[carrier as u8]);
        out
    }
    pub fn carrier(&mut self, online: bool) {
        if self.carrier != online {
            self.carrier = online;
            self.multicast(1, NEWLINK, &self.link(2));
        }
    }
}

pub struct RouteSocket {
    inbox: Rc<RefCell<Inbox>>,
    admin: bool,
}
impl RouteSocket {
    fn process(&self, engine: &mut Engine, header: &[u8], body: &[u8]) -> Result<()> {
        let kind = short(&header[4..]);
        let flags = short(&header[6..]);
        let seq = word(&header[8..]);
        let pid = self.inbox.borrow().port;
        let dump = flags & 0x300 == 0x300;
        let reply = |ty, bytes: &[u8]| {
            self.inbox
                .borrow_mut()
                .push(0, packet(ty, if dump { 2 } else { 0 }, seq, pid, bytes))
        };
        let network = &mut engine.network;
        match kind {
            GETLINK => {
                let index = if body.len() >= 16 {
                    word(&body[4..])
                } else {
                    0
                };
                let name = if body.len() >= 16 {
                    Attributes::parse(&body[16..])?.name(3)?
                } else {
                    None
                };
                let mut found = false;
                for i in 1..=if network.mac.is_some() { 2 } else { 1 } {
                    if !dump
                        && (index != 0 && index != i
                            || name
                                .as_ref()
                                .is_some_and(|n| n != if i == 1 { "lo" } else { "eth0" }))
                    {
                        continue;
                    }
                    reply(NEWLINK, &network.link(i));
                    found = true;
                }
                if !found {
                    return Err(ENODEV);
                }
            }
            GETADDR | GETRULE | GETROUTE if dump => {
                for record in &network.rows {
                    if record.kind == kind - 2
                        && body.first().is_none_or(|f| *f == 0 || *f == record.body[0])
                    {
                        reply(record.kind, &record.body);
                    }
                }
            }
            NEWLINK | SETLINK | NEWADDR | DELADDR | NEWROUTE | DELROUTE | NEWRULE | DELRULE => {
                if !self.admin {
                    return Err(EPERM);
                }
                network.change(&mut engine.link, kind, flags, body)?;
            }
            _ => return Err(EOPNOTSUPP),
        }
        if dump && matches!(kind, GETADDR | GETLINK | GETROUTE | GETRULE) {
            reply(3, &[0; 4])
        }
        Ok(())
    }

    fn submit(&self, engine: &mut Engine, mut data: &[u8]) -> Result<()> {
        while !data.is_empty() {
            if data.len() < 16 {
                return Err(EINVAL);
            }
            let n = word(data) as usize;
            if !(16..=data.len()).contains(&n) {
                return Err(EINVAL);
            }
            let header = &data[..16];
            let error = self
                .process(engine, header, &data[16..n])
                .err()
                .unwrap_or(0);
            if error != 0 || short(&header[6..]) & 4 != 0 {
                let mut ack = (-error).to_ne_bytes().to_vec();
                let mut inbox = self.inbox.borrow_mut();
                let capped = error == 0 || inbox.cap_ack;
                ack.extend_from_slice(if capped { header } else { &data[..n] });
                let port = inbox.port;
                inbox.push(
                    0,
                    packet(
                        2,
                        if capped { 0x100 } else { 0 },
                        word(&header[8..]),
                        port,
                        &ack,
                    ),
                );
            }
            data = &data[n.next_multiple_of(4).min(data.len())..];
        }
        Ok(())
    }
}
fn address(out: &mut Message, port: u32, groups: u32) {
    out.address_len = 12;
    out.address[0] = 16;
    out.address[4..8].copy_from_slice(&port.to_ne_bytes());
    out.address[8..12].copy_from_slice(&groups.to_ne_bytes());
}
impl Endpoint for RouteSocket {
    fn events(&mut self, _: &mut Stack) -> u32 {
        let inbox = self.inbox.borrow();
        4 | u32::from(!inbox.messages.is_empty()) | if inbox.overrun { 8 } else { 0 }
    }
    fn close(self: Box<Self>, _: &mut Stack) {}
    fn request(
        &mut self,
        engine: &mut Engine,
        req: &Message,
        out: &mut Message,
        data: &mut [u8],
    ) -> Result<Option<Box<dyn Endpoint>>> {
        let port = word(&req.address[4..]);
        let groups = word(&req.address[8..]);
        if matches!(req.op, 42 | 49) || req.op == 44 && req.address_len != 0 {
            if req.address_len < 12 || short(&req.address) != 16 {
                return Err(EINVAL);
            }
            if req.op != 49 && (port != 0 || groups != 0) {
                return Err(ECONNREFUSED);
            }
        }
        match req.op {
            7 => out.flags = self.events(engine.stack()),
            42 => (),
            49 => {
                if port != 0 && self.inbox.borrow().port != port {
                    if engine.network.used(port) {
                        return Err(EADDRINUSE);
                    }
                    self.inbox.borrow_mut().port = port;
                }
                self.inbox.borrow_mut().groups = groups;
            }
            51 => {
                let s = self.inbox.borrow();
                address(out, s.port, s.groups);
            }
            52 => address(out, 0, 0),
            44 => {
                self.submit(engine, data)?;
                out.len = data.len() as u32;
            }
            45 => {
                let mut inbox = self.inbox.borrow_mut();
                if std::mem::take(&mut inbox.overrun) {
                    return Err(ENOBUFS);
                }
                let Some((group, bytes)) = inbox.messages.front() else {
                    return Err(EAGAIN);
                };
                let len = bytes.len();
                let n = len.min(data.len());
                data[..n].copy_from_slice(&bytes[..n]);
                out.len = if req.flags & MSG_TRUNC as u32 != 0 {
                    len
                } else {
                    n
                } as u32;
                if n < len {
                    out.flags |= MSG_TRUNC as u32
                }
                address(out, 0, *group);
                if inbox.passcred {
                    // Kernel-generated route notifications carry SCM_CREDENTIALS.
                    out.data[..8].copy_from_slice(&28u64.to_ne_bytes());
                    out.data[8..12].copy_from_slice(&1u32.to_ne_bytes());
                    out.data[12..16].copy_from_slice(&2u32.to_ne_bytes());
                    out.arg = 32;
                }
                if req.flags & MSG_PEEK as u32 == 0 {
                    inbox.used -= len;
                    inbox.messages.pop_front();
                }
            }
            54 => {
                if req.len < 4 {
                    return Err(EINVAL);
                }
                let n = word(&req.data);
                let mut s = self.inbox.borrow_mut();
                match (req.arg, req.flags) {
                    (1, 16) => s.passcred = n != 0,
                    (1, 8 | 33) => s.limit = (n as usize * 2).clamp(4096, 8388608),
                    (270, 10) => s.cap_ack = n != 0,
                    (270, 1 | 2) if (1..=32).contains(&n) => {
                        if req.flags == 1 {
                            s.groups |= 1 << (n - 1)
                        } else {
                            s.groups &= !(1 << (n - 1))
                        }
                    }
                    _ => return Err(ENOPROTOOPT),
                }
            }
            _ => return Err(EOPNOTSUPP),
        }
        Ok(None)
    }
}
