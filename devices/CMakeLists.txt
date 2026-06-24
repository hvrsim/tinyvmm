target_sources(tinyvmm PRIVATE
    acpi/AcpiPm.cpp
    char/DebugConsole.cpp
    char/Uart16550.cpp
    char/Cmos.cpp
    pci/PciHostBridge.cpp
    debug/DebugExit.cpp
    virtio/VirtQueue.cpp
    virtio/VirtioPciDevice.cpp
    virtio/VirtioConsole.cpp
    virtio/VirtioBlk.cpp)
