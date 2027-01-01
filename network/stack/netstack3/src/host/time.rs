// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! A monotonic clock for the host bindings context, backed by
//! [`std::time::Instant`].

use core::sync::atomic::Ordering;
use core::time::Duration;
use std::sync::Mutex;

use netstack3_base::{
    AtomicInstant, InspectableValue, Inspector, Instant, InstantBindingsTypes, InstantContext,
};

use crate::host::HostBindingsCtx;

/// A point in time on the host's monotonic clock.
#[derive(Copy, Clone, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub struct HostInstant(std::time::Instant);

impl HostInstant {
    /// Returns the current instant on the host's monotonic clock.
    pub fn now() -> Self {
        Self(std::time::Instant::now())
    }

    /// Returns the underlying [`std::time::Instant`].
    pub fn into_std(self) -> std::time::Instant {
        let Self(instant) = self;
        instant
    }
}

impl From<std::time::Instant> for HostInstant {
    fn from(instant: std::time::Instant) -> Self {
        Self(instant)
    }
}

impl Instant for HostInstant {
    fn checked_duration_since(&self, earlier: Self) -> Option<Duration> {
        let (Self(this), Self(earlier)) = (self, earlier);
        this.checked_duration_since(earlier)
    }

    fn saturating_duration_since(&self, earlier: Self) -> Duration {
        let (Self(this), Self(earlier)) = (self, earlier);
        this.saturating_duration_since(earlier)
    }

    fn checked_add(&self, duration: Duration) -> Option<Self> {
        let Self(this) = self;
        this.checked_add(duration).map(Self)
    }

    fn saturating_add(&self, duration: Duration) -> Self {
        // WHY: `std::time::Instant` has no representable maximum to saturate
        // to, so the only available saturation point is the largest value the
        // platform clock accepts. Falling back to `self` keeps the result
        // monotonically non-decreasing, which is the property callers rely on.
        self.checked_add(duration).unwrap_or(*self)
    }

    fn checked_sub(&self, duration: Duration) -> Option<Self> {
        let Self(this) = self;
        this.checked_sub(duration).map(Self)
    }
}

impl InspectableValue for HostInstant {
    fn record<I: Inspector>(&self, name: &str, inspector: &mut I) {
        // WHY: `std::time::Instant` is opaque and has no epoch, so there is no
        // meaningful numeric form to record. The debug string is the only
        // faithful representation.
        let Self(instant) = self;
        inspector.record_debug(name, instant)
    }
}

/// An atomically updatable [`HostInstant`].
#[derive(Debug)]
pub struct HostAtomicInstant(Mutex<HostInstant>);

impl HostAtomicInstant {
    fn with<O>(&self, f: impl FnOnce(&mut HostInstant) -> O) -> O {
        let Self(instant) = self;
        f(&mut instant.lock().expect("host atomic instant poisoned"))
    }
}

impl AtomicInstant<HostInstant> for HostAtomicInstant {
    fn new(instant: HostInstant) -> Self {
        Self(Mutex::new(instant))
    }

    // WHY: the mutex serializes every access, which is strictly stronger than
    // any `Ordering` a caller can request. Ignoring the argument is therefore
    // correct rather than a shortcut.
    fn load(&self, _ordering: Ordering) -> HostInstant {
        self.with(|stored| *stored)
    }

    fn store(&self, instant: HostInstant, _ordering: Ordering) {
        self.with(|stored| *stored = instant)
    }

    fn store_max(&self, instant: HostInstant, _ordering: Ordering) {
        self.with(|stored| *stored = (*stored).max(instant))
    }
}

impl InstantBindingsTypes for HostBindingsCtx {
    type Instant = HostInstant;
    type AtomicInstant = HostAtomicInstant;
}

impl InstantContext for HostBindingsCtx {
    fn now(&self) -> HostInstant {
        HostInstant::now()
    }
}
