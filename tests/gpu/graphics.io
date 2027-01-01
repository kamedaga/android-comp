local hw = Io.system_bus()
Io.add_vbusses {
  gpu = Io.Vi.System_bus {
    PCI0 = Io.Vi.PCI_bus {
      gpu = wrap(hw:match("PCI/VEN_1af4&DEV_1050"))
    }
  }
}
