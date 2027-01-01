PKGDIR ?= .
L4DIR ?= $(error L4DIRに公式L4Reソースの絶対パスを指定してください)
TARGET = android-launcher
SYSTEMS = amd64-l4f

# 公式のTaskローダーとLua環境を別の実行ファイルに組み込み、Ned本体は変更しない。
NED = $(L4DIR)/pkg/l4re-core/ned/server/src
CXXFLAGS += -iquote $(NED) -std=c++17
vpath %.cc $(NED)
vpath %.lua $(NED)
SRC_CC = commit.cc credentials.cc spawn.cc cgroup.cc lua_bindings.cc \
         remote_mem.cc app_model.cc app_task.cc main.cc \
         lua.cc lua_env.cc lua_ns.cc lua_cap.cc lua_exec.cc lua_factory.cc \
         lua_info.cc server.cc lua_platform_control.cc lua_debug_obj.cc \
         foreign_server.cc lua_sleep.cc
SRC_DATA = ned.lua
REQUIRES_LIBS = libloader lua++ libc_support_misc cxx_libc_io cxx_io libstdc++
DEFAULT_HEAP_SIZE = 0x20000
BID_CAN_PIE = y
include $(L4DIR)/mk/prog.mk
