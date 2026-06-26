target_sources(tinyvmm PRIVATE
    Backend.cpp
    NetworkBackend.cpp)

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(tinyvmm PRIVATE
        kvm/KvmHypervisor.cpp
        kvm/KvmVcpu.cpp
        whpx/WhpxIoApic.cpp
        whpx/WhpxPit.cpp)
elseif (WIN32)
    target_sources(tinyvmm PRIVATE
        whpx/WhpxHypervisor.cpp
        whpx/WhpxVcpu.cpp
        whpx/WhpxIoApic.cpp
        whpx/WhpxPit.cpp)
    target_link_libraries(tinyvmm PRIVATE WinHvPlatform WinHvEmulation)
else()
    message(FATAL_ERROR "tinyvmm requires KVM (Linux) or WHPX (Windows); no backend for ${CMAKE_SYSTEM_NAME}")
endif()
