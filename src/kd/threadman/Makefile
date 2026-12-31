# Copyright (C) 2016 The uOFW team
# See the file COPYING for copying permission.

TARGET = threadman
# The objects are linked in the order of the original module (its code, strings, tables and .bss variables follow
# this order).
OBJS = threadman_asm.o waitq.o callback.o callback_ret.o threadwait.o semaphore.o eventflag.o mutex.o \
	   lwmutex.o mbx.o msgpipe.o vpl.o fpl.o tlspl.o timer.o timer_syscall.o timer_handler.o ktls.o threadman.o

#DEBUG = 1

LIBS = 	-lInterruptManagerForKernel -lExceptionManagerForKernel -lSysMemForKernel -lKDebugForKernel \
		-lsceSuspendForKernel -lSysclibForKernel -lLoadCoreForKernel

# ROOT_DIR is exported by the top-level Makefile; default it to the repository root for a build run from this
# directory (make here, or make -C src/kd/threadman from the root).
ROOT_DIR ?= $(abspath $(CURDIR)/../../..)

include $(ROOT_DIR)/lib/build.mak
# Code generation closest to the original module (measured against the 6.60 binary): -O2 without the
# optimisations that the original compiler did not perform (inlining of small functions, identical code
# folding, IPA register allocation, shrink wrapping, caller-saved register spilling, jump threading,
# statement sinking, value range propagation, sibling calls). No strict aliasing: the UID control blocks
# are accessed through casts.
CFLAGS += -O2 -fno-inline-small-functions -fno-ipa-icf -fno-ipa-ra -fno-shrink-wrap -fno-caller-saves \
		  -fno-thread-jumps -fno-tree-sink -fno-tree-vrp -fno-optimize-sibling-calls -fno-strict-aliasing
# The original module does not merge its string literals (e.g. "WaitQ" is stored once per source file).
CFLAGS += -fno-merge-constants
