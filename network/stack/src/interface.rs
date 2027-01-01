use netstack3::core_stack::device::{
    DeviceId, EthernetCreationProperties, EthernetDeviceId, EthernetLinkDevice,
    MaxEthernetFrameSize, RecvEthernetFrameMeta,
};
#[cfg(feature = "integration")]
use netstack3::ip::device::{IpDeviceConfigurationUpdate, Ipv4DeviceConfigurationUpdate};
#[cfg(feature = "integration")]
use netstack3::ip::{Entry, Generation};
#[cfg(feature = "integration")]
use netstack3::net_types::ip::{AddrSubnet, Ipv4, Ipv4Addr};
use netstack3::net_types::{UnicastAddr, ethernet::Mac, ip::Mtu};
use netstack3::{
    HostBindingsCtx, HostDeviceIdentifier, HostDeviceState, RawMetric, Stack, packet::Buf,
};
use std::collections::VecDeque;
use std::time::Duration;

pub type Device = DeviceId<HostBindingsCtx>;
#[cfg(feature = "integration")]
pub type Route4 = Entry<Ipv4Addr, Device>;

pub struct Ethernet {
    // Device IDs own strong references and must drop before StackState.
    pub(crate) eth: EthernetDeviceId<HostBindingsCtx>,
    pub stack: Stack,
    tx: VecDeque<Vec<u8>>,
}

impl Ethernet {
    pub fn new(mac: [u8; 6], mtu: u32) -> Option<Self> {
        let mut stack = Stack::new();
        let eth = stack.api().device::<EthernetLinkDevice>().add_device(
            HostDeviceIdentifier::new("eth0"),
            EthernetCreationProperties {
                mac: UnicastAddr::new(Mac::new(mac))?,
                max_frame_size: MaxEthernetFrameSize::from_mtu(Mtu::new(mtu))?,
                tx_offload_spec: Default::default(),
            },
            RawMetric(100),
            HostDeviceState,
            Default::default(),
        );
        Some(Self {
            stack,
            eth,
            tx: VecDeque::new(),
        })
    }

    pub fn id(&self) -> Device {
        self.eth.clone().into()
    }

    #[cfg(feature = "integration")]
    pub fn set_ipv4(&mut self, enabled: bool) -> Result<(), String> {
        let id = self.id();
        self.stack
            .api()
            .device_ip::<Ipv4>()
            .update_configuration(
                &id,
                Ipv4DeviceConfigurationUpdate {
                    ip_config: IpDeviceConfigurationUpdate {
                        ip_enabled: Some(enabled),
                        ..Default::default()
                    },
                    ..Default::default()
                },
            )
            .map(|_| ())
            .map_err(|e| format!("{e:?}"))
    }

    #[cfg(feature = "integration")]
    pub fn add_v4_address(&mut self, address: AddrSubnet<Ipv4Addr>) -> Result<(), String> {
        let device = self.id();
        self.stack
            .api()
            .device_ip::<Ipv4>()
            .add_ip_addr_subnet(&device, address)
            .map_err(|e| format!("{e:?}"))
    }

    #[cfg(feature = "integration")]
    pub fn replace_v4_routes(&mut self, entries: Vec<Route4>) {
        let mut routes = self.stack.api().routes::<Ipv4>();
        let table = routes.main_table_id();
        let mut generation = Generation::initial();
        let entries = entries
            .into_iter()
            .map(|entry| {
                let record = entry.with_generation(generation);
                generation = generation.next();
                record
            })
            .collect();
        routes.set_routes(&table, entries);
    }

    pub fn poll(&mut self) -> Option<Duration> {
        let report = self.stack.poll();
        self.tx
            .extend(self.stack.take_sent_frames().into_iter().map(|f| f.data));
        report.next_deadline.map(|when| {
            when.into_std()
                .saturating_duration_since(self.stack.now().into_std())
        })
    }
}

// The C++ driver borrows the owner exclusively for each callback. Neither the
// stack nor a socket retains a reference to device-owned DMA memory.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn netstack_receive(port: &mut Ethernet, frame: *const u8, size: usize) {
    let bytes = unsafe { std::slice::from_raw_parts(frame, size) };
    port.stack
        .api()
        .device::<EthernetLinkDevice>()
        .receive_frame(
            RecvEthernetFrameMeta {
                device_id: port.eth.clone(),
                parsing_context: Default::default(),
            },
            Buf::new(bytes.to_vec(), ..),
        );
}

#[unsafe(no_mangle)]
pub unsafe extern "C" fn netstack_transmit(
    port: &mut Ethernet,
    frame: *mut u8,
    capacity: usize,
) -> usize {
    let Some(packet) = port.tx.pop_front() else {
        return 0;
    };
    assert!(packet.len() <= capacity);
    unsafe { std::ptr::copy_nonoverlapping(packet.as_ptr(), frame, packet.len()) };
    packet.len()
}
