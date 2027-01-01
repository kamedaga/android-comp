local hw = Io.system_bus()
Io.add_vbusses {
  net = Io.Vi.System_bus {
    PCI0 = Io.Vi.PCI_bus {
      net = wrap(hw:match("PCI/VEN_1af4&DEV_1041"))
    }
  }
}
