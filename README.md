# tinyvmm

A lightweight KVM/WHPX hypervisor written in C++20, with a small, clearly
layered codebase and host-backend abstractions for Linux and Windows.

## Status

tinyvmm boots modern firmware and UEFI applications over a serial console using a
deliberately minimal, chipset-free substrate:

- **PVH direct boot** (Xen `hvm_start_info`) — no `fw_cfg`, no legacy BIOS. The
  VMM loads a PVH ELF, builds an e820 map, and enters 32-bit protected mode.
- **virtio-scsi** and **virtio-net** over modern virtio-pci with **MSI-X**
  interrupts (injected through KVM or WHPX), PCI config via legacy I/O ports and
  **ECAM**, a **16550 serial** console, KVM's in-kernel irqchip or tinyvmm's
  userspace I/O APIC for WHPX legacy IRQs, and a debug-exit device. The virtqueues support both the
  **split** and **packed** layouts with `INDIRECT_DESC`, `EVENT_IDX`, `IN_ORDER`,
  `RING_RESET`, and `NOTIFICATION_DATA`.
- A **queue-per-core** virtio transport (one request virtqueue per guest CPU,
  serviced in parallel) feeding a **multithreaded block storage layer**
  (`core/block`): disk transfers are dispatched to a thread pool and run off the
  vCPU threads, across all cores at once, straight in and out of guest memory.
  The platform block seam selects Linux **io_uring** or Windows **IO Ring** when
  available, falling back to positioned file I/O otherwise.
- Two interchangeable **virtio-net** backends behind one seam on Linux: a
  high-performance **multiqueue TAP** device (zero-copy to the kernel, with
  io_uring readiness, vectored packet I/O, and `/dev/vhost-net` offload through
  KVM ioeventfd/irqfd when the guest programs compatible split rings) and a
  portable **userspace NAT engine** (`core/net`) that reverse-engineers the
  guest's frames onto ordinary host sockets, so the guest reaches the network
  with no host configuration. Windows currently supports the userspace NAT mode.

End to end, it boots a stock Linux PVH kernel that enumerates the virtio-scsi
HBA, attaches the SCSI disk, and mounts its root filesystem over the serial
console. Disks are raw images by default; an `.iso` is attached as a read-only
2048-byte-block disk and can be mounted with `mount -t iso9660`.

A PVH serial stub remains as the smallest smoke test.

## Layout

The three source folders form a strict, one-directional stack: `platform/`
depends on nothing internal, `core/` depends only on `platform/`, and `devices/`
depends on both.

- `core/` — the host- and architecture-agnostic hypervisor engine and device
  model (`Machine`, the `DeviceBus` that routes trapped vCPU port-I/O and MMIO to
  `IoDevice`/`MmioDevice`, `PciDevice`/`PciConfigSpace`, the portable `block/`
  request pool (`BlockPool`), the portable `net/` userspace network engine (a NAT
  stack that reverse-engineers virtio-net frames onto host sockets), `acpi/` table
  generation, the PVH boot protocol and ELF loader).
- `devices/` — OS-agnostic device emulation: `char/Uart16550`, the
  `chipset/IsaDevice` glue device (MC146818 RTC, i8042 reset, and isa-debug-exit),
  `pci/PciHostBridge`, and
  `virtio/VirtioPciDevice`/`VirtQueue`/`VirtioScsi`/`VirtioNet`.
- `platform/` — the Linux/KVM and Windows/WHPX backends plus every OS-/arch-specific service the
  engine builds on: the hypervisor (`Hypervisor`, `Vcpu`, `GuestIoDispatcher`,
  `MsiController`/`LegacyInterruptController`, `MemoryRegion`), guest memory
  (`GuestMemory`), console I/O (`Console`/`ConsoleStream`/`ConsoleHost`), logging,
  the block backend (`BlockDevice` + `createBlockDevice`, the io_uring / IO Ring
  seam) and the network seam (`NetworkBackend`): the multiqueue-TAP backend
  (`TapNetworkBackend`) and the host-socket reactor (`HostSocket`) the
  userspace engine drives.
- `scripts/` — the TAP/iperf3 network stress-test harness.

## Building

```sh
cmake -S . -B build
cmake --build build -j
./build/tinyvmm --help
```

Requirements: a C++20 compiler (tested with g++ 15 on Linux), CMake >= 3.20,
and a host accelerator: `/dev/kvm` access on Linux (membership of the `kvm`
group) or Windows Hypervisor Platform enabled on x86-64 Windows.

> On WSL, configure the build in a native (ext4) directory rather than under
> `/mnt/...`, which can reject CMake's setup with `Operation not permitted`.

## Booting firmware / a UEFI app over serial

> Storage is now exposed as **virtio-scsi**. `rust-hypervisor-firmware` speaks
> only virtio-blk, so it no longer enumerates the boot disk; use a virtio-scsi
> aware payload (a Linux PVH kernel, or an EDK2/OVMF build that includes
> `VirtioScsiDxe`).

Supply a PVH-capable firmware image and a virtio-scsi boot disk, then configure
them directly:

```sh
cat > config.ini <<'EOF'
[system]
firmware-path = "hypervisor-fw"
memory = 256

[serial.0]
enabled = true
output = "stdio"

[disk.0]
filepath = "boot.img"
read-only = false
EOF

./build/tinyvmm --config config.ini   # prints "EFI OK" over serial
```

Console output is configured with `[serial.N]` sections. `output = "stdio"`
uses the terminal; any other value is a path to a log file or FIFO:

```ini
[serial.0]
enabled = true
output = "serial.log"
```

When no `[logging]` section is present and an enabled serial console uses
`stdio`, tinyvmm suppresses its own diagnostic logs so the terminal carries only
guest console traffic. To keep logs, route them to a distinct output:

```ini
[logging]
enabled = true
output = "tinyvmm.log"
level = "warn"
```

## Direct-booting a Linux kernel with an initramfs

A PVH-capable Linux kernel (an uncompressed `vmlinux` ELF carrying the Xen
`PHYS32_ENTRY` note, as built with `CONFIG_PVH=y`) can be booted directly, with
an optional initramfs handed to it as a PVH boot module:

```ini
[system]
memory = 1024
cpus = 1

[boot]
kernel = "vmlinux"
initrd = "initramfs.img"
cmdline = "console=ttyS0,115200n8 root=/dev/vda2 rootfstype=ext4"

[serial.0]
enabled = true
output = "stdio"

[disk.0]
filepath = "rootfs.img"
read-only = false

[net]
mode = "user"
```

The initramfs is placed high in guest RAM (below 4 GiB, page-aligned, clear of
the kernel), following QEMU's `x86_load_linux` placement. The kernel finds it
through the `hvm_start_info` module list. Virtqueue completions are signalled
with **MSI-X** interrupts, so a stock Linux kernel boots all the way to a serial
login prompt.

`tinyvmm` reads `config.ini` in the current directory by default, or a path
passed with `--config`. Relative paths inside the INI are resolved relative to
the config file. `[disk]` or `[disk.N]` sections attach virtio-scsi disks in
file order (one SCSI target per PCI function); a `.iso` filepath is presented
read-only with 2048-byte blocks regardless of the `read-only` key. `[serial.0]`
through `[serial.3]` map to the standard x86 COM ports.

The optional `[net]` section attaches a virtio-net PCI function and picks one of
two backends with `mode`. Both present the same multiqueue NIC: one virtqueue
pair per guest CPU (capped), with the active pair count negotiated through the
control queue, so receive and transmit scale across cores.

- `mode = "tap"` (the default when `tap-device` is set) is the high-performance
  Linux backend: it opens one `IFF_MULTI_QUEUE` TAP queue per pair and moves
  frames zero-copy between the guest's virtqueue buffers and the kernel. Requires
  a preconfigured TAP interface named by `tap-device`. vhost-net offload is
  attempted by default; set `vhost-offload = false` to force the userspace
  virtio-net data path over the TAP queues.
- `mode = "user"` (the default when no `tap-device` is set) is the portable
  userspace NAT engine (`core/net`): it reverse-engineers the guest's
  Ethernet/ARP/IPv4/ICMP/UDP/TCP frames and bridges flows onto ordinary host
  sockets, so the guest reaches the network with **no host setup**. It answers
  ARP and DHCP (leasing the guest `10.0.2.15` behind gateway `10.0.2.2`), replies
  to gateway pings, and NATs UDP and TCP. `dns = "a.b.c.d"` overrides the DNS
  server handed to the guest (default `8.8.8.8`).

  Some live installers, including Alpine, leave the NIC administratively down.
  Bring it up inside the guest before testing networking:

  ```sh
  ip link set lo up
  ip link set eth0 up
  udhcpc -i eth0
  ```

`mac-address = "xx:xx:xx:xx:xx:xx"` overrides the guest NIC's default MAC in
either mode. `[logging]` accepts `enabled`, `output`, and `level` (`info`,
`warn`, or `error`) and uses the same `stdio`/path output model as serial
devices. Enabled serial ports and logging must each use a unique output.
`boot.cmdline` can be either raw kernel command-line text or a path to a text
file.

## Testing TAP networking

On Linux, install `iproute2`, `iperf3`, and `tcpdump`, then run:

```sh
scripts/test-network.sh
```

The script creates a multiqueue TAP device, assigns the host endpoint, starts an
`iperf3` server in the background with its output discarded, and prints the
matching tinyvmm configuration and guest commands. It enables vhost-net and then
runs `tcpdump` in the foreground. Press Ctrl-C to stop the capture, server, and
TAP device.

The TAP name can be passed as the first argument. Host/guest addresses, port,
duration, and parallel stream count can be overridden with `HOST_CIDR`,
`GUEST_CIDR`, `IPERF_PORT`, `TEST_SECONDS`, and `PARALLEL_STREAMS`.

## Contributing

See [AGENTS.md](AGENTS.md) for the architecture rules, WebKit/ISO C++ coding
style, and commit-message format that all contributions must follow.
