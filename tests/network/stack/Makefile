PKGDIR ?= .
TARGET = netstack-check
SYSTEMS = amd64-l4f
SRC_CC = main.cc virtio_net.cc
VPATH_SRC_BASE = $(SRC_DIR) $(SRC_DIR)/../../../drivers/net
PRIVATE_INCDIR = $(PKGDIR)/../../../drivers/net
CXXFLAGS += -std=c++17
REQUIRES_LIBS = libstdc++ libio-vbus l4re-util libpthread
LIBS += $(STACK)
LIBDEPS += $(STACK)
LDFLAGS += --defsym=fstat64=fstat --defsym=stat64=stat --defsym=open64=open --defsym=lseek64=lseek
include $(L4DIR)/mk/prog.mk
