target_sources(tinyvmm PRIVATE
    char/Uart16550.cpp
    char/Cmos.cpp
    isa/I8042Controller.cpp
    pci/PciHostBridge.cpp
    debug/DebugExit.cpp
    virtio/VirtQueue.cpp
    virtio/VirtioPciDevice.cpp
    virtio/VirtioScsi.cpp
    virtio/VirtioNet.cpp)
