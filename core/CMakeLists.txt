target_sources(tinyvmm PRIVATE
    main.cpp
    Machine.cpp
    acpi/Aml.cpp
    acpi/AcpiPm.cpp
    acpi/AcpiTables.cpp
    Console.cpp
    ConsoleStream.cpp
    ConsoleHost.cpp
    GuestMemory.cpp
    IniFile.cpp
    Logging.cpp
    MappedFile.cpp
    PvhImage.cpp
    PciConfigSpace.cpp
    IoBus.cpp
    MmioBus.cpp)
