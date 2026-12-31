# Copyright (C) 2011, 2012, 2013 The uOFW team
# See the file COPYING for copying permission.

#include "common_asm.h"

    .text
    .set noat
    .set noreorder

    .global sceKernelCpuSuspendIntr
    .global sceKernelCpuResumeIntr
    .global sceKernelCpuResumeIntrWithSync
    .global sceKernelIsCpuIntrSuspended
    .global sceKernelIsCpuIntrEnable

##
# sceKernelCpuSuspendIntr
##

    .ent sceKernelCpuSuspendIntr
sceKernelCpuSuspendIntr:
    mfic        $v0, INTR_CTRL_STATE
    mtic        $zero, INTR_CTRL_STATE
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    jr          $ra
    nop
    .end sceKernelCpuSuspendIntr

##
# sceKernelCpuResumeIntr
##

    .ent sceKernelCpuResumeIntr
sceKernelCpuResumeIntr:
    mtic        $a0, INTR_CTRL_STATE
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    jr          $ra
    nop
    .end sceKernelCpuResumeIntr

##
# sceKernelCpuResumeIntrWithSync
##

    .ent sceKernelCpuResumeIntrWithSync
sceKernelCpuResumeIntrWithSync:
    sync
    nop
    sync
    nop
    mtic        $a0, $0
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    jr          $ra
    nop
    .end sceKernelCpuResumeIntrWithSync

##
# sceKernelIsCpuIntrSuspended
##

    .ent sceKernelIsCpuIntrSuspended
sceKernelIsCpuIntrSuspended:
    jr          $ra
    sltiu       $v0, $a0, 1
    .end sceKernelIsCpuIntrSuspended

##
# sceKernelIsCpuIntrEnable
##

    .ent sceKernelIsCpuIntrEnable
sceKernelIsCpuIntrEnable:
    mfic        $v0, $0
    jr          $ra
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    nop
    .end sceKernelIsCpuIntrEnable
