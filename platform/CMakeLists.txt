target_sources(tinyvmm PRIVATE
    Backend.cpp
    NetworkBackend.cpp)

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(tinyvmm PRIVATE
        kvm/KvmHypervisor.cpp
        kvm/KvmVcpu.cpp)
elseif (WIN32)
    target_sources(tinyvmm PRIVATE
        whpx/WhpxHypervisor.cpp)
    # TODO: link WinHvPlatform once the WHPX backend is implemented.
else()
    target_sources(tinyvmm PRIVATE
        null/NullHypervisor.cpp)
endif()
