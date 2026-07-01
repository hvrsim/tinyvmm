# AGENTS.md

Guidance for coding agents (and humans) working in **tinyvmm**. Read this fully
before making changes. Following these conventions is mandatory, not optional.

## What this project is

tinyvmm is a lightweight Linux/KVM hypervisor written in **C++20**. Its goal is
to boot Linux ISOs using the host's native virtualization stack:

- **Linux** -> KVM (`/dev/kvm`)

tinyvmm currently targets Linux only; configuring on any other operating system
is a hard error. Keep the `platform/` host interfaces (`Hypervisor` / `Vcpu`)
clean so another host backend can be added later without rewriting the core
engine.

It is intentionally small. Prefer a clean, well-factored core over breadth of
features.

## Repository layout

The codebase is organized into exactly three top-level source folders. Put new
code in the folder that matches its responsibility — do not blur the boundaries.

| Folder      | Responsibility                                              | Examples |
|-------------|-------------------------------------------------------------|----------|
| `core/`     | The hypervisor engine and device-/CPU-facing model; builds on `platform/` and owns the device bus and guest-memory model | `core/main.cpp`, `core/Machine.cpp`, `core/DeviceBus.cpp`, `core/Device.h` |
| `devices/`  | Device emulation (concrete `IoDevice` implementations)      | `devices/char/Uart16550.cpp`, `devices/virtio/VirtioScsi.cpp` |
| `platform/` | Host backends, the backend factory, and the host-abstraction interfaces `core/` builds on | `platform/Hypervisor.h`, `platform/Vcpu.h`, `platform/InterruptController.h`, `platform/kvm/KvmHypervisor.cpp` |

Architectural rules:

- **Dependencies point down, toward `platform/`.** The layering is strict and
  one-directional: `platform/` depends on nothing internal, `core/` depends only
  on `platform/`, and `devices/` depends on `core/` and `platform/`. The
  host-abstraction interfaces a backend implements or hands upward (`Hypervisor`
  and `MemoryRegion` in `platform/Hypervisor.h`; `MsiController` /
  `LegacyInterruptController` in `platform/InterruptController.h`; `NetworkBackend`;
  and `Vcpu` plus the `GuestIoDispatcher` a vCPU calls on a trapped access, both
  in `platform/Vcpu.h`) live in `platform/`. The engine and device model
  (`IoDevice`, `MmioDevice`, `GuestExitRequested` in `core/Device.h`; `PciDevice`;
  `GuestMemory`; and the `DeviceBus` that implements `GuestIoDispatcher`) lives in
  `core/`. The sole exception is the composition root `core/main.cpp`, which wires
  concrete devices and the backend together and may include from any layer.
- **Backends are interchangeable.** Anything OS-specific (syscalls, `ioctl`s,
  register/reset state) belongs in `platform/`. The selection of a backend
  happens once, in `platform/Backend.cpp::createHostHypervisor()`, guarded by
  `__linux__` (any other target is a compile-time error).
- **Includes are quoted and rooted at the repository.** Write
  `#include "core/Machine.h"`, never relative `../` paths.

## Build & run

```sh
cmake -S . -B build           # configure (Ninja or Make, your choice)
cmake --build build -j        # build the single `tinyvmm` executable
./build/tinyvmm --help        # prints command-line usage
```

- Requires a C++20 compiler (tested with g++ 15) and CMake >= 3.20.
- Each source folder contributes to one executable via `target_sources(tinyvmm ...)`.
- Running the KVM backend needs access to `/dev/kvm` (membership of the `kvm`
  group).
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

**Add a platform backend:**
1. Implement the `platform/` `Hypervisor` and `Vcpu` interfaces under
   `platform/<name>/`, driving guest port-I/O and MMIO through the
   `GuestIoDispatcher&` handed to `createVcpu` (never reach into `core/`).
2. Wire selection into `platform/Backend.cpp` behind the right OS macro and add
   the sources to `platform/CMakeLists.txt` under the matching branch.
3. Keep all OS-specific headers and calls inside that folder.

## Commit messages

Use a single subject line, with **no body paragraph and no trailers**:

```
<subsystem>: <short sentence describing the change>
```

- `<subsystem>` is the area touched: `core`, `devices`, `platform`, `build`,
  `docs`, or a more specific path like `platform/kvm`.
- The subject is one concise sentence, lowercase after the colon, no trailing
  period.
- Do not add a body, bullet points, or any `Co-authored-by`/other trailer.
- Keep commits scoped to one subsystem where practical.

Example:

```
platform/kvm: dispatch trapped port I/O to the device bus
```

## Definition of done

- Builds clean with `-Wall -Wextra -Wpedantic`, zero warnings.
- `clang-format` produces no diff.
- New behavior is exercised (the PVH serial stub or Linux boot path must still work on KVM).
- The layering holds: `platform/` includes nothing from `core/` or `devices/`,
  and `core/` includes nothing from `devices/` (the composition root
  `core/main.cpp` is the only place allowed to include any layer).
