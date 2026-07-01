target_sources(tinyvmm PRIVATE
    main.cpp
    Machine.cpp
    acpi/Aml.cpp
    acpi/AcpiPm.cpp
    acpi/AcpiTables.cpp
    block/BlockPool.cpp
    block/FileBlockDevice.cpp
    Console.cpp
    ConsoleStream.cpp
    ConsoleHost.cpp
    GuestMemory.cpp
    IniFile.cpp
    Logging.cpp
    PvhImage.cpp
    PciConfigSpace.cpp
    DeviceBus.cpp)
