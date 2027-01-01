// Classic socket filters (SO_ATTACH_FILTER), distinct from Android's eBPF
// cgroup programs. Instructions and metadata use native byte order, packet
// loads use network byte order. All jumps must remain inside the program.
use libc::EINVAL;

struct Instruction {
    code: u16,
    yes: u8,
    no: u8,
    value: u32,
}

pub struct Filter(Vec<Instruction>);
impl Filter {
    pub fn load(bytes: &[u8]) -> Result<Self, i32> {
        if bytes.is_empty() || bytes.len() > 4096 * 8 || !bytes.len().is_multiple_of(8) {
            return Err(EINVAL);
        }
        let mut code = Vec::with_capacity(bytes.len() / 8);
        for (pc, raw) in bytes.chunks_exact(8).enumerate() {
            let op = u16::from_ne_bytes([raw[0], raw[1]]);
            let value = u32::from_ne_bytes(raw[4..].try_into().unwrap());
            let (yes, no) = (raw[2], raw[3]);
            let remaining = bytes.len() / 8 - pc - 1;
            let valid = match op {
                0x00 | 0x01 | 0x20 | 0x28 | 0x30 | 0x40 | 0x48 | 0x50 | 0x80 | 0x81 | 0xb1 => true,
                0x02 | 0x03 | 0x60 | 0x61 => value < 16,
                0x04 | 0x0c | 0x14 | 0x1c | 0x24 | 0x2c | 0x3c | 0x44 | 0x4c | 0x54 | 0x5c
                | 0x6c | 0x7c | 0x84 | 0x9c | 0xa4 | 0xac => true,
                0x34 | 0x94 => value != 0,
                0x64 | 0x74 => value < 32,
                0x05 => (value as usize) < remaining,
                0x15 | 0x1d | 0x25 | 0x2d | 0x35 | 0x3d | 0x45 | 0x4d => {
                    (yes.max(no) as usize) < remaining
                }
                0x06 | 0x16 | 0x07 | 0x87 => true,
                _ => false,
            };
            if !valid {
                return Err(EINVAL);
            }
            code.push(Instruction {
                code: op,
                yes,
                no,
                value,
            });
        }
        if !matches!(code.last().map(|i| i.code), Some(0x06 | 0x16)) {
            return Err(EINVAL);
        }
        Ok(Self(code))
    }
    pub fn length(&self, frame: &[u8], raw: bool, index: u32, kind: u8) -> usize {
        self.evaluate(frame, raw, index, kind).unwrap_or(0) as usize
    }
    fn evaluate(&self, frame: &[u8], raw: bool, index: u32, kind: u8) -> Option<u32> {
        // Linux classic BPF uses negative offsets for metadata and header-relative
        // loads. The Android DHCP filter uses NET_OFF for both MSH and IND.
        const LL_OFF: u32 = 0xffe00000;
        const NET_OFF: u32 = 0xfff00000;
        const AD_OFF: u32 = 0xfffff000;
        let network = frame.get(14..)?;
        let bytes = if raw { frame } else { network };
        let load = |offset: u32, width: u16| -> Option<u32> {
            let b = if offset >= AD_OFF {
                return match offset - AD_OFF {
                    0 => Some(u16::from_be_bytes([frame[12], frame[13]]) as u32),
                    4 => Some(kind as u32),
                    8 => Some(index),
                    28 => Some(if index == 1 { 772 } else { 1 }),

                    52 => Some(14),
                    _ => None,
                };
            } else if offset >= NET_OFF {
                network.get((offset - NET_OFF) as usize..)?
            } else if offset >= LL_OFF {
                frame.get((offset - LL_OFF) as usize..)?
            } else {
                bytes.get(offset as usize..)?
            };
            Some(match width {
                0 => u32::from_be_bytes(b.get(..4)?.try_into().ok()?),
                8 => u16::from_be_bytes(b.get(..2)?.try_into().ok()?) as u32,
                _ => *b.first()? as u32,
            })
        };
        let mut mem = [0u32; 16];
        let (mut a, mut x, mut pc) = (0u32, 0u32, 0usize);
        while let Some(i) = self.0.get(pc) {
            pc += 1;
            let k = i.value;
            let src = if i.code & 8 != 0 { x } else { k };
            match i.code & 7 {
                0 | 1 => {
                    let val = match i.code & 0xe0 {
                        0 => k,
                        0x60 => mem[k as usize],
                        0x80 => bytes.len() as u32,
                        0xa0 => (load(k, 16)? & 15) * 4,
                        mode => {
                            let offset = if mode == 0x40 { x.checked_add(k)? } else { k };
                            load(offset, i.code & 0x18)?
                        }
                    };
                    if i.code & 1 == 0 { a = val } else { x = val }
                }
                2 => mem[k as usize] = a,
                3 => mem[k as usize] = x,
                4 => {
                    a = match i.code & 0xf0 {
                        0 => a.wrapping_add(src),
                        0x10 => a.wrapping_sub(src),
                        0x20 => a.wrapping_mul(src),
                        0x30 => a.checked_div(src)?,
                        0x40 => a | src,
                        0x50 => a & src,
                        0x60 => a.checked_shl(src).unwrap_or(0),
                        0x70 => a.checked_shr(src).unwrap_or(0),
                        0x80 => a.wrapping_neg(),
                        0x90 => a.checked_rem(src)?,
                        0xa0 => a ^ src,
                        _ => return None,
                    }
                }
                5 => {
                    let taken = match i.code & 0xf0 {
                        0 => {
                            pc += k as usize;
                            continue;
                        }
                        0x10 => a == src,
                        0x20 => a > src,
                        0x30 => a >= src,
                        0x40 => a & src != 0,
                        _ => return None,
                    };
                    pc += if taken { i.yes } else { i.no } as usize;
                }
                6 => return Some(if i.code == 6 { k } else { a }),
                7 => {
                    if i.code == 7 {
                        x = a
                    } else {
                        a = x
                    }
                }
                _ => return None,
            }
        }
        None
    }
}

#[test]
fn filter_bounds() {
    let mut program = [
        0x28, 0, 0, 0, 12, 0, 0, 0, 0x15, 0, 0, 1, 0, 8, 0, 0, 6, 0, 0, 0, 255, 0, 0, 0, 6, 0, 0,
        0, 0, 0, 0, 0,
    ];
    let f = Filter::load(&program).unwrap();
    let mut frame = [0; 14];
    assert_eq!(f.length(&frame, true, 2, 0), 0);
    frame[12] = 8;
    assert_eq!(f.length(&frame, true, 2, 0), 255);
    assert_eq!(f.length(&frame[..13], true, 2, 0), 0);
    program[11] = 2;
    assert!(Filter::load(&program).is_err());
}

#[test]
fn dhcp_header_relative_loads() {
    let mut program = Vec::new();
    // Load IPv4 IHL and read the UDP destination, even with IP options.
    for (code, k) in [(0xb1u16, 0xfff00000u32), (0x48, 0xfff00002), (0x16, 0)] {
        program.extend_from_slice(&code.to_ne_bytes());
        program.extend_from_slice(&[0; 2]);
        program.extend_from_slice(&k.to_ne_bytes());
    }
    let filter = Filter::load(&program).unwrap();
    let mut frame = [0; 14 + 24 + 8];
    frame[14] = 0x46;
    frame[14 + 24 + 3] = 68;
    for raw in [true, false] {
        assert_eq!(filter.length(&frame, raw, 2, 0), 68);
        assert_eq!(filter.length(&frame[..41], raw, 2, 0), 0);
    }
}
