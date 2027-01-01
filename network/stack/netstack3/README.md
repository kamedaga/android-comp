# Fuchxia

Build and test Fuchsia's portable Rust networking crates with Cargo, without a Fuchsia platform checkout at build time.

This workspace is for systems and networking engineers who need Netstack3, packet formats, DHCP, or Spinel logic outside the Fuchsia GN build. It preserves the upstream Rust sources, supplies standalone Cargo manifests, and excludes platform-only FIDL and Zircon integrations.

Fuchxia is an independent Cargo packaging project. It is not an official Fuchsia distribution.

## Quick start

### Prerequisites

- Linux or another host supported by the selected crates.
- [Rust 1.97.1](https://github.com/rust-lang/rust/releases/tag/1.97.1), installed automatically by `rustup` from `rust-toolchain.toml`.

Build the complete portable surface:

```sh
cargo build -p fuchxia --features full
```

The command builds the standalone Netstack3, DHCPv4, DHCPv6, and Spinel surfaces. It does not read source or libraries from a Fuchsia checkout.

Install the complete portable surface from crates.io:

```toml
[dependencies]
fuchxia = { version = "0.1.0", features = ["full"] }
```

The umbrella crate exposes:

```rust
use fuchxia::{dhcp, netstack3, spinel};
```

Select only the group you need:

| Feature | Exports |
|---|---|
| `netstack3` (default) | Netstack3 core, network types, packet buffers, and packet formats |
| `dhcp` | DHCPv4 protocol types and the DHCPv6 client core |

| `spinel` | Spinel packet encoding and decoding |
| `full` | All three groups |

Five copied libraries use `fuchxia-` package names because their original names are owned on crates.io. Existing Rust imports stay unchanged: `fuchxia-replace-with` is `replace_with`, `fuchxia-internet-checksum` is `internet_checksum`, `fuchxia-lock-order` is `lock_order`, `fuchxia-packet` is `packet`, and `fuchxia-mdns` is `mdns`.

## Live Netstack3 proof

`netstack3-tap-demo` connects the standalone stack to a fresh Linux TAP interface. It assigns `192.168.77.2/24` to Netstack3 and answers ARP and ICMP echo requests. After it creates the interface, it drops every root identity and Linux capability before it processes frames.

Build and start the bridge in one terminal. Creating a TAP interface requires `CAP_NET_ADMIN`:

```sh
cargo build -p netstack3-tap-demo
sudo target/debug/netstack3-tap-demo
```

Configure and probe the host side in another terminal:

```sh
sudo ip link set ns3demo up
sudo ip addr add 192.168.77.1/24 dev ns3demo
ip route get 192.168.77.2
ping -I ns3demo -c 3 -W 2 192.168.77.2
```

The route command must report `dev ns3demo`. A successful probe reports three replies with no packet loss. The bridge also reports the three requests received by Netstack3 and the three replies emitted by Netstack3. It creates the TAP with `IFF_TUN_EXCL`, so it fails instead of attaching to a pre-existing persistent interface.

## What is portable

The workspace includes 40 Cargo packages grouped around these stacks:

- Netstack3 protocol core, devices, IP, filtering, TCP, UDP, ICMP echo, synchronization, tracing, and lock-order contracts.
- The five standard Netstack3 host integration suites and the optimized loom threading suite.
- Address, packet-buffer, packet-format, checksum, declaration, diagnostics, mDNS, and netsvc support crates.
- DHCPv4 protocol types and DHCPv6 client state logic.
- Spinel packet codecs and their derive macros.
- Test utilities needed to exercise the upstream core through its public test context.

The workspace deliberately excludes FIDL services, component lifecycle code, Zircon handles, Fuchsia async executors, Inspect integration, and device drivers. Those surfaces are platform integrations, not portable Rust crates. There are no compatibility shims for them.

## Source synchronization

Most `crates/*/src` trees are upstream-owned copies. The Rust files under `crates/netstack3-core-integration-tests/tests` and `crates/netstack3-core-loom-tests/tests` are also upstream-owned. `tools/sync-upstream.sh` is their only write path. The local exceptions are the non-FIDL `net-declare` facade and the Linux TAP proof binary.

Refresh from a local Fuchsia checkout:

```sh
FUCHSIA_DIR=/path/to/fuchsia FUCHSIA_REV=HEAD tools/sync-upstream.sh
```

The script resolves `FUCHSIA_REV` to an immutable commit, rejects symlink entries, exports the declared paths from Git objects, removes stale copied files, and records the source revision in the tracked `upstream-sync.log`. The current copy comes from Fuchsia commit `46328feaa31879ebd98c07f02051449688d3fc12`; the log records each package's upstream path. Dirty or untracked worktree files cannot enter the standalone copy. Running the script twice against the same revision produces identical copied-source hashes.

Cargo manifests, the umbrella facade, the TAP binary, workspace policy, and documentation are maintained here. Do not patch copied source to make Cargo pass; fix the manifest translation or refresh from upstream.

## Verification

Run the repository gate:

```sh
cargo fmt --check \
  -p net-declare \
  -p fuchxia \
  -p netstack3-tap-demo
cargo build --workspace --all-targets
cargo test --workspace
cargo test -p netstack3-core-integration-tests --features host-tests
cargo test -p netstack3-core --features testutils
env RUSTFLAGS=--cfg=loom cargo test \
  -p netstack3-core-loom-tests \
  --features loom-tests \
  --release
cargo build -p net-types --no-default-features
cargo build -p fuchxia --features full
cargo clippy --no-deps \
  -p net-declare \
  -p fuchxia \
  -p netstack3-tap-demo \
  --all-targets -- -D warnings
cargo clippy --workspace --all-targets \
  --exclude net-declare \
  --exclude fuchxia \
  --exclude netstack3-tap-demo \
  -- -D warnings -A clippy::all
```

The format gate targets standalone-owned source because stable rustfmt cannot apply Fuchsia's nightly `imports_granularity` setting without rewriting copied files. Clippy warnings are denied for standalone-owned crates. Copied crates are still compiled with rustc warnings denied; `clippy::all` is allowed because their lint policy and source fixes are owned upstream.

The explicit host-test command runs the five portable upstream device, filter, ICMP echo, IP, and UDP integration targets under the same instrumented testutils variants as their GN targets. The explicit optimized loom command runs the upstream threading target with its required `cfg(loom)` and loom-specific dependency variants. Feature gates isolate both test populations from normal workspace unit tests; they also keep the expensive state-space test out of normal workspace builds.

The checked-in pre-commit hook runs the format and two Clippy commands. `cargo-husky` installs the user hook when Cargo uses a repository-local target directory.

Several copied crates disable Cargo doctests because their upstream documentation contains in-module macro sketches or ASCII protocol timelines that Fuchsia's GN targets do not compile as standalone Rust programs. Their unit tests remain enabled. This avoids adding a Cargo-only rustdoc-test target for those crates without rewriting upstream-owned documentation.

## Dependency grounding

Grounded on 2026-08-12. `Cargo.lock` records the exact resolution. The manifest ranges mirror the upstream Fuchsia dependency and API lines; they are not an instruction to update copied source independently. Rust and these crates publish no LTS or end-of-support schedule.

A dependency marked as an upstream API dependency has no release in the previous 12 months. It remains only where copied Fuchsia source uses that API. Replacing one requires an upstream source change, not a standalone compatibility layer. `cargo-husky` is the explicit exception required by the repository's commit-hook contract; its latest release is old.

| Direct package | Resolved version | Release date | Selection basis |
|---|---:|---:|---|
| [anyhow](https://crates.io/crates/anyhow/1.0.104) | 1.0.104 | 2026-07-18 | current stable |
| [arbitrary](https://crates.io/crates/arbitrary/1.4.2) | 1.4.2 | 2025-08-14 | current stable |
| [arc-swap](https://crates.io/crates/arc-swap/1.9.2) | 1.9.2 | 2026-06-28 | current stable |
| [arrayvec](https://crates.io/crates/arrayvec/0.7.8) | 0.7.8 | 2026-07-02 | current stable |
| [assert_matches](https://crates.io/crates/assert_matches/1.5.0) | 1.5.0 | 2021-02-05 | upstream API dependency |
| [bitflags](https://crates.io/crates/bitflags/2.13.1) | 2.13.1 | 2026-07-15 | current stable |
| [bstr](https://crates.io/crates/bstr/1.13.1) | 1.13.1 | 2026-08-10 | current stable |
| [byteorder](https://crates.io/crates/byteorder/1.5.0) | 1.5.0 | 2023-10-06 | upstream API dependency |
| [cargo-husky](https://crates.io/crates/cargo-husky/1.5.0) | 1.5.0 | 2020-01-21 | latest release; required hook installer |
| [cfg-if](https://crates.io/crates/cfg-if/1.0.4) | 1.0.4 | 2025-10-15 | current stable |
| [criterion](https://crates.io/crates/criterion/0.8.2) | 0.8.2 | 2026-02-04 | current stable |
| [derivative](https://crates.io/crates/derivative/2.2.0) | 2.2.0 | 2021-01-23 | upstream API dependency |
| [either](https://crates.io/crates/either/1.17.0) | 1.17.0 | 2026-07-24 | current stable |
| [hex](https://crates.io/crates/hex/0.4.3) | 0.4.3 | 2021-03-03 | upstream API dependency |
| [hmac](https://crates.io/crates/hmac/0.13.0) | 0.13.0 | 2026-03-29 | current stable |
| [itertools](https://crates.io/crates/itertools/0.14.0) | 0.14.0 | 2024-12-31 | upstream 0.14 API; 0.15.0 is current stable |
| [libc](https://crates.io/crates/libc/0.2.189) | 0.2.189 | 2026-07-21 | current stable 0.2 line |
| [log](https://crates.io/crates/log/0.4.33) | 0.4.33 | 2026-06-20 | current stable |
| [loom](https://crates.io/crates/loom/0.7.2) | 0.7.2 | 2024-04-23 | upstream API dependency |
| [lru-cache](https://crates.io/crates/lru-cache/0.1.2) | 0.1.2 | 2019-03-21 | upstream API dependency |
| [num](https://crates.io/crates/num/0.4.3) | 0.4.3 | 2024-05-08 | upstream API dependency |
| [num-derive](https://crates.io/crates/num-derive/0.4.2) | 0.4.2 | 2024-02-06 | upstream 0.4 API; 0.5.1 is current stable |
| [num-traits](https://crates.io/crates/num-traits/0.2.19) | 0.2.19 | 2024-05-03 | upstream API dependency |
| [once_cell](https://crates.io/crates/once_cell/1.21.4) | 1.21.4 | 2026-03-12 | current stable |
| [proc-macro2](https://crates.io/crates/proc-macro2/1.0.107) | 1.0.107 | 2026-07-19 | current stable |
| [proptest](https://crates.io/crates/proptest/1.11.0) | 1.11.0 | 2026-03-24 | current stable |
| [quote](https://crates.io/crates/quote/1.0.47) | 1.0.47 | 2026-07-19 | current stable |
| [rand](https://crates.io/crates/rand/0.9.5) | 0.9.5 | 2026-07-11 | upstream 0.9 API; 0.10.2 is current stable |
| [rand_xorshift](https://crates.io/crates/rand_xorshift/0.4.0) | 0.4.0 | 2025-01-27 | upstream 0.4 API; 0.5.0 is current stable |
| [ref-cast](https://crates.io/crates/ref-cast/1.0.26) | 1.0.26 | 2026-07-18 | current stable |
| [scopeguard](https://crates.io/crates/scopeguard/1.2.0) | 1.2.0 | 2023-07-17 | upstream API dependency |
| [serde](https://crates.io/crates/serde/1.0.229) | 1.0.229 | 2026-07-18 | current stable |
| [sha2](https://crates.io/crates/sha2/0.11.0) | 0.11.0 | 2026-03-25 | current stable |
| [siphasher](https://crates.io/crates/siphasher/1.0.3) | 1.0.3 | 2026-05-03 | current stable |
| [smallvec](https://crates.io/crates/smallvec/1.15.2) | 1.15.2 | 2026-06-11 | current stable |
| [static_assertions](https://crates.io/crates/static_assertions/1.1.0) | 1.1.0 | 2019-11-03 | upstream API dependency |
| [strum](https://crates.io/crates/strum/0.28.0) | 0.28.0 | 2026-02-22 | current stable |
| [strum_macros](https://crates.io/crates/strum_macros/0.28.0) | 0.28.0 | 2026-02-22 | current stable |
| [syn](https://crates.io/crates/syn/2.0.119) | 2.0.119 | 2026-07-15 | upstream 2.x API; 3.0.3 is current stable |
| [test-case](https://crates.io/crates/test-case/3.3.1) | 3.3.1 | 2023-11-17 | upstream API dependency |
| [thiserror](https://crates.io/crates/thiserror/2.0.20) | 2.0.20 | 2026-08-08 | current stable |
| [unicase](https://crates.io/crates/unicase/2.9.0) | 2.9.0 | 2026-01-06 | current stable |
| [uuid](https://crates.io/crates/uuid/1.24.0) | 1.24.0 | 2026-07-15 | current stable |
| [zerocopy](https://crates.io/crates/zerocopy/0.8.56) | 0.8.56 | 2026-08-06 | current stable |

## License

The copied Fuchsia sources and this workspace use the two-clause BSD license in [`LICENSE`](LICENSE). Each package archive contains an identical `LICENSE` file and declares the SPDX identifier `BSD-2-Clause`, matching the official [Fuchsia license](https://fuchsia.googlesource.com/fuchsia/+/refs/heads/main/LICENSE). Fuchsia's patent grant is separate from the SPDX copyright-license identifier.
