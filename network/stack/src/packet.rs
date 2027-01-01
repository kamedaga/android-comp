// AF_PACKET uses Netstack3's device socket API. Receive and transmit go
// through the same Ethernet device as IP, including DMA backpressure.
use crate::engine::{Endpoint, Engine, Link, Message};
use libc::{
    EAGAIN, EINVAL, EMSGSIZE, ENETDOWN, ENODEV, ENOPROTOOPT, EOPNOTSUPP, MSG_PEEK, MSG_TRUNC,
};
use netstack3::core_stack::device::{EthernetLinkDevice, WeakDeviceId};
use netstack3::core_stack::device_socket::{
    DeviceSocketMetadata, Protocol, SocketId, TargetDevice,
};
use netstack3::host::sockets::{ReceivedDeviceFrame, SocketQueue};
use netstack3::{HostBindingsCtx, Stack, packet::Buf};
use std::{collections::VecDeque, num::NonZeroU16};

pub struct Packet {
    id: SocketId<HostBindingsCtx>,
    queue: SocketQueue<ReceivedDeviceFrame>,
    protocol: u16,
    index: u32,
    raw: bool,
    mac: [u8; 6],
    backlog: VecDeque<(ReceivedDeviceFrame, usize)>,
    used: usize,
    limit: usize,
    filter: Option<crate::filter::Filter>,
}
fn size(frame: &ReceivedDeviceFrame) -> usize {
    frame.data.len() + size_of::<ReceivedDeviceFrame>()
}
impl Packet {
    pub fn new(engine: &mut Engine, raw: bool, protocol: u16) -> Self {
        let queue = SocketQueue::default();
        let id = engine.stack().api().device_socket().create(queue.clone());
        let mut s = Self {
            id,
            queue,
            raw,
            protocol: 0,
            index: 0,
            mac: engine.network.mac.unwrap_or_default(),
            backlog: VecDeque::new(),
            used: 0,
            limit: 212992,
            filter: None,
        };
        s.bind(engine, 0, protocol).expect("unbound device socket");
        s
    }
    fn bind(&mut self, engine: &mut Engine, index: u32, protocol: u16) -> Result<(), i32> {
        let id = match index {
            0 => None,
            1 => Some(engine.network.lo.clone()),
            2 => match &engine.link {
                Link::Ethernet(e) => Some(e.id()),
                _ => return Err(ENODEV),
            },
            _ => return Err(ENODEV),
        };
        let device = if let Some(ref id) = id {
            TargetDevice::SpecificDevice(id)
        } else {
            TargetDevice::AnyDevice
        };
        let mut api = engine.stack().api().device_socket();
        let protocol = if protocol == 0 {
            self.protocol
        } else {
            protocol
        };
        if let Some(num) = NonZeroU16::new(protocol) {
            let p = if protocol == 3 {
                Protocol::All
            } else {
                Protocol::Specific(num)
            };
            api.set_device_and_protocol(&self.id, device, p);
        } else {
            api.set_device(&self.id, device);
        }
        self.index = index;
        self.protocol = protocol;
        Ok(())
    }
    fn drain(&mut self) {
        while let Some(frame) = self.queue.pop() {
            if frame.data.len() < 14 || self.used + size(&frame) > self.limit {
                continue;
            }
            let payload = if self.raw {
                &frame.data[..]
            } else {
                &frame.data[14..]
            };
            let snap = if let Some(filter) = &self.filter {
                let index = if matches!(frame.device, WeakDeviceId::Ethernet(_)) {
                    2
                } else {
                    1
                };
                let n = filter.length(
                    &frame.data,
                    self.raw,
                    index,
                    packet_type(&frame.data, self.mac),
                );
                if n == 0 {
                    continue;
                }
                n.min(payload.len())
            } else {
                payload.len()
            };
            self.used += size(&frame);
            self.backlog.push_back((frame, snap));
        }
    }
    fn send(
        &self,
        engine: &mut Engine,
        index: u32,
        protocol: u16,
        addr: &[u8],
        data: &[u8],
    ) -> Result<(), i32> {
        let Link::Ethernet(e) = &mut engine.link else {
            return Err(ENODEV);
        };
        if index != 2 {
            return Err(ENODEV);
        }
        if !engine.network.up {
            return Err(ENETDOWN);
        }
        let frame = if self.raw {
            if data.len() < 14 {
                return Err(EINVAL);
            }
            data.to_vec()
        } else {
            if addr[11] != 6 || protocol == 0 {
                return Err(EINVAL);
            }
            let mut bytes = Vec::with_capacity(data.len() + 14);
            bytes.extend_from_slice(&addr[12..18]);
            bytes.extend_from_slice(&self.mac);
            bytes.extend_from_slice(&protocol.to_be_bytes());
            bytes.extend_from_slice(data);
            bytes
        };
        if frame.len() > engine.network.mtu as usize + 14 {
            return Err(EMSGSIZE);
        }
        let meta = DeviceSocketMetadata::<EthernetLinkDevice, _> {
            device_id: e.eth.clone(),
            metadata: None,
        };
        e.stack
            .api()
            .device_socket()
            .send_frame(&self.id, meta, Buf::new(frame, ..))
            .map_err(|_| EAGAIN)
    }
}

fn packet_type(bytes: &[u8], mac: [u8; 6]) -> u8 {
    if bytes[6..12] == mac {
        4
    } else if bytes[..6] == [255; 6] {
        1
    } else if bytes[0] & 1 != 0 {
        2
    } else {
        0
    }
}
fn sockaddr(out: &mut Message, index: u32, protocol: u16, mac: &[u8], kind: u8) {
    out.address[0] = 17;
    out.address[2..4].copy_from_slice(&protocol.to_be_bytes());
    out.address[4..8].copy_from_slice(&index.to_ne_bytes());
    out.address[8..10].copy_from_slice(&(if index == 1 { 772u16 } else { 1 }).to_ne_bytes());
    out.address[10] = kind;
    out.address[11] = 6;
    out.address[12..18].copy_from_slice(mac);
    out.address_len = 20;
}
impl Endpoint for Packet {
    fn events(&mut self, _: &mut Stack) -> u32 {
        self.drain();
        4 | u32::from(!self.backlog.is_empty())
    }
    fn close(self: Box<Self>, stack: &mut Stack) {
        let _ = stack.api().device_socket().remove(self.id);
    }
    fn request(
        &mut self,
        engine: &mut Engine,
        req: &Message,
        out: &mut Message,
        data: &mut [u8],
    ) -> Result<Option<Box<dyn Endpoint>>, i32> {
        let addr = &req.address;
        let (index, protocol) = if req.address_len != 0 {
            if req.address_len < 20 || addr[..2] != [17, 0] {
                return Err(EINVAL);
            }
            (
                u32::from_ne_bytes(addr[4..8].try_into().unwrap()),
                u16::from_be_bytes([addr[2], addr[3]]),
            )
        } else {
            (self.index, self.protocol)
        };
        match req.op {
            7 => out.flags = self.events(engine.stack()),
            49 => self.bind(engine, index, protocol)?,
            51 => sockaddr(out, self.index, self.protocol, &self.mac, 0),
            44 => {
                self.send(
                    engine,
                    index,
                    if protocol != 0 {
                        protocol
                    } else {
                        self.protocol
                    },
                    addr,
                    data,
                )?;
                out.len = data.len() as u32;
            }
            45 => {
                self.drain();
                let (frame, snap) = self.backlog.front().ok_or(EAGAIN)?;
                let index = match &frame.device {
                    WeakDeviceId::Ethernet(_) => 2,
                    _ => 1,
                };
                let bytes = &frame.data;
                let kind = packet_type(bytes, self.mac);
                sockaddr(
                    out,
                    index,
                    u16::from_be_bytes([bytes[12], bytes[13]]),
                    &bytes[6..12],
                    kind,
                );
                let payload = if self.raw { &bytes[..] } else { &bytes[14..] };
                let payload = &payload[..*snap];
                let n = data.len().min(payload.len());
                data[..n].copy_from_slice(&payload[..n]);
                if n < payload.len() {
                    out.flags |= MSG_TRUNC as u32
                }
                out.len = if req.flags & MSG_TRUNC as u32 != 0 {
                    payload.len()
                } else {
                    n
                } as u32;
                if req.flags & MSG_PEEK as u32 == 0 {
                    self.used -= size(frame);
                    self.backlog.pop_front();
                }
            }
            54 => match (req.arg, req.flags) {
                (1, 26) => self.filter = Some(crate::filter::Filter::load(data)?),
                (1, 27) => {
                    self.filter.take().ok_or(libc::ENOENT)?;
                }
                (1, 8 | 33) if req.len >= 4 => {
                    self.limit = (crate::netlink::word(&req.data) as usize * 2).clamp(4096, 8388608)
                }
                _ => return Err(ENOPROTOOPT),
            },
            _ => return Err(EOPNOTSUPP),
        }
        Ok(None)
    }
}
