/* Copyright (C(); 2014 The uOFW team
   See the file COPYING for copying permission.
*/

#ifndef LOWIO_NAND_H
#define LOWIO_NAND_H

#include "common_header.h"

typedef struct {
	u8	user_ecc[3]; //0
	u8	reserved0; //3
	u8	block_fmt; //4
	u8	block_stat; //5
	union {
		u16 lbn;
		struct {
			u8 idx;
			u8 ver;
		} IdStorId;
	};
	union {
		u32 	id;	/* 0x38 0x4a 0xc6 0x6d for IPL area */
		struct {
			u8 formatted;
			u8 readonly;
		} IdStorInfo;
	};
	u8	spare_ecc[2];
	u8	reserved1[2];
} SceNandSpare_t;

typedef enum {
	USER_ECC_IN_SPARE	= 0x01,
	NO_AUTO_USER_ECC	= 0x10,
	NO_AUTO_SPARE_ECC	= 0x20
} SceNandEccMode_t;

/* Error codes of sceNand_driver (names derived from the module's behaviour). */
#define SCE_ERROR_NAND_RESET_FAILED     0x80230001
#define SCE_ERROR_NAND_USER_ECC         0x80230003
#define SCE_ERROR_NAND_ERASE_FAILED     0x80230004
#define SCE_ERROR_NAND_WRITE_FAILED     0x80230005
#define SCE_ERROR_NAND_VERIFY_FAILED    0x80230006
#define SCE_ERROR_NAND_WRITE_PROTECTED  0x80230007
#define SCE_ERROR_NAND_INVALID_PAGE     0x80230008
#define SCE_ERROR_NAND_SPARE_ECC        0x80230009

s32 sceNandSetWriteProtect(s32 protect);
s32 sceNandReset(u8 *status);
s32 sceNandReadId(u8 *id, s32 len);
s32 sceNandReadStatus(void);
s32 sceNandReadAccess(u32 ppn, void *user, void *spare, u32 len, SceNandEccMode_t mode);
s32 sceNandIsBadBlock(u32 ppn);
s32 sceNandWriteAccess(u32 ppn, void *user, void *spare, u32 len, SceNandEccMode_t mode);
s32 sceNandSetScramble(u32 scramble);
s32 sceNandVerifyEcc(u8 *buf, u16 ecc);
s32 sceNandEraseAllBlock(void);
s32 sceNandDetectChipMakersBBM(u32 ppn);
s32 sceNandDumpWearBBMSize(void);
s32 sceNandUnlock(void);
s32 sceNandReadExtraOnly(u32, void*, u32);
s32 sceNandVerifyBlockWithRetry(u32 ppn, void *user, void *spare);
s32 sceNandWriteBlock(u32 ppn, void *user, void *spare);
//s32 sceNandReadAccess();
//s32 sceNandReset();
//s32 sceNandSetWriteProtect();
s32 sceNandCorrectEcc(u8 *buf, u16 ecc);
s32 sceNandWritePagesRawExtra(u32 ppn, void *user, void *spare, u32 len);
s32 sceNandEraseBlockWithRetry(u32 ppn);
s32 sceNandReadPages(u32 ppn, void *user, void *spare, u32 len);
s32 sceNandWritePages(u32 ppn, void *user, void *spare, u32 len);
s32 sceNandTestBlock(u32 ppn);
s32 sceNandLock(s32);
s32 sceNandGetPagesPerBlock(void);
s32 sceNandWriteBlockWithVerify(u32 ppn, void *user, void *spare);
//s32 sceNandCollectEcc();
s32 sceNandWritePagesRawAll(u32 ppn, void *user, void *spare, u32 len);
s32 sceNandGetTotalBlocks(void);
s32 sceNandDoMarkAsBadBlock(u32 ppn);
s32 sceNandReadBlockWithRetry(u32 ppn, void *user, void *spare);
s32 sceNandReadPagesRawAll(u32 ppn, void *user, void *spare, u32 len);
s32 sceNandGetPageSize(void);
s32 sceNandDetectChip(void);
s32 sceNandReadPagesRawExtra(u32 ppn, void *user, void *spare, u32 len);
//s32 sceNandReadStatus();
s32 sceNandEraseBlock(u32);
s32 sceNandCountChipMakersBBM(void);
s32 sceNandCalcEcc(u8 *buf);
//s32 sceNandReadId();

#endif	/* LOWIO_NAND_H */

