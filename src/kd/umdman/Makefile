# Copyright (C) 2011, 2012, 2013, 2014 The uOFW team
# See the file COPYING for copying permission.

TARGET = umdman
OBJS = umdman.o

# NB: -lsceAta_driver is also required once the ATA-backed operations are
# implemented; its stub library is produced by the ata module (reversed in
# parallel) and is not yet present in lib/.
LIBS = -lInitForKernel -lInterruptManagerForKernel -lKDebugForKernel -lLoadExecForKernel \
		-lSysMemForKernel -lSysclibForKernel -lThreadManForKernel -lUtilsForKernel \
		-lsceSysEventForKernel -lsceSyscon_driver -lsceSysreg_driver -lsceGpio_driver \
		-lsceClockgen_driver -lsceIdStorage_driver -lsceDdr_driver -lsceUmd

include $(ROOT_DIR)/lib/build.mak
