// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! A real-clock timer heap for the host bindings context.

use core::cmp::Ordering as CmpOrdering;
use std::collections::BinaryHeap;

use netstack3_base::{TimerBindingsTypes, TimerContext};
use netstack3_core::TimerId;

use crate::host::{HostBindingsCtx, HostInstant};

/// A dispatch identifier handed back to core when a timer fires.
pub type HostDispatchId = TimerId<HostBindingsCtx>;

/// A handle to a timer owned by core and scheduled by [`TimerHeap`].
#[derive(Debug)]
pub struct Timer<D> {
    unique_id: u64,
    dispatch_id: D,
}

impl<D> Timer<D> {
    /// Returns the dispatch identifier this timer fires with.
    pub fn dispatch_id(&self) -> &D {
        &self.dispatch_id
    }

    /// Returns the identifier that distinguishes this timer from every other
    /// timer created by the same heap.
    pub fn unique_id(&self) -> u64 {
        self.unique_id
    }
}

/// The timer handle this crate's bindings context hands to core.
pub type HostTimer = Timer<HostDispatchId>;

/// The timer heap this crate's bindings context drives.
pub type HostTimerHeap = TimerHeap<HostDispatchId>;

/// An entry in the scheduling heap.
#[derive(Debug)]
struct Scheduled<D> {
    at: HostInstant,
    unique_id: u64,
    dispatch_id: D,
}

impl<D> PartialEq for Scheduled<D> {
    fn eq(&self, other: &Self) -> bool {
        self.cmp(other) == CmpOrdering::Equal
    }
}

impl<D> Eq for Scheduled<D> {}

impl<D> Ord for Scheduled<D> {
    // WHY: `BinaryHeap` is a max-heap, but timers must fire earliest-first.
    // Reversing the instant comparison turns it into the min-heap we need. The
    // `unique_id` tie-break is also reversed so that, among timers due at the
    // same instant, the one created first pops first.
    fn cmp(&self, other: &Self) -> CmpOrdering {
        other.at.cmp(&self.at).then_with(|| other.unique_id.cmp(&self.unique_id))
    }
}

impl<D> PartialOrd for Scheduled<D> {
    fn partial_cmp(&self, other: &Self) -> Option<CmpOrdering> {
        Some(self.cmp(other))
    }
}

/// A min-heap of scheduled timers keyed by firing instant.
///
/// Generic over the dispatch identifier so the ordering and cancellation
/// behavior can be exercised without constructing a core timer id.
#[derive(Debug)]
pub struct TimerHeap<D> {
    heap: BinaryHeap<Scheduled<D>>,
    next_unique_id: u64,
}

impl<D> Default for TimerHeap<D> {
    fn default() -> Self {
        Self { heap: BinaryHeap::new(), next_unique_id: 0 }
    }
}

impl<D: Clone> TimerHeap<D> {
    /// Creates a new timer that dispatches `dispatch_id` when it fires.
    ///
    /// The timer is not scheduled until [`TimerHeap::schedule`] is called.
    pub fn new_timer(&mut self, dispatch_id: D) -> Timer<D> {
        let unique_id = self.next_unique_id;
        self.next_unique_id += 1;
        Timer { unique_id, dispatch_id }
    }

    /// Schedules `timer` to fire at `at`, returning the instant it was
    /// previously scheduled for.
    pub fn schedule(&mut self, at: HostInstant, timer: &Timer<D>) -> Option<HostInstant> {
        let previous = self.cancel(timer.unique_id);
        self.heap.push(Scheduled {
            at,
            unique_id: timer.unique_id,
            dispatch_id: timer.dispatch_id.clone(),
        });
        previous
    }

    /// Cancels the timer with `unique_id`, returning the instant it was
    /// scheduled for.
    pub fn cancel(&mut self, unique_id: u64) -> Option<HostInstant> {
        // Both passes are linear, which is acceptable: timer cancellation is
        // not on a per-packet path.
        let previous = self.heap.iter().find(|s| s.unique_id == unique_id).map(|s| s.at)?;
        self.heap.retain(|s| s.unique_id != unique_id);
        Some(previous)
    }

    /// Returns the instant the timer with `unique_id` is scheduled for.
    pub fn scheduled_instant(&self, unique_id: u64) -> Option<HostInstant> {
        self.heap.iter().find(|s| s.unique_id == unique_id).map(|s| s.at)
    }

    /// Returns the instant the earliest scheduled timer fires at.
    pub fn next_deadline(&self) -> Option<HostInstant> {
        self.heap.peek().map(|s| s.at)
    }

    /// Pops the earliest timer that is due at or before `now`.
    pub fn pop_expired(&mut self, now: HostInstant) -> Option<(D, u64)> {
        let due = self.heap.peek().is_some_and(|s| s.at <= now);
        if !due {
            return None;
        }
        // A heap entry only exists while the timer is scheduled, so a popped
        // entry is always live.
        let Scheduled { at: _, unique_id, dispatch_id } = self.heap.pop()?;
        Some((dispatch_id, unique_id))
    }
}

impl TimerBindingsTypes for HostBindingsCtx {
    type Timer = HostTimer;
    type DispatchId = HostDispatchId;
    type UniqueTimerId = u64;
}

impl TimerContext for HostBindingsCtx {
    fn new_timer(&mut self, id: Self::DispatchId) -> Self::Timer {
        self.with_inner_mut(|inner| inner.timers.new_timer(id))
    }

    fn schedule_timer_instant(
        &mut self,
        time: Self::Instant,
        timer: &mut Self::Timer,
    ) -> Option<Self::Instant> {
        self.with_inner_mut(|inner| inner.timers.schedule(time, timer))
    }

    fn cancel_timer(&mut self, timer: &mut Self::Timer) -> Option<Self::Instant> {
        self.with_inner_mut(|inner| inner.timers.cancel(timer.unique_id))
    }

    fn scheduled_instant(&self, timer: &mut Self::Timer) -> Option<Self::Instant> {
        self.with_inner(|inner| inner.timers.scheduled_instant(timer.unique_id))
    }

    fn unique_timer_id(&self, timer: &Self::Timer) -> Self::UniqueTimerId {
        timer.unique_id
    }
}
