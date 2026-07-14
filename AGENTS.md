# AGENTS.md

Guidance for coding agents (and humans) working in **tinyvmm**. Read this fully
before making changes. Following these conventions is mandatory, not optional.

## What this project is

tinyvmm is a lightweight KVM/WHPX hypervisor written in **C++20**. Its goal is
to boot Linux ISOs using the host's native virtualization stack:

- **Linux** -> KVM (`/dev/kvm`)
- **Windows** -> WHPX (Windows Hypervisor Platform)

tinyvmm currently targets x86-64 hosts only; configuring on any other CPU
architecture is a hard build-time error. The core engine is host- and
CPU-architecture-agnostic — every OS syscall and CPU-specific facility lives
behind a `platform/` interface or factory — so additional host or guest
architectures are additive and never rewrite the core engine (see "How to
extend").

It is intentionally small. Prefer a clean, well-factored core over breadth of
features.

## Repository layout

The codebase is organized into exactly three top-level source folders. Put new
code in the folder that matches its responsibility — do not blur the boundaries.

| Folder      | Responsibility                                              | Examples |
|-------------|-------------------------------------------------------------|----------|
| `core/`     | The host- and CPU-architecture-agnostic hypervisor engine and device model; owns the device bus, PCI model, ACPI/PVH, and the block pool | `core/main.cpp`, `core/Machine.cpp`, `core/DeviceBus.cpp`, `core/Device.h` |
| `devices/`  | Device emulation (concrete `IoDevice`/`MmioDevice` implementations); OS-agnostic | `devices/char/Uart16550.cpp`, `devices/virtio/VirtioScsi.cpp` |
| `platform/` | Portable host interfaces at the root and complete native backends under one OS directory, including the hypervisor API implementation, memory, console, block, sockets, and networking | `platform/linux/KvmVcpu.cpp`, `platform/windows/WhpVcpu.cpp`, `platform/BlockBackend.h`, `platform/NetworkBackend.h` |

Architectural rules:

- **Dependencies point down, toward `platform/`.** The layering is strict and
  one-directional: `platform/` depends on nothing internal, `core/` depends only
  on `platform/`, and `devices/` depends on `core/` and `platform/`. The
  host-abstraction interfaces and every OS-specific service live in `platform/`:
  the backend (`Hypervisor`, `Vcpu`, `GuestIoDispatcher`, `MemoryRegion`,
  `MsiController`/`LegacyInterruptController`), guest memory (`GuestMemory`),
  console I/O (`Console`/`ConsoleStream`/`ConsoleHost`), logging, and the block
  (`BlockDevice` + `createBlockDevice`) and network (`NetworkBackend` +
  `createNetworkBackends`) backends. The engine and device model (`IoDevice`,
  `MmioDevice`, `GuestExitRequested` in `core/Device.h`; `PciDevice`; `DeviceBus`;
  `BlockPool`; ACPI/PVH) lives in `core/`. The sole exception is the composition
  root `core/main.cpp`, which wires concrete devices and the backend together and
  may include from any layer.
- **Host- and CPU-specifics live only in `platform/`.** `core/` and `devices/`
  must never call an OS syscall/`ioctl` or use a CPU-architecture-specific
  facility directly; wrap it behind a `platform/` interface or factory instead.
  `platform/CMakeLists.txt` selects exactly one complete native backend under
  `platform/<os>/`. That backend defines `createHostHypervisor()` and implements
  every host service, so OS code and its native hypervisor API cannot drift into
  separate peer layers. An unsupported OS or architecture is a build-time error.
- **Includes are quoted and rooted at the repository.** Write
  `#include "core/Machine.h"`, never relative `../` paths.

## Build & run

```sh
cmake -S . -B build           # configure (Ninja or Make, your choice)
cmake --build build -j        # build the single `tinyvmm` executable
./build/tinyvmm --help        # prints command-line usage
```

- Requires a C++20 compiler (tested with g++ 15 on Linux) and CMake >= 3.20.
- Each source folder contributes to one executable via `target_sources(tinyvmm ...)`.
- Running the KVM backend needs access to `/dev/kvm` (membership of the `kvm`
  group).
- Running the WHPX backend needs x86-64 Windows with Windows Hypervisor Platform
  enabled.
- **WSL note:** configuring CMake on a drvfs-mounted path (`/mnt/...`) can fail
  with `Operation not permitted`. Use a build directory on a native (ext4) path,
  e.g. `cmake -S . -B ~/tinyvmm-build`.

## Coding style — WebKit + ISO C++ Core Guidelines

All C++ must follow the **WebKit C++ coding style** and the **ISO C++ Core
Guidelines**. Run `clang-format` (config: `.clang-format`, `BasedOnStyle: WebKit`)
on every change: `clang-format -i <files>`. clang-format does not enforce naming
— that is on you. The essentials:

**Formatting**
- 4-space indentation, no tabs. No trailing whitespace.
- Opening brace on its **own line** for *function definitions only*; on the
  **same line** for everything else (`class`, `struct`, `namespace`, `if`,
  `for`, `while`, `switch`).
- `*` and `&` bind to the type: `int* data`, `const GuestMemory& memory`.
- One statement per line. Omit braces for single-statement bodies, but never
  combine them onto the same line as the condition.
- Use `#pragma once`, not include guards.

**Naming**
- Types (class/struct/enum/concept): `UpperCamelCase` — `KvmVcpu`, `MachineConfig`.
- Functions and variables: `lowerCamelCase` — `createVcpu`, `guestBase`.
- Member variables: `m_` prefix — `m_vcpuFd`, `m_ioBus`.
- Static data members / globals: `s_` / `g_` prefix.
- Constants / `constexpr`: `UpperCamelCase` — `Uart16550::Com1Base`.
- Enums are `enum class` with `UpperCamelCase` enumerators — `LogLevel::Warning`.
- Acronyms keep their case inside CamelCase identifiers — `KvmVcpu`, `IoBus`.
- Project namespace is `tinyvmm` (lowercase). All code lives inside it.

**Filenames**
- WebKit CamelCase, named after the primary type in the file: class `Uart16550`
  lives in `Uart16550.h` / `Uart16550.cpp`.
- The **only** exception is the entry point: `core/main.cpp` stays lowercase.

**Practices (ISO C++ Core Guidelines)**
- Prefer `nullptr`; never `NULL` or `0` for pointers.
- RAII owns every resource. Raw `new`/`delete`, file descriptors, and `mmap`
  regions must be wrapped so they are released in a destructor (see
  `GuestMemory`, `KvmVcpu`). Use smart pointers for ownership.
- Mark overrides `override` and leaf classes `final`.
- `[[nodiscard]]` on accessors and factory functions whose result must be used.
- Pass read-only objects by `const&`; return owned heap objects by
  `std::unique_ptr`.
- Keep interfaces abstract and minimal; depend on `core/` interfaces, not
  concrete backends.

## Embrace C++20

Use modern features where they make the code clearer — do not write C++11. Good
fits already in the codebase:

- `std::span` for buffer/byte views (`GuestMemory::bytes()`, `Machine::loadImage`).
- `std::format` / `std::format_string` for logging (`core/Logging.h`); never
  `printf`-style format strings in new code.
- Designated initializers for C `ioctl` structs
  (`kvm_userspace_memory_region { .slot = ... }`).
- `enum class`, `constexpr`, `[[nodiscard]]`, `[[noreturn]]`.
- Reach for `<concepts>`, `<ranges>`, and `consteval` when they improve clarity.

## How to extend

**Add an emulated device** (e.g. a serial port):
1. Create `devices/<category>/<Name>.{h,cpp}` implementing `tinyvmm::IoDevice`
   (or `MmioDevice`) from `core/Device.h`.
2. Add the `.cpp` to `devices/CMakeLists.txt`.
3. Register it in `core/main.cpp` with `machine.addIoDevice(first, last, device)`.

**Add a platform (host) backend:**
1. Add one complete native backend under `platform/<os>/`, implementing the
   `Hypervisor` and `Vcpu` interfaces and driving guest port-I/O and MMIO through the
   `GuestIoDispatcher&` handed to `createVcpu` (never reach into `core/`).
2. Provide the OS's implementations of the host-service seams: `GuestMemory`
   (RAM + read-only file mapping), the `Console`/`ConsoleStream`/`ConsoleHost`
   host I/O, `createBlockDevice` (`platform/BlockBackend.h`), and
   `createNetworkBackends` (`platform/NetworkBackend.h`).
3. Define `createHostHypervisor()` in that native backend and add its sources to
   the matching branch in `platform/CMakeLists.txt`. Keep all OS-specific headers
   and calls inside `platform/<os>/`.

**Add an accelerated block backend — e.g. Linux io_uring or Windows IO Ring:**
- Implement `BlockDevice` (`platform/BlockDevice.h`) with the new backend and
  return it from `createBlockDevice` (`platform/BlockBackend.h`), selecting it by
  host capability. Nothing in `core/` (the `BlockPool`) or `devices/`
  (`VirtioScsi`) changes.

**Add a CPU-architecture (guest) port — e.g. AArch64:**
- The KVM and WHPX guest bring-up (register/reset state, CPUID, interrupt
  injection) is x86-64 only today. An AArch64 vCPU (`KVM_ARM_VCPU_INIT`, GICv3,
  PL011 UART, virtio-mmio, FDT boot instead of PVH) is a new arch-specific
  source selected by `CMAKE_SYSTEM_PROCESSOR` in `platform/CMakeLists.txt`,
  alongside the x86 sources.

## Commit messages

Use a single subject line, with **no body paragraph and no trailers**:

```
<subsystem>: <short sentence describing the change>
```

- `<subsystem>` is the area touched: `core`, `devices`, `platform`, `build`,
  `docs`, or a more specific path like `platform/linux`.
- The subject is one concise sentence, lowercase after the colon, no trailing
  period.
- Do not add a body, bullet points, or any `Co-authored-by`/other trailer.
- Keep commits scoped to one subsystem where practical.

Example:

```
platform/linux: dispatch trapped port I/O to the device bus
```

## Definition of done

- Builds clean with `-Wall -Wextra -Wpedantic` (or `/W4` on MSVC), zero warnings.
- `clang-format` produces no diff.
- New behavior is exercised (the PVH serial stub or Linux boot path must still work on KVM).
- The layering holds: `platform/` includes nothing from `core/` or `devices/`,
  and `core/` includes nothing from `devices/` (the composition root
  `core/main.cpp` is the only place allowed to include any layer).
