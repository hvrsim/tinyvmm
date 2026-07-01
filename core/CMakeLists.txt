target_sources(tinyvmm PRIVATE
    main.cpp
    Machine.cpp
    acpi/Aml.cpp
    acpi/AcpiPm.cpp
    acpi/AcpiTables.cpp
    block/BlockPool.cpp
    net/NetworkProtocols.cpp
    net/FrameBuilder.cpp
    net/DhcpServer.cpp
    net/TcpNatConnection.cpp
    net/UserspaceNetwork.cpp
    IniFile.cpp
    PvhImage.cpp
    PciConfigSpace.cpp
    DeviceBus.cpp)
