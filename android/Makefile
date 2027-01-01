PKGDIR ?= .
TARGET = libcapcomp-android.p.a
SYSTEMS = amd64-l4f
SRC_CC = android.cc launch.cc identity.cc spawn.cc sockets.cc logd.cc properties.cc zygote.cc vfs.cc storage.cc camera_sensor.cc mounts.cc selinux.cc \
         inet.cc task_profiles.cc bpf.cc cgroup.cc xtables.cc network_vfs.cc
REQUIRES_LIBS = l4re-util libstdc++ libpthread
PRIVATE_INCDIR = $(CAPCOMP_DIR)/linux $(CAPCOMP_DIR)/linux/syscalls
CXXFLAGS += -ftls-model=initial-exec -std=c++17 -Wall -Wextra -Werror -mgeneral-regs-only \
            -mno-red-zone -fno-exceptions -fno-rtti -fno-stack-protector -fcf-protection=none
include $(L4DIR)/mk/lib.mk
