#![deny(unreachable_patterns, non_snake_case)]
#![recursion_limit = "512"]
mod engine;
#[cfg(feature = "integration")]
mod external;
mod filter;
mod ifreq;
mod interface;
mod netlink;
mod packet;
mod routing;
mod socket;
mod sysctl;

#[cfg(any(test, feature = "integration"))]
mod check;

#[cfg(target_os = "l4re")]
#[unsafe(no_mangle)]
pub fn l4re_random(bytes: &mut [u8]) {
    getrandom::fill(bytes).expect("L4Re network entropy unavailable");
}

#[cfg(feature = "integration")]
#[unsafe(no_mangle)]
pub extern "C" fn check_routes() {
    check::run();
}

#[test]
fn virtual_ethernet() {
    check::run();
}
