# Host-neutral platform sources contain only portable interfaces and common code.
target_sources(tinyvmm PRIVATE
    Console.cpp
    Logging.cpp)

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    if (CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64)$")
        target_sources(tinyvmm PRIVATE
            linux/ConsoleHost.cpp
            linux/ConsoleStream.cpp
            linux/FileBlockDevice.cpp
            linux/GuestMemory.cpp
            linux/HostSocket.cpp
            linux/IoUring.cpp
            linux/IoUringBlockDevice.cpp
            linux/KvmHypervisor.cpp
            linux/KvmVcpu.cpp
            linux/TapNetworkBackend.cpp
            linux/VhostNet.cpp)
    elseif (CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
        message(FATAL_ERROR "tinyvmm: the Linux AArch64 backend is not implemented yet (see platform/linux/ and AGENTS.md)")
    else()
        message(FATAL_ERROR "tinyvmm: unsupported target architecture '${CMAKE_SYSTEM_PROCESSOR}'")
    endif()
elseif (WIN32)
    if (NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|amd64|AMD64|x64|X64)$")
        message(FATAL_ERROR "tinyvmm: the Windows WHPX backend currently supports x86-64 only")
    endif()

    target_sources(tinyvmm PRIVATE
        windows/ConsoleHost.cpp
        windows/ConsoleStream.cpp
        windows/FileBlockDevice.cpp
        windows/GuestMemory.cpp
        windows/HostSocket.cpp
        windows/IoRingBlockDevice.cpp
        windows/TapNetworkBackend.cpp
        windows/VhostNet.cpp
        windows/WhpHypervisor.cpp
        windows/WhpVcpu.cpp)
    target_link_libraries(tinyvmm PRIVATE WinHvPlatform WinHvEmulation ws2_32)
else()
    message(FATAL_ERROR "tinyvmm: no native backend for ${CMAKE_SYSTEM_NAME}; implement one under platform/<os>/")
endif()
