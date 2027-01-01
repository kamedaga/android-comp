// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Device-layer state, frame egress, and queue wakeups for the host bindings
//! context.

use core::fmt::{self, Display};
use core::num::NonZeroU64;
use core::sync::atomic::{AtomicU64, Ordering};

use net_types::ip::IpVersion;
use netstack3_base::{ChecksumOffloadResult, MatcherBindingsTypes};
use netstack3_device::ethernet::{EthernetDeviceId, EthernetWeakDeviceId};
use netstack3_device::loopback::LoopbackDeviceId;
use netstack3_device::pure_ip::{PureIpDeviceId, PureIpWeakDeviceId};
use netstack3_device::queue::{
    BufVecU8Allocator, ReceiveQueueBindingsContext, TransmitQueueBindingsContext,
};
use netstack3_device::{
    DeviceBufferBindingsTypes, DeviceClassMatcher, DeviceId, DeviceIdAndNameMatcher,
    DeviceLayerEventDispatcher, DeviceLayerStateTypes, DeviceSendFrameError,
};
use packet::Buf;

use crate::host::HostBindingsCtx;

/// The next identifier handed out by [`HostDeviceIdentifier::default`].
///
/// Starts at 1 because device identifiers are `NonZeroU64`.
static NEXT_DEVICE_ID: AtomicU64 = AtomicU64::new(1);

/// An opaque identifier for a device installed in the stack.
///
/// Carries both the numeric identifier and the interface name so that filtering
/// and routing rules can match on either.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct HostDeviceIdentifier {
    id: NonZeroU64,
    name: String,
}

impl HostDeviceIdentifier {
    /// Creates an identifier with a freshly allocated id and the given `name`.
    pub fn new(name: impl Into<String>) -> Self {
        Self { id: Self::next_id(), name: name.into() }
    }

    /// Returns the numeric identifier.
    pub fn id(&self) -> NonZeroU64 {
        self.id
    }

    /// Returns the interface name.
    pub fn name(&self) -> &str {
        &self.name
    }

    fn next_id() -> NonZeroU64 {
        let id = NEXT_DEVICE_ID.fetch_add(1, Ordering::Relaxed);
        NonZeroU64::new(id).expect("device identifier counter wrapped to zero")
    }
}

impl Default for HostDeviceIdentifier {
    fn default() -> Self {
        let id = Self::next_id();
        Self { id, name: format!("if{id}") }
    }
}

impl Display for HostDeviceIdentifier {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let Self { id, name } = self;
        write!(f, "{name}({id})")
    }
}

impl DeviceIdAndNameMatcher for HostDeviceIdentifier {
    fn id_matches(&self, id: &NonZeroU64) -> bool {
        self.id == *id
    }

    fn name_matches(&self, name: &str) -> bool {
        self.name == name
    }
}

/// The bindings state this crate attaches to every device.
///
/// This crate keeps no per-device bindings data; callers that need some write
/// their own bindings context.
#[derive(Copy, Clone, Debug, Default, PartialEq, Eq)]
pub struct HostDeviceState;

impl DeviceClassMatcher<()> for HostDeviceState {
    // WHY: this crate exposes exactly one device class, the unit class, so
    // every device is a member of it.
    fn device_class_matches(&self, (): &()) -> bool {
        true
    }
}

/// The device a [`SentFrame`] left the stack through.
#[derive(Debug)]
pub enum SentFrameDevice {
    /// An Ethernet device. The frame includes its Ethernet header.
    Ethernet(EthernetWeakDeviceId<HostBindingsCtx>),
    /// A pure IP device. The frame is a bare IP packet of `version`.
    PureIp {
        /// The device the packet was sent through.
        device: PureIpWeakDeviceId<HostBindingsCtx>,
        /// The IP version of the packet.
        version: IpVersion,
    },
}

/// A frame core handed to bindings to put on the wire.
#[derive(Debug)]
pub struct SentFrame {
    /// The device the frame was sent through.
    pub device: SentFrameDevice,
    /// The serialized frame.
    pub data: Vec<u8>,
}

impl MatcherBindingsTypes for HostBindingsCtx {
    type DeviceClass = ();
    // WHY: this crate installs no bindings-defined packet matchers, so the
    // matcher type is uninhabited and the filter engine can never call one.
    type BindingsPacketMatcher = core::convert::Infallible;
}

impl DeviceLayerStateTypes for HostBindingsCtx {
    type LoopbackDeviceState = HostDeviceState;
    type EthernetDeviceState = HostDeviceState;
    type PureIpDeviceState = HostDeviceState;
    type BlackholeDeviceState = HostDeviceState;
    type DeviceIdentifier = HostDeviceIdentifier;
}

impl DeviceBufferBindingsTypes for HostBindingsCtx {
    type TxBuffer = Buf<Vec<u8>>;
    type TxAllocator = BufVecU8Allocator;
}

impl ReceiveQueueBindingsContext<LoopbackDeviceId<Self>> for HostBindingsCtx {
    fn wake_rx_task(&mut self, device: &LoopbackDeviceId<Self>) {
        self.with_inner_mut(|inner| inner.rx_available.push(device.clone()))
    }
}

impl<D: Clone + Into<DeviceId<Self>>> TransmitQueueBindingsContext<D> for HostBindingsCtx {
    fn wake_tx_task(&mut self, device: &D) {
        self.with_inner_mut(|inner| inner.tx_available.push(device.clone().into()))
    }
}

impl DeviceLayerEventDispatcher for HostBindingsCtx {
    type DequeueContext = ();

    fn send_ethernet_frame(
        &mut self,
        device: &EthernetDeviceId<Self>,
        frame: Self::TxBuffer,
        _dequeue_context: Option<&mut Self::DequeueContext>,
        _csum_offload: Option<ChecksumOffloadResult>,
    ) -> Result<(), DeviceSendFrameError> {
        let frame = SentFrame {
            device: SentFrameDevice::Ethernet(device.downgrade()),
            data: frame.into_inner(),
        };
        self.with_inner_mut(|inner| inner.sent_frames.push_back(frame));
        Ok(())
    }

    fn send_ip_packet(
        &mut self,
        device: &PureIpDeviceId<Self>,
        packet: Self::TxBuffer,
        ip_version: IpVersion,
        _dequeue_context: Option<&mut Self::DequeueContext>,
        _csum_offload: Option<ChecksumOffloadResult>,
    ) -> Result<(), DeviceSendFrameError> {
        let frame = SentFrame {
            device: SentFrameDevice::PureIp { device: device.downgrade(), version: ip_version },
            data: packet.into_inner(),
        };
        self.with_inner_mut(|inner| inner.sent_frames.push_back(frame));
        Ok(())
    }
}
