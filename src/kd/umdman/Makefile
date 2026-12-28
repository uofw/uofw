# Copyright (C) 2011, 2012, 2013, 2014 The uOFW team
# See the file COPYING for copying permission.

TARGET = umdman
OBJS = umdman.o

LIBS = -lInitForKernel -lInterruptManagerForKernel -lKDebugForKernel -lLoadExecForKernel \
		-lSysMemForKernel -lSysclibForKernel -lThreadManForKernel -lUtilsForKernel \
		-lsceSysEventForKernel -lsceSyscon_driver -lsceSysreg_driver -lsceGpio_driver \
		-lsceClockgen_driver -lsceIdStorage_driver -lsceDdr_driver -lsceUmd -lsceAta_driver

include $(ROOT_DIR)/lib/build.mak
