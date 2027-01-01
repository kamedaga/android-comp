// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Behavior tests for the host bindings context and the stack facade.

use core::num::NonZeroU8;
use core::time::Duration;

use net_types::UnicastAddr;
use net_types::ethernet::Mac;
use net_types::ip::{Ipv6, Mtu};
use netstack3_base::RngContext as _;
use netstack3_core::device::{
    DeviceId, EthernetCreationProperties, EthernetDeviceId, EthernetLinkDevice,
    MaxEthernetFrameSize, RecvEthernetFrameMeta,
};
use netstack3_core::device_socket::{Protocol, TargetDevice};
use netstack3_ip::RawMetric;
use netstack3_ip::device::{
    IpDeviceConfigurationUpdate, IpDeviceEvent, Ipv6DeviceConfigurationUpdate,
};
use packet::Buf;
use rand::RngCore as _;

use crate::Stack;
use crate::host::sockets::{ReceivedDeviceFrame, SocketQueue};
use crate::host::{
    HostBindingsCtx, HostDeviceIdentifier, HostDeviceState, HostEvent, HostInstant, SentFrame,
    SentFrameDevice, TimerHeap,
};

const METRIC: RawMetric = RawMetric(100);

/// Builds a stack with one Ethernet device that has IPv6 enabled and router
/// solicitations configured.
///
/// Router solicitation is the shortest path to real work: it schedules a core
/// timer and, when that timer fires, emits a real frame. Nothing here needs a
/// route, which the public API cannot install. See the crate docs.
fn soliciting_stack(mac: [u8; 6], name: &str) -> (Stack, EthernetDeviceId<HostBindingsCtx>) {
    let mut stack = Stack::new();
    let eth = stack.api().device::<EthernetLinkDevice>().add_device(
        HostDeviceIdentifier::new(name),
        EthernetCreationProperties {
            mac: UnicastAddr::new(Mac::new(mac)).expect("unicast mac"),
            max_frame_size: MaxEthernetFrameSize::from_mtu(Mtu::new(1500)).expect("valid mtu"),
            tx_offload_spec: Default::default(),
        },
        METRIC,
        HostDeviceState,
        Default::default(),
    );
    let device: DeviceId<_> = eth.clone().into();
    let _prev = stack
        .api()
        .device_ip::<Ipv6>()
        .update_configuration(
            &device,
            Ipv6DeviceConfigurationUpdate {
                max_router_solicitations: Some(NonZeroU8::new(2)),
                ip_config: IpDeviceConfigurationUpdate {
                    ip_enabled: Some(true),
                    gmp_enabled: Some(true),
                    ..Default::default()
                },
                ..Default::default()
            },
        )
        .expect("enable ipv6");
    (stack, eth)
}

/// Runs `stack` until a timer fires or `budget` elapses.
fn poll_until_timer(stack: &mut Stack, budget: Duration) -> usize {
    let deadline = std::time::Instant::now() + budget;
    loop {
        let report = stack.poll();
        if report.timers_fired > 0 {
            return report.timers_fired;
        }
        if std::time::Instant::now() >= deadline {
            return 0;
        }
        std::thread::sleep(Duration::from_millis(5));
    }
}

#[test]
fn timer_heap_pops_in_deadline_order() {
    let mut heap = TimerHeap::<&'static str>::default();
    let base = HostInstant::now();
    let at = |ms: u64| HostInstant::from(base.into_std() + Duration::from_millis(ms));

    let long = heap.new_timer("long");
    let short = heap.new_timer("short");
    let middle = heap.new_timer("middle");
    assert_eq!(heap.schedule(at(30), &long), None);
    assert_eq!(heap.schedule(at(10), &short), None);
    assert_eq!(heap.schedule(at(20), &middle), None);

    assert_eq!(heap.next_deadline(), Some(at(10)), "the earliest timer sets the deadline");
    assert_eq!(heap.pop_expired(at(5)), None, "nothing is due yet");

    let mut fired = Vec::new();
    while let Some((dispatch, _unique)) = heap.pop_expired(at(100)) {
        fired.push(dispatch);
    }
    assert_eq!(fired, ["short", "middle", "long"]);
    assert_eq!(heap.next_deadline(), None);
}

#[test]
fn timer_heap_reschedule_reports_previous_and_replaces() {
    let mut heap = TimerHeap::<&'static str>::default();
    let base = HostInstant::now();
    let at = |ms: u64| HostInstant::from(base.into_std() + Duration::from_millis(ms));

    let timer = heap.new_timer("only");
    assert_eq!(heap.schedule(at(10), &timer), None);
    assert_eq!(heap.schedule(at(50), &timer), Some(at(10)), "rescheduling reports the old instant");
    assert_eq!(heap.scheduled_instant(timer.unique_id()), Some(at(50)));

    assert_eq!(heap.pop_expired(at(20)), None, "the timer moved past this instant");
    assert!(heap.pop_expired(at(60)).is_some());
    assert_eq!(heap.pop_expired(at(60)), None, "a timer fires once");
}

#[test]
fn timer_heap_cancel_removes_only_that_timer() {
    let mut heap = TimerHeap::<&'static str>::default();
    let base = HostInstant::now();
    let at = |ms: u64| HostInstant::from(base.into_std() + Duration::from_millis(ms));

    let early = heap.new_timer("early");
    let late = heap.new_timer("late");
    assert_eq!(heap.schedule(at(10), &early), None);
    assert_eq!(heap.schedule(at(20), &late), None);

    assert_eq!(heap.cancel(early.unique_id()), Some(at(10)));
    assert_eq!(heap.cancel(early.unique_id()), None, "cancelling twice reports nothing");
    assert_eq!(heap.scheduled_instant(early.unique_id()), None);

    let mut fired = Vec::new();
    while let Some((dispatch, _unique)) = heap.pop_expired(at(100)) {
        fired.push(dispatch);
    }
    assert_eq!(fired, ["late"]);
}

#[test]
fn stack_fires_real_core_timers_and_emits_a_frame() {
    let (mut stack, _eth) = soliciting_stack([0x02, 0, 0, 0, 0, 1], "solicit0");

    let report = stack.poll();
    assert_eq!(report.timers_fired, 0, "nothing is due immediately");
    assert!(report.next_deadline.is_some(), "enabling ipv6 schedules a core timer");
    assert_eq!(stack.take_sent_frames().len(), 0, "no frame before the timer fires");

    let fired = poll_until_timer(&mut stack, Duration::from_secs(5));
    assert!(fired > 0, "the router solicitation timer fires");

    let frames = stack.take_sent_frames();
    assert_eq!(frames.len(), 1, "the fired timer emits one frame: {frames:?}");
    let SentFrame { device, data } = frames.into_iter().next().expect("one frame");
    assert!(matches!(device, SentFrameDevice::Ethernet(_)));
    assert!(data.len() > 14, "the frame carries an ethernet header and a payload");
}

#[test]
fn a_frame_from_one_stack_is_delivered_to_another() {
    let (mut sender, _sender_eth) = soliciting_stack([0x02, 0, 0, 0, 0, 1], "sender0");
    let (mut receiver, receiver_eth) = soliciting_stack([0x02, 0, 0, 0, 0, 2], "receiver0");

    // A device socket observing every protocol on the receiving device is the
    // narrowest observable proof that a frame crossed the link layer.
    let inbox = SocketQueue::<ReceivedDeviceFrame>::default();
    let socket = receiver.api().device_socket().create(inbox.clone());
    receiver.api().device_socket().set_device_and_protocol(
        &socket,
        TargetDevice::SpecificDevice(&receiver_eth.clone().into()),
        Protocol::All,
    );

    assert!(
        poll_until_timer(&mut sender, Duration::from_secs(5)) > 0,
        "the sender's solicitation timer fires"
    );
    // Let the receiver emit its own solicitation first; device sockets see
    // egress as well as ingress, so its own frame would otherwise be counted.
    assert!(
        poll_until_timer(&mut receiver, Duration::from_secs(5)) > 0,
        "the receiver's solicitation timer fires"
    );
    let _own = inbox.drain();
    let _own_frames = receiver.take_sent_frames();

    let frames = sender.take_sent_frames();
    assert_eq!(frames.len(), 1);
    let sent = frames[0].data.clone();

    for SentFrame { device: _, data } in frames {
        receiver.api().device::<EthernetLinkDevice>().receive_frame(
            RecvEthernetFrameMeta {
                device_id: receiver_eth.clone(),
                parsing_context: Default::default(),
            },
            Buf::new(data, ..),
        );
    }
    let _report = receiver.poll();

    let delivered = inbox.drain();
    assert_eq!(delivered.len(), 1, "the frame is delivered once: {delivered:?}");
    assert_eq!(delivered[0].data, sent, "the delivered bytes are the bytes sent");
}

#[test]
fn rng_differs_per_stack_and_reproduces_from_a_seed() {
    let mut first = HostBindingsCtx::builder().build();
    let mut second = HostBindingsCtx::builder().build();
    assert_ne!(
        first.rng().next_u64(),
        second.rng().next_u64(),
        "two stacks must not share an RNG stream"
    );

    let mut a = HostBindingsCtx::builder().rng_seed([7; 32]).build();
    let mut b = HostBindingsCtx::builder().rng_seed([7; 32]).build();
    let a: Vec<u64> = (0..4).map(|_| a.rng().next_u64()).collect();
    let b: Vec<u64> = (0..4).map(|_| b.rng().next_u64()).collect();
    assert_eq!(a, b, "an explicit seed must reproduce the stream");
}

#[test]
fn device_setup_emits_events_and_drains() {
    let (mut stack, _eth) = soliciting_stack([0x02, 0, 0, 0, 0, 1], "events0");

    let events = stack.take_events();
    assert!(
        events.iter().any(|e| matches!(
            e,
            HostEvent::IpDeviceIpv6(IpDeviceEvent::EnabledChanged { ip_enabled: true, .. })
        )),
        "enabling the device is reported: {events:?}"
    );
    assert!(stack.take_events().is_empty(), "a second drain yields nothing");
}
