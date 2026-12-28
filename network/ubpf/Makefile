PKGDIR ?= .
L4DIR ?= $(error L4DIRに公式L4Reソースの絶対パスを指定してください)
TARGET = libandroid-ubpf.a
PC_FILENAME = android-ubpf
SYSTEMS = amd64-l4f
SRC_C = ubpf_vm.c ubpf_safe.c ubpf_instruction_valid.c ubpf_jit.c
SRC_C += ubpf_jit_x86_64.c ubpf_jit_support.c
SRC_CC = memory.cc
REQUIRES_LIBS = l4re-util
vpath %.c $(UBPF_DIR)/vm
PRIVATE_INCDIR = $(PKGDIR) $(UBPF_DIR)/vm/inc

# GCCでは上流のconstructorで初期化済みだが、非Linux用の経路が未定義関数を呼ぶ。
CFLAGS += -D'ensure_seed_initialized()=((void)0)'
# uBPF内の呼び出しだけを置換し、他のライブラリの写像には関与しない。
CFLAGS += -Dmmap=ubpf_l4_mmap -Dmprotect=ubpf_l4_mprotect -Dmunmap=ubpf_l4_munmap
include $(L4DIR)/mk/lib.mk
