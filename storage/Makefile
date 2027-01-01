PKGDIR ?= .
TARGET = f2fs-storage
SYSTEMS = amd64-l4f
VPATH_SRC_BASE = $(SRC_DIR) $(PF2FS_DIR)
CORE = $(patsubst $(PF2FS_DIR)/%,%,$(wildcard $(PF2FS_DIR)/src/storage/f2fs/*.cc))
SRC_CC = virtio_blk.cc cpu_count.cc src/filesystem.cc $(CORE) \
         src/storage/f2fs/third_party/ext2_hash/hash.cc \
         ports/host/file.cc ports/host/page_buffer.cc ports/host/platform.cc \
         third_party/fuchsia/alloc_checker.cc third_party/fuchsia/raw-bitmap.cc \
         third_party/fuchsia/string_buffer.cc
SRC_CC_f2fs-storage = main.cc server.cc
ifeq ($(STORAGE_TEST),check)
TARGET += f2fs-storage-test
SRC_CC_f2fs-storage-test = test.cc
endif
REQUIRES_LIBS = libstdc++ libio-vbus l4re-util
PRIVATE_INCDIR = $(PKGDIR)/../drivers $(PF2FS_DIR)/include $(PF2FS_DIR)
CXXFLAGS += -std=c++23 -isystem $(PF2FS_DIR)/third_party/fuchsia/include
CXXFLAGS += -include $(PF2FS_DIR)/ports/host/platform.h
# L4Re の libc は aligned_alloc を提供するが、libstdc++ の検出結果には含まれない。
CXXFLAGS += -D_GLIBCXX_HAVE_ALIGNED_ALLOC=1
include $(L4DIR)/mk/prog.mk
