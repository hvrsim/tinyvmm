target_sources(tinyvmm PRIVATE
    acpi/AcpiPm.cpp
    char/DebugConsole.cpp
    char/Uart16550.cpp
    char/Cmos.cpp
    isa/DmaController.cpp
    isa/I8042Controller.cpp
    isa/IoApic.cpp
    isa/Pit.cpp
    isa/SystemControlPort.cpp
    pci/PciHostBridge.cpp
    debug/DebugExit.cpp
    virtio/VirtQueue.cpp
    virtio/VirtioPciDevice.cpp
    virtio/VirtioBlk.cpp
    virtio/VirtioNet.cpp)
