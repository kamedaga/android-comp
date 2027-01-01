// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! A cryptographically secure RNG for the host bindings context.

use std::sync::{Arc, Mutex};

use netstack3_base::RngContext;
use rand::rngs::StdRng;
use rand::{CryptoRng, RngCore, SeedableRng};

use crate::host::HostBindingsCtx;

/// A shareable handle to the stack's cryptographically secure RNG.
#[derive(Clone, Debug)]
pub struct HostRng(Arc<Mutex<StdRng>>);

impl HostRng {
    /// Creates an RNG seeded from the operating system's entropy source.
    pub fn from_os() -> Self {
        Self(Arc::new(Mutex::new(StdRng::from_os_rng())))
    }

    /// Creates an RNG from a fixed `seed`.
    ///
    /// Intended for reproducible tests. Production stacks must use
    /// [`HostRng::from_os`]: a predictable stack RNG is a security defect.
    pub fn from_seed(seed: [u8; 32]) -> Self {
        Self(Arc::new(Mutex::new(StdRng::from_seed(seed))))
    }

    fn with<O>(&self, f: impl FnOnce(&mut StdRng) -> O) -> O {
        let Self(rng) = self;
        f(&mut rng.lock().expect("host rng poisoned"))
    }
}

impl RngCore for HostRng {
    fn next_u32(&mut self) -> u32 {
        self.with(|rng| rng.next_u32())
    }

    fn next_u64(&mut self) -> u64 {
        self.with(|rng| rng.next_u64())
    }

    fn fill_bytes(&mut self, dst: &mut [u8]) {
        self.with(|rng| rng.fill_bytes(dst))
    }
}

impl CryptoRng for HostRng {}

impl RngContext for HostBindingsCtx {
    // WHY: the RNG lives behind the context's mutex, so a borrow cannot escape
    // the guard. The GAT is an owned handle that shares the same generator.
    type Rng<'a> = HostRng;

    fn rng(&mut self) -> Self::Rng<'_> {
        self.with_inner(|inner| inner.rng.clone())
    }
}
