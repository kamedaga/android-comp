use crate::engine::Link;
use crate::interface::Device;
use crate::netlink::*;
use libc::{EADDRNOTAVAIL, EAFNOSUPPORT, EEXIST, EINVAL, ENODEV, ENOMEM, EOPNOTSUPP, ESRCH};
use netstack3::base::SubnetMatcher;
use netstack3::base::{MarkDomain, MarkMatcher, MarkMatchers};
use netstack3::core_stack::device::{BoundInterfaceMatcher, InterfaceMatcher};
use netstack3::ip::{
    Entry, Generation, Metric, RoutePreference, RoutingTableId, Rule, RuleAction, RuleMatcher,
    TrafficOriginMatcher,
};
use netstack3::net_types::{
    SpecifiedAddr,
    ip::{AddrSubnet, Ip, Ipv4, Ipv4Addr, Ipv6, Ipv6Addr, Subnet},
};
use netstack3::{HostBindingsCtx, RawMetric, Stack};
use std::collections::BTreeMap;

pub struct Routing<I: Ip> {
    tables: BTreeMap<u32, RoutingTableId<I, Device, HostBindingsCtx>>,
    connected: Option<RoutingTableId<I, Device, HostBindingsCtx>>,
}
impl<I: Ip> Default for Routing<I> {
    fn default() -> Self {
        Self {
            tables: BTreeMap::new(),
            connected: None,
        }
    }
}
#[derive(Clone)]
pub struct Record {
    pub kind: u16,
    pub body: Vec<u8>,
}

// Linux reports flags and lifetimes even when the request omitted them.
fn address_metadata(body: &mut Vec<u8>, flags: bool, cache: bool) {
    if cache {
        let mut info = [0u8; 16];
        info[..8].fill(0xff); // permanent preferred and valid lifetimes
        attr(body, 6, &info);
        body[2] |= 0x80;
    }
    if flags {
        let value = u32::from(body[2]);
        attr(body, 8, &value.to_ne_bytes());
    }
}

impl Record {
    pub fn defaults() -> Vec<Self> {
        let mut rows = vec![];
        for family in [2, 10] {
            let mut addr = vec![
                family,
                if family == 2 { 8 } else { 128 },
                128,
                254,
                1,
                0,
                0,
                0,
            ];
            let ip = if family == 2 {
                vec![127, 0, 0, 1]
            } else {
                std::net::Ipv6Addr::LOCALHOST.octets().to_vec()
            };
            attr(&mut addr, 1, &ip);
            attr(&mut addr, 2, &ip);
            attr(&mut addr, 3, b"lo\0");
            address_metadata(&mut addr, true, true);
            rows.push(Self {
                kind: NEWADDR,
                body: addr,
            });
            let mut route = vec![
                family,
                if family == 2 { 8 } else { 128 },
                0,
                0,
                255,
                2,
                254,
                2,
                0,
                0,
                0,
                0,
            ];
            attr(
                &mut route,
                1,
                if family == 2 { &[127, 0, 0, 0] } else { &ip },
            );
            attr(&mut route, 4, &1u32.to_ne_bytes());
            rows.push(Self {
                kind: NEWROUTE,
                body: route,
            });
            for (priority, table) in [(0u32, 255u8), (32766, 254)] {
                let mut rule = vec![family, 0, 0, 0, table, 0, 0, 1, 0, 0, 0, 0];
                attr(&mut rule, 6, &priority.to_ne_bytes());
                rows.push(Self {
                    kind: NEWRULE,
                    body: rule,
                });
            }
        }
        rows
    }
    fn group(&self) -> u32 {
        match (self.kind, self.body[0]) {
            (NEWADDR, 2) => 0x10,
            (NEWADDR, 10) => 0x100,
            (NEWROUTE, 2) => 0x40,
            (NEWROUTE, 10) => 0x400,
            (NEWRULE, 2) => 0x80,
            (NEWRULE, 10) => 0x40000,
            _ => 0,
        }
    }
    fn matches(&self, other: &Self) -> bool {
        if self.kind != other.kind || self.body[0] != other.body[0] {
            return false;
        }
        let start = if self.kind == NEWADDR { 8 } else { 12 };
        let Ok(a) = Attributes::parse(&self.body[start..]) else {
            return false;
        };
        let Ok(b) = Attributes::parse(&other.body[start..]) else {
            return false;
        };
        match self.kind {
            NEWADDR => {
                self.body[4..8] == other.body[4..8]
                    && a.get(2).or(a.get(1)) == b.get(2).or(b.get(1))
            }
            NEWROUTE => {
                self.body[..5] == other.body[..5]
                    && [1, 6, 15].iter().all(|&k| a.get(k) == b.get(k))
            }
            NEWRULE => {
                self.body[..12] == other.body[..12]
                    && [2, 3, 6, 10, 15, 16, 17, 20]
                        .iter()
                        .all(|&k| a.get(k) == b.get(k))
            }
            _ => false,
        }
    }
}

impl Network {
    pub fn change(&mut self, link: &mut Link, kind: u16, flags: u16, body: &[u8]) -> Result<()> {
        if matches!(kind, NEWLINK | SETLINK) {
            if body.len() < 16 {
                return Err(EINVAL);
            }
            let index = word(&body[4..]);
            if index != 2 {
                return Err(if index == 1 { EOPNOTSUPP } else { ENODEV });
            }
            let Link::Ethernet(e) = link else {
                return Err(ENODEV);
            };
            let attrs = Attributes::parse(&body[16..])?;
            if attrs.number(4, self.mtu)? != self.mtu {
                return Err(EOPNOTSUPP);
            }
            let change = word(&body[12..]);
            let enabled = word(&body[8..]) & 1 != 0;
            if change & 1 != 0 && enabled != self.up {
                self.config.apply(e, enabled)?;
                self.up = enabled;
                self.multicast(1, NEWLINK, &self.link(2));
            }
            return Ok(());
        }
        let base = kind & !1;
        let delete = kind != base;
        if body.len() < if base == NEWADDR { 8 } else { 12 } {
            return Err(EINVAL);
        }
        if !matches!(body[0], 2 | 10) {
            return Err(EAFNOSUPPORT);
        }
        let mut row = Record {
            kind: base,
            body: body.to_vec(),
        };
        if base == NEWADDR {
            let attrs = Attributes::parse(&body[8..])?;
            if attrs.get(6).is_some_and(|b| b.len() != 16)
                || attrs.get(8).is_some_and(|b| b.len() != 4)
            {
                return Err(EINVAL);
            }
            address_metadata(
                &mut row.body,
                attrs.get(8).is_none(),
                attrs.get(6).is_none(),
            );
            let len = if body[0] == 2 { 4 } else { 16 };
            for key in [1, 2] {
                if attrs.get(key).is_some_and(|b| b.len() != len) {
                    return Err(EINVAL);
                }
            }
            if attrs.get(1).is_none() {
                attr(&mut row.body, 1, attrs.get(2).ok_or(EINVAL)?);
            }
            if body[0] == 2 && attrs.get(2).is_none() {
                attr(&mut row.body, 2, attrs.get(1).ok_or(EINVAL)?);
            }
        }
        let pos = self.rows.iter().position(|old| old.matches(&row));
        // Keep only the changed row for rollback if Netstack rejects the update.
        let previous = if delete {
            Some(self.rows.remove(pos.ok_or(ESRCH)?))
        } else if let Some(pos) = pos {
            if flags & 0x200 != 0 || base == NEWADDR {
                return Err(EEXIST);
            }
            Some(std::mem::replace(&mut self.rows[pos], row.clone()))
        } else {
            self.rows.try_reserve(1).map_err(|_| ENOMEM)?;
            self.rows.push(row.clone());
            None
        };
        let (stack, eth) = match link {
            Link::Isolated(s) => (s, None),
            Link::Ethernet(e) => {
                let device = e.id();
                (&mut e.stack, Some(device))
            }
        };
        let result = match body[0] {
            2 => self.v4.apply(stack, &self.lo, eth, &self.rows, &row, delete),
            10 => self.v6.apply(stack, &self.lo, eth, &self.rows, &row, delete),
            _ => Err(EAFNOSUPPORT),
        };
        if let Err(error) = result {
            match (pos, previous) {
                (Some(i), Some(old)) if delete => self.rows.insert(i, old),
                (Some(i), Some(old)) => self.rows[i] = old,
                _ => { self.rows.pop(); }
            }
            return Err(error);
        }
        self.multicast(row.group(), kind, &row.body);
        Ok(())
    }
}

fn marks(attrs: &Attributes, invert: bool) -> Result<MarkMatchers> {
    let mut fields = vec![];
    if attrs.get(10).is_some() || attrs.get(16).is_some() {
        let mask = attrs.number(16, u32::MAX)?;
        let value = attrs.number(10, 0)? & mask;
        fields.push((
            MarkDomain::Mark1,
            MarkMatcher::Marked {
                mask,
                start: value,
                end: value,
                invert,
            },
        ));
    } else if invert {
        return Err(EOPNOTSUPP);
    }
    if let Some(range) = attrs.get(20) {
        if range.len() != 8 || word(range) > word(&range[4..]) {
            return Err(EINVAL);
        }
        fields.push((
            MarkDomain::Mark2,
            MarkMatcher::Marked {
                mask: u32::MAX,
                start: word(range),
                end: word(&range[4..]),
                invert: false,
            },
        ));
    }
    Ok(MarkMatchers::new(fields))
}

mod ipv4 {
    use super::*;
    type I = Ipv4;
    const FAMILY: u8 = 2;
    fn ip(data: &[u8]) -> Result<Ipv4Addr> {
        Ok(Ipv4Addr::new(data.try_into().map_err(|_| EINVAL)?))
    }
    include!("table.rs");
}
mod ipv6 {
    use super::*;
    type I = Ipv6;
    const FAMILY: u8 = 10;
    fn ip(data: &[u8]) -> Result<Ipv6Addr> {
        Ok(Ipv6Addr::from_bytes(data.try_into().map_err(|_| EINVAL)?))
    }
    include!("table.rs");
}
