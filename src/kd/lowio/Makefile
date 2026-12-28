# Copyright (C) 2026 The uOFW team
# See the file COPYING for copying permission.

TARGET = lowio
# In the order of the original's code (sysreg.c 0x0, ddr.c 0x1194, ddr_sp.S 0x1218, lowio.c 0x1630,
# sysreg_misc.c 0x1718, clkc.c 0x2A9C, gpio.c 0x2CFC, pwm.c 0x386C, i2c.c 0x3C5C, dmacplus.c 0x4F50,
# lcdc.c 0x75F0, nand.c 0x8B30, ddr_pll.c 0xB014).
OBJS = sysreg.o ddr.o ddr_sp.o lowio.o sysreg_misc.o clkc.o gpio.o pwm.o i2c.o dmacplus.o lcdc.o nand.o ddr_pll.o

LIBS = -lsceSysEventForKernel -lKDebugForKernel -lInterruptManagerForKernel -lThreadManForKernel -lDmacManForKernel -lUtilsForKernel -lSysclibForKernel

include $(ROOT_DIR)/lib/build.mak
