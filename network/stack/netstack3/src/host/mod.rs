// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! A production [`BindingsContext`] for hosted (std) environments.
//!
//! [`HostBindingsCtx`] supplies everything netstack3 core asks of its embedder:
//! a monotonic clock, a timer heap, a cryptographically secure RNG, an event
//! sink, frame egress, TCP buffers, and destruction notifiers. Drive it through
//! [`crate::Stack`] rather than calling into core directly.
//!
//! [`BindingsContext`]: netstack3_core::BindingsContext

mod device;
mod event;
mod notifier;
mod rng;
pub mod sockets;
pub mod tcp;
mod time;
mod timer;

use core::num::NonZeroUsize;
use core::ops::Deref;
use std::collections::VecDeque;
use std::sync::{Arc, Mutex};

use netstack3_base::{BufferSizeSettings, SettingsContext, TxMetadataBindingsTypes};
use netstack3_core::CoreTxMetadata;
use netstack3_core::device::DeviceId;
use netstack3_datagram::PendingDatagramSocketError;
use netstack3_device::loopback::LoopbackDeviceId;
use netstack3_icmp_echo::IcmpEchoSettings;
use netstack3_ip::IpRoutingBindingsTypes;
use netstack3_tcp::TcpSettings;
use netstack3_udp::UdpSettings;

pub use device::{HostDeviceIdentifier, HostDeviceState, SentFrame, SentFrameDevice};
pub use event::HostEvent;
pub use notifier::{HostLinkResolutionNotifier, HostNotifier, HostReferenceReceiver};
pub use rng::HostRng;
pub use tcp::{
    HostConnectionBuffers, HostReceiveBuffer, HostRing, HostSendBuffer, HostSendQueue,
    HostSocketWritableListener, HostTcpBuffers,
};
pub use time::{HostAtomicInstant, HostInstant};
pub use timer::{HostDispatchId, HostTimer, HostTimerHeap, Timer, TimerHeap};

/// A pending deferred resource removal.
///
/// Returns `true` once the resource has been reclaimed.
type DeferredRemoval = Box<dyn FnMut() -> bool + Send>;

/// The state every clone of a [`HostBindingsCtx`] shares.
pub(crate) struct HostBindingsCtxInner {
    pub(crate) socket_filter: Option<sockets::PacketFilter>,
    pub(crate) timers: HostTimerHeap,
    pub(crate) rng: HostRng,
    pub(crate) events: VecDeque<HostEvent>,
    pub(crate) sent_frames: VecDeque<SentFrame>,
    pub(crate) rx_available: Vec<LoopbackDeviceId<HostBindingsCtx>>,
    pub(crate) tx_available: Vec<DeviceId<HostBindingsCtx>>,
    pub(crate) socket_errors: VecDeque<PendingDatagramSocketError>,
    pub(crate) deferred: Vec<DeferredRemoval>,
}

impl core::fmt::Debug for HostBindingsCtxInner {
    fn fmt(&self, f: &mut core::fmt::Formatter<'_>) -> core::fmt::Result {
        let Self {
            socket_filter: _,
            timers,
            rng,
            events,
            sent_frames,
            rx_available,
            tx_available,
            socket_errors,
            deferred,
        } = self;
        f.debug_struct("HostBindingsCtxInner")
            .field("timers", timers)
            .field("rng", rng)
            .field("events", events)
            .field("sent_frames", sent_frames)
            .field("rx_available", rx_available)
            .field("tx_available", tx_available)
            .field("socket_errors", socket_errors)
            .field("deferred", &deferred.len())
            .finish()
    }
}

/// The bindings context for a host netstack.
///
/// Cloning yields another handle onto the same stack state, which is what core
/// expects: it clones the context freely and every clone must observe the same
/// timers, queues, and RNG.
#[derive(Clone, Debug)]
pub struct HostBindingsCtx(Arc<Mutex<HostBindingsCtxInner>>);

impl HostBindingsCtx {
    /// Returns a builder for a new context.
    pub fn builder() -> HostBindingsCtxBuilder {
        HostBindingsCtxBuilder::default()
    }

    pub(crate) fn with_inner<O>(&self, f: impl FnOnce(&HostBindingsCtxInner) -> O) -> O {
        let Self(inner) = self;
        f(&inner.lock().expect("host bindings ctx poisoned"))
    }

    pub(crate) fn with_inner_mut<O>(&self, f: impl FnOnce(&mut HostBindingsCtxInner) -> O) -> O {
        let Self(inner) = self;
        f(&mut inner.lock().expect("host bindings ctx poisoned"))
    }

    /// Removes and returns every frame core has handed to bindings to transmit.
    ///
    /// The queue is unbounded. A caller that never drains it grows memory
    /// without limit.
    pub fn take_sent_frames(&self) -> Vec<SentFrame> {
        self.with_inner_mut(|inner| inner.sent_frames.drain(..).collect())
    }

    /// Removes and returns every event core has emitted.
    ///
    /// The queue is unbounded. A caller that never drains it grows memory
    /// without limit; dropping events instead would hide state changes the
    /// caller cannot recover.
    pub fn take_events(&self) -> Vec<HostEvent> {
        self.with_inner_mut(|inner| inner.events.drain(..).collect())
    }

    /// Removes and returns every asynchronous datagram socket error.
    pub fn take_socket_errors(&self) -> Vec<PendingDatagramSocketError> {
        self.with_inner_mut(|inner| inner.socket_errors.drain(..).collect())
    }

    /// Returns the instant the earliest scheduled timer fires at.
    pub fn next_timer_deadline(&self) -> Option<HostInstant> {
        self.with_inner(|inner| inner.timers.next_deadline())
    }
}

/// Builds a [`HostBindingsCtx`].
#[derive(Default)]
pub struct HostBindingsCtxBuilder {
    rng_seed: Option<[u8; 32]>,
}

impl HostBindingsCtxBuilder {
    /// Seeds the stack RNG deterministically.
    ///
    /// Intended for reproducible tests. Leaving this unset draws entropy from
    /// the operating system, which is what a production stack must do.
    pub fn rng_seed(mut self, seed: [u8; 32]) -> Self {
        self.rng_seed = Some(seed);
        self
    }

    /// Builds the context.
    pub fn build(self) -> HostBindingsCtx {
        let Self { rng_seed } = self;
        let rng = match rng_seed {
            Some(seed) => HostRng::from_seed(seed),
            None => HostRng::from_os(),
        };
        HostBindingsCtx(Arc::new(Mutex::new(HostBindingsCtxInner {
            socket_filter: None,
            timers: HostTimerHeap::default(),
            rng,
            events: VecDeque::new(),
            sent_frames: VecDeque::new(),
            rx_available: Vec::new(),
            tx_available: Vec::new(),
            socket_errors: VecDeque::new(),
            deferred: Vec::new(),
        })))
    }
}

impl Default for HostBindingsCtx {
    fn default() -> Self {
        Self::builder().build()
    }
}

impl TxMetadataBindingsTypes for HostBindingsCtx {
    type TxMetadata = CoreTxMetadata<Self>;
}

impl IpRoutingBindingsTypes for HostBindingsCtx {
    // WHY: this crate exposes a single routing table, so the identifier carries
    // no information.
    type RoutingTableId = ();
}

/// Yields a settings value by value rather than by reference.
struct OwnedSettings<T>(T);

impl<T> Deref for OwnedSettings<T> {
    type Target = T;

    fn deref(&self) -> &T {
        let Self(settings) = self;
        settings
    }
}

// The settings surface is fixed at three types. Each is implemented separately
// rather than through a blanket impl over `T: Default`, because core's
// `testutils` feature carries its own blanket impl that would then overlap.
macro_rules! impl_default_settings {
    ($($settings:ty),* $(,)?) => {
        $(
            impl SettingsContext<$settings> for HostBindingsCtx {
                fn settings(&self) -> impl Deref<Target = $settings> + '_ {
                    OwnedSettings(<$settings>::default())
                }
            }
        )*
    };
}

impl_default_settings!(UdpSettings, IcmpEchoSettings);

/// The TCP buffer-size policy this crate applies.
///
/// `TcpSettings` has no production `Default`, so the policy is stated here.
/// The values match the Linux defaults for `net.ipv4.tcp_rmem` and
/// `net.ipv4.tcp_wmem`, which are well-tested for host workloads.
fn host_tcp_settings() -> TcpSettings {
    fn sizes(min: usize, default: usize, max: usize) -> BufferSizeSettings<NonZeroUsize> {
        let nonzero = |v: usize| NonZeroUsize::new(v).expect("buffer size must be non-zero");
        BufferSizeSettings::new(nonzero(min), nonzero(default), nonzero(max))
            .expect("buffer sizes must satisfy min <= default <= max")
    }
    TcpSettings {
        receive_buffer: sizes(4 * 1024, 128 * 1024, 6 * 1024 * 1024),
        send_buffer: sizes(4 * 1024, 16 * 1024, 4 * 1024 * 1024),
    }
}

impl SettingsContext<TcpSettings> for HostBindingsCtx {
    fn settings(&self) -> impl Deref<Target = TcpSettings> + '_ {
        OwnedSettings(host_tcp_settings())
    }
}

/// Fails the build if [`HostBindingsCtx`] stops satisfying core's contract.
const fn assert_bindings_context<BC: netstack3_core::BindingsContext>() {}
const _: () = assert_bindings_context::<HostBindingsCtx>();
