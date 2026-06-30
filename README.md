# tinyvmm

A lightweight Linux/KVM hypervisor written in C++20, with a small, clearly
layered codebase and a host-backend abstraction for future ports.

## Status

tinyvmm boots modern firmware and UEFI applications over a serial console using a
deliberately minimal, chipset-free substrate:

- **PVH direct boot** (Xen `hvm_start_info`) — no `fw_cfg`, no legacy BIOS. The
  VMM loads a PVH ELF, builds an e820 map, and enters 32-bit protected mode.
- **virtio-blk** and **virtio-net** over modern virtio-pci with **MSI-X**
  interrupts (injected through KVM), PCI config via legacy I/O ports and **ECAM**,
  a **16550 serial** console, KVM's in-kernel local APIC plus userspace I/O APIC
  and PIT emulation, and a debug-exit device. The virtqueues support both the
  **split** and **packed** layouts with `INDIRECT_DESC`, `EVENT_IDX`, `IN_ORDER`,
  `RING_RESET`, and `NOTIFICATION_DATA`.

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

A PVH serial stub remains as the smallest smoke test.

## Layout

- `core/` — hypervisor model and interfaces (`Machine`, `Hypervisor`, `Vcpu`,
  `GuestMemory`, `IoBus`/`IoDevice`, `MmioBus`/`MmioDevice`,
  `PciDevice`/`PciConfigSpace`, the `Console`/`ConsoleStream`/`ConsoleHost`
  console abstraction, `acpi/` table generation, the PVH boot protocol and ELF
  loader).
- `devices/` — device emulation: `char/Uart16550`/`Cmos`,
  `isa/I8042Controller`, `pci/PciHostBridge`,
  `virtio/VirtioPciDevice`/`VirtQueue`/`VirtioBlk`/`VirtioNet`,
  `debug/DebugExit`.
- `platform/` — the Linux/KVM backend and backend factory.
- `scripts/` — helpers to generate bootable test artifacts.

## Building

```sh
cmake -S . -B build
cmake --build build -j
./build/tinyvmm --help
```

Requirements: Linux, a C++20 compiler (tested with g++ 15), CMake >= 3.20, and
access to `/dev/kvm` (membership of the `kvm` group).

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

To use Cloud Hypervisor's prebuilt EDK2 CloudHv OVMF release instead of
`rust-hypervisor-firmware`:

```sh
scripts/fetch-cloudhv-ovmf.sh --output CLOUDHV.fd
# Then set system.firmware-path = "CLOUDHV.fd" in config.ini.
./build/tinyvmm --config config.ini
```

The script downloads `CLOUDHV.fd` from the `cloud-hypervisor/edk2`
`ch-1e1b96f126` release and verifies its SHA-256 digest before copying it into
place.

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

Or PVH-boot a tiny serial stub directly, with no firmware or disk:

```sh
scripts/make-pvh-stub.py pvh-stub.elf
cat > pvh-stub.ini <<'EOF'
[boot]
kernel = "pvh-stub.elf"

[serial.0]
enabled = true
output = "stdio"
EOF
./build/tinyvmm --config pvh-stub.ini                    # prints "PVH OK"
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
tap-device = "tap0"
```

The initramfs is placed high in guest RAM (below 4 GiB, page-aligned, clear of
the kernel), following QEMU's `x86_load_linux` placement. The kernel finds it
through the `hvm_start_info` module list. Virtqueue completions are signalled
with **MSI-X** interrupts, so a stock Linux kernel boots all the way to a serial
login prompt.

`tinyvmm` reads `config.ini` in the current directory by default, or a path
passed with `--config`. Relative paths inside the INI are resolved relative to
the config file. `[disk]` or `[disk.N]` sections attach virtio-blk devices in
file order, and `[serial.0]` through `[serial.3]` map to the standard x86 COM
ports. The optional `[net]` section attaches a virtio-net PCI function to an
existing Linux TAP interface, with `mac-address = "xx:xx:xx:xx:xx:xx"`
overriding the default MAC address. `[logging]` accepts `enabled`, `output`, and
`level` (`info`, `warn`, or `error`) and uses the same `stdio`/path output model
as serial devices. Enabled serial ports and logging must each use a unique
output. `boot.cmdline` can be either raw kernel command-line text or a path to a
text file.

## Contributing

See [AGENTS.md](AGENTS.md) for the architecture rules, WebKit/ISO C++ coding
style, and commit-message format that all contributions must follow.
