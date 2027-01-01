// Linux x86_64 ifreq. The network task resolves names and attributes from the
// same interface and address state used by rtnetlink and packet delivery.
use crate::engine::{Engine, Message};
use crate::netlink::*;
use libc::{EADDRNOTAVAIL, EINVAL, ENODEV, ENOTTY, EOPNOTSUPP, EPERM};
const GET_NAME: u32 = 0x8910;
const GET_FLAGS: u32 = 0x8913;
const SET_FLAGS: u32 = 0x8914;
const SET_ADDR: u32 = 0x8916;
const SET_MASK: u32 = 0x891c;
const GET_ADDR: u32 = 0x8915;
const GET_BROADCAST: u32 = 0x8919;
const GET_MASK: u32 = 0x891b;
const GET_MTU: u32 = 0x8921;
const SET_MTU: u32 = 0x8922;
const GET_HWADDR: u32 = 0x8927;
const GET_INDEX: u32 = 0x8933;

fn request(engine: &mut Engine, uid: u32, req: &Message, out: &mut Message) -> Result<()> {
    if req.len != 40 {
        return Err(EINVAL);
    }
    let net = &mut engine.network;
    let name = &req.data[..16];
    let data = &req.data[16..40];
    let index = if req.arg == GET_NAME {
        word(data)
    } else {
        match name.split(|b| *b == 0).next() {
            Some(b"lo") => 1,
            Some(b"eth0") => 2,
            _ => return Err(ENODEV),
        }
    };
    if index != 1 && (index != 2 || net.mac.is_none()) {
        return Err(ENODEV);
    }
    let link = net.link(index);
    let attrs = Attributes::parse(&link[16..])?;
    let ifname = attrs.get(3).ok_or(ENODEV)?;
    out.data[..ifname.len()].copy_from_slice(ifname);
    let outdata = &mut out.data[16..40];
    match req.arg {
        GET_NAME | GET_INDEX => outdata[..4].copy_from_slice(&index.to_ne_bytes()),
        GET_FLAGS => outdata[..2].copy_from_slice(&link[8..10]),
        GET_HWADDR => {
            outdata[..2].copy_from_slice(&link[2..4]);
            outdata[2..8].copy_from_slice(attrs.get(1).ok_or(ENODEV)?);
        }
        GET_MTU => outdata[..4].copy_from_slice(attrs.get(4).ok_or(ENODEV)?),
        GET_ADDR | GET_BROADCAST | GET_MASK => {
            let row = net
                .rows
                .iter()
                .find(|r| r.kind == NEWADDR && r.body[0] == 2 && word(&r.body[4..]) == index)
                .ok_or(EADDRNOTAVAIL)?;
            let address = Attributes::parse(&row.body[8..])?;
            let local = address.get(2).or(address.get(1)).ok_or(EADDRNOTAVAIL)?;
            let mask = u32::MAX.checked_shl(32 - row.body[1] as u32).unwrap_or(0);
            let ip = u32::from_be_bytes(local.try_into().map_err(|_| EINVAL)?);
            let value = match req.arg {
                GET_MASK => mask,
                GET_BROADCAST => ip | !mask,
                _ => ip,
            };
            outdata[0] = 2;
            outdata[4..8].copy_from_slice(&value.to_be_bytes());
        }
        SET_ADDR | SET_MASK => {
            if !matches!(uid, 0 | 1000 | 1073) {
                return Err(EPERM);
            }
            if index != 2 {
                return Err(EOPNOTSUPP);
            }
            let old = net
                .rows
                .iter()
                .find(|row| {
                    row.kind == NEWADDR && row.body[0] == 2 && word(&row.body[4..]) == index
                })
                .cloned();
            let value = u32::from_be_bytes(data[4..8].try_into().unwrap());
            let (local, prefix) = if req.arg == SET_MASK {
                if value.leading_ones() + value.trailing_zeros() != 32 {
                    return Err(EINVAL);
                }
                let row = old.as_ref().ok_or(EADDRNOTAVAIL)?;
                let ip = Attributes::parse(&row.body[8..])?
                    .get(2)
                    .ok_or(EADDRNOTAVAIL)?;
                (ip, value.leading_ones() as u8)
            } else {
                (&data[4..8], old.as_ref().map_or(32, |r| r.body[1]))
            };
            let mut addr = vec![2, prefix, 128, 0, 2, 0, 0, 0];
            attr(&mut addr, 2, local);
            attr(&mut addr, 3, b"eth0\0");
            if let Some(row) = &old {
                net.change(&mut engine.link, DELADDR, 0, &row.body)?;
            }
            if local != [0; 4] {
                if let Err(err) = net.change(&mut engine.link, NEWADDR, 0, &addr) {
                    if let Some(row) = old {
                        let _ = net.change(&mut engine.link, NEWADDR, 0, &row.body);
                    }
                    return Err(err);
                }
            }
        }
        SET_MTU | SET_FLAGS => {
            if !matches!(uid, 0 | 1000 | 1073) {
                return Err(EPERM);
            }
            if req.arg == SET_FLAGS {
                let mut msg = link[..16].to_vec();
                msg[8..10].copy_from_slice(&data[..2]);
                msg[12] = 1;
                net.change(&mut engine.link, SETLINK, 0, &msg)?;
            } else if attrs.number(4, 0)? != word(data) {
                return Err(EOPNOTSUPP);
            }
        }
        _ => return Err(ENOTTY),
    }
    out.len = 40;
    Ok(())
}

#[unsafe(no_mangle)]
pub extern "C" fn ns_ifreq(engine: &mut Engine, uid: u32, req: &Message, out: &mut Message) -> i32 {
    request(engine, uid, req, out).map_or_else(|e| -e, |()| 0)
}
