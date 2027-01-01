// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! Reference-destruction and link-resolution notifiers for the host bindings
//! context.
//!
//! Core defers destruction of a resource that still has outstanding references,
//! and hands bindings a receiver to observe completion. This crate implements
//! both halves with channels so that a caller can see the resource actually go
//! away rather than assume it did.

use core::fmt::Debug;
use core::marker::PhantomData;
use std::sync::mpsc::{Receiver, Sender, channel};

use net_types::UnicastAddr;
use net_types::ip::Ip;
use netstack3_base::sync::{DynDebugReferences, RcNotifier};
use netstack3_base::{
    AddressResolutionFailed, DeferredResourceRemovalContext, LinkDevice, ReferenceNotifiers,
    RemoveResourceResult, RemoveResourceResultWithContext, SocketDiagnosticsSeed,
};
use netstack3_ip::nud::{LinkResolutionContext, LinkResolutionNotifier};
use netstack3_tcp::{TcpSocketDestructionContext, TcpSocketDiagnostics};

use crate::host::{HostBindingsCtx, HostInstant};

/// The notifier core holds while a resource is pending destruction.
#[derive(Debug)]
pub struct HostNotifier<T>(Sender<T>);

impl<T: Send + 'static> RcNotifier<T> for HostNotifier<T> {
    fn notify(&mut self, data: T) {
        // A disconnected receiver means the caller stopped caring about this
        // resource, which is normal.
        let Self(tx) = self;
        let _: Result<(), _> = tx.send(data);
    }
}

/// The receiver bindings holds to observe a deferred resource destruction.
#[derive(Debug)]
pub struct HostReferenceReceiver<T> {
    debug_refs: DynDebugReferences,
    rx: Receiver<T>,
}

impl<T> HostReferenceReceiver<T> {
    /// Returns the resource if destruction has completed.
    pub fn try_recv(&self) -> Option<T> {
        self.rx.try_recv().ok()
    }

    /// Returns a description of the references that kept the resource alive.
    pub fn debug_refs(&self) -> &DynDebugReferences {
        &self.debug_refs
    }
}

impl ReferenceNotifiers for HostBindingsCtx {
    type ReferenceReceiver<T: 'static> = HostReferenceReceiver<T>;
    type ReferenceNotifier<T: Send + 'static> = HostNotifier<T>;

    fn new_reference_notifier<T: Send + 'static>(
        debug_references: DynDebugReferences,
    ) -> (Self::ReferenceNotifier<T>, Self::ReferenceReceiver<T>) {
        let (tx, rx) = channel();
        (HostNotifier(tx), HostReferenceReceiver { debug_refs: debug_references, rx })
    }
}

impl DeferredResourceRemovalContext for HostBindingsCtx {
    fn defer_removal<T: Send + 'static>(&mut self, receiver: Self::ReferenceReceiver<T>) {
        // The receiver is typed per `T`, so erase it behind a closure that
        // answers the only question the poll loop asks: has the resource been
        // reclaimed yet?
        self.with_inner_mut(|inner| {
            inner.deferred.push(Box::new(move || receiver.try_recv().is_some()))
        })
    }
}

/// The notifier core holds while resolving a neighbor's link address.
#[derive(Debug)]
pub struct HostLinkResolutionNotifier<D: LinkDevice>(
    Sender<Result<UnicastAddr<D::Address>, AddressResolutionFailed>>,
    // WHY: `PhantomData<D>` would inherit `D`'s auto traits, but the trait
    // requires the notifier to be `Send` for every link device. A function
    // pointer marker binds `D` without borrowing its auto traits.
    PhantomData<fn() -> D>,
);

impl<D: LinkDevice> LinkResolutionNotifier<D> for HostLinkResolutionNotifier<D> {
    type Observer = Receiver<Result<UnicastAddr<D::Address>, AddressResolutionFailed>>;

    fn new() -> (Self, Self::Observer) {
        let (tx, rx) = channel();
        (Self(tx, PhantomData), rx)
    }

    fn notify(self, result: Result<UnicastAddr<D::Address>, AddressResolutionFailed>) {
        // A disconnected observer means the caller stopped waiting.
        let Self(tx, PhantomData) = self;
        let _: Result<(), _> = tx.send(result);
    }
}

impl<D: LinkDevice> LinkResolutionContext<D> for HostBindingsCtx {
    type Notifier = HostLinkResolutionNotifier<D>;
}

impl TcpSocketDestructionContext for HostBindingsCtx {
    fn defer_tcp_socket_destruction<I, S>(&self, result: RemoveResourceResultWithContext<S, Self>)
    where
        I: Ip,
        S: SocketDiagnosticsSeed<Output = TcpSocketDiagnostics<I, HostInstant>> + Send + 'static,
    {
        match result {
            RemoveResourceResult::Removed(_state) => {}
            RemoveResourceResult::Deferred(receiver) => self.with_inner_mut(|inner| {
                inner.deferred.push(Box::new(move || receiver.try_recv().is_some()))
            }),
        }
    }
}
