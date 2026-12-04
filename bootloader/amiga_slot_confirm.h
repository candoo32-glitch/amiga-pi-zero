#ifndef AMIGA_SLOT_CONFIRM_H
#define AMIGA_SLOT_CONFIRM_H

#include "amiga_slot_format.h"

// Include this in a Circle kernel that was installed as a trial slot. Call
// only after its hardware and core services have initialized successfully.
// The caller must initialize the EMMC device and mount the FAT boot volume
// as "SD:" before calling this function.
#include <fatfs/ff.h>
#include <circle/string.h>
#include <string.h>

static inline boolean AmigaIsTrialBoot (void)
{
	FIL File;
	if (f_open (&File, AmigaAppTrialPath, FA_READ) != FR_OK)
		return FALSE;
	char Marker[sizeof AmigaAppTrialMarker - 1U];
	UINT Read = 0;
	FRESULT ReadResult = f_read (&File, Marker, sizeof Marker, &Read);
	FRESULT CloseResult = f_close (&File);
	return ReadResult == FR_OK && CloseResult == FR_OK
		&& Read == sizeof Marker
		&& memcmp (Marker, AmigaAppTrialMarker, sizeof Marker) == 0;
}

static inline boolean AmigaConfirmTrialBoot (void)
{
	static const unsigned char Marker[] = {'A','M','I','G','A','B','T','1'};
	FIL File;
	if (f_open (&File, "SD:/BOOT.OK", FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
	{
		return FALSE;
	}
	UINT Written = 0;
	FRESULT WriteResult = f_write (&File, Marker, sizeof Marker, &Written);
	FRESULT SyncResult = f_sync (&File);
	FRESULT CloseResult = f_close (&File);
	if (WriteResult != FR_OK || SyncResult != FR_OK || CloseResult != FR_OK
	    || Written != sizeof Marker)
	{
		return FALSE;
	}
	if (f_open (&File, "SD:/BOOT.OK", FA_READ) != FR_OK)
	{
		return FALSE;
	}
	unsigned char Readback[sizeof Marker];
	UINT Read = 0;
	FRESULT ReadResult = f_read (&File, Readback, sizeof Readback, &Read);
	CloseResult = f_close (&File);
	return ReadResult == FR_OK && CloseResult == FR_OK && Read == sizeof Marker
		&& memcmp (Marker, Readback, sizeof Marker) == 0;
}

#endif
