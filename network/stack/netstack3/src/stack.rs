// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! A netstack that owns its bindings context and pumps its own work queues.

use netstack3_base::{RngContext as _, WorkQueueReport};
use netstack3_core::device::{DeviceId, EthernetLinkDevice, PureIpDevice};
use netstack3_core::{CoreApi, StackState, StackStateBuilder};
use netstack3_datagram::PendingDatagramSocketError;
use netstack3_device::queue::BatchSize;
use netstack3_ip::device::IidSecret;

use crate::host::{HostBindingsCtx, HostEvent, HostInstant, SentFrame};

/// What one call to [`Stack::poll`] did, and when it next needs to run.
#[derive(Debug, Default, PartialEq, Eq)]
pub struct PollReport {
    /// The number of timers that fired.
    pub timers_fired: usize,
    /// The number of queued receive and transmit items handled.
    pub queue_items: usize,
    /// The number of frames waiting to be taken with
    /// [`Stack::take_sent_frames`].
    pub frames_ready: usize,
    /// The number of resources still pending deferred destruction.
    pub deferred_pending: usize,
    /// When the next timer is due, if any. A caller should not sleep past it.
    pub next_deadline: Option<HostInstant>,
}

/// A netstack3 stack with a host bindings context attached.
///
/// This owns both halves of the context pair that core needs, so a caller
/// supplies no clock, timer heap, or RNG of their own. Use [`Stack::api`] for
/// every configuration and socket operation, and call [`Stack::poll`] in the
/// event loop.
pub struct Stack {
    state: StackState<HostBindingsCtx>,
    bindings_ctx: HostBindingsCtx,
}

impl Stack {
    /// Creates a stack with default state and an OS-seeded RNG.
    pub fn new() -> Self {
        Self::with_state(HostBindingsCtx::builder().build(), |_builder| {})
    }

    /// Creates a stack from an explicit bindings context, letting `customize`
    /// adjust the state builder first.
    ///
    /// The SLAAC stable secret key is drawn from the context's RNG before
    /// `customize` runs, because core panics when it is left unset. A caller
    /// that wants a specific key sets it inside `customize`.
    pub fn with_state(
        mut bindings_ctx: HostBindingsCtx,
        customize: impl FnOnce(&mut StackStateBuilder),
    ) -> Self {
        let mut builder = StackStateBuilder::default();
        let secret = IidSecret::new_random(&mut bindings_ctx.rng());
        let _ipv6 = builder.ipv6_builder().slaac_stable_secret_key(secret);
        customize(&mut builder);
        let state = builder.build_with_ctx(&mut bindings_ctx);
        Self { state, bindings_ctx }
    }

    /// Returns the entry point for every core operation.
    pub fn api(&mut self) -> CoreApi<'_, &mut HostBindingsCtx> {
        let Self { state, bindings_ctx } = self;
        state.api(bindings_ctx)
    }

    /// Returns the bindings context.
    pub fn bindings_ctx(&self) -> &HostBindingsCtx {
        &self.bindings_ctx
    }

    /// Returns the current instant on the stack's clock.
    pub fn now(&self) -> HostInstant {
        HostInstant::now()
    }

    /// Returns when the next timer is due, if any.
    pub fn next_timer_deadline(&self) -> Option<HostInstant> {
        self.bindings_ctx.next_timer_deadline()
    }

    /// Fires every timer that is due, returning how many fired.
    pub fn run_ready_timers(&mut self) -> usize {
        let mut fired = 0;
        loop {
            // Re-read the clock each round so a slow handler does not starve a
            // timer that came due while it ran.
            let now = HostInstant::now();
            let Some((dispatch, timer)) =
                self.bindings_ctx.with_inner_mut(|inner| inner.timers.pop_expired(now))
            else {
                break fired;
            };
            self.api().handle_timer(dispatch, timer);
            fired += 1;
        }
    }

    /// Drains the device receive and transmit queues, returning how many items
    /// were handled.
    pub fn pump_queues(&mut self) -> usize {
        self.pump_rx_queues() + self.pump_tx_queues()
    }

    fn pump_rx_queues(&mut self) -> usize {
        let mut handled = 0;
        loop {
            let available =
                self.bindings_ctx.with_inner_mut(|inner| core::mem::take(&mut inner.rx_available));
            if available.is_empty() {
                break handled;
            }
            for device in available {
                loop {
                    handled += 1;
                    match self.api().receive_queue().handle_queued_frames(&device) {
                        WorkQueueReport::AllDone => break,
                        WorkQueueReport::Pending => (),
                    }
                }
            }
        }
    }

    fn pump_tx_queues(&mut self) -> usize {
        let mut handled = 0;
        loop {
            let available =
                self.bindings_ctx.with_inner_mut(|inner| core::mem::take(&mut inner.tx_available));
            if available.is_empty() {
                break handled;
            }
            for device in available {
                handled += self.transmit_device(&device);
            }
        }
    }

    /// Drains one device's transmit queue, returning how many batches ran.
    ///
    /// A device whose driver reports no buffers stops early; core requeues the
    /// frames and the next wakeup retries them.
    ///
    /// Loopback and blackhole devices are skipped. Core types their dequeue
    /// context as uninhabited and never installs a transmit queue for them, so
    /// there is nothing to drain and no way to call into one.
    fn transmit_device(&mut self, device: &DeviceId<HostBindingsCtx>) -> usize {
        let mut batches = 0;
        loop {
            batches += 1;
            let report = match device {
                DeviceId::Ethernet(device) => self
                    .api()
                    .transmit_queue::<EthernetLinkDevice>()
                    .transmit_queued_frames(device, BatchSize::default(), &mut ()),
                DeviceId::PureIp(device) => self
                    .api()
                    .transmit_queue::<PureIpDevice>()
                    .transmit_queued_frames(device, BatchSize::default(), &mut ()),
                DeviceId::Loopback(_) | DeviceId::Blackhole(_) => return batches,
            };
            match report {
                Ok(WorkQueueReport::AllDone) | Err(_) => break batches,
                Ok(WorkQueueReport::Pending) => (),
            }
        }
    }

    /// Reaps completed deferred resource removals, returning how many are still
    /// outstanding.
    pub fn pump_deferred_removals(&mut self) -> usize {
        self.bindings_ctx.with_inner_mut(|inner| {
            inner.deferred.retain_mut(|reclaimed| !reclaimed());
            inner.deferred.len()
        })
    }

    /// Runs one iteration of the stack's work: timers, queues, and cleanup.
    pub fn poll(&mut self) -> PollReport {
        let timers_fired = self.run_ready_timers();
        let queue_items = self.pump_queues();
        let deferred_pending = self.pump_deferred_removals();
        let frames_ready = self.bindings_ctx.with_inner(|inner| inner.sent_frames.len());
        PollReport {
            timers_fired,
            queue_items,
            frames_ready,
            deferred_pending,
            next_deadline: self.next_timer_deadline(),
        }
    }

    /// Removes and returns every frame the stack wants to put on the wire.
    pub fn take_sent_frames(&mut self) -> Vec<SentFrame> {
        self.bindings_ctx.take_sent_frames()
    }

    /// Removes and returns every event the stack has emitted.
    pub fn take_events(&mut self) -> Vec<HostEvent> {
        self.bindings_ctx.take_events()
    }

    /// Removes and returns every asynchronous datagram socket error.
    pub fn take_socket_errors(&mut self) -> Vec<PendingDatagramSocketError> {
        self.bindings_ctx.take_socket_errors()
    }
}

impl Default for Stack {
    fn default() -> Self {
        Self::new()
    }
}
