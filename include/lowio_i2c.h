/* Copyright (C) 2011, 2012 The uOFW team
   See the file COPYING for copying permission.
*/

#ifndef LOWIO_I2C_H
#define LOWIO_I2C_H

/* Error codes of sceI2c_driver (names derived from the module's behaviour). */
#define SCE_ERROR_I2C_TRANSMIT  0x803F4900
#define SCE_ERROR_I2C_RECEIVE   0x803F4901

s32 sceI2cMasterTransmitReceive(u32, u8 *, s32, u32, u8 *, s32);
s32 sceI2cMasterTransmit(u32, u8 *, s32);
s32 sceI2cSetClock(s32, s32);
s32 sceI2cMasterReceive(u32, u8 *, s32);
s32 sceI2cSetDebugHandlers(void *);
s32 sceI2cSetPollingMode(s32);
s32 sceI2cReset(void);

#endif /* LOWIO_I2C_H */
