# Copyright (C) The uOFW team
# See the file COPYING for copying permission.

TARGET = lfatfs
OBJS = lfatfs.o

LIBS = -lLoadExecForKernel -lInitForKernel -lInterruptManagerForKernel -lIoFileMgrForKernel \
       -lThreadManForKernel -lUtilsForKernel -lSysclibForKernel -lKDebugForKernel \
       -lsceNand_driver -lsceRtc_driver -lsceSysreg_driver -lsceSuspendForKernel \
       -lsceSysEventForKernel

include $(ROOT_DIR)/lib/build.mak
