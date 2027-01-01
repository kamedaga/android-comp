local hw = Io.system_bus()
Io.add_vbusses {
  clock_bus = Io.Vi.System_bus {
    rtc = wrap(hw:match("PNP0B00"))
  },
  net = Io.Vi.System_bus {
    PCI0 = Io.Vi.PCI_bus {
      net = wrap(hw:match("PCI/VEN_1af4&DEV_1041"))
    }
  },
  disk = Io.Vi.System_bus {
    PCI0 = Io.Vi.PCI_bus {
      disk = wrap(hw:match("PCI/VEN_1af4&DEV_1042"))
    }
  },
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
