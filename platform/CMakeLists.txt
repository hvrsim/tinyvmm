# Host-neutral platform sources: the backend selector, the console byte-routing
# base, and the logger (no OS syscalls of their own).
target_sources(tinyvmm PRIVATE
    Backend.cpp
    Console.cpp
    Logging.cpp)

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # POSIX host-service implementations (arch-neutral: mmap memory, poll/termios
    # console I/O, TAP networking, host-socket reactor, positioned file I/O).
    target_sources(tinyvmm PRIVATE
        ConsoleHost.cpp
        ConsoleStream.cpp
        GuestMemory.cpp
        linux/IoUring.cpp
        net/TapNetworkBackend.cpp
        net/VhostNet.cpp
        net/HostSocket.cpp
        block/FileBlockDevice.cpp
        block/IoUringBlockDevice.cpp)
    # The KVM backend's guest bring-up (register/reset state, CPUID, interrupt
    # controller) is CPU-architecture specific.
    if (CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        target_sources(tinyvmm PRIVATE
            kvm/KvmHypervisor.cpp
            kvm/KvmVcpu.cpp)
    elseif (CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        # TODO(arm64): an AArch64 KVM vCPU (KVM_ARM_VCPU_INIT, GICv3 instead of
        # the i8259/IOAPIC + PIT, PL011 UART, virtio-mmio, and an FDT boot instead
        # of PVH) plugs in here alongside the x86 sources.
        message(FATAL_ERROR "tinyvmm: the AArch64 KVM vCPU is not implemented yet (see platform/kvm/ and AGENTS.md)")
    else()
        message(FATAL_ERROR "tinyvmm: unsupported target architecture '${CMAKE_SYSTEM_PROCESSOR}'")
    endif()
elseif (WIN32)
    if (NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64|x64|X64)$")
        message(FATAL_ERROR "tinyvmm: the Windows WHPX backend currently supports x86-64 only")
    endif()

    target_sources(tinyvmm PRIVATE
        whp/WhpHypervisor.cpp
        whp/WhpVcpu.cpp
        win/ConsoleHost.cpp
        win/ConsoleStream.cpp
        win/GuestMemory.cpp
        win/FileBlockDevice.cpp
        win/IoRingBlockDevice.cpp
        win/HostSocket.cpp
        win/TapNetworkBackend.cpp
        win/VhostNet.cpp)
    target_link_libraries(tinyvmm PRIVATE WinHvPlatform WinHvEmulation ws2_32)
else()
    message(FATAL_ERROR "tinyvmm: no host backend for ${CMAKE_SYSTEM_NAME}; implement one under platform/")
endif()
