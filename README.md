# tinyvmm

A lightweight, cross-platform hypervisor written in C++20. It boots guests using
the host's native virtualization stack — **KVM** on Linux and **WHPX** on Windows
(in progress) — with a small, clearly layered codebase.

## Status

Early scaffolding. The core machine model, an I/O device bus, a debug console,
and a working **KVM** backend are in place. Without a guest image, tinyvmm runs a
tiny built-in real-mode payload that prints `tinyvmm` through the 0xE9 debug
console and halts — exercising the whole memory -> vCPU -> I/O-exit -> device ->
halt pipeline.

## Layout

- `core/` — hypervisor model and interfaces (`Machine`, `Hypervisor`, `Vcpu`,
  `IoBus`, `GuestMemory`, `IoDevice`).
- `devices/` — device emulation (e.g. `tty/DebugConsole`).
- `platform/` — OS-specific backends (`kvm/`, `whpx/`, `null/`) selected at
  configure time, plus the backend factory.

## Building

```sh
cmake -S . -B build
cmake --build build -j
./build/tinyvmm                # prints "tinyvmm" and exits
./build/tinyvmm --memory 128   # 128 MiB of guest RAM
```

Requirements: a C++20 compiler (tested with g++ 15) and CMake >= 3.20. The KVM
backend needs access to `/dev/kvm` (membership of the `kvm` group).

> On WSL, configure the build in a native (ext4) directory rather than under
> `/mnt/...`, which can reject CMake's setup with `Operation not permitted`.

## Contributing

See [AGENTS.md](AGENTS.md) for the architecture rules, WebKit/ISO C++ coding
style, and commit-message format that all contributions must follow.
