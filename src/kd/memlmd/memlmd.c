/* Copyright (C) 2011 - 2026 The uOFW team
   See the file COPYING for copying permission.
*/

/*
 * sceMemlmd: the KIRK driver ("semaphore" library) and the module decryption ("memlmd" library) used by loadcore.
 * Rewritten against memlmd_02g.prx of 6.60. memlmd_03g.prx - 11g.prx have the same code and differ only in data:
 * the tags 0x4C9492F0 and 0x4C9496F0 (instead of 0x4C9491F0 and 0x4C9495F0), the key of the former and the two
 * scramble seeds. memlmd_01g.prx differs in code as well and is not covered.
 * Based on earlier work by Draan, adrahil, FreePlay and jas0nuk.
 */

#include <common_imp.h>
#include <crypto/kirk.h>
#include <interruptman.h>
#include <memlmd.h>
#include <sysmem_suspend_kernel.h>
#include <sysmem_sysevent.h>
#include <sysmem_utils_kernel.h>
#include <threadman_kernel.h>

SCE_MODULE_INFO("sceMemlmd", SCE_MODULE_KERNEL | SCE_MODULE_KIRK_MEMLMD_LIB | SCE_MODULE_KIRK_SEMAPHORE_LIB
    | SCE_MODULE_ATTR_CANT_STOP | SCE_MODULE_ATTR_EXCLUSIVE_LOAD | SCE_MODULE_ATTR_EXCLUSIVE_START, 1, 28);
SCE_SDK_VERSION(0x06060010); /* not SDK_VERSION: this module was built with 6.60.0010 */

#define MEMLMD_ERROR_KIRK_DECRYPT_KEY       (-101) /* KIRK error while decrypting the key */
#define MEMLMD_ERROR_KIRK_HASH              (-102) /* KIRK error while hashing */
#define MEMLMD_ERROR_KIRK_DECRYPT_HEADER    (-103) /* KIRK error while decrypting the header */
#define MEMLMD_ERROR_DECRYPT_KEY            (-104)
#define MEMLMD_ERROR_HASH                   (-105)
#define MEMLMD_ERROR_DECRYPT_HEADER         (-106)
#define MEMLMD_ERROR_KIRK_NOT_INITIALIZED   (-107)
#define MEMLMD_ERROR_INVALID_ARGUMENT       (-201)
#define MEMLMD_ERROR_INVALID_SIZE           (-202)
#define MEMLMD_ERROR_NOT_ALIGNED            (-203)
#define MEMLMD_ERROR_INVALID_ADDRESS        (-204)
#define MEMLMD_ERROR_SIZE_MISMATCH          (-206)
#define MEMLMD_ERROR_NOT_SUPPORTED          (-207)
#define MEMLMD_ERROR_UNKNOWN_TAG            (-301)
#define MEMLMD_ERROR_HASH_MISMATCH          (-302)
#define MEMLMD_ERROR_KIRK_DECRYPT_BODY      (-303)
#define MEMLMD_ERROR_DECRYPT_BODY           (-304)
#define MEMLMD_ERROR_NOT_WHITELISTED        (-305)
#define MEMLMD_ERROR_SIGNATURE              (-306)

#define MEMLMD_HEADER_SIZE      0x150

/* Bit of the sysreg bus clock register (0xBC100050) for the KIRK. */
#define MEMLMD_KIRK_BUS_CLOCK   0x80

/* Address segments (address >> 27) a module to decrypt can be in: 0x08000000 and 0x48000000 (user segment,
   cached and uncached), 0x88000000 (kseg0) and 0xA8000000 (kseg1). */
#define MEMLMD_VALID_SEGMENTS   0x00220202

typedef struct {
    s32 op; /* 0: idle, 1: waiting for the KIRK interrupt, 2: polling */
    SceUID semaId; /* 4 */
    SceUID eventFlagId; /* 8 */
    s32 result; /* 12 */
    u32 status; /* 16 */
    s32 kirkClockWasOn; /* 20 */
} SceMemlmdKirk;

static s32 memlmdSysEventHandler(s32 eventId, char *eventName, void *param, s32 *result);

/* 0x000022C4: public key (ECDSA point) checking the signature of new-type modules */
static const u8 g_sigPubKey[KIRK_ECDSA_PUBLIC_KEY_LEN] = {
    0x77, 0x3F, 0x4B, 0xE1, 0x4C, 0x0A, 0xB4, 0x52, 0x67, 0x2B, 0x67, 0x56, 0x82, 0x4C, 0xCF, 0x42,
    0xAA, 0x37, 0xFF, 0xC0, 0x89, 0x41, 0xE5, 0x63, 0x5E, 0x84, 0xE9, 0xFB, 0x53, 0xDA, 0x94, 0x9E,
    0x9B, 0xB7, 0xC2, 0xA4, 0x22, 0x9F, 0xDF, 0x1F
};

/* 0x000022EC: the tags (header offset 0xD0) memlmd knows */
static const u32 g_tags[6] = { 0x00000000, 0x01000000, 0x4C9490F0, 0x4C9494F0, 0x4C9491F0, 0x4C9495F0 };

/* 0x00002304, 0x00002314: the keys xor-ed around the KIRK decryption of the unsign header */
static const u8 g_unsignKeyOut[16] = {
    0x71, 0xF6, 0xA8, 0x31, 0x1E, 0xE0, 0xFF, 0x1E, 0x50, 0xBA, 0x6C, 0xD2, 0x98, 0x2D, 0xD6, 0x2D
};
static const u8 g_unsignKeyIn[16] = {
    0xAA, 0x85, 0x4D, 0xB0, 0xFF, 0xCA, 0x47, 0xEB, 0x38, 0x7F, 0xD7, 0xE4, 0x3D, 0x62, 0xB0, 0x10
};

/* 0x00002324: key of tag 0x00000000 */
static const u8 g_key00000000[0x90] = {
    0x6A, 0x19, 0x71, 0xF3, 0x18, 0xDE, 0xD3, 0xA2, 0x6D, 0x3B, 0xDE, 0xC7, 0xBE, 0x98, 0xE2, 0x4C,
    0xE3, 0xDC, 0xDF, 0x42, 0x7B, 0x5B, 0x12, 0x28, 0x7D, 0xC0, 0x7A, 0x59, 0x86, 0xF0, 0xF5, 0xB5,
    0x58, 0xD8, 0x64, 0x18, 0x84, 0x24, 0x7F, 0xE9, 0x57, 0xAB, 0x4F, 0xC6, 0x92, 0x6D, 0x70, 0x29,
    0xD3, 0x61, 0x87, 0x87, 0xD0, 0xAE, 0x2C, 0xE7, 0x37, 0x77, 0xC7, 0x3C, 0x96, 0x7E, 0x21, 0x1F,
    0x65, 0x95, 0xC0, 0x61, 0x57, 0xAC, 0x64, 0xD8, 0x5A, 0x6D, 0x14, 0xD2, 0x9C, 0x54, 0xC6, 0x68,
    0x5D, 0xF5, 0xC3, 0xF0, 0x50, 0xDA, 0xEA, 0x19, 0x43, 0xA7, 0xAD, 0xC3, 0x2A, 0x14, 0xCA, 0xC8,
    0x4C, 0x83, 0x86, 0x18, 0xAE, 0x86, 0x49, 0xFB, 0x4F, 0x45, 0x75, 0xD2, 0xC3, 0xD6, 0xE1, 0x13,
    0x69, 0x37, 0xC6, 0x90, 0xCF, 0xF9, 0x79, 0xA1, 0x77, 0x3A, 0x3E, 0xBB, 0xBB, 0xD5, 0x3B, 0x84,
    0x1B, 0x9A, 0xB8, 0x79, 0xF0, 0xD3, 0x5F, 0x6F, 0x4C, 0xC0, 0x28, 0x87, 0xBC, 0xAE, 0xDA, 0x00
};

/* 0x000023B4: key of tag 0x01000000 */
static const u8 g_key01000000[0x90] = {
    0x50, 0xCC, 0x03, 0xAC, 0x3F, 0x53, 0x1A, 0xFA, 0x0A, 0xA4, 0x34, 0x23, 0x86, 0x61, 0x7F, 0x97,
    0x84, 0x1C, 0x1A, 0x1D, 0x08, 0xD4, 0x50, 0xB6, 0xD9, 0x73, 0x27, 0x80, 0xD1, 0xDE, 0xEE, 0xCA,
    0x49, 0x8B, 0x84, 0x37, 0xDB, 0xF0, 0x70, 0xA2, 0xA6, 0x2B, 0x09, 0x4D, 0x3B, 0x29, 0xDE, 0x0B,
    0xE1, 0x6F, 0x04, 0x7A, 0xC4, 0x18, 0x7A, 0x69, 0x73, 0xBF, 0x02, 0xD8, 0xA1, 0xD0, 0x58, 0x7E,
    0x69, 0xCE, 0xAC, 0x5E, 0x1B, 0x0A, 0xF8, 0x19, 0xE6, 0x9A, 0xC0, 0xDE, 0xA0, 0xB2, 0xCE, 0x04,
    0x43, 0xC0, 0x9D, 0x50, 0x5D, 0x0A, 0xD7, 0xFD, 0xC6, 0x53, 0xAA, 0x13, 0xDD, 0x2C, 0x3B, 0x2B,
    0xBF, 0xAB, 0x7C, 0xF5, 0xA0, 0x4A, 0x79, 0xE3, 0xF1, 0x7B, 0x2E, 0xB2, 0xA3, 0xAC, 0x8E, 0x0A,
    0x38, 0x9B, 0x9E, 0xAA, 0xEC, 0x2B, 0xA3, 0x75, 0x13, 0x75, 0x77, 0x98, 0x6A, 0x66, 0x92, 0x65,
    0xBC, 0x97, 0x80, 0x0E, 0x32, 0x88, 0x9F, 0x64, 0xBA, 0x99, 0x8A, 0x72, 0x96, 0x9F, 0xE1, 0xE0
};

/* 0x00002444, 0x00002454: xor-ed with the 32 bytes given to memlmd_F26A33C3() to make the scramble keys */
static const u8 g_scrambleSeed2[16] = {
    0x37, 0xBC, 0x9C, 0x53, 0x1C, 0xCD, 0xC9, 0x7C, 0x56, 0x80, 0x12, 0x66, 0x71, 0x49, 0x1C, 0x53
};
static const u8 g_scrambleSeed1[16] = {
    0xFF, 0x61, 0x61, 0x89, 0xBB, 0x45, 0xB8, 0xBC, 0x69, 0x7B, 0xD4, 0x6D, 0xF0, 0x6A, 0xC7, 0x43
};

/* 0x00002464: SHA-1 hashes of the only modules of tags 0x00000000 and 0x01000000 that may be loaded */
static const u8 g_whitelist[13 * KIRK_SHA1_DIGEST_LEN] = {
    0x7B, 0xBC, 0x67, 0x1A, 0x0B, 0x98, 0xA8, 0xDC, 0x00, 0x72, 0x74, 0xB0, 0x32, 0x0D, 0x60, 0xF1,
    0x09, 0x2E, 0x34, 0x05, 0x93, 0x56, 0x47, 0x21, 0xB8, 0xE3, 0x89, 0x11, 0x04, 0x11, 0xC5, 0x1A,
    0x94, 0xF5, 0x0A, 0x40, 0xF2, 0xD5, 0x85, 0xBE, 0x95, 0xC1, 0x44, 0x0B, 0xAC, 0x02, 0xAE, 0x8D,
    0x87, 0x6F, 0x18, 0x40, 0x92, 0xC4, 0xDA, 0xE7, 0xD7, 0xF1, 0x91, 0xF1, 0x5B, 0x71, 0x04, 0xD4,
    0xC1, 0xCD, 0x64, 0x33, 0xB4, 0x08, 0x78, 0x86, 0x5B, 0x11, 0x33, 0x63, 0x8F, 0x4F, 0xA8, 0x3E,
    0x83, 0xA1, 0x86, 0x2F, 0x24, 0x78, 0x28, 0x65, 0x95, 0xC1, 0xF5, 0xF8, 0x99, 0x9A, 0x4C, 0x64,
    0xA1, 0x7A, 0x66, 0xC2, 0x62, 0x61, 0xFB, 0x3B, 0xE3, 0x76, 0x60, 0xF1, 0xA7, 0xC7, 0x22, 0x27,
    0x7A, 0x9A, 0x1D, 0x70, 0xE8, 0xA1, 0xA5, 0x9F, 0x8E, 0x5D, 0x4D, 0x03, 0x06, 0xEF, 0x3B, 0xA7,
    0xBB, 0x7A, 0x20, 0x6A, 0x26, 0xD6, 0x31, 0x76, 0xC8, 0xB5, 0xAA, 0x87, 0x15, 0x72, 0xBE, 0x6E,
    0xC3, 0x5C, 0x1C, 0xB1, 0x28, 0x31, 0x40, 0x1D, 0xF8, 0xF8, 0x18, 0xBB, 0x92, 0xCF, 0x26, 0x7D,
    0xCE, 0x9D, 0x02, 0xE8, 0xD0, 0x26, 0x76, 0x80, 0x4D, 0x6E, 0x69, 0xC0, 0xA1, 0x75, 0x84, 0x01,
    0x21, 0x25, 0x70, 0x46, 0x81, 0xDF, 0x67, 0x18, 0xAC, 0xF1, 0xF7, 0x62, 0xCC, 0x70, 0x90, 0xE4,
    0xC6, 0x01, 0xD3, 0x5A, 0xB4, 0x98, 0xB5, 0xE2, 0x66, 0xEE, 0x26, 0x79, 0xCB, 0x51, 0x51, 0xDA,
    0x48, 0x06, 0x35, 0x8C, 0x66, 0x61, 0x54, 0xAC, 0x0E, 0xAF, 0x56, 0x86, 0x5F, 0x6F, 0xF4, 0x01,
    0xD9, 0x53, 0x0A, 0x53, 0xFB, 0xD9, 0xB5, 0xF1, 0x6F, 0x84, 0x5F, 0x71, 0x91, 0xF8, 0x6A, 0xA6,
    0xFE, 0x55, 0x0A, 0x9F, 0x24, 0xA8, 0x14, 0x13, 0x38, 0xA2, 0xE2, 0x96, 0xB6, 0xCD, 0xAC, 0x2B,
    0x49, 0x2D, 0x6B, 0x2B
};

/* 0x00002580, 0x00002584: the scramble keys set by memlmd_F26A33C3(), in the reset vector RAM */
static u8 *g_scrambleKey2 = (u8 *)0xBFC00240;
static u8 *g_scrambleKey1 = (u8 *)0xBFC00220;

/* 0x00002588: key of tag 0x4C9491F0 */
static u8 g_key4C9491F0[16] = {
    0x85, 0x93, 0x1F, 0xED, 0x2C, 0x4D, 0xA4, 0x53, 0x59, 0x9C, 0x3F, 0x16, 0xF3, 0x50, 0xDE, 0x46
};

/* 0x00002598: key of tag 0x4C9490F0 */
static u8 g_key4C9490F0[16] = {
    0xFA, 0x79, 0x09, 0x36, 0xE6, 0x19, 0xE8, 0xA4, 0xA9, 0x41, 0x37, 0x18, 0x81, 0x02, 0xE9, 0xB3
};

/* 0x000025A8 - 0x000025B0: work buffers in the reset vector RAM */
static u8 *g_kirkKeyBuf = (u8 *)0xBFC00280; /* 0x90 bytes */
static u8 *g_kirkBuf = (u8 *)0xBFC00A00; /* 0x164 bytes */
static u8 *g_kirkHashBuf = (u8 *)0xBFC00340; /* 0xB4 bytes */

/* 0x000025B4 */
static SceSysEventHandler g_sysEventHandler = {
    .size = sizeof(SceSysEventHandler),
    .name = "SceUtils1024",
    .typeMask = SCE_SUSPEND_EVENTS | SCE_RESUME_EVENTS,
    .handler = memlmdSysEventHandler,
    .gp = 0,
    .busy = SCE_FALSE,
    .next = NULL,
    .reserved = {0}
};

static void *g_lastKirkBuf; /* 0x00002600 */
static u8 g_header[MEMLMD_HEADER_SIZE]; /* 0x00002604 */
static u8 g_signature[KIRK_ECDSA_SIG_LEN] __attribute__((aligned(64))); /* 0x00002780 */
static u8 g_prngSeed[0x1C] __attribute__((aligned(64))); /* 0x000027C0 */
static SceMemlmdKirk g_kirk; /* 0x000027DC */

/* Subroutine sub_00000000 - Address 0x00000000 */
static s32 memlmdKirkDecrypt(u8 *buf, SceSize size, s32 keySeed, s32 polling)
{
    KirkAESHeader *hdr = (KirkAESHeader *)buf;

    g_lastKirkBuf = buf;
    hdr->mode = 5;
    hdr->keyIndex = keySeed;
    hdr->unk4 = 0;
    hdr->unk8 = 0;
    hdr->dataSize = size;
    if (polling)
        return sceUtilsBufferCopyByPollingWithRange(buf, size + sizeof(KirkAESHeader), buf,
            size + sizeof(KirkAESHeader), KIRK_CMD_DECRYPT_AES_CBC_IV_NONE);
    return sceUtilsBufferCopyWithRange(buf, size + sizeof(KirkAESHeader), buf, size + sizeof(KirkAESHeader),
        KIRK_CMD_DECRYPT_AES_CBC_IV_NONE);
}

/* Subroutine sub_0000006C - Address 0x0000006C */
static s32 memlmdCompare(const u8 *a, const u8 *b, u32 size)
{
    u32 i;
    s32 diff = 0;

    for (i = 0; i < size; i++) {
        u8 c1 = *a++;
        u8 c2 = *b++;
        if (c1 != c2) {
            diff = c1 - c2;
            break;
        }
    }
    return diff;
}

static inline s32 memlmdCompareSigned(const s8 *a, const s8 *b, s32 size)
{
    s32 i;
    s32 diff = 0;

    for (i = 0; i < size; i++) {
        s8 c1 = *a++;
        s8 c2 = *b++;
        if (c1 != c2) {
            diff = c1 - c2;
            break;
        }
    }
    return diff;
}

/* Subroutine sub_000000A8 - Address 0x000000A8 */
static s32 memlmdIsWhitelisted(u8 *prx, SceSize size, const u8 *list, u32 listSize, s32 polling)
{
    u32 i;
    s32 status;

    for (i = 0; i < 4; i++)
        g_kirkHashBuf[i] = prx[i];
    *(u32 *)prx = size - 4;
    if (polling)
        status = sceUtilsBufferCopyByPollingWithRange(g_kirkBuf, KIRK_SHA1_DIGEST_LEN, prx, size,
            KIRK_CMD_HASH_GEN_SHA1);
    else
        status = sceUtilsBufferCopyWithRange(g_kirkBuf, KIRK_SHA1_DIGEST_LEN, prx, size, KIRK_CMD_HASH_GEN_SHA1);
    if (status != 0)
        return 0;

    for (i = 0; i < 4; i++)
        prx[i] = g_kirkHashBuf[i];
    for (i = 0; i < listSize / KIRK_SHA1_DIGEST_LEN; i++) {
        if (memlmdCompareSigned((const s8 *)&list[i * KIRK_SHA1_DIGEST_LEN], (const s8 *)g_kirkBuf,
            KIRK_SHA1_DIGEST_LEN) == 0)
            return 1;
    }
    return 0;
}

/* Subroutine sub_0000020C - Address 0x0000020C */
static s32 memlmdDecrypt(u8 *prx, SceSize size, SceSize *newSize, s32 polling)
{
    u8 sig[KIRK_ECDSA_SIG_LEN];
    u8 hash[KIRK_SHA1_DIGEST_LEN];
    const u8 *key;
    s32 keySeed;
    s32 type;
    s32 status;
    s32 i;
    u32 j;

    if (prx == NULL || newSize == NULL) {
        status = MEMLMD_ERROR_INVALID_ARGUMENT;
        goto end;
    }
    if (size < 0x160) {
        status = MEMLMD_ERROR_INVALID_SIZE;
        goto end;
    }
    if (((u32)prx & 0x3F) != 0) {
        status = MEMLMD_ERROR_NOT_ALIGNED;
        goto end;
    }
    if (((MEMLMD_VALID_SEGMENTS >> ((u32)prx >> 27)) & 1) == 0) {
        status = MEMLMD_ERROR_INVALID_ADDRESS;
        goto end;
    }

    for (j = 0; j < MEMLMD_HEADER_SIZE; j++)
        g_header[j] = prx[j];

    /* Type 4: the key is derived (KIRK command 7) from a 16-byte key, the header is signed. Type 0: the key is
       given whole, the module must be whitelisted. */
    if (memlmdCompare((const u8 *)&g_tags[5], &g_header[0xD0], 4) == 0) {
        key = g_scrambleKey2;
        keySeed = 0x43;
        type = 4;
    } else if (memlmdCompare((const u8 *)&g_tags[4], &g_header[0xD0], 4) == 0) {
        key = g_key4C9491F0;
        keySeed = 0x43;
        type = 4;
    } else if (memlmdCompare((const u8 *)&g_tags[3], &g_header[0xD0], 4) == 0) {
        key = g_scrambleKey1;
        keySeed = 0x43;
        type = 4;
    } else if (memlmdCompare((const u8 *)&g_tags[2], &g_header[0xD0], 4) == 0) {
        key = g_key4C9490F0;
        keySeed = 0x43;
        type = 4;
    } else if (memlmdCompare((const u8 *)&g_tags[0], &g_header[0xD0], 4) == 0) {
        key = g_key00000000;
        keySeed = 0x42;
        type = 0;
    } else if (memlmdCompare((const u8 *)&g_tags[1], &g_header[0xD0], 4) == 0) {
        key = g_key01000000;
        keySeed = 0x43;
        type = 0;
    } else {
        status = MEMLMD_ERROR_UNKNOWN_TAG;
        goto end;
    }

    if (type != 0) {
        for (i = 0; i < 0x30; i++) {
            if (g_header[0xD4 + i] != 0) {
                status = MEMLMD_ERROR_HASH_MISMATCH;
                goto end;
            }
        }
    }
    if (type == 0) {
        if (memlmdIsWhitelisted(prx, size, g_whitelist, sizeof(g_whitelist), polling) != 1) {
            status = MEMLMD_ERROR_NOT_WHITELISTED;
            goto end;
        }
    }

    *newSize = (g_header[0xB3] << 24) | (g_header[0xB2] << 16) | (g_header[0xB1] << 8) | g_header[0xB0];
    if (size - MEMLMD_HEADER_SIZE < *newSize) {
        status = MEMLMD_ERROR_SIZE_MISMATCH;
        goto end;
    }

    if (type != 0) {
        /* Check the ECDSA signature of the header (bytes 0x104 - 0x12C) */
        for (i = 0; i < 9; i++) {
            for (j = 0; j < 16; j++)
                g_kirkBuf[sizeof(KirkAESHeader) + i * 16 + j] = key[j];
            g_kirkBuf[sizeof(KirkAESHeader) + i * 16] = i;
        }
        for (j = 0; j < KIRK_ECDSA_SIG_LEN; j++)
            g_signature[j] = prx[0x104 + j];
        for (j = 0; j < KIRK_ECDSA_SIG_LEN; j++)
            prx[0x104 + j] = 0;
        for (j = 0; j < KIRK_ECDSA_SIG_LEN; j++)
            sig[j] = g_signature[j];

        g_lastKirkBuf = prx;
        *(u32 *)prx = size - 4;
        if (polling)
            status = sceUtilsBufferCopyByPollingWithRange(prx, size, prx, size, KIRK_CMD_HASH_GEN_SHA1);
        else
            status = sceUtilsBufferCopyWithRange(prx, size, prx, size, KIRK_CMD_HASH_GEN_SHA1);
        if (status != 0) {
            if (status < 0)
                status = MEMLMD_ERROR_KIRK_HASH;
            else if (status == KIRK_NOT_INITIALIZED)
                status = MEMLMD_ERROR_KIRK_NOT_INITIALIZED;
            else
                status = MEMLMD_ERROR_HASH;
            goto restore;
        }

        for (j = 0; j < KIRK_SHA1_DIGEST_LEN; j++)
            hash[j] = prx[j];
        for (j = 0; j < 0x20; j++)
            prx[j] = g_header[j];
        for (j = 0; j < KIRK_ECDSA_PUBLIC_KEY_LEN; j++)
            g_kirkHashBuf[j] = g_sigPubKey[j];
        for (j = 0; j < KIRK_SHA1_DIGEST_LEN; j++)
            g_kirkHashBuf[KIRK_ECDSA_PUBLIC_KEY_LEN + j] = hash[j];
        for (j = 0; j < KIRK_ECDSA_SIG_LEN; j++)
            g_kirkHashBuf[KIRK_ECDSA_PUBLIC_KEY_LEN + KIRK_SHA1_DIGEST_LEN + j] = sig[j];
        if (polling)
            status = sceUtilsBufferCopyByPollingWithRange(NULL, 0, g_kirkHashBuf, 100, KIRK_CMD_SIG_VER_ECDSA);
        else
            status = sceUtilsBufferCopyWithRange(NULL, 0, g_kirkHashBuf, 100, KIRK_CMD_SIG_VER_ECDSA);
        if (status != 0) {
            status = MEMLMD_ERROR_SIGNATURE;
            goto restore;
        }

        for (j = 0; j < 16; j++)
            g_scrambleKey1[j] = 0;
        for (j = 0; j < 16; j++)
            g_scrambleKey2[j] = 0;
    } else {
        for (j = 0; j < 0x90; j++)
            g_kirkBuf[sizeof(KirkAESHeader) + j] = key[j];
    }

    /* Decrypt the key */
    status = memlmdKirkDecrypt(g_kirkBuf, 0x90, keySeed, polling);
    if (status != 0) {
        if (status < 0)
            status = MEMLMD_ERROR_KIRK_DECRYPT_KEY;
        else if (status == KIRK_NOT_INITIALIZED)
            status = MEMLMD_ERROR_KIRK_NOT_INITIALIZED;
        else
            status = MEMLMD_ERROR_DECRYPT_KEY;
        goto restore;
    }
    for (j = 0; j < 0x90; j++)
        g_kirkKeyBuf[j] = g_kirkBuf[j];

    /* Rebuild the KIRK command 1 header from the module header */
    if (type != 0) {
        for (j = 0; j < 0x5C; j++)
            g_kirkBuf[j] = g_header[0xD0 + j];
        for (j = 0; j < 0x10; j++)
            g_kirkBuf[0x5C + j] = g_header[0x140 + j];
        for (j = 0; j < 0x14; j++)
            g_kirkBuf[0x6C + j] = g_header[0x12C + j];
        for (j = 0; j < 0x30; j++)
            g_kirkBuf[0x80 + j] = g_header[0x80 + j];
        for (j = 0; j < 0x10; j++)
            g_kirkBuf[0xB0 + j] = g_header[0xC0 + j];
        for (j = 0; j < 0x10; j++)
            g_kirkBuf[0xC0 + j] = g_header[0xB0 + j];
        for (j = 0; j < 0x80; j++)
            g_kirkBuf[0xD0 + j] = g_header[j];
        for (j = 0; j < 0x28; j++)
            g_kirkBuf[0x34 + j] = 0;
    } else {
        for (j = 0; j < 0x80; j++)
            g_kirkBuf[j] = g_header[0xD0 + j];
        for (j = 0; j < 0x50; j++)
            g_kirkBuf[0x80 + j] = g_header[0x80 + j];
        for (j = 0; j < 0x80; j++)
            g_kirkBuf[0xD0 + j] = g_header[j];
    }

    if (type != 0) {
        for (j = 0; j < 0x60; j++)
            g_kirkHashBuf[sizeof(KirkAESHeader) + j] = g_kirkBuf[0x5C + j];
        status = memlmdKirkDecrypt(g_kirkHashBuf, 0x60, keySeed, polling);
        if (status != 0)
            goto header_error;
        for (j = 0; j < 0x60; j++)
            g_kirkBuf[0x5C + j] = g_kirkHashBuf[j];
    }

    /* Check the hash of the header */
    if (type != 0) {
        for (j = 0; j < KIRK_SHA1_DIGEST_LEN; j++)
            g_kirkHashBuf[j] = g_kirkBuf[0x6C + j];
        for (j = 0; j < 0x10; j++)
            g_kirkBuf[0x70 + j] = g_kirkBuf[0x5C + j];
        for (j = 0; j < 0x58; j++)
            g_kirkBuf[0x18 + j] = 0;
        g_lastKirkBuf = g_kirkBuf;
        for (j = 0; j < 4; j++)
            g_kirkBuf[4 + j] = g_kirkBuf[j];
        *(u32 *)g_kirkBuf = 0x14C;
        for (j = 0; j < 0x10; j++)
            g_kirkBuf[8 + j] = g_kirkKeyBuf[j];
        for (j = 0; j < 0x10; j++)
            g_kirkKeyBuf[j] = 0;
    } else {
        for (j = 0; j < KIRK_SHA1_DIGEST_LEN; j++)
            g_kirkHashBuf[j] = g_kirkBuf[4 + j];
        g_lastKirkBuf = g_kirkBuf;
        *(u32 *)g_kirkBuf = 0x14C;
        for (j = 0; j < KIRK_SHA1_DIGEST_LEN; j++)
            g_kirkBuf[4 + j] = g_kirkKeyBuf[j];
    }
    if (polling)
        status = sceUtilsBufferCopyByPollingWithRange(g_kirkBuf, MEMLMD_HEADER_SIZE, g_kirkBuf, MEMLMD_HEADER_SIZE,
            KIRK_CMD_HASH_GEN_SHA1);
    else
        status = sceUtilsBufferCopyWithRange(g_kirkBuf, MEMLMD_HEADER_SIZE, g_kirkBuf, MEMLMD_HEADER_SIZE,
            KIRK_CMD_HASH_GEN_SHA1);
    if (status != 0) {
        if (status < 0)
            status = MEMLMD_ERROR_KIRK_HASH;
        else if (status == KIRK_NOT_INITIALIZED)
            status = MEMLMD_ERROR_KIRK_NOT_INITIALIZED;
        else
            status = MEMLMD_ERROR_HASH;
        goto restore;
    }
    if (memlmdCompareSigned((const s8 *)g_kirkBuf, (const s8 *)g_kirkHashBuf, KIRK_SHA1_DIGEST_LEN) != 0) {
        status = MEMLMD_ERROR_HASH_MISMATCH;
        goto restore;
    }

    /* Decrypt the header and put the KIRK command 1 header back into the module */
    if (type != 0) {
        for (i = 0; i < 0x40; i++)
            g_kirkBuf[0x80 + i] ^= g_kirkKeyBuf[0x10 + i];
        for (j = 0; j < 0x40; j++)
            g_kirkKeyBuf[0x10 + j] = 0;
        status = memlmdKirkDecrypt(g_kirkBuf + 0x6C, 0x40, keySeed, polling);
        if (status != 0)
            goto header_error;
        for (i = 0; i < 0x40; i++)
            prx[0x40 + i] = g_kirkBuf[0x6C + i] ^ g_kirkKeyBuf[0x50 + i];
        for (j = 0; j < 0x40; j++)
            g_kirkKeyBuf[0x50 + j] = 0;
        for (j = 0; j < 0x30; j++)
            prx[0x80 + j] = 0;
        prx[0xA0] = 1;
        for (j = 0; j < 0x10; j++)
            prx[0xB0 + j] = g_kirkBuf[0xC0 + j];
        for (j = 0; j < 0x10; j++)
            prx[0xC0 + j] = 0;
        for (j = 0; j < 0x80; j++)
            prx[0xD0 + j] = g_kirkBuf[0xD0 + j];
    } else {
        for (i = 0; i < 0x70; i++)
            g_kirkBuf[0x40 + i] ^= g_kirkKeyBuf[0x14 + i];
        status = memlmdKirkDecrypt(g_kirkBuf + 0x2C, 0x70, keySeed, polling);
        if (status != 0)
            goto header_error;
        for (i = 0; i < 0x70; i++)
            prx[0x40 + i] = g_kirkBuf[0x2C + i] ^ g_kirkKeyBuf[0x20 + i];
        for (j = 0; j < 0xA0; j++)
            prx[0xB0 + j] = g_kirkBuf[0xB0 + j];
        if (prx[0xA4] != 1) {
            status = MEMLMD_ERROR_KIRK_DECRYPT_BODY;
            goto restore;
        }
    }

    /* Decrypt the module (KIRK command 1) */
    if (polling)
        status = sceUtilsBufferCopyByPollingWithRange(prx, size, prx + 0x40, size - 0x40, HW_KIRK_COMMAND_PRIV_DEC);
    else
        status = sceUtilsBufferCopyWithRange(prx, size, prx + 0x40, size - 0x40, HW_KIRK_COMMAND_PRIV_DEC);
    if (status != 0) {
        if (status < 0)
            status = MEMLMD_ERROR_KIRK_DECRYPT_BODY;
        else if (status == KIRK_NOT_INITIALIZED)
            status = MEMLMD_ERROR_KIRK_NOT_INITIALIZED;
        else
            status = MEMLMD_ERROR_DECRYPT_BODY;
        goto restore;
    }
    if (*newSize < MEMLMD_HEADER_SIZE) {
        for (j = 0; j < MEMLMD_HEADER_SIZE - *newSize; j++)
            prx[*newSize + j] = 0;
    }
    status = SCE_ERROR_OK;
    goto end;

header_error:
    if (status < 0)
        status = MEMLMD_ERROR_KIRK_DECRYPT_HEADER;
    else if (status == KIRK_NOT_INITIALIZED)
        status = MEMLMD_ERROR_KIRK_NOT_INITIALIZED;
    else
        status = MEMLMD_ERROR_DECRYPT_HEADER;

restore:
    for (j = 0; j < MEMLMD_HEADER_SIZE; j++)
        prx[j] = g_header[j];
    *newSize = 0;

end:
    for (j = 0; j < 16; j++)
        g_scrambleKey1[j] = 0;
    for (j = 0; j < 16; j++)
        g_scrambleKey2[j] = 0;
    for (j = 0; j < 0x90; j++)
        g_kirkKeyBuf[j] = 0;
    for (j = 0; j < MEMLMD_HEADER_SIZE; j++)
        g_kirkBuf[j] = 0;
    for (j = 0; j < 0xB4; j++)
        g_kirkHashBuf[j] = 0;
    for (j = 0; j < MEMLMD_HEADER_SIZE; j++)
        g_header[j] = 0;
    return status;
}

/* Subroutine memlmd_EF73E85B - Address 0x00000FC4 */
s32 memlmd_EF73E85B(u8 *prx, u32 size, u32 *newSize)
{
    s32 status;

    sceKernelPowerLock(0);
    status = memlmdDecrypt(prx, size, newSize, 0);
    sceKernelPowerUnlock(0);
    return status;
}

/* Subroutine memlmd_CF03556B - Address 0x00001028 */
s32 memlmd_CF03556B(u8 *prx, u32 size, u32 *newSize)
{
    s32 status;

    sceKernelPowerLock(0);
    status = memlmdDecrypt(prx, size, newSize, 1);
    sceKernelPowerUnlock(0);
    return status;
}

/* Subroutine sub_0000108C - Address 0x0000108C */
static s32 memlmdKirkDecryptFuse(u8 *buf, SceSize size, s32 polling)
{
    KirkAESHeader *hdr = (KirkAESHeader *)buf;

    g_lastKirkBuf = buf;
    hdr->mode = 5;
    hdr->keyIndex = 0x100;
    hdr->unk4 = 0;
    hdr->unk8 = 0;
    hdr->dataSize = size;
    if (polling)
        return sceUtilsBufferCopyByPollingWithRange(buf, size + sizeof(KirkAESHeader), buf,
            size + sizeof(KirkAESHeader), KIRK_CMD_DECRYPT_AES_CBC_IV_FUSE);
    return sceUtilsBufferCopyWithRange(buf, size + sizeof(KirkAESHeader), buf, size + sizeof(KirkAESHeader),
        KIRK_CMD_DECRYPT_AES_CBC_IV_FUSE);
}

/* Subroutine sub_000010F8 - Address 0x000010F8 */
static s32 memlmdUnsign(u8 *prx, SceSize size, s32 polling)
{
    u8 *data = g_kirkBuf + sizeof(KirkAESHeader);
    s32 status;
    s32 i;
    u32 j;

    if (prx == NULL)
        status = MEMLMD_ERROR_INVALID_ARGUMENT;
    else if (size < 0x160)
        status = MEMLMD_ERROR_INVALID_SIZE;
    else if (((u32)prx & 0x3F) != 0)
        status = MEMLMD_ERROR_NOT_ALIGNED;
    else if (((MEMLMD_VALID_SEGMENTS >> ((u32)prx >> 27)) & 1) == 0)
        status = MEMLMD_ERROR_INVALID_ADDRESS;
    else {
        for (j = 0; j < 0xD0; j++)
            data[j] = prx[0x80 + j];
        for (i = 0; i < 0xD0; i++)
            data[i] ^= g_unsignKeyIn[i & 0xF];
        status = memlmdKirkDecryptFuse(g_kirkBuf, 0xD0, polling);
        if (status == 0) {
            for (i = 0; i < 0xD0; i++)
                g_kirkBuf[i] ^= g_unsignKeyOut[i & 0xF];
            for (j = 0; j < 0x90; j++)
                prx[0x80 + j] = g_kirkBuf[0x40 + j];
            for (j = 0; j < 0x40; j++)
                prx[0x110 + j] = g_kirkBuf[j];
            status = SCE_ERROR_OK;
        } else if (status < 0)
            status = MEMLMD_ERROR_KIRK_DECRYPT_HEADER;
        else if (status == KIRK_NOT_INITIALIZED)
            status = MEMLMD_ERROR_KIRK_NOT_INITIALIZED;
        else
            status = MEMLMD_ERROR_DECRYPT_HEADER;
    }
    for (j = 0; j < 0x164; j++)
        g_kirkBuf[j] = 0;
    return status;
}

/* Subroutine memlmd_6192F715 - Address 0x00001298 */
s32 memlmd_6192F715(u8 *addr, u32 size)
{
    s32 status;

    sceKernelPowerLock(0);
    status = memlmdUnsign(addr, size, 0);
    sceKernelPowerUnlock(0);
    return status;
}

/* Subroutine memlmd_EA94592C - Address 0x000012EC */
s32 memlmd_EA94592C(u8 *addr, u32 size)
{
    s32 status;

    sceKernelPowerLock(0);
    status = memlmdUnsign(addr, size, 1);
    sceKernelPowerUnlock(0);
    return status;
}

/* Subroutine memlmd_F26A33C3 - Address 0x00001340 */
s32 memlmd_F26A33C3(u32 unk, vs32 *hashAddr)
{
    const u8 *hash = (const u8 *)hashAddr;
    s32 i;

    if (unk != 0)
        return MEMLMD_ERROR_NOT_SUPPORTED;
    for (i = 0; i < 16; i++) {
        if (hash[i] != 0)
            break;
    }
    if (i == 16)
        return MEMLMD_ERROR_NOT_SUPPORTED;

    sceKernelPowerLock(0);
    for (i = 0; i < 16; i++) {
        g_scrambleKey1[i] = g_scrambleSeed1[i] ^ hash[i];
        g_scrambleKey2[i] = g_scrambleSeed2[i] ^ hash[16 + i];
    }
    sceKernelPowerUnlock(0);
    return SCE_ERROR_OK;
}

/* Subroutine memlmd_76B7E315 - Address 0x00001414 */
s32 memlmd_76B7E315(u32 unk)
{
    s32 i;

    if (unk != 0)
        return MEMLMD_ERROR_NOT_SUPPORTED;

    sceKernelPowerLock(0);
    for (i = 0; i < 16; i++) {
        g_scrambleKey1[i] = 0;
        g_scrambleKey2[i] = 0;
    }
    sceKernelPowerUnlock(0);
    return SCE_ERROR_OK;
}

static s32 memlmdInit(void);
static s32 memlmdEnd(void);

/* Subroutine module_start - Address 0x00001478 */
s32 module_start(SceSize argc __attribute__((unused)), void *argp __attribute__((unused)))
{
    return memlmdInit();
}

/* Subroutine module_reboot_before - Address 0x00001494 */
s32 module_reboot_before(SceSize argc __attribute__((unused)), void *argp __attribute__((unused)))
{
    return memlmdEnd();
}

/* Subroutine memlmd_2AE425D2 - Address 0x000014B0 */
s32 memlmd_2AE425D2(u32 unk)
{
    return (unk & 0xFFFF0000) > 0xF009FFFF;
}

/* Subroutine memlmd_9D36A439 - Address 0x000014C4 */
s32 memlmd_9D36A439(u32 unk)
{
    return (unk & 0xFFFF0000) > 0xF093FFFF;
}

/* Subroutine sub_000014D8 - Address 0x000014D8 */
static s32 memlmdIntrHandler(s32 unk __attribute__((unused)), SceMemlmdKirk *kirk)
{
    if (kirk->op == 1) {
        kirk->result = HW(HW_KIRK_COMMAND_RESULT);
        kirk->op = 0;
        kirk->status = HW(HW_KIRK_STATUS);
        HW(HW_KIRK_COMMAND_END) = HW(HW_KIRK_STATUS);
        pspSync();
        sceKernelSetEventFlag(kirk->eventFlagId, 1);
    } else {
        HW(HW_KIRK_COMMAND_END) = HW(HW_KIRK_STATUS);
        pspSync();
    }
    return -1;
}

/* Subroutine sub_00001558 - Address 0x00001558 */
static void memlmdSetBusClock(u32 mask, s32 enable)
{
    s32 intr = sceKernelCpuSuspendIntr();
    u32 clock = HW(0xBC100050);

    HW(0xBC100050) = enable ? (clock | mask) : (clock & ~mask);
    sceKernelCpuResumeIntrWithSync(intr);
}

/* Subroutine sub_000015B0 - Address 0x000015B0 */
static s32 memlmdSuspend(void)
{
    sceKernelDisableIntr(SCE_MEMLMD_INT);
    if (g_kirk.op == 1) {
        while ((HW(HW_KIRK_STATUS) & 0x33) == 0)
            ;
        g_kirk.result = HW(HW_KIRK_COMMAND_RESULT);
        g_kirk.status = HW(HW_KIRK_STATUS);
        g_kirk.op = 0;
        HW(HW_KIRK_COMMAND_END) = HW(HW_KIRK_STATUS);
        pspSync();
        sceKernelSetEventFlag(g_kirk.eventFlagId, 1);
    }
    g_kirk.kirkClockWasOn = (HW(0xBC100050) & MEMLMD_KIRK_BUS_CLOCK) != 0;
    memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 0);
    return SCE_ERROR_OK;
}

static s32 memlmdKirkPolling(void *outBuf, SceSize outSize, void *inBuf, SceSize inSize, s32 cmd, s32 noRange);

/* Subroutine sub_0000167C - Address 0x0000167C */
static s32 memlmdResume(void)
{
    memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 1);
    HW(HW_KIRK_ERROR) = 1;
    while (HW(HW_KIRK_ERROR) == 1)
        ;
    sceKernelEnableIntr(SCE_MEMLMD_INT);
    memlmdKirkPolling(g_prngSeed, sizeof(g_prngSeed), g_prngSeed, sizeof(g_prngSeed), HW_KIRK_COMMAND_PRNG_SEED, 0);
    if (g_kirk.kirkClockWasOn != 1)
        memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 0);
    return SCE_ERROR_OK;
}

/* Subroutine sub_00001708 - Address 0x00001708 */
static s32 memlmdSysEventHandler(s32 eventId, char *eventName __attribute__((unused)),
    void *param __attribute__((unused)), s32 *result __attribute__((unused)))
{
    if (eventId == SCE_SYSTEM_SUSPEND_EVENT_PHASE0_0)
        return memlmdSuspend();
    if (eventId == SCE_SYSTEM_RESUME_EVENT_PHASE0_0)
        return memlmdResume();
    return SCE_ERROR_OK;
}

/* Subroutine sub_00001754 - Address 0x00001754 */
static s32 memlmdEnd(void)
{
    sceKernelUnregisterSysEventHandler(&g_sysEventHandler);
    sceKernelReleaseIntrHandler(SCE_MEMLMD_INT);
    sceKernelSignalSema(g_kirk.semaId, 1);
    memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 1);
    return SCE_ERROR_OK;
}

/* Subroutine sub_0000179C - Address 0x0000179C */
static s32 memlmdInit(void)
{
    u32 i;

    g_kirk.op = 0;
    if (sceKernelRegisterIntrHandler(SCE_MEMLMD_INT, 1, memlmdIntrHandler, &g_kirk, NULL) != SCE_ERROR_OK)
        return SCE_KERNEL_NO_RESIDENT;
    if (sceKernelEnableIntr(SCE_MEMLMD_INT) != SCE_ERROR_OK) {
        sceKernelReleaseIntrHandler(SCE_MEMLMD_INT);
        return SCE_KERNEL_NO_RESIDENT;
    }
    if (sceKernelRegisterSysEventHandler(&g_sysEventHandler) != SCE_ERROR_OK) {
        sceKernelDisableIntr(SCE_MEMLMD_INT);
        sceKernelReleaseIntrHandler(SCE_MEMLMD_INT);
        return SCE_KERNEL_NO_RESIDENT;
    }
    g_kirk.semaId = sceKernelCreateSema("SceUtils1024", 0, 1, 1, NULL);
    if (g_kirk.semaId <= 0) {
        sceKernelUnregisterSysEventHandler(&g_sysEventHandler);
        sceKernelDisableIntr(SCE_MEMLMD_INT);
        sceKernelReleaseIntrHandler(SCE_MEMLMD_INT);
        return SCE_KERNEL_NO_RESIDENT;
    }
    g_kirk.eventFlagId = sceKernelCreateEventFlag("SceUtils1024", 0, 0, NULL);
    if (g_kirk.eventFlagId <= 0) {
        sceKernelUnregisterSysEventHandler(&g_sysEventHandler);
        sceKernelDisableIntr(SCE_MEMLMD_INT);
        sceKernelReleaseIntrHandler(SCE_MEMLMD_INT);
        sceKernelDeleteSema(g_kirk.semaId);
        return SCE_KERNEL_NO_RESIDENT;
    }
    for (i = 0; i < sizeof(g_prngSeed); i++)
        g_prngSeed[i] = 0;
    if (sceUtilsBufferCopyByPolling(g_prngSeed, g_prngSeed, HW_KIRK_COMMAND_PRNG_SEED) != 0) {
        sceKernelUnregisterSysEventHandler(&g_sysEventHandler);
        sceKernelDisableIntr(SCE_MEMLMD_INT);
        sceKernelReleaseIntrHandler(SCE_MEMLMD_INT);
        sceKernelDeleteSema(g_kirk.semaId);
        sceKernelDeleteEventFlag(g_kirk.eventFlagId);
        return SCE_KERNEL_NO_RESIDENT;
    }
    return SCE_KERNEL_RESIDENT;
}

/* Subroutine sub_00001928 - Address 0x00001928 */
static s32 memlmdKirkPolling(void *outBuf, SceSize outSize, void *inBuf, SceSize inSize, s32 cmd, s32 noRange)
{
    s32 result;

    g_kirk.op = 2;
    if (noRange)
        sceKernelDcacheWritebackInvalidateAll();
    else if (outBuf == inBuf)
        sceKernelDcacheWritebackInvalidateRange(outBuf, (inSize < outSize) ? outSize : inSize);
    else {
        sceKernelDcacheWritebackInvalidateRange(outBuf, outSize);
        sceKernelDcacheWritebackInvalidateRange(inBuf, inSize);
    }
    HW(HW_KIRK_COMMAND) = cmd;
    HW(HW_KIRK_SRC_BUF) = (u32)inBuf & 0x1FFFFFFF;
    HW(HW_KIRK_DST_BUF) = (u32)outBuf & 0x1FFFFFFF;
    HW(HW_KIRK_START) = HW_KIRK_START_PHASE1;
    while ((HW(HW_KIRK_STATUS) & 0x33) == 0)
        ;
    if ((HW(HW_KIRK_STATUS) & 0x22) != 0) {
        HW(HW_KIRK_ERROR) = 1;
        result = -1;
    } else if ((HW(HW_KIRK_STATUS) & HW_KIRK_STATUS_NEEDPHASE2) != 0) {
        HW(HW_KIRK_START) = HW_KIRK_START_PHASE2;
        while ((HW(HW_KIRK_STATUS) & 0x33) == 0)
            ;
        if ((HW(HW_KIRK_STATUS) & HW_KIRK_STATUS_PHASE2_FINISH) == 0)
            HW(HW_KIRK_ERROR) = 1;
        result = -1;
    } else
        result = HW(HW_KIRK_COMMAND_RESULT);
    g_kirk.op = 0;
    HW(HW_KIRK_COMMAND_END) = HW(HW_KIRK_STATUS);
    pspSync();
    return result;
}

/* Subroutine sub_00001AA0 - Address 0x00001AA0 */
static s32 memlmdKirkAsync(void *outBuf, SceSize outSize, void *inBuf, SceSize inSize, s32 cmd, s32 noRange)
{
    s32 intr;

    if (noRange)
        sceKernelDcacheWritebackInvalidateAll();
    else if (outBuf == inBuf)
        sceKernelDcacheWritebackInvalidateRange(outBuf, (inSize < outSize) ? outSize : inSize);
    else {
        sceKernelDcacheWritebackInvalidateRange(outBuf, outSize);
        sceKernelDcacheWritebackInvalidateRange(inBuf, inSize);
    }

    intr = sceKernelCpuSuspendIntr();
    HW(HW_KIRK_COMMAND) = cmd;
    g_kirk.op = 1;
    HW(HW_KIRK_SRC_BUF) = (u32)inBuf & 0x1FFFFFFF;
    HW(HW_KIRK_DST_BUF) = (u32)outBuf & 0x1FFFFFFF;
    HW(0xBDE00020) = 0x33;
    HW(HW_KIRK_START) = HW_KIRK_START_PHASE1;
    sceKernelCpuResumeIntrWithSync(intr);
    if (sceKernelWaitEventFlag(g_kirk.eventFlagId, 1, SCE_KERNEL_EW_OR | SCE_KERNEL_EW_CLEAR_PAT, NULL, NULL) != 0)
        return -1;
    HW(0xBDE00024) = 0x33;
    if ((g_kirk.status & 0x22) == 0) {
        if ((g_kirk.status & HW_KIRK_STATUS_NEEDPHASE2) == 0)
            return g_kirk.result;

        intr = sceKernelCpuSuspendIntr();
        HW(0xBDE00020) = 2;
        g_kirk.op = 1;
        HW(HW_KIRK_START) = HW_KIRK_START_PHASE2;
        sceKernelCpuResumeIntrWithSync(intr);
        if (sceKernelWaitEventFlag(g_kirk.eventFlagId, 1, SCE_KERNEL_EW_OR | SCE_KERNEL_EW_CLEAR_PAT, NULL,
            NULL) != 0)
            return -1;
        HW(0xBDE00024) = 2;
        if ((g_kirk.status & HW_KIRK_STATUS_PHASE2_FINISH) != 0)
            return -1;
    }
    HW(HW_KIRK_ERROR) = 1;
    pspSync();
    return -1;
}

/* Subroutine sceUtilsBufferCopy - Address 0x00001C48 */
int sceUtilsBufferCopy(u8 *outbuff, u8 *inbuff, int cmd)
{
    s32 status;

    if (sceKernelWaitSema(g_kirk.semaId, 1, NULL) != SCE_ERROR_OK)
        return -1;
    memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 1);
    status = memlmdKirkAsync(outbuff, 0, inbuff, 0, cmd, 1);
    memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 0);
    if (sceKernelSignalSema(g_kirk.semaId, 1) != SCE_ERROR_OK)
        return -1;
    return status;
}

/* Subroutine sceUtilsBufferCopyByPolling - Address 0x00001D04 */
int sceUtilsBufferCopyByPolling(u8 *outbuff, u8 *inbuff, int cmd)
{
    s32 status;

    if (sceKernelPollSema(g_kirk.semaId, 1) != SCE_ERROR_OK)
        return -1;
    memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 1);
    status = memlmdKirkPolling(outbuff, 0, inbuff, 0, cmd, 1);
    memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 0);
    if (sceKernelSignalSema(g_kirk.semaId, 1) != SCE_ERROR_OK)
        return -1;
    return status;
}

/* Subroutine sceUtilsBufferCopyWithRange - Address 0x00001DBC */
int sceUtilsBufferCopyWithRange(u8 *outbuff, int outsize, u8 *inbuff, int insize, int cmd)
{
    s32 status;

    if (sceKernelWaitSema(g_kirk.semaId, 1, NULL) != SCE_ERROR_OK)
        return -1;
    memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 1);
    status = memlmdKirkAsync(outbuff, outsize, inbuff, insize, cmd, 0);
    memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 0);
    if (sceKernelSignalSema(g_kirk.semaId, 1) != SCE_ERROR_OK)
        return -1;
    return status;
}

/* Subroutine sceUtilsBufferCopyByPollingWithRange - Address 0x00001E90 */
int sceUtilsBufferCopyByPollingWithRange(u8 *outbuff, int outsize, u8 *inbuff, int insize, int cmd)
{
    s32 status;

    if (sceKernelPollSema(g_kirk.semaId, 1) != SCE_ERROR_OK)
        return -1;
    memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 1);
    status = memlmdKirkPolling(outbuff, outsize, inbuff, insize, cmd, 0);
    memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 0);
    if (sceKernelSignalSema(g_kirk.semaId, 1) != SCE_ERROR_OK)
        return -1;
    return status;
}

/* Subroutine memlmd_2F3D7E2D - Address 0x00001F60 */
s32 memlmd_2F3D7E2D(void)
{
    if (sceKernelPollSema(g_kirk.semaId, 1) != SCE_ERROR_OK)
        return -1;
    memlmdSetBusClock(MEMLMD_KIRK_BUS_CLOCK, 1);
    if (sceKernelSignalSema(g_kirk.semaId, 1) != SCE_ERROR_OK)
        return -1;
    return SCE_ERROR_OK;
}
