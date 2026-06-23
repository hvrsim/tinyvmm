# AGENTS.md

Guidance for coding agents (and humans) working in **tinyvmm**. Read this fully
before making changes. Following these conventions is mandatory, not optional.

## What this project is

tinyvmm is a lightweight, cross-platform hypervisor written in **C++20**. Its goal
is to boot Linux ISOs and (eventually) Windows guests using the host's native
virtualization stack:

- **Linux** -> KVM (`/dev/kvm`)
- **Windows** -> WHPX (Windows Hypervisor Platform)
- **Other** -> a null backend so the project still builds everywhere

It is intentionally small. Prefer a clean, well-factored core over breadth of
features.

## Repository layout

The codebase is organized into exactly three top-level source folders. Put new
code in the folder that matches its responsibility — do not blur the boundaries.

| Folder      | Responsibility                                              | Examples |
|-------------|-------------------------------------------------------------|----------|
| `core/`     | Core hypervisor model and the interfaces everything else implements | `core/main.cpp`, `core/Machine.cpp`, `core/Hypervisor.h`, `core/Vcpu.h`, `core/IoBus.cpp` |
| `devices/`  | Device emulation (concrete `IoDevice` implementations)      | `devices/tty/DebugConsole.cpp` |
| `platform/` | Operating-system-specific backends and the backend factory  | `platform/kvm/KvmVcpu.cpp`, `platform/whpx/WhpxHypervisor.cpp`, `platform/null/NullHypervisor.cpp` |

Architectural rules:

- **Dependencies point inward.** `devices/` and `platform/` may include `core/`;
  `core/` must never include from `devices/` or `platform/`. Cross-cutting
  abstractions (e.g. `IoDevice`, `Hypervisor`, `Vcpu`, `IoBus`, `GuestMemory`)
  live in `core/`.
- **Backends are interchangeable.** Anything OS-specific (syscalls, `ioctl`s,
  Win32/WHPX calls, register/reset state) belongs in `platform/`. The selection
  of a backend happens once, in `platform/Backend.cpp::createHostHypervisor()`,
  guarded by `__linux__` / `_WIN32` / else.
- **Includes are quoted and rooted at the repository.** Write
  `#include "core/Machine.h"`, never relative `../` paths.

## Build & run

```sh
cmake -S . -B build           # configure (Ninja or Make, your choice)
cmake --build build -j        # build the single `tinyvmm` executable
./build/tinyvmm               # runs a built-in demo payload, prints "tinyvmm"
./build/tinyvmm --memory 128  # 128 MiB of guest RAM
```

- Requires a C++20 compiler (tested with g++ 15) and CMake >= 3.20.
- Each source folder contributes to one executable via `target_sources(tinyvmm ...)`.
- Running the KVM backend needs access to `/dev/kvm` (membership of the `kvm`
  group). WHPX requires Windows with the feature enabled.
- **WSL note:** configuring CMake on a Windows-mounted drive (`/mnt/...`) can fail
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
- Constants / `constexpr`: `UpperCamelCase` — `DebugConsole::Port`.
- Enums are `enum class` with `UpperCamelCase` enumerators — `LogLevel::Warning`.
- Acronyms keep their case inside CamelCase identifiers — `KvmVcpu`, `IoBus`,
  `WhpxHypervisor`.
- Project namespace is `tinyvmm` (lowercase). All code lives inside it.

**Filenames**
- WebKit CamelCase, named after the primary type in the file: class `DebugConsole`
  lives in `DebugConsole.h` / `DebugConsole.cpp`.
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
1. Create `devices/<category>/<Name>.{h,cpp}` implementing `tinyvmm::IoDevice`.
2. Add the `.cpp` to `devices/CMakeLists.txt`.
3. Register it in `core/main.cpp` with `machine.addIoDevice(first, last, device)`.

**Add a platform backend:**
1. Implement `Hypervisor` and `Vcpu` under `platform/<name>/`.
2. Wire selection into `platform/Backend.cpp` behind the right OS macro and add
   the sources to `platform/CMakeLists.txt` under the matching branch.
3. Keep all OS-specific headers and calls inside that folder.

## Commit messages

Use this exact format:

```
<subsystem>: <short sentence describing the change>

<a short paragraph explaining what changed and why>
```

- `<subsystem>` is the area touched: `core`, `devices`, `platform`, `build`,
  `docs`, or a more specific path like `platform/kvm`.
- Subject line is a single concise sentence, lowercase after the colon, no
  trailing period.
- Follow with a blank line, then one short paragraph (not a bullet list).
- Keep commits scoped to one subsystem where practical.

Example:

```
platform/kvm: dispatch trapped port I/O to the device bus

Implement the KVM_RUN loop in KvmVcpu so that KVM_EXIT_IO exits read or
write the kvm_run data buffer and forward each access to the IoBus, exiting
the loop cleanly on KVM_EXIT_HLT.
```

## Definition of done

- Builds clean with `-Wall -Wextra -Wpedantic` (MSVC: `/W4`), zero warnings.
- `clang-format` produces no diff.
- New behavior is exercised (the demo payload boot path must still work on KVM).
- No `core/` -> `devices/` or `core/` -> `platform/` dependency was introduced.
