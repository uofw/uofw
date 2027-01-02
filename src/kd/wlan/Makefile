# Copyright (C) The uOFW team
# See the file COPYING for copying permission.

TARGET = wlan
OBJS = wlan.o

#DEBUG = 1

LIBS = -lsceNetIfhandle_driver -lsceWlanDrv_lib -lDmacManForKernel -lsceSysEventForKernel \
       -lModuleMgrForKernel -lsceSysreg_driver -lsceSyscon_driver -lsceLed_driver \
       -lsceIdStorage_driver -lscePower_driver -lSysclibForKernel -lThreadManForKernel \
       -lInterruptManagerForKernel -lUtilsForKernel -lKDebugForKernel

include $(ROOT_DIR)/lib/build.mak
