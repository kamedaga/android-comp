PKGDIR ?= .
TARGET = libcapcomp-binder.p.a
SYSTEMS = amd64-l4f
SRC_CC = binder.cc binder_ipc.cc binder_receiver.cc binder_parcel.cc binder_objects.cc \
         binder_channel.cc binder_sync.cc binder_oneway.cc binder_transfer.cc
REQUIRES_LIBS = l4re-util libstdc++ libpthread
PRIVATE_INCDIR = $(CAPCOMP_DIR)/linux $(CAPCOMP_DIR)/linux/syscalls
CXXFLAGS += -ftls-model=initial-exec -std=c++17 -Wall -Wextra -Werror -mgeneral-regs-only \
            -mno-red-zone -fno-exceptions -fno-rtti -fno-stack-protector -fcf-protection=none
include $(L4DIR)/mk/lib.mk
