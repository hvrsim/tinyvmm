target_sources(tinyvmm PRIVATE
    acpi/AcpiPm.cpp
    console/ConsoleOutput.cpp
    tty/DebugConsole.cpp
    serial/Uart16550.cpp
    rtc/Cmos.cpp
    pci/PciHostBridge.cpp
    debug/DebugExit.cpp
    virtio/VirtQueue.cpp
    virtio/VirtioPciDevice.cpp
    virtio/VirtioConsole.cpp
    virtio/VirtioBlk.cpp)
