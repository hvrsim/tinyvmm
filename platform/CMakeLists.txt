target_sources(tinyvmm PRIVATE
    Backend.cpp
    NetworkBackend.cpp)

if (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_sources(tinyvmm PRIVATE
        kvm/KvmHypervisor.cpp
        kvm/KvmVcpu.cpp)
else()
    message(FATAL_ERROR "tinyvmm currently supports KVM on Linux only; no backend for ${CMAKE_SYSTEM_NAME}")
endif()
