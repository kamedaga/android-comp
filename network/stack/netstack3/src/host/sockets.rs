// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Datagram, raw, and device socket delivery for the host bindings context.
//!
//! Every delivery path queues into per-socket state the application owns, so
//! nothing core hands to bindings is dropped on the floor.

use core::fmt::Debug;
use std::collections::VecDeque;
use std::sync::{Arc, Mutex};

use net_types::ip::{Ip, IpVersion};
use netstack3_base::{MarkDomain, Marks};
use netstack3_core::IpExt;
use netstack3_core::device::{DeviceId, WeakDeviceId};
use netstack3_datagram::PendingDatagramSocketError;
use netstack3_device::socket::{
    DeviceSocketBindingsContext, DeviceSocketTypes, Frame, ReceiveFrameError, SocketId,
};
use netstack3_filter::{
    FilterIpExt, FilterIpPacket, SocketEgressFilterResult, SocketInfo, SocketIngressFilterResult,
    SocketOpsFilter, SocketOpsFilterBindingContext,
};
use netstack3_icmp_echo::{
    IcmpEchoBindingsContext, IcmpEchoBindingsTypes, IcmpSocketId, ReceiveIcmpEchoError,
};
use netstack3_ip::MarksBindingsContext;
use netstack3_ip::raw::{
    RawIpSocketId, RawIpSocketsBindingsContext, RawIpSocketsBindingsTypes, ReceivePacketError,
};
use netstack3_udp::{
    ReceiveUdpError, UdpBindingsTypes, UdpPacketMeta, UdpReceiveBindingsContext, UdpSocketId,
};
use packet::{BufferMut, FragmentedByteSlice};
use packet_formats::ip::IpPacket as _;
use zerocopy::SplitByteSlice;

use crate::host::tcp::HostSocketWritableListener;
use crate::host::{HostBindingsCtx, HostDeviceIdentifier};

/// A queue of items delivered to one socket.
///
/// Cloning shares the queue, which is how core and the application both reach
/// it.
#[derive(Debug)]
pub struct SocketQueue<T>(Arc<Mutex<VecDeque<T>>>);

impl<T> Clone for SocketQueue<T> {
    fn clone(&self) -> Self {
        let Self(queue) = self;
        Self(Arc::clone(queue))
    }
}

impl<T> Default for SocketQueue<T> {
    fn default() -> Self {
        Self(Arc::new(Mutex::new(VecDeque::new())))
    }
}

impl<T> SocketQueue<T> {
    fn push(&self, item: T) {
        let Self(queue) = self;
        queue.lock().expect("socket queue poisoned").push_back(item)
    }

    /// Removes and returns the oldest item.
    pub fn pop(&self) -> Option<T> {
        let Self(queue) = self;
        queue.lock().expect("socket queue poisoned").pop_front()
    }

    /// Removes and returns every queued item.
    pub fn drain(&self) -> Vec<T> {
        let Self(queue) = self;
        queue.lock().expect("socket queue poisoned").drain(..).collect()
    }

    /// Returns the number of queued items.
    pub fn len(&self) -> usize {
        let Self(queue) = self;
        queue.lock().expect("socket queue poisoned").len()
    }

    /// Returns whether the queue is empty.
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }
}

/// A UDP datagram delivered to a socket.
#[derive(Debug)]
pub struct ReceivedUdp<I: Ip> {
    /// The device the datagram arrived on.
    pub device: HostDeviceIdentifier,
    /// Addressing metadata for the datagram.
    pub meta: UdpPacketMeta<I>,
    /// The datagram payload.
    pub body: Vec<u8>,
}

/// An ICMP echo reply delivered to a socket.
#[derive(Debug)]
pub struct ReceivedIcmpEcho<I: Ip> {
    /// The source address of the reply.
    pub src_ip: I::Addr,
    /// The destination address of the reply.
    pub dst_ip: I::Addr,
    /// The echo identifier of the reply.
    pub id: u16,
    /// The echo payload.
    pub body: Vec<u8>,
}

/// An IP packet delivered to a raw socket.
#[derive(Debug)]
pub struct ReceivedRawIpPacket<I: Ip> {
    /// The source address of the packet.
    pub src_ip: I::Addr,
    /// The destination address of the packet.
    pub dst_ip: I::Addr,
    /// The transport payload of the packet.
    pub body: Vec<u8>,
}

/// A link-layer frame delivered to a device socket.
#[derive(Debug)]
pub struct ReceivedDeviceFrame {
    /// The device the frame arrived on.
    pub device: WeakDeviceId<HostBindingsCtx>,
    /// The raw frame, including its link-layer header.
    pub data: Vec<u8>,
}

impl UdpBindingsTypes for HostBindingsCtx {
    type ExternalData<I: Ip> = SocketQueue<ReceivedUdp<I>>;
    type SocketWritableListener = HostSocketWritableListener;
}

impl<I: IpExt> UdpReceiveBindingsContext<I, DeviceId<Self>> for HostBindingsCtx {
    fn receive_udp(
        &mut self,
        id: &UdpSocketId<I, WeakDeviceId<Self>, Self>,
        device_id: &DeviceId<Self>,
        meta: UdpPacketMeta<I>,
        body: &[u8],
    ) -> Result<(), ReceiveUdpError> {
        id.external_data().push(ReceivedUdp {
            device: device_id.bindings_id().clone(),
            meta,
            body: body.to_vec(),
        });
        Ok(())
    }

    fn on_socket_error(
        &mut self,
        _id: &UdpSocketId<I, WeakDeviceId<Self>, Self>,
        err: PendingDatagramSocketError,
    ) {
        self.with_inner_mut(|inner| inner.socket_errors.push_back(err))
    }
}

impl IcmpEchoBindingsTypes for HostBindingsCtx {
    type ExternalData<I: Ip> = SocketQueue<ReceivedIcmpEcho<I>>;
    type SocketWritableListener = HostSocketWritableListener;
}

impl<I: IpExt> IcmpEchoBindingsContext<I, DeviceId<Self>> for HostBindingsCtx {
    fn receive_icmp_echo_reply<B: BufferMut>(
        &mut self,
        conn: &IcmpSocketId<I, WeakDeviceId<Self>, Self>,
        _device: &DeviceId<Self>,
        src_ip: I::Addr,
        dst_ip: I::Addr,
        id: u16,
        data: B,
    ) -> Result<(), ReceiveIcmpEchoError> {
        conn.external_data().push(ReceivedIcmpEcho {
            src_ip,
            dst_ip,
            id,
            body: data.as_ref().to_vec(),
        });
        Ok(())
    }
}

impl RawIpSocketsBindingsTypes for HostBindingsCtx {
    type RawIpSocketState<I: Ip> = SocketQueue<ReceivedRawIpPacket<I>>;
}

impl<I: IpExt> RawIpSocketsBindingsContext<I, DeviceId<Self>> for HostBindingsCtx {
    fn receive_packet<B: SplitByteSlice>(
        &self,
        socket: &RawIpSocketId<I, WeakDeviceId<Self>, Self>,
        packet: &I::Packet<B>,
        _device: &DeviceId<Self>,
    ) -> Result<(), ReceivePacketError> {
        socket.external_state().push(ReceivedRawIpPacket {
            src_ip: packet.src_ip(),
            dst_ip: packet.dst_ip(),
            body: packet.body().to_vec(),
        });
        Ok(())
    }
}

impl DeviceSocketTypes for HostBindingsCtx {
    type SocketState<D: Send + Sync + Debug> = SocketQueue<ReceivedDeviceFrame>;
}

impl DeviceSocketBindingsContext<DeviceId<Self>> for HostBindingsCtx {
    fn receive_frame(
        &self,
        socket_id: &SocketId<Self>,
        device: &DeviceId<Self>,
        _frame: Frame<&[u8]>,
        raw_frame: &[u8],
    ) -> Result<(), ReceiveFrameError> {
        socket_id
            .socket_state()
            .push(ReceivedDeviceFrame { device: device.downgrade(), data: raw_frame.to_vec() });
        Ok(())
    }
}

/// A packet at the socket filter hook. Egress serializers may expose just
/// the headers. The total size always includes the payload.
pub struct SocketPacket<'a> {
    /// True for packets delivered to this socket.
    pub incoming: bool,
    /// IP bytes available for inspection.
    pub bytes: &'a [u8],
    /// IP datagram length.
    pub size: usize,
    /// Interface selected by the stack.
    pub device: &'a DeviceId<HostBindingsCtx>,
    /// Transport and socket cookie.
    pub info: SocketInfo,
    /// Socket marks.
    pub marks: &'a Marks,
}

/// Return true to pass the packet to the next layer.
pub type PacketFilter = fn(SocketPacket<'_>) -> bool;

impl HostBindingsCtx {
    /// Install a socket operations filter for this stack only.
    pub fn set_socket_filter(&self, filter: Option<PacketFilter>) {
        self.with_inner_mut(|state| state.socket_filter = filter);
    }
}

struct HostSocketOpsFilter(Option<PacketFilter>);

impl SocketOpsFilter<DeviceId<HostBindingsCtx>> for HostSocketOpsFilter {
    fn on_egress<I: FilterIpExt, P: FilterIpPacket<I>>(
        &self,
        packet: &P,
        device: &DeviceId<HostBindingsCtx>,
        info: SocketInfo,
        marks: &Marks,
    ) -> SocketEgressFilterResult {
        use packet::PartialSerializeResult;
        let pass = SocketEgressFilterResult::Pass { congestion: false };
        let drop = SocketEgressFilterResult::Drop { congestion: false };
        let Some(filter) = self.0 else { return pass };
        let mut context = netstack3_base::NetworkSerializationContext::default();
        let Ok(data) = packet.partial_serialize(&mut context, packet::new_buf_vec) else {
            return drop;
        };
        let (bytes, size) = match &data {
            PartialSerializeResult::Slice(s) => (*s, s.len()),
            PartialSerializeResult::NewBuffer { buffer, total_size } => (buffer.as_ref(), *total_size),
        };
        if filter(SocketPacket { incoming: false, bytes, size, device, info, marks }) {
            pass
        } else {
            drop
        }
    }

    fn on_ingress(
        &self,
        _ip_version: IpVersion,
        packet: FragmentedByteSlice<'_, &[u8]>,
        _header_len: usize,
        device: &DeviceId<HostBindingsCtx>,
        info: SocketInfo,
        marks: &Marks,
    ) -> SocketIngressFilterResult {
        use SocketIngressFilterResult::{Accept, Drop};
        let Some(filter) = self.0 else { return Accept };
        let size = packet.len();
        let mut fragments = packet.iter_fragments();
        let first = fragments.next().unwrap_or_default();
        let mut collected;
        let bytes = if first.len() == size {
            first
        } else {
            collected = Vec::with_capacity(size);
            collected.extend_from_slice(first);
            for fragment in fragments {
                collected.extend_from_slice(fragment);
            }
            &collected
        };
        if filter(SocketPacket { incoming: true, bytes, size, device, info, marks }) {
            Accept
        } else {
            Drop
        }
    }
}

impl SocketOpsFilterBindingContext<DeviceId<Self>> for HostBindingsCtx {
    fn socket_ops_filter(&self) -> impl SocketOpsFilter<DeviceId<Self>> {
        HostSocketOpsFilter(self.with_inner(|state| state.socket_filter))
    }
}

impl MarksBindingsContext for HostBindingsCtx {
    // WHY: this crate applies no packet marks of its own. Copying marks a
    // caller never set would silently change routing and filtering decisions.
    fn marks_to_keep_on_egress() -> &'static [MarkDomain] {
        &[]
    }

    fn marks_to_set_on_ingress() -> &'static [MarkDomain] {
        &[]
    }
}
