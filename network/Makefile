PKGDIR ?= .
L4DIR ?= $(error L4DIRに公式L4Reソースの絶対パスを指定してください)
TARGET = android-network android-net-client
SYSTEMS = amd64-l4f
SRC_CC_android-network = loader.cc maps.cc helpers.cc main.cc selftest.cc policy.cc transport.cc virtio_net.cc
VPATH_SRC_BASE = $(SRC_DIR) $(SRC_DIR)/../drivers/net
SRC_CC_android-net-client = client.cc
PRIVATE_INCDIR = $(PKGDIR)/ubpf $(UBPF_DIR)/vm/inc $(UBPF_DIR)/vm $(NETD_DIR)
REQUIRES_LIBS = android-ubpf libstdc++ libio-vbus l4re-util libpthread
LIBDEPS = $(addprefix $(firstword $(L4LIBDIR))/,libandroid-ubpf.a) $(STACK)
LIBS += $(if $(filter android-network,$@),$(STACK))
LDFLAGS += $(if $(filter android-network,$@),--defsym=fstat64=fstat --defsym=stat64=stat --defsym=open64=open --defsym=lseek64=lseek)
CXXFLAGS += -std=c++17
include $(L4DIR)/mk/prog.mk
