PKGDIR ?= .
L4DIR ?= $(error L4DIRに公式L4Reソースの絶対パスを指定してください)
TARGET = android-gpu
SYSTEMS = amd64-l4f
SRC_CC = main.cc server.cc transport.cc
REQUIRES_LIBS = libio-vbus l4re-util libstdc++
PRIVATE_INCDIR = $(CAPCOMP_DIR)/linux
CXXFLAGS += -std=c++17 -Wall -Wextra -Werror
include $(L4DIR)/mk/prog.mk
