PKGDIR ?= .
L4DIR ?= $(error L4DIRに公式L4Reソースの絶対パスを指定してください)
TARGET = android-network android-net-client
SYSTEMS = amd64-l4f
SRC_CC_android-network = loader.cc maps.cc helpers.cc main.cc selftest.cc policy.cc transport.cc
SRC_CC_android-net-client = client.cc
PRIVATE_INCDIR = $(PKGDIR)/ubpf $(UBPF_DIR)/vm/inc $(UBPF_DIR)/vm $(NETD_DIR)
REQUIRES_LIBS = android-ubpf libstdc++ android-lwip
LIBDEPS = $(addprefix $(firstword $(L4LIBDIR))/,libandroid-ubpf.a libandroid-lwip.a)
CXXFLAGS += -std=c++17
include $(L4DIR)/mk/prog.mk
