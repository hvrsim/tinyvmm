# tinyvmm

A lightweight, cross-platform hypervisor written in C++20. It boots guests using
the host's native virtualization stack — **KVM** on Linux and **WHPX** on Windows
(in progress) — with a small, clearly layered codebase.

## Status

tinyvmm boots modern firmware and UEFI applications over a serial console using a
deliberately minimal, chipset-free substrate:

- **PVH direct boot** (Xen `hvm_start_info`) — no `fw_cfg`, no legacy BIOS. The
  VMM loads a PVH ELF, builds an e820 map, and enters 32-bit protected mode.
- **virtio-blk** and **virtio-net** over modern virtio-pci with **MSI-X**
  interrupts (injected through KVM), PCI config via legacy I/O ports and **ECAM**,
  a **16550 serial** console, an in-kernel KVM interrupt controller, and a
  debug-exit device. The virtqueues support both the **split** and **packed**
  layouts with `INDIRECT_DESC`, `EVENT_IDX`, `IN_ORDER`, `RING_RESET`, and
  `NOTIFICATION_DATA`.

End to end, it runs cloud-hypervisor's **rust-hypervisor-firmware**, which
enumerates the virtio-blk disk, parses the **GPT**, mounts the **FAT** EFI System
Partition, loads `\EFI\BOOT\BOOTX64.EFI`, and executes it — printing over serial:

```
[INFO] Booting with PVH Boot Protocol
[INFO] Virtio block device configured. Capacity: 102400 sectors
[INFO] Found EFI partition
[INFO] Found bootloader: \EFI\BOOT\BOOTX64.EFI
EFI OK
```

A PVH serial stub remains as the smallest smoke test. The **WHPX** (Windows)
backend is scaffolded.

## Layout

- `core/` — hypervisor model and interfaces (`Machine`, `Hypervisor`, `Vcpu`,
  `GuestMemory`, `IoBus`/`IoDevice`, `MmioBus`/`MmioDevice`,
  `PciDevice`/`PciConfigSpace`, the `Console`/`ConsoleStream`/`ConsoleHost`
  console abstraction, the PVH boot protocol and ELF loader).
- `devices/` — device emulation: `char/Uart16550`/`DebugConsole`/`Cmos`,
  `pci/PciHostBridge`, `virtio/VirtioPciDevice`/`VirtQueue`/`VirtioBlk`,
  `VirtioNet`, `debug/DebugExit`.
- `platform/` — OS-specific backends (`kvm/`, `whpx/`, `null/`) selected at
  configure time, plus the backend factory.
- `scripts/` — helpers to generate bootable test artifacts.

## Building

```sh
cmake -S . -B build
cmake --build build -j
./build/tinyvmm --help
```

Requirements: a C++20 compiler (tested with g++ 15) and CMake >= 3.20. The KVM
backend needs access to `/dev/kvm` (membership of the `kvm` group).

> On WSL, configure the build in a native (ext4) directory rather than under
> `/mnt/...`, which can reject CMake's setup with `Operation not permitted`.

## Booting firmware / a UEFI app over serial

```sh
# Build a GPT disk whose EFI System Partition holds a tiny BOOTX64.EFI.
# Requires: dosfstools, mtools, gdisk, python3.
scripts/make-boot-disk.sh boot.img

# Fetch a PVH firmware that loads UEFI apps (cloud-hypervisor rust-hypervisor-firmware).
curl -L -o hypervisor-fw \
  https://github.com/cloud-hypervisor/rust-hypervisor-firmware/releases/download/0.5.0/hypervisor-fw

./build/tinyvmm --kernel hypervisor-fw --disk boot.img   # prints "EFI OK" over serial
```

To use Cloud Hypervisor's prebuilt EDK2 CloudHv OVMF release instead of
`rust-hypervisor-firmware`:

```sh
scripts/fetch-cloudhv-ovmf.sh --output CLOUDHV.fd
./build/tinyvmm --kernel CLOUDHV.fd --disk boot.img
```

The script downloads `CLOUDHV.fd` from the `cloud-hypervisor/edk2`
`ch-1e1b96f126` release and verifies its SHA-256 digest before copying it into
place.

Console output is selectable and repeatable:

```sh
./build/tinyvmm --kernel hypervisor-fw --console serial
./build/tinyvmm --kernel hypervisor-fw --console debug,file=debug.log --console serial,file=serial.log
```

Or PVH-boot a tiny serial stub directly, with no firmware or disk:

```sh
scripts/make-pvh-stub.py pvh-stub.elf
./build/tinyvmm --kernel pvh-stub.elf                    # prints "PVH OK"
```

## Direct-booting a Linux kernel with an initramfs

A PVH-capable Linux kernel (an uncompressed `vmlinux` ELF carrying the Xen
`PHYS32_ENTRY` note, as built with `CONFIG_PVH=y`) can be booted directly, with
an optional initramfs handed to it as a PVH boot module via `--initrd`:

```sh
./build/tinyvmm --kernel vmlinux --initrd initramfs.img --disk rootfs.img \
  --console serial --memory 1024 --net tap=tap0 \
  --cmdline "console=ttyS0,115200n8 root=/dev/vda2 rootfstype=ext4"
```

The initramfs is placed high in guest RAM (below 4 GiB, page-aligned, clear of
the kernel), following QEMU's `x86_load_linux` placement. The kernel finds it
through the `hvm_start_info` module list. Virtqueue completions are signalled
with **MSI-X** interrupts, so a stock Linux kernel boots all the way to a serial
login prompt.

`--net tap=<ifname>[,mac=<addr>]` attaches a virtio-net PCI function to an
existing Linux TAP interface. The TAP file descriptor uses `IFF_VNET_HDR` and
checksum/TSO offloads so negotiated virtio-net offload headers are passed through
instead of copied or fixed up in userspace.

## Contributing

See [AGENTS.md](AGENTS.md) for the architecture rules, WebKit/ISO C++ coding
style, and commit-message format that all contributions must follow.
