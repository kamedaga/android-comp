// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

//! TCP send and receive buffers for the host bindings context.
//!
//! Core owns one end of each buffer and the application owns the other, so both
//! halves are handles onto the same ring.

use core::fmt::{self, Debug};
use core::sync::atomic::{AtomicBool, AtomicUsize, Ordering};
use std::collections::VecDeque;
use std::sync::{Arc, Mutex};

use netstack3_base::socket::SocketWritableListener;
use netstack3_base::{FragmentedPayload, Payload};
use netstack3_tcp::{
    Buffer, BufferLimits, BufferSizes, IntoBuffers, ListenerNotifier, ReceiveBuffer, SendBuffer,
    TcpBindingsTypes,
};

use crate::host::HostBindingsCtx;

/// A circular byte buffer.
///
/// Memory is in one of three regions: *readable* bytes waiting to be consumed,
/// *writable* bytes available to be filled, and *reserved* bytes that were read
/// and are not yet recycled. Reading recycles readable memory into writable
/// memory; [`HostRing::make_readable`] does the reverse.
#[derive(Clone, PartialEq, Eq)]
pub struct HostRing {
    storage: Vec<u8>,
    /// The index the reader reads from, always `< storage.len()`.
    head: usize,
    /// The number of readable bytes starting at `head`, never exceeding
    /// `storage.len()`.
    len: usize,
}

impl Debug for HostRing {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let Self { storage, head, len } = self;
        f.debug_struct("HostRing")
            .field("capacity", &storage.len())
            .field("head", head)
            .field("len", len)
            .finish()
    }
}

impl Default for HostRing {
    fn default() -> Self {
        Self::new(netstack3_base::WindowSize::DEFAULT.into())
    }
}

impl HostRing {
    /// Creates a ring holding `capacity` bytes.
    pub fn new(capacity: usize) -> Self {
        Self { storage: vec![0; capacity], head: 0, len: 0 }
    }

    /// Calls `f` with the contiguous runs covering `len` bytes from `start`.
    fn with_readable<'a, F, R>(storage: &'a [u8], start: usize, len: usize, f: F) -> R
    where
        F: for<'b> FnOnce(&'b [&'a [u8]]) -> R,
    {
        let end = start + len;
        if end > storage.len() {
            let first = &storage[start..storage.len()];
            let second = &storage[0..len - first.len()];
            f(&[first, second][..])
        } else {
            f(&[&storage[start..end]][..])
        }
    }

    /// Calls `f` with the readable runs and discards the byte count `f`
    /// returns.
    ///
    /// # Panics
    ///
    /// Panics if `f` asks to discard more bytes than are readable.
    pub fn read_with<F>(&mut self, f: F) -> usize
    where
        F: for<'a, 'b> FnOnce(&'b [&'a [u8]]) -> usize,
    {
        let Self { storage, head, len } = self;
        if storage.is_empty() {
            return f(&[&[]]);
        }
        let nread = Self::with_readable(storage, *head, *len, f);
        assert!(nread <= *len, "cannot discard {nread} bytes of {len} readable");
        *len -= nread;
        *head = (*head + nread) % storage.len();
        nread
    }

    /// Appends as much of `data` as fits and marks it readable.
    ///
    /// Returns the number of bytes appended.
    pub fn enqueue_data(&mut self, data: &[u8]) -> usize {
        let written = self.write_at(0, &data);
        self.make_readable(written, false);
        written
    }
}

impl Buffer for HostRing {
    fn limits(&self) -> BufferLimits {
        let Self { storage, len, head: _ } = self;
        BufferLimits { len: *len, capacity: storage.len() }
    }

    fn target_capacity(&self) -> usize {
        let Self { storage, len: _, head: _ } = self;
        storage.len()
    }

    fn request_capacity(&mut self, size: usize) {
        let Self { storage, head, len } = self;
        // Readable bytes cannot be discarded, so a shrink stops at `len`.
        let size = size.max(*len);
        if size == storage.len() {
            return;
        }
        let mut resized = vec![0u8; size];
        if *len > 0 {
            let first = (storage.len() - *head).min(*len);
            resized[..first].copy_from_slice(&storage[*head..*head + first]);
            resized[first..*len].copy_from_slice(&storage[..*len - first]);
        }
        *storage = resized;
        *head = 0;
    }
}

impl ReceiveBuffer for HostRing {
    fn write_at<P: Payload>(&mut self, offset: usize, data: &P) -> usize {
        let BufferLimits { capacity, len } = self.limits();
        let available = capacity - len;
        let Self { storage, head, len } = self;
        if storage.is_empty() || offset > available {
            return 0;
        }
        let start = (*head + *len + offset) % storage.len();
        let to_write = data.len().min(available - offset);
        let first = to_write.min(storage.len() - start);
        data.partial_copy(0, &mut storage[start..start + first]);
        if to_write > first {
            data.partial_copy(first, &mut storage[0..to_write - first]);
        }
        to_write
    }

    fn make_readable(&mut self, count: usize, _has_outstanding: bool) {
        let BufferLimits { capacity, len } = self.limits();
        assert!(
            count <= capacity - len,
            "cannot make {count} bytes readable, {} free",
            capacity - len
        );
        self.len += count;
    }
}

impl SendBuffer for HostRing {
    type Payload<'a> = FragmentedPayload<'a, 2>;

    fn mark_read(&mut self, count: usize) {
        let Self { storage, head, len } = self;
        assert!(count <= *len, "cannot mark {count} bytes read of {len} readable");
        *len -= count;
        *head = (*head + count) % storage.len();
    }

    fn peek_with<'a, F, R>(&'a mut self, offset: usize, f: F) -> R
    where
        F: FnOnce(Self::Payload<'a>) -> R,
    {
        let Self { storage, head, len } = self;
        if storage.is_empty() {
            return f(FragmentedPayload::new_empty());
        }
        assert!(offset <= *len, "cannot peek at offset {offset} of {len} readable");
        Self::with_readable(storage, (*head + offset) % storage.len(), *len - offset, |readable| {
            f(readable.iter().copied().collect())
        })
    }
}

/// The receive half of a TCP connection's buffers.
///
/// Core writes into it; the application drains it with
/// [`HostReceiveBuffer::read_with`].
#[derive(Clone, Debug)]
pub struct HostReceiveBuffer(Arc<Mutex<HostRing>>);

impl HostReceiveBuffer {
    fn new(capacity: usize) -> Self {
        Self(Arc::new(Mutex::new(HostRing::new(capacity))))
    }

    fn with<O>(&self, f: impl FnOnce(&mut HostRing) -> O) -> O {
        let Self(ring) = self;
        f(&mut ring.lock().expect("tcp receive buffer poisoned"))
    }

    /// Calls `f` with the readable runs and discards the byte count `f`
    /// returns.
    pub fn read_with<F>(&self, f: F) -> usize
    where
        F: for<'a, 'b> FnOnce(&'b [&'a [u8]]) -> usize,
    {
        self.with(|ring| ring.read_with(f))
    }

    /// Reads up to `dst.len()` bytes, returning the number read.
    pub fn read(&self, dst: &mut [u8]) -> usize {
        self.with(|ring| {
            let mut written = 0;
            ring.read_with(|runs| {
                for run in runs {
                    let n = run.len().min(dst.len() - written);
                    dst[written..written + n].copy_from_slice(&run[..n]);
                    written += n;
                    if written == dst.len() {
                        break;
                    }
                }
                written
            })
        })
    }
}

impl Buffer for HostReceiveBuffer {
    fn limits(&self) -> BufferLimits {
        self.with(|ring| ring.limits())
    }

    fn target_capacity(&self) -> usize {
        self.with(|ring| ring.target_capacity())
    }

    fn request_capacity(&mut self, size: usize) {
        self.with(|ring| ring.request_capacity(size))
    }
}

impl ReceiveBuffer for HostReceiveBuffer {
    fn write_at<P: Payload>(&mut self, offset: usize, data: &P) -> usize {
        self.with(|ring| ring.write_at(offset, data))
    }

    fn make_readable(&mut self, count: usize, has_outstanding: bool) {
        self.with(|ring| ring.make_readable(count, has_outstanding))
    }
}

/// The send half of a TCP connection's buffers.
///
/// The application appends to `pending` through [`HostSendQueue::write`]; core
/// pulls from the inline ring. The ring is owned rather than shared because
/// [`SendBuffer::peek_with`] hands out borrows of it, which cannot outlive a
/// lock guard.
#[derive(Debug)]
pub struct HostSendBuffer {
    pending: Arc<Mutex<VecDeque<u8>>>,
    ring: HostRing,
}

impl HostSendBuffer {
    /// Moves as many pending bytes as fit into the ring.
    fn refill(&mut self) {
        let Self { pending, ring } = self;
        let mut pending = pending.lock().expect("tcp send queue poisoned");
        let BufferLimits { capacity, len } = ring.limits();
        let n = (capacity - len).min(pending.len());
        if n == 0 {
            return;
        }
        let written = {
            let contiguous = pending.make_contiguous();
            ring.enqueue_data(&contiguous[..n])
        };
        let _drained = pending.drain(..written);
    }
}

/// The application's handle for writing into a TCP connection's send buffer.
#[derive(Clone, Debug)]
pub struct HostSendQueue(Arc<Mutex<VecDeque<u8>>>);

impl HostSendQueue {
    /// Queues `data` to be sent.
    pub fn write(&self, data: &[u8]) {
        let Self(pending) = self;
        pending.lock().expect("tcp send queue poisoned").extend(data.iter().copied());
    }

    /// Returns the number of bytes queued but not yet handed to core.
    pub fn len(&self) -> usize {
        let Self(pending) = self;
        pending.lock().expect("tcp send queue poisoned").len()
    }

    /// Returns whether no bytes are queued.
    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }
}

impl Buffer for HostSendBuffer {
    fn limits(&self) -> BufferLimits {
        let Self { pending, ring } = self;
        let BufferLimits { capacity, len } = ring.limits();
        let pending = pending.lock().expect("tcp send queue poisoned").len();
        BufferLimits { len: len + pending, capacity: capacity + pending }
    }

    fn target_capacity(&self) -> usize {
        let Self { pending: _, ring } = self;
        ring.target_capacity()
    }

    fn request_capacity(&mut self, size: usize) {
        let Self { pending: _, ring } = self;
        ring.request_capacity(size)
    }
}

impl SendBuffer for HostSendBuffer {
    type Payload<'a> = FragmentedPayload<'a, 2>;

    fn mark_read(&mut self, count: usize) {
        let Self { pending: _, ring } = self;
        ring.mark_read(count)
    }

    fn peek_with<'a, F, R>(&'a mut self, offset: usize, f: F) -> R
    where
        F: FnOnce(Self::Payload<'a>) -> R,
    {
        self.refill();
        let Self { pending: _, ring } = self;
        ring.peek_with(offset, f)
    }
}

/// The buffers of an established TCP connection, from the application's side.
#[derive(Clone, Debug)]
pub struct HostConnectionBuffers {
    /// Bytes received from the peer.
    pub receive: HostReceiveBuffer,
    /// Bytes queued to send to the peer.
    pub send: HostSendQueue,
}

/// What bindings hands core when opening or listening on a TCP socket.
///
/// After a connection is established the buffers appear in
/// [`HostTcpBuffers::take_buffers`]. On a listening socket it counts pending
/// incoming connections instead.
#[derive(Clone, Debug, Default)]
pub struct HostTcpBuffers {
    buffers: Arc<Mutex<Option<HostConnectionBuffers>>>,
    ready: Arc<AtomicUsize>,
}

impl HostTcpBuffers {
    /// Returns the connection's buffers once core has established it.
    pub fn take_buffers(&self) -> Option<HostConnectionBuffers> {
        self.buffers.lock().expect("tcp buffers poisoned").take()
    }

    /// Returns the number of connections waiting to be accepted.
    pub fn ready_connections(&self) -> usize {
        self.ready.load(Ordering::Relaxed)
    }
}

impl ListenerNotifier for HostTcpBuffers {
    fn new_incoming_connections(&mut self, num_ready: usize) {
        self.ready.store(num_ready, Ordering::Relaxed);
    }
}

fn new_buffers(
    buffer_sizes: BufferSizes,
) -> (HostReceiveBuffer, HostSendBuffer, HostConnectionBuffers) {
    let BufferSizes { send, receive } = buffer_sizes;
    let receive_buffer = HostReceiveBuffer::new(receive);
    let pending = Arc::new(Mutex::new(VecDeque::new()));
    let send_buffer = HostSendBuffer { pending: Arc::clone(&pending), ring: HostRing::new(send) };
    let returned =
        HostConnectionBuffers { receive: receive_buffer.clone(), send: HostSendQueue(pending) };
    (receive_buffer, send_buffer, returned)
}

impl IntoBuffers<HostReceiveBuffer, HostSendBuffer> for HostTcpBuffers {
    fn into_buffers(self, buffer_sizes: BufferSizes) -> (HostReceiveBuffer, HostSendBuffer) {
        let (receive, send, returned) = new_buffers(buffer_sizes);
        *self.buffers.lock().expect("tcp buffers poisoned") = Some(returned);
        (receive, send)
    }
}

/// Tracks whether a socket's send buffer has room.
#[derive(Clone, Debug, Default)]
pub struct HostSocketWritableListener(Arc<AtomicBool>);

impl HostSocketWritableListener {
    /// Returns whether the socket currently accepts more data.
    pub fn is_writable(&self) -> bool {
        let Self(writable) = self;
        writable.load(Ordering::Relaxed)
    }
}

impl SocketWritableListener for HostSocketWritableListener {
    fn on_writable_changed(&mut self, writable: bool) {
        let Self(flag) = self;
        flag.store(writable, Ordering::Relaxed);
    }
}

impl TcpBindingsTypes for HostBindingsCtx {
    type ReceiveBuffer = HostReceiveBuffer;
    type SendBuffer = HostSendBuffer;
    type ReturnedBuffers = HostConnectionBuffers;
    type ListenerNotifierOrProvidedBuffers = HostTcpBuffers;

    fn new_passive_open_buffers(
        buffer_sizes: BufferSizes,
    ) -> (Self::ReceiveBuffer, Self::SendBuffer, Self::ReturnedBuffers) {
        new_buffers(buffer_sizes)
    }
}
