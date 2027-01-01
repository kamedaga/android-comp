// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! The netstack3 network stack, in one crate.
//!
//! This crate does two jobs. It is a big tent: every netstack3 library crate is
//! re-exported as a module here, so a caller adds `netstack3` and nothing else.
//! It is also batteries-included: [`HostBindingsCtx`] is a working
//! [`BindingsContext`] for hosted environments, and [`Stack`] owns it and pumps
//! the stack's timers and device queues. Callers write no clock, timer heap, or
//! RNG of their own.
//!
//! ```no_run
//! use netstack3::device::ethernet::{EthernetCreationProperties, EthernetLinkDevice};
//! use netstack3::device::ethernet::MaxEthernetFrameSize;
//! use netstack3::net_types::ethernet::Mac;
//! use netstack3::net_types::ip::Mtu;
//! use netstack3::net_types::UnicastAddr;
//! use netstack3::{HostDeviceIdentifier, HostDeviceState, RawMetric, Stack};
//!
//! let mut stack = Stack::new();
//! let device = stack.api().device::<EthernetLinkDevice>().add_device(
//!     HostDeviceIdentifier::new("eth0"),
//!     EthernetCreationProperties {
//!         mac: UnicastAddr::new(Mac::new([0x02, 0, 0, 0, 0, 1])).unwrap(),
//!         max_frame_size: MaxEthernetFrameSize::from_mtu(Mtu::new(1500)).unwrap(),
//!         tx_offload_spec: Default::default(),
//!     },
//!     RawMetric(100),
//!     HostDeviceState,
//!     Default::default(),
//! );
//! let _ = &device;
//!
//! loop {
//!     let report = stack.poll();
//!     for frame in stack.take_sent_frames() {
//!         // Write `frame.data` to the wire.
//!         let _ = &frame;
//!     }
//!     // Sleep until `report.next_deadline` or until the link has a frame.
//!     let _ = report.next_deadline;
//! #   break;
//! }
//! ```
//!
//! # Limitation: installing routes
//!
//! Routes cannot be installed through the published API. The only mutating
//! entry point is `netstack3_ip`'s `RoutesApi::set_routes`, and its parameter
//! type `EntryAndGeneration` is not exported from that crate, so no value of it
//! can be constructed outside the crate. Until `netstack3-ip` exports
//! `EntryAndGeneration`, traffic that needs a route lookup, which is all
//! forwarded and most locally originated traffic, cannot be sent. Everything
//! that does not consult the route table works: device management, addressing,
//! neighbor entries, timers, device sockets, and frame ingress and egress.
#![deny(missing_docs)]
// Core's context traits nest deeply enough that auto-trait resolution exceeds
// the default limit while proving `Send` for socket state.
#![recursion_limit = "256"]

pub mod host;
pub mod stack;

#[cfg(test)]
mod tests;

pub use netstack3_base as base;
pub use netstack3_core as core_stack;
pub use netstack3_datagram as datagram;
pub use netstack3_device as device;
pub use netstack3_filter as filter;
pub use netstack3_hashmap as hashmap;
pub use netstack3_icmp_echo as icmp_echo;
pub use netstack3_ip as ip;
pub use netstack3_sync as sync;
pub use netstack3_tcp as tcp;
pub use netstack3_trace as trace;
pub use netstack3_udp as udp;
pub use {net_types, packet, packet_formats};

pub use host::{
    HostBindingsCtx, HostBindingsCtxBuilder, HostDeviceIdentifier, HostDeviceState, HostEvent,
    HostInstant, HostRng, SentFrame, SentFrameDevice,
};
pub use stack::{PollReport, Stack};

// The names a caller reaches for first, lifted to the crate root.
pub use netstack3_base::{Counter, WorkQueueReport};
pub use netstack3_core::{
    BindingsContext, BindingsTypes, CoreApi, CoreCtx, CtxPair, Inspector, IpExt, StackState,
    StackStateBuilder, TimerId,
};
pub use netstack3_ip::RawMetric;
