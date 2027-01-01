// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! The event sink for the host bindings context.
//!
//! Core emits a handful of distinct event types. They are funnelled into a
//! single [`HostEvent`] enum and queued for the application to drain through
//! [`crate::Stack::take_events`].

use net_types::ethernet::Mac;
use net_types::ip::{GenericOverIp, Ip, Ipv4, Ipv6};
use netstack3_base::EventContext;
use netstack3_core::IpExt;
use netstack3_core::device::{DeviceId, WeakDeviceId};
use netstack3_device::ethernet::{EthernetDeviceEvent, EthernetDeviceId, EthernetWeakDeviceId};
use netstack3_ip::device::IpDeviceEvent;
use netstack3_ip::nud;
use netstack3_ip::{IpLayerEvent, RouterAdvertisementEvent};

use crate::host::{HostBindingsCtx, HostInstant};

/// Every event core emits to bindings, wrapped in a single type.
#[derive(Debug, GenericOverIp)]
#[generic_over_ip()]
#[allow(missing_docs)]
pub enum HostEvent {
    IpDeviceIpv4(IpDeviceEvent<WeakDeviceId<HostBindingsCtx>, Ipv4, HostInstant>),
    IpDeviceIpv6(IpDeviceEvent<WeakDeviceId<HostBindingsCtx>, Ipv6, HostInstant>),
    IpLayerIpv4(IpLayerEvent<WeakDeviceId<HostBindingsCtx>, Ipv4>),
    IpLayerIpv6(IpLayerEvent<WeakDeviceId<HostBindingsCtx>, Ipv6>),
    NeighborIpv4(nud::Event<Mac, EthernetWeakDeviceId<HostBindingsCtx>, Ipv4, HostInstant>),
    NeighborIpv6(nud::Event<Mac, EthernetWeakDeviceId<HostBindingsCtx>, Ipv6, HostInstant>),
    RouterAdvertisement(RouterAdvertisementEvent<WeakDeviceId<HostBindingsCtx>>),
    EthernetDevice(EthernetDeviceEvent<EthernetWeakDeviceId<HostBindingsCtx>>),
}

impl<I: Ip> From<IpDeviceEvent<DeviceId<HostBindingsCtx>, I, HostInstant>> for HostEvent {
    fn from(e: IpDeviceEvent<DeviceId<HostBindingsCtx>, I, HostInstant>) -> HostEvent {
        let e = e.map_device(|d| d.downgrade());
        I::map_ip(e, HostEvent::IpDeviceIpv4, HostEvent::IpDeviceIpv6)
    }
}

impl<I: IpExt> From<IpLayerEvent<DeviceId<HostBindingsCtx>, I>> for HostEvent {
    fn from(e: IpLayerEvent<DeviceId<HostBindingsCtx>, I>) -> HostEvent {
        let e = e.map_device(|d| d.downgrade());
        I::map_ip(e, HostEvent::IpLayerIpv4, HostEvent::IpLayerIpv6)
    }
}

impl<I: Ip> From<nud::Event<Mac, EthernetDeviceId<HostBindingsCtx>, I, HostInstant>> for HostEvent {
    fn from(e: nud::Event<Mac, EthernetDeviceId<HostBindingsCtx>, I, HostInstant>) -> HostEvent {
        let e = e.map_device(|d| d.downgrade());
        I::map_ip(e, HostEvent::NeighborIpv4, HostEvent::NeighborIpv6)
    }
}

impl From<EthernetDeviceEvent<EthernetDeviceId<HostBindingsCtx>>> for HostEvent {
    fn from(e: EthernetDeviceEvent<EthernetDeviceId<HostBindingsCtx>>) -> HostEvent {
        HostEvent::EthernetDevice(e.map_device(|d| d.downgrade()))
    }
}

impl From<RouterAdvertisementEvent<DeviceId<HostBindingsCtx>>> for HostEvent {
    fn from(e: RouterAdvertisementEvent<DeviceId<HostBindingsCtx>>) -> HostEvent {
        HostEvent::RouterAdvertisement(e.map_device(|d| d.downgrade()))
    }
}

impl<T: Into<HostEvent>> EventContext<T> for HostBindingsCtx {
    fn on_event(&mut self, event: T) {
        self.with_inner_mut(|inner| inner.events.push_back(event.into()))
    }
}
