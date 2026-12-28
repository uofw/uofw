# Copyright (C) 2011, 2012 The uOFW team
# See the file COPYING for copying permission.

TARGET = umd9660
OBJS = umd9660.o

DEBUG = 0
INSTALLER = 1

LIBS = -lInitForKernel -lInterruptManagerForKernel -lKDebugForKernel -lModuleMgrForKernel \
       -lSysMemForKernel -lSysclibForKernel -lThreadManForKernel -lUtilsForKernel \
       -lIoFileMgrForKernel -lsceUmd -lsceUmdMan_driver -lsceUmdCache_driver

include $(ROOT_DIR)/lib/build.mak
