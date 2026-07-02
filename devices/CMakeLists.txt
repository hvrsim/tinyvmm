target_sources(tinyvmm PRIVATE
    char/Uart16550.cpp
    chipset/IoApic.cpp
    chipset/IsaDevice.cpp
    pci/PciHostBridge.cpp
    virtio/VirtQueue.cpp
    virtio/VirtioPciDevice.cpp
    virtio/VirtioScsi.cpp
    virtio/VirtioNet.cpp)
