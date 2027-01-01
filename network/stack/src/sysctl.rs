// Per-interface Linux controls. Changes are committed only after the stack
// accepts the configuration, and survive subsequent link down/up transitions.
use crate::engine::{Engine, Link, Message};
use crate::interface::Ethernet;
use libc::{EINVAL, ENODEV, ENOENT, EPERM};
use netstack3::ip::device::{
    IidGenerationConfiguration, StableSlaacAddressConfiguration, TemporarySlaacAddressConfiguration,
};
use netstack3::ip::device::{
    IpDeviceConfigurationUpdate, Ipv4DeviceConfigurationUpdate, Ipv6DeviceConfigurationUpdate,
};
use netstack3::net_types::ip::{Ipv4, Ipv6};

#[derive(Clone, Copy)]
pub struct Config {
    disabled: bool,
    privacy: i32,
    accept_ra: i32,
    default_route: bool,
    autoconf: bool,
    forwarding4: bool,
    forwarding6: bool,
    dad: u16,
    solicit: u8,
    addr_gen_mode: i32,
}

impl Default for Config {
    fn default() -> Self {
        Self {
            disabled: false,
            privacy: 0,
            accept_ra: 1,
            default_route: true,
            autoconf: true,
            forwarding4: false,
            forwarding6: false,
            dad: 1,
            solicit: 3,
            addr_gen_mode: 0,
        }
    }
}
impl Config {
    fn update(&mut self, path: &str, set: Option<i32>) -> Result<i32, i32> {
        let switch = |v: &mut bool| {
            if let Some(n) = set {
                if !matches!(n, 0 | 1) {
                    return Err(EINVAL);
                }
                *v = n != 0;
            }
            Ok(*v as i32)
        };
        match path {
            "ipv4/ip_forward" | "ipv4/conf/all/forwarding" | "ipv4/conf/eth0/forwarding" => {
                switch(&mut self.forwarding4)
            }
            "ipv6/conf/all/forwarding" | "ipv6/conf/eth0/forwarding" => {
                switch(&mut self.forwarding6)
            }
            "ipv6/conf/eth0/disable_ipv6" => switch(&mut self.disabled),
            "ipv6/conf/eth0/accept_ra_defrtr" => switch(&mut self.default_route),
            "ipv6/conf/eth0/autoconf" => switch(&mut self.autoconf),
            "ipv6/conf/eth0/use_tempaddr" => {
                if let Some(value) = set {
                    self.privacy = value;
                }
                Ok(self.privacy)
            }
            "ipv6/conf/eth0/accept_ra" => {
                if let Some(value) = set {
                    if !(0..=2).contains(&value) {
                        return Err(EINVAL);
                    }
                    self.accept_ra = value;
                }
                Ok(self.accept_ra)
            }
            "ipv6/conf/eth0/addr_gen_mode" => {
                if let Some(value) = set {
                    if !(0..=3).contains(&value) {
                        return Err(EINVAL);
                    }
                    self.addr_gen_mode = value;
                }
                Ok(self.addr_gen_mode)
            }
            "ipv6/conf/eth0/dad_transmits" => {
                if let Some(value) = set {
                    self.dad = value.try_into().map_err(|_| EINVAL)?;
                }
                Ok(self.dad as i32)
            }
            "ipv6/conf/eth0/router_solicitations" => {
                if let Some(value) = set {
                    self.solicit = value.try_into().map_err(|_| EINVAL)?;
                }
                Ok(self.solicit as i32)
            }
            _ => Err(ENOENT),
        }
    }
    pub fn apply(&self, e: &mut Ethernet, up: bool) -> Result<(), i32> {
        let id = e.id();
        let enabled = up && !self.disabled;
        let ra = self.accept_ra == 2 || self.accept_ra == 1 && !self.forwarding6;
        let mut config = Ipv6DeviceConfigurationUpdate {
            ip_config: IpDeviceConfigurationUpdate {
                ip_enabled: Some(enabled),
                unicast_forwarding_enabled: Some(self.forwarding6),
                dad_transmits: Some(std::num::NonZeroU16::new(self.dad)),
                gmp_enabled: Some(true),
                ..Default::default()
            },
            max_router_solicitations: Some(if ra {
                std::num::NonZeroU8::new(self.solicit)
            } else {
                None
            }),
            ..Default::default()
        };
        config.route_discovery_config.allow_default_route = Some(ra && self.default_route);
        config.slaac_config.stable_address_configuration =
            Some(if ra && self.autoconf && self.addr_gen_mode != 1 {
                StableSlaacAddressConfiguration::Enabled {
                    iid_generation: if self.addr_gen_mode == 0 {
                        IidGenerationConfiguration::Eui64
                    } else {
                        IidGenerationConfiguration::Opaque { idgen_retries: 3 }
                    },
                }
            } else {
                StableSlaacAddressConfiguration::Disabled
            });
        config.slaac_config.temporary_address_configuration =
            Some(if ra && self.autoconf && self.privacy > 0 {
                TemporarySlaacAddressConfiguration::enabled_with_rfc_defaults()
            } else {
                TemporarySlaacAddressConfiguration::Disabled
            });
        let old = e
            .stack
            .api()
            .device_ip::<Ipv6>()
            .update_configuration(&id, config)
            .map_err(|_| EINVAL)?;
        if e.stack
            .api()
            .device_ip::<Ipv4>()
            .update_configuration(
                &id,
                Ipv4DeviceConfigurationUpdate {
                    ip_config: IpDeviceConfigurationUpdate {
                        ip_enabled: Some(up),
                        unicast_forwarding_enabled: Some(self.forwarding4),
                        gmp_enabled: Some(true),
                        ..Default::default()
                    },
                    ..Default::default()
                },
            )
            .is_err()
        {
            let _ = e
                .stack
                .api()
                .device_ip::<Ipv6>()
                .update_configuration(&id, old);
            return Err(EINVAL);
        }
        Ok(())
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn ns_sysctl(
    engine: &mut Engine,
    uid: u32,
    req: &Message,
    out: &mut Message,
) -> i32 {
    if req.len as usize > req.data.len() {
        return -EINVAL;
    }
    let Ok(path) = std::str::from_utf8(&req.data[..req.len as usize]) else {
        return -EINVAL;
    };
    if req.flags != 0 && uid != 0 {
        return -EPERM;
    }
    let mut cfg = engine.network.config;
    let value = match cfg.update(path, (req.flags != 0).then_some(req.arg as i32)) {
        Ok(v) => v,
        Err(error) => return -error,
    };
    if let Link::Ethernet(e) = &mut engine.link {
        if req.flags != 0 {
            if let Err(error) = cfg.apply(e, engine.network.up) {
                return -error;
            }
        }
    } else if path.contains("/eth0/") {
        return -ENODEV;
    }
    engine.network.config = cfg;
    out.arg = value as u32;
    0
}
