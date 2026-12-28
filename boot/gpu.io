local hw = Io.system_bus()
Io.add_vbusses {
  input = Io.Vi.System_bus {
    PCI0 = Io.Vi.PCI_bus {
      devices = wrap(hw:match("PCI/VEN_1af4&DEV_1052"))
    }
  },
  gpu = Io.Vi.System_bus {
    PCI0 = Io.Vi.PCI_bus {
      gpu = wrap(hw:match("PCI/VEN_1af4&DEV_1050"))
    }
  }
}
