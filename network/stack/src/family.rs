use super::*;
impl Stream<I> {
    fn new(
        id: tcp::TcpSocketId<I, Weak, HostBindingsCtx>,
        buffers: HostTcpBuffers,
        conn: Option<HostConnectionBuffers>,
    ) -> Self {
        Self {
            id,
            buffers,
            conn,
            connecting: false,
            error: 0,
            read_closed: false,
            write_closed: false,
        }
    }

    fn refresh(&mut self, stack: &mut Stack) -> State {
        let mut api = stack.api().tcp::<I>();
        if let Some(error) = api.get_socket_error(&self.id) {
            self.error = err(error);
            self.connecting = false;
        }
        let state = api.get_tcp_info(&self.id).state;
        if self.connecting && matches!(state, State::Established | State::CloseWait) {
            self.conn = self.buffers.take_buffers();
            self.connecting = false;
        }
        if self.conn.is_some() {
            self.read_closed |= matches!(
                state,
                State::CloseWait | State::LastAck | State::Closing | State::TimeWait | State::Close
            );
            self.write_closed |= matches!(
                state,
                State::LastAck
                    | State::Closing
                    | State::TimeWait
                    | State::Close
                    | State::FinWait1
                    | State::FinWait2
            );
        }
        state
    }

    fn events(&mut self, stack: &mut Stack) -> u32 {
        let state = self.refresh(stack);
        let mut flags = if self.error != 0 { 8 | 4 } else { 0 };
        if state == State::Listen && self.buffers.ready_connections() > 0 {
            flags |= 1;
        }
        if self.read_closed {
            flags |= 1 | 0x2000;
        }
        if self.read_closed && self.write_closed {
            flags |= 16;
        }
        if let Some(conn) = &self.conn {
            conn.receive.read_with(|chunks| {
                if chunks.iter().any(|chunk| !chunk.is_empty()) {
                    flags |= 1;
                }
                0
            });
            if self.write_closed
                || conn.send.len()
                    < stack
                        .api()
                        .tcp::<I>()
                        .send_buffer_size(&self.id)
                        .unwrap_or(0)
            {
                flags |= 4;
            }
        }
        flags
    }

    fn receive(&mut self, stack: &mut Stack, buf: &mut [u8], flags: i32) -> Result<usize> {
        self.refresh(stack);
        let Some(conn) = self.conn.as_ref() else {
            return Err(self.take_error(ENOTCONN));
        };
        let mut count = 0;
        let peek = flags & MSG_PEEK != 0;
        conn.receive.read_with(|chunks| {
            for chunk in chunks {
                let len = chunk.len().min(buf.len() - count);
                buf[count..count + len].copy_from_slice(&chunk[..len]);
                count += len;
            }
            if peek { 0 } else { count }
        });
        if count > 0 && !peek {
            stack.api().tcp::<I>().on_receive_buffer_read(&self.id);
        }
        if count != 0 || buf.is_empty() {
            return Ok(count);
        }
        if self.error != 0 {
            return Err(self.take_error(EAGAIN));
        }
        if self.read_closed { Ok(0) } else { Err(EAGAIN) }
    }

    fn take_error(&mut self, otherwise: i32) -> i32 {
        if self.error == 0 {
            otherwise
        } else {
            std::mem::take(&mut self.error)
        }
    }

    fn send(&mut self, stack: &mut Stack, buf: &[u8]) -> Result<usize> {
        self.refresh(stack);
        if self.error != 0 || self.write_closed {
            return Err(self.take_error(EPIPE));
        }
        let conn = self
            .conn
            .as_ref()
            .ok_or(if self.connecting { EAGAIN } else { EPIPE })?;
        let mut api = stack.api().tcp::<I>();
        let limit = api.send_buffer_size(&self.id).ok_or(ENOTCONN)?;
        let len = buf.len().min(limit.saturating_sub(conn.send.len()));
        if len == 0 && !buf.is_empty() {
            return Err(EAGAIN);
        }
        conn.send.write(&buf[..len]);
        api.do_send(&self.id);
        Ok(len)
    }
}

impl Socket<I> {
    pub fn new(stack: &mut Stack, stream: bool, uid: u32) -> Self {
        if stream {
            let buffers = HostTcpBuffers::default();
            let mut api = stack.api().tcp::<I>();
            let id = api.create(buffers.clone());
            api.set_mark(&id, MarkDomain::Mark1, Mark(Some(0)));
            api.set_mark(&id, MarkDomain::Mark2, Mark(Some(uid)));
            Self::Tcp(Stream::new(id, buffers, None))
        } else {
            let queue = SocketQueue::default();
            let mut api = stack.api().udp::<I>();
            let id = api.create_with(queue.clone(), Default::default());
            api.set_mark(&id, MarkDomain::Mark1, Mark(Some(0)));
            api.set_mark(&id, MarkDomain::Mark2, Mark(Some(uid)));
            Self::Udp(Datagram {
                id,
                queue,
                packets: VecDeque::new(),
                used: 0,
                limit: 212992,
                read_closed: false,
                write_closed: false,
            })
        }
    }

    pub fn events(&mut self, stack: &mut Stack) -> u32 {
        match self {
            Self::Tcp(t) => t.events(stack),
            Self::Udp(d) => {
                d.drain();
                4 | u32::from(d.read_closed || !d.packets.is_empty())
            }
        }
    }
    pub fn close(self, stack: &mut Stack) {
        match self {
            Self::Tcp(t) => stack.api().tcp::<I>().close(t.id),
            Self::Udp(d) => {
                let _ = stack.api().udp::<I>().close(d.id);
            }
        }
    }
    pub fn listen(&self, stack: &mut Stack, n: usize) -> Result<()> {
        let Self::Tcp(t) = self else {
            return Err(EOPNOTSUPP);
        };
        stack
            .api()
            .tcp::<I>()
            .listen(&t.id, NonZeroUsize::new(n.max(1)).unwrap())
            .map_err(|_| EINVAL)
    }
    pub fn bind(&self, stack: &mut Stack, addr: &Address) -> Result<()> {
        let ip = SpecifiedAddr::new(I::ip(addr)?).map(ZonedAddr::Unzoned);
        let port = NonZeroU16::new(addr.port);
        match self {
            Self::Tcp(t) => stack
                .api()
                .tcp::<I>()
                .bind(&t.id, ip, port)
                .map_err(|e| match e {
                    tcp::BindError::AlreadyBound => EINVAL,
                    _ => EADDRINUSE,
                }),
            Self::Udp(d) => stack
                .api()
                .udp::<I>()
                .listen(&d.id, ip, port)
                .map_err(|_| EADDRINUSE),
        }
    }
    pub fn connect(&mut self, stack: &mut Stack, addr: &Address) -> Result<()> {
        if addr.family == 0 {
            if let Self::Udp(d) = self {
                let _ = stack.api().udp::<I>().disconnect(&d.id);
                return Ok(());
            }
        }
        let ip = SpecifiedAddr::new(I::ip(addr)?).map(ZonedAddr::Unzoned);
        match self {
            Self::Tcp(t) => {
                let port = NonZeroU16::new(addr.port).ok_or(EINVAL)?;
                if t.conn.is_some() {
                    return Err(EISCONN);
                }
                if t.connecting {
                    return Err(EALREADY);
                }
                stack
                    .api()
                    .tcp::<I>()
                    .connect(&t.id, ip, port)
                    .map_err(|e| match e {
                        tcp::ConnectError::NoRoute => ENETUNREACH,
                        tcp::ConnectError::NoPort => EADDRNOTAVAIL,
                        tcp::ConnectError::Pending => EALREADY,
                        tcp::ConnectError::Aborted => ECONNABORTED,
                        _ => EINVAL,
                    })?;
                t.connecting = true;
                Err(EINPROGRESS)
            }
            Self::Udp(d) => stack
                .api()
                .udp::<I>()
                .connect(&d.id, ip, addr.port.into())
                .map_err(|_| ENETUNREACH),
        }
    }
    pub fn accept(&self, stack: &mut Stack, addr: &mut Address) -> Result<Self> {
        let Self::Tcp(t) = self else {
            return Err(EOPNOTSUPP);
        };
        let (id, peer, buffers) = stack.api().tcp::<I>().accept(&t.id).map_err(|e| match e {
            tcp::AcceptError::WouldBlock => EAGAIN,
            _ => EINVAL,
        })?;
        *addr = Address::new(*peer.ip.addr(), peer.port.get());
        Ok(Self::Tcp(Stream::new(
            id,
            Default::default(),
            Some(buffers),
        )))
    }
    pub fn shutdown(&mut self, stack: &mut Stack, how: u32) -> Result<()> {
        let which = shutdown(how)?;
        let (send, recv) = which.to_send_receive();
        match self {
            Self::Tcp(t) => {
                stack
                    .api()
                    .tcp::<I>()
                    .shutdown(&t.id, which)
                    .map_err(|_| ENOTCONN)?;
                t.write_closed |= send;
                t.read_closed |= recv;
            }
            Self::Udp(d) => {
                stack
                    .api()
                    .udp::<I>()
                    .shutdown(&d.id, which)
                    .map_err(|_| ENOTCONN)?;
                d.write_closed |= send;
                d.read_closed |= recv;
            }
        }
        Ok(())
    }
    pub fn address(&self, stack: &mut Stack, peer: bool) -> Result<Address> {
        let none = || {
            if peer {
                Err(ENOTCONN)
            } else {
                Ok(Address::new(I::UNSPECIFIED_ADDRESS, 0))
            }
        };
        match self {
            Self::Tcp(t) => match stack.api().tcp::<I>().get_info(&t.id) {
                tcp::SocketInfo::Connection(info) => {
                    let sa = if peer {
                        info.remote_addr
                    } else {
                        info.local_addr
                    };
                    Ok(Address::new(*sa.ip.addr(), sa.port.get()))
                }
                tcp::SocketInfo::Bound(info) if !peer => Ok(Address::new(
                    info.addr
                        .map(|a| *a.addr())
                        .unwrap_or(I::UNSPECIFIED_ADDRESS),
                    info.port.get(),
                )),
                _ => none(),
            },
            Self::Udp(d) => match stack.api().udp::<I>().get_info(&d.id) {
                datagram::SocketInfo::Connected(info) if peer => Ok(Address::new(
                    info.remote_ip.into_inner_without_witness().addr(),
                    info.remote_identifier,
                )),
                datagram::SocketInfo::Connected(info) => Ok(Address::new(
                    info.local_ip.into_inner_without_witness().addr(),
                    info.local_identifier.get(),
                )),
                datagram::SocketInfo::Listener(info) if !peer => Ok(Address::new(
                    info.local_ip
                        .map(|a| a.into_inner_without_witness().addr())
                        .unwrap_or(I::UNSPECIFIED_ADDRESS),
                    info.local_identifier.get(),
                )),
                _ => none(),
            },
        }
    }
    pub fn send(
        &mut self,
        stack: &mut Stack,
        addr: Option<&Address>,
        data: &[u8],
    ) -> Result<usize> {
        let Self::Udp(d) = self else {
            let Self::Tcp(t) = self else { unreachable!() };
            return t.send(stack, data);
        };
        if d.write_closed {
            return Err(EPIPE);
        }
        if data.len() > if I::VERSION.is_v4() { 65507 } else { 65527 } {
            return Err(EMSGSIZE);
        }
        let mut api = stack.api().udp::<I>();
        let body = Buf::new(data.to_vec(), ..);
        if let Some(addr) = addr {
            let ip = SpecifiedAddr::new(I::ip(addr)?).map(ZonedAddr::Unzoned);
            let port = NonZeroU16::new(addr.port).ok_or(EINVAL)?;
            api.send_to(&d.id, ip, port.into(), body)
                .map_err(|_| ENETUNREACH)?;
        } else {
            api.send(&d.id, body).map_err(|_| EDESTADDRREQ)?;
        }
        Ok(data.len())
    }
    pub fn receive(
        &mut self,
        stack: &mut Stack,
        addr: &mut Address,
        data: &mut [u8],
        flags: i32,
    ) -> Result<usize> {
        match self {
            Self::Tcp(t) => t.receive(stack, data, flags),
            Self::Udp(d) => {
                d.drain();
                let Some(packet) = d.packets.front() else {
                    return if d.read_closed { Ok(0) } else { Err(EAGAIN) };
                };
                let n = packet.body.len().min(data.len());
                data[..n].copy_from_slice(&packet.body[..n]);
                *addr = Address::new(
                    packet.meta.src_ip,
                    packet.meta.src_port.map(NonZeroU16::get).unwrap_or(0),
                );
                let reported = if flags & MSG_TRUNC != 0 {
                    packet.body.len()
                } else {
                    n
                };
                if flags & MSG_PEEK == 0 {
                    d.used -= charge(packet);
                    d.packets.pop_front();
                }
                Ok(reported)
            }
        }
    }
}

impl Socket<I> {
    fn option(
        &mut self,
        stack: &mut Stack,
        level: u32,
        key: u32,
        value: Option<i32>,
    ) -> Result<i32> {
        let level = level as i32;
        let key = key as i32;
        if value.is_none() && level == SOL_SOCKET {
            match key {
                SO_TYPE => {
                    return Ok(if matches!(self, Self::Tcp(_)) {
                        SOCK_STREAM
                    } else {
                        SOCK_DGRAM
                    });
                }
                SO_DOMAIN => {
                    return Ok(if I::VERSION.is_v4() {
                        AF_INET
                    } else {
                        AF_INET6
                    });
                }
                SO_PROTOCOL => {
                    return Ok(if matches!(self, Self::Tcp(_)) {
                        IPPROTO_TCP
                    } else {
                        IPPROTO_UDP
                    });
                }
                _ => {}
            }
        }
        let size = |n: i32| (n as usize).saturating_mul(2).clamp(4096, 8 * 1024 * 1024);
        match self {
            Self::Tcp(t) => {
                let state = t.refresh(stack);
                let mut api = stack.api().tcp::<I>();
                let id = &t.id;
                match (level, key, value) {
                    (SOL_SOCKET, SO_ERROR, None) => return Ok(t.take_error(0)),
                    (SOL_SOCKET, SO_ACCEPTCONN, None) => return Ok((state == State::Listen) as i32),
                    (SOL_SOCKET, SO_MARK, Some(v)) => {
                        api.set_mark(id, MarkDomain::Mark1, Mark(Some(v as u32)))
                    }
                    (SOL_SOCKET, SO_MARK, None) => {
                        return Ok(api.get_mark(id, MarkDomain::Mark1).0.unwrap_or(0) as i32);
                    }
                    (SOL_SOCKET, SO_REUSEADDR, Some(v)) => {
                        api.set_reuseaddr(id, v != 0).map_err(|_| EINVAL)?
                    }
                    (SOL_SOCKET, SO_REUSEADDR, None) => return Ok(api.reuseaddr(id) as i32),
                    (SOL_SOCKET, SO_SNDBUF, Some(v)) => api.set_send_buffer_size(id, size(v)),
                    (SOL_SOCKET, SO_SNDBUF, None) => {
                        return Ok(api.send_buffer_size(id).unwrap_or_default() as i32);
                    }
                    (SOL_SOCKET, SO_RCVBUF, Some(v)) => api.set_receive_buffer_size(id, size(v)),
                    (SOL_SOCKET, SO_RCVBUF, None) => {
                        return Ok(api.receive_buffer_size(id).unwrap_or_default() as i32);
                    }
                    (SOL_SOCKET, SO_KEEPALIVE, Some(v)) => {
                        api.with_socket_options_mut(id, |o| o.keep_alive.enabled = v != 0)
                    }
                    (SOL_SOCKET, SO_KEEPALIVE, None) => {
                        return Ok(api.with_socket_options(id, |o| o.keep_alive.enabled) as i32);
                    }
                    (IPPROTO_TCP, TCP_KEEPIDLE | TCP_KEEPINTVL, Some(v)) => {
                        if !(1..=32767).contains(&v) {
                            return Err(EINVAL);
                        }
                        let time =
                            netstack3::packet_formats::utils::NonZeroDuration::from_secs(v as u64)
                                .ok_or(EINVAL)?;
                        api.with_socket_options_mut(id, |o| {
                            if key == TCP_KEEPIDLE {
                                o.keep_alive.idle = time;
                            } else {
                                o.keep_alive.interval = time;
                            }
                        })
                    }
                    (IPPROTO_TCP, TCP_KEEPIDLE | TCP_KEEPINTVL, None) => {
                        return Ok(api
                            .with_socket_options(id, |o| {
                                if key == TCP_KEEPIDLE {
                                    o.keep_alive.idle
                                } else {
                                    o.keep_alive.interval
                                }
                            })
                            .get()
                            .as_secs() as i32);
                    }
                    (IPPROTO_TCP, TCP_KEEPCNT, Some(v)) => {
                        if !(1..=127).contains(&v) {
                            return Err(EINVAL);
                        }
                        let count = std::num::NonZeroU8::new(v as u8).ok_or(EINVAL)?;
                        api.with_socket_options_mut(id, |o| o.keep_alive.count = count)
                    }
                    (IPPROTO_TCP, TCP_KEEPCNT, None) => {
                        return Ok(api.with_socket_options(id, |o| o.keep_alive.count.get()) as i32);
                    }
                    (IPPROTO_TCP, TCP_NODELAY, Some(v)) => {
                        api.with_socket_options_mut(id, |o| o.nagle_enabled = v == 0)
                    }
                    (IPPROTO_TCP, TCP_NODELAY, None) => {
                        return Ok(!api.with_socket_options(id, |o| o.nagle_enabled) as i32);
                    }
                    (IPPROTO_IPV6, IPV6_V6ONLY, Some(v)) => {
                        api.set_dual_stack_enabled(id, v == 0).map_err(|_| EINVAL)?
                    }
                    (IPPROTO_IPV6, IPV6_V6ONLY, None) => {
                        return Ok(!api.dual_stack_enabled(id).map_err(|_| EINVAL)? as i32);
                    }
                    _ => return Err(ENOPROTOOPT),
                }
            }
            Self::Udp(d) => {
                let mut api = stack.api().udp::<I>();
                let id = &d.id;
                match (level, key, value) {
                    (SOL_SOCKET, SO_ERROR | SO_ACCEPTCONN, None) => return Ok(0),
                    (SOL_SOCKET, SO_MARK, Some(v)) => {
                        api.set_mark(id, MarkDomain::Mark1, Mark(Some(v as u32)))
                    }
                    (SOL_SOCKET, SO_MARK, None) => {
                        return Ok(api.get_mark(id, MarkDomain::Mark1).0.unwrap_or(0) as i32);
                    }
                    (SOL_SOCKET, SO_REUSEADDR, Some(v)) => {
                        api.set_posix_reuse_addr(id, v != 0).map_err(|_| EINVAL)?
                    }
                    (SOL_SOCKET, SO_REUSEADDR, None) => {
                        return Ok(api.get_posix_reuse_addr(id) as i32);
                    }
                    (SOL_SOCKET, SO_BROADCAST, Some(v)) => api.set_broadcast(id, v != 0),
                    (SOL_SOCKET, SO_BROADCAST, None) => return Ok(api.get_broadcast(id) as i32),
                    (SOL_SOCKET, SO_RCVBUF, Some(v)) => d.limit = size(v),
                    (SOL_SOCKET, SO_RCVBUF, None) => return Ok(d.limit as i32),
                    (IPPROTO_IPV6, IPV6_V6ONLY, Some(v)) => {
                        api.set_dual_stack_enabled(id, v == 0).map_err(|_| EINVAL)?
                    }
                    (IPPROTO_IPV6, IPV6_V6ONLY, None) => {
                        return Ok(!api.get_dual_stack_enabled(id).map_err(|_| EINVAL)? as i32);
                    }
                    _ => return Err(ENOPROTOOPT),
                }
            }
        }
        Ok(0)
    }
}

impl Endpoint for Socket<I> {
    fn cookie(&self) -> u64 {
        match self {
            Self::Tcp(t) => t.id.socket_cookie().export_value(),
            Self::Udp(d) => d.id.socket_cookie().export_value(),
        }
    }
    fn events(&mut self, stack: &mut Stack) -> u32 {
        self.events(stack)
    }
    fn close(self: Box<Self>, stack: &mut Stack) {
        (*self).close(stack)
    }
    fn request(
        &mut self,
        engine: &mut crate::engine::Engine,
        req: &Message,
        out: &mut Message,
        data: &mut [u8],
    ) -> Result<Option<Box<dyn Endpoint>>> {
        if req.op == 54 && req.arg == 1 && req.flags == 25 {
            // SO_BINDTODEVICE
            let name = req.data[..req.len as usize]
                .split(|c| *c == 0)
                .next()
                .unwrap_or_default();
            let device = match name {
                b"" => None,
                b"lo" => Some(engine.network.lo.clone()),
                b"eth0" => match &engine.link {
                    crate::engine::Link::Ethernet(e) => Some(e.id()),
                    _ => return Err(ENODEV),
                },
                _ => return Err(ENODEV),
            };
            match self {
                Self::Tcp(t) => engine
                    .stack()
                    .api()
                    .tcp::<I>()
                    .set_device(&t.id, device)
                    .map_err(|_| EINVAL)?,
                Self::Udp(d) => engine
                    .stack()
                    .api()
                    .udp::<I>()
                    .set_device(&d.id, device.as_ref())
                    .map_err(|_| EINVAL)?,
            }
            return Ok(None);
        }
        let stack = engine.stack();
        let mut addr = Address::default();
        match req.op {
            0 => {
                let Self::Tcp(t) = self else {
                    return Err(EINVAL);
                };
                t.refresh(stack);
                if t.connecting {
                    return Err(EINPROGRESS);
                }
                if t.conn.is_none() {
                    return Err(t.take_error(ECONNABORTED));
                }
            }
            7 => out.flags = self.events(stack),
            93 => {
                let uid = Mark(Some(req.arg));
                match self {
                    Self::Tcp(t) => stack
                        .api()
                        .tcp::<I>()
                        .set_mark(&t.id, MarkDomain::Mark2, uid),
                    Self::Udp(d) => stack
                        .api()
                        .udp::<I>()
                        .set_mark(&d.id, MarkDomain::Mark2, uid),
                }
            }
            42 => self.connect(stack, &req.address()?)?,
            43 => {
                let child = self.accept(stack, &mut addr)?;
                out.set_address(addr);
                return Ok(Some(Box::new(child)));
            }
            44 => {
                let to = if req.address_len > 0 {
                    Some(req.address()?)
                } else {
                    None
                };
                out.len = self.send(stack, to.as_ref(), data)? as u32;
            }
            45 => {
                out.len = self.receive(stack, &mut addr, data, req.flags as i32)? as u32;
                out.set_address(addr);
            }
            48 => self.shutdown(stack, req.arg)?,
            49 => self.bind(stack, &req.address()?)?,
            50 => self.listen(stack, (req.arg as usize).min(4096))?,
            51 | 52 => out.set_address(self.address(stack, req.op == 52)?),
            54 => {
                if req.len < 4 {
                    return Err(EINVAL);
                }
                let value = i32::from_ne_bytes(req.data[..4].try_into().unwrap());
                self.option(stack, req.arg, req.flags, Some(value))?;
            }
            55 => {
                let value = self.option(stack, req.arg, req.flags, None)?;
                out.data[..4].copy_from_slice(&value.to_ne_bytes());
                out.len = 4;
            }
            _ => return Err(EOPNOTSUPP),
        }
        Ok(None)
    }
}
