#ifndef AMIGA_PI_SLOT_UPDATE_H
#define AMIGA_PI_SLOT_UPDATE_H

#include "../../bootloader/amiga_slot_format.h"

#include <fatfs/ff.h>
#include <circle/string.h>
#include <string.h>

namespace amiga_update
{

inline bool WriteSmallFile (const char *path, const char *text);
static const unsigned MaxImageBytes = 16U * 1024U * 1024U;
static const unsigned ChunkBytes = 1024U;
static const char *const SlotPaths[2] = {"SD:/SLOT_A.IMG", "SD:/SLOT_B.IMG"};
static const char *const StatePaths[2] = {"SD:/BOOT0.DAT", "SD:/BOOT1.DAT"};
static const char ConfirmPath[] = "SD:/BOOT.OK";
static const char AppAttemptPath[] = "SD:/APPBOOT.DAT";
static const char *const LoaderPaths[2] = {"SD:/LOADER_A.IMG", "SD:/LOADER_B.IMG"};
static const char *const LoaderConfigLines[2] = {"kernel=LOADER_A.IMG", "kernel=LOADER_B.IMG"};

inline bool WriteSmallFile (const char *path, const char *text);

inline bool ClearAppBootAttempt (void)
{
	FRESULT result = f_unlink (AppAttemptPath);
	return result == FR_OK || result == FR_NO_FILE;
}

inline uint32_t CRC32Update (uint32_t crc, const uint8_t *data, unsigned length)
{
	for (unsigned i = 0; i < length; ++i)
	{
		crc ^= data[i];
		for (unsigned bit = 0; bit < 8; ++bit)
		{
			crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
		}
	}
	return crc;
}

inline bool ReadStateRecord (unsigned index, AmigaBootState *state)
{
	if (index > 1U || state == 0) return false;
	FIL file;
	if (f_open (&file, StatePaths[index], FA_READ) != FR_OK) return false;
	UINT read = 0;
	FRESULT result = f_read (&file, state, sizeof *state, &read);
	FRESULT closeResult = f_close (&file);
	if (result != FR_OK || closeResult != FR_OK || read != sizeof *state
	    || state->Magic != AmigaSlotStateMagic || state->ConfirmedSlot > 1U
	    || (state->TrialSlot != AmigaNoSlot && state->TrialSlot > 1U)
	    || state->TrialAttempted > 1U)
	{
		return false;
	}
	uint32_t crc = CRC32Update (0xFFFFFFFFU,
		reinterpret_cast<const uint8_t *> (state), sizeof *state - sizeof state->CRC)
		^ 0xFFFFFFFFU;
	return crc == state->CRC;
}

inline bool LoadState (AmigaBootState *state, int *index)
{
	AmigaBootState a, b;
	bool validA = ReadStateRecord (0, &a);
	bool validB = ReadStateRecord (1, &b);
	if (!validA && !validB)
	{
		memset (state, 0, sizeof *state);
		state->Magic = AmigaSlotStateMagic;
		state->ConfirmedSlot = 0;
		state->TrialSlot = AmigaNoSlot;
		*index = -1;
		return false;
	}
	*index = validA && (!validB || static_cast<int32_t> (a.Sequence - b.Sequence) > 0)
		? 0 : 1;
	*state = *index == 0 ? a : b;
	return true;
}

inline bool SaveState (AmigaBootState *state)
{
	AmigaBootState current;
	int currentIndex;
	LoadState (&current, &currentIndex);
	state->Magic = AmigaSlotStateMagic;
	state->Sequence = current.Sequence + 1U;
	state->CRC = CRC32Update (0xFFFFFFFFU,
		reinterpret_cast<const uint8_t *> (state), sizeof *state - sizeof state->CRC)
		^ 0xFFFFFFFFU;
	unsigned target = currentIndex < 0 ? 0U : 1U - static_cast<unsigned> (currentIndex);
	FIL file;
	if (f_open (&file, StatePaths[target], FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
		return false;
	UINT written = 0;
	FRESULT writeResult = f_write (&file, state, sizeof *state, &written);
	FRESULT syncResult = f_sync (&file);
	FRESULT closeResult = f_close (&file);
	if (writeResult != FR_OK || syncResult != FR_OK || closeResult != FR_OK
	    || written != sizeof *state)
		return false;
	AmigaBootState verify;
	return ReadStateRecord (target, &verify)
		&& memcmp (&verify, state, sizeof *state) == 0;
}

inline bool VerifyFile (const char *path, unsigned size, uint32_t expectedCRC)
{
	FIL file;
	if (f_open (&file, path, FA_READ) != FR_OK) return false;
	if (f_size (&file) != size)
	{
		f_close (&file);
		return false;
	}
	uint8_t buffer[ChunkBytes];
	unsigned remaining = size;
	uint32_t crc = 0xFFFFFFFFU;
	bool good = true;
	while (remaining != 0)
	{
		unsigned count = remaining < sizeof buffer ? remaining : sizeof buffer;
		UINT read = 0;
		if (f_read (&file, buffer, count, &read) != FR_OK || read != count)
		{
			good = false;
			break;
		}
		crc = CRC32Update (crc, buffer, read);
		remaining -= read;
	}
	FRESULT closeResult = f_close (&file);
	return good && closeResult == FR_OK && (crc ^ 0xFFFFFFFFU) == expectedCRC;
}

inline int ActiveLoaderSlot (const char *path)
{
	FIL file;
	if (f_open (&file, path, FA_READ) != FR_OK) return -1;
	char text[512];
	UINT read = 0;
	FRESULT result = f_read (&file, text, sizeof text - 1, &read);
	FRESULT closeResult = f_close (&file);
	if (result != FR_OK || closeResult != FR_OK) return -1;
	text[read] = '\0';
	if (strstr (text, LoaderConfigLines[0]) != 0) return 0;
	if (strstr (text, LoaderConfigLines[1]) != 0) return 1;
	return -1;
}

inline bool WriteAppBootConfig (unsigned slot, bool trial)
{
	if (slot > 1U) return false;
	char slotName = slot == 0U ? 'A' : 'B';
	CString slotOptions;
	// Circle's command-line parser does not trim CR/LF from the final token.
	slotOptions.Format ("amiga_app_slot=%c", slotName);
	CString slotOptionsPath;
	slotOptionsPath.Format ("SD:/app-slot-%c.txt", slotName);
	if (!WriteSmallFile ((const char *) slotOptionsPath,
			     (const char *) slotOptions)) return false;
	CString config;
	config.Format ("arm_64bit=0\narm_freq=1000\narm_freq_min=1000\n"
		"kernel=SLOT_%c.IMG\ncmdline=%s\n"
		"enable_uart=1\ndisable_splash=1\n", slotName,
		trial ? "app-trial.txt" : (slot == 0U
			? "app-slot-A.txt" : "app-slot-B.txt"));
	if (!WriteSmallFile ("SD:/CONFIG.NEW", (const char *) config)) return false;
	f_unlink ("SD:/CONFIG.OLD");
	if (f_rename ("SD:/config.txt", "SD:/CONFIG.OLD") != FR_OK) return false;
	if (f_rename ("SD:/CONFIG.NEW", "SD:/config.txt") != FR_OK)
	{
		f_rename ("SD:/CONFIG.OLD", "SD:/config.txt");
		return false;
	}
	return true;
}

// If the confirmed app cannot bring up its network, send the next cold boot
// through the recovery loader. LOADER.ACTIVE is recorded when an app trial is
// promoted, so this does not depend on a fixed loader slot.
inline bool SelectRecoveryLoaderBoot (void)
{
	int slot = ActiveLoaderSlot ("SD:/LOADER.ACTIVE");
	if (slot < 0 || slot > 1) return false;
	CString config;
	config.Format ("arm_64bit=0\nkernel=LOADER_%c.IMG\n"
		"enable_uart=1\ndisable_splash=1\n", slot == 0 ? 'A' : 'B');
	if (!WriteSmallFile ("SD:/CONFIG.NEW", (const char *) config)) return false;
	f_unlink ("SD:/CONFIG.OLD");
	if (f_rename ("SD:/config.txt", "SD:/CONFIG.OLD") != FR_OK) return false;
	if (f_rename ("SD:/CONFIG.NEW", "SD:/config.txt") != FR_OK)
	{
		f_rename ("SD:/CONFIG.OLD", "SD:/config.txt");
		return false;
	}
	return true;
}

inline bool PromoteAppTrial (void)
{
	AmigaBootState state;
	int stateIndex;
	LoadState (&state, &stateIndex);
	unsigned slot = state.TrialSlot != AmigaNoSlot
		? state.TrialSlot : state.ConfirmedSlot;
	if (slot > 1U) return false;
	// Save which recovery loader is installed before config.txt switches from
	// the loader kernel to the confirmed application slot.
	int loaderSlot = ActiveLoaderSlot ("SD:/config.txt");
	if (loaderSlot >= 0 && loaderSlot <= 1
	    && !WriteSmallFile ("SD:/LOADER.ACTIVE", LoaderConfigLines[loaderSlot]))
		return false;
	if (state.TrialSlot != AmigaNoSlot)
	{
		if (state.TrialSlot != slot || !WriteAppBootConfig (slot, true)) return false;
		state.ConfirmedSlot = slot;
		state.TrialSlot = AmigaNoSlot;
		state.TrialAttempted = 0;
		if (!SaveState (&state)) return false;
	}
	if (!WriteAppBootConfig (slot, false)) return false;
	f_unlink ("SD:/APPTRIAL.DAT");
	f_unlink ("SD:/app-trial.txt");
	f_unlink ("SD:/tryboot.txt");
	return true;
}

inline bool WriteSmallFile (const char *path, const char *text)
{
	FIL file;
	if (f_open (&file, path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) return false;
	unsigned length = strlen (text);
	UINT written = 0;
	FRESULT writeResult = f_write (&file, text, length, &written);
	FRESULT syncResult = f_sync (&file);
	FRESULT closeResult = f_close (&file);
	if (writeResult != FR_OK || syncResult != FR_OK || closeResult != FR_OK
	    || written != length) return false;
	FIL verify;
	if (f_open (&verify, path, FA_READ) != FR_OK) return false;
	char buffer[192];
	UINT read = 0;
	FRESULT readResult = f_read (&verify, buffer, sizeof buffer - 1, &read);
	FRESULT verifyClose = f_close (&verify);
	buffer[read < sizeof buffer ? read : sizeof buffer - 1] = '\0';
	return readResult == FR_OK && verifyClose == FR_OK && read == length
		&& memcmp (buffer, text, length) == 0;
}

inline bool InstallLoaderTrial (const uint8_t *data, unsigned size)
{
	if (data == 0 || size == 0 || size > MaxImageBytes) return false;
	int active = ActiveLoaderSlot ("SD:/config.txt");
	if (active < 0 || active > 1)
		active = ActiveLoaderSlot ("SD:/LOADER.ACTIVE");
	if (active < 0 || active > 1) return false;
	unsigned target = 1U - static_cast<unsigned> (active);
	uint32_t crc = CRC32Update (0xFFFFFFFFU, data, size) ^ 0xFFFFFFFFU;
	FIL file;
	if (f_open (&file, LoaderPaths[target], FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
		return false;
	unsigned offset = 0;
	bool good = true;
	while (offset < size)
	{
		unsigned count = size - offset < ChunkBytes ? size - offset : ChunkBytes;
		UINT written = 0;
		if (f_write (&file, data + offset, count, &written) != FR_OK || written != count)
		{
			good = false;
			break;
		}
		offset += count;
	}
	FRESULT syncResult = f_sync (&file);
	FRESULT closeResult = f_close (&file);
	if (!good || syncResult != FR_OK || closeResult != FR_OK
	    || !VerifyFile (LoaderPaths[target], size, crc)) return false;
	CString trialConfig;
	trialConfig.Format ("arm_64bit=0\nkernel=LOADER_%c.IMG\ncmdline=loader-trial.txt\n"
		"enable_uart=1\ndisable_splash=1\n", target == 0 ? 'A' : 'B');
	if (!WriteSmallFile ("SD:/tryboot.txt", trialConfig)) return false;
	return WriteSmallFile ("SD:/loader-trial.txt", "amiga_loader_trial=1\n");
}

// Write a verified trial image while preserving the confirmed slot. If this
// application is itself running as a trial, its image is already in RAM, so
// the same trial slot can safely be replaced with the next candidate.
inline bool InstallTrial (const uint8_t *data, unsigned size,
			  bool runningTrial, bool overclockTrial = false)
{
	if (data == 0 || size == 0 || size > MaxImageBytes) return false;
	uint32_t crc = CRC32Update (0xFFFFFFFFU, data, size) ^ 0xFFFFFFFFU;
	AmigaBootState state;
	int stateIndex;
	LoadState (&state, &stateIndex);
	unsigned target = state.TrialSlot != AmigaNoSlot
		? state.TrialSlot : 1U - state.ConfirmedSlot;
	if (target > 1U || target == state.ConfirmedSlot) return false;

	FIL file;
	if (f_open (&file, SlotPaths[target], FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
		return false;
	unsigned offset = 0;
	bool good = true;
	while (offset < size)
	{
		unsigned count = size - offset < ChunkBytes ? size - offset : ChunkBytes;
		UINT written = 0;
		if (f_write (&file, data + offset, count, &written) != FR_OK || written != count)
		{
			good = false;
			break;
		}
		offset += count;
	}
	FRESULT syncResult = f_sync (&file);
	FRESULT closeResult = f_close (&file);
	if (!good || syncResult != FR_OK || closeResult != FR_OK
	    || !VerifyFile (SlotPaths[target], size, crc))
		return false;

	// A marker from the previous app must never confirm this new candidate.
	f_unlink (ConfirmPath);
	state.TrialSlot = target;
	// The recovery loader sets TrialAttempted immediately before it actually
	// chains into this slot. Marking it here makes an update staged from a
	// running trial look like a failed boot on the next reset, so the loader
	// rolls it back without ever executing the replacement image.
	// A confirmed app selects its trial directly with Pi tryboot, so record
	// that attempt before reboot. An app that is already a trial must return
	// through recovery first; leave this clear so recovery can chain into the
	// replacement candidate instead of treating it as a failed second boot.
	state.TrialAttempted = runningTrial ? 0U : 1U;
	state.SlotCRC[target] = crc;
	CString trialConfig;
	if (overclockTrial)
		trialConfig.Format ("arm_64bit=0\narm_freq=1000\narm_freq_min=1000\n"
			"kernel=SLOT_%c.IMG\ncmdline=app-trial.txt\n"
			"enable_uart=1\ndisable_splash=1\n",
			target == 0U ? 'A' : 'B');
	else
		trialConfig.Format ("arm_64bit=0\nkernel=SLOT_%c.IMG\ncmdline=app-trial.txt\n"
			"enable_uart=1\ndisable_splash=1\n",
			target == 0U ? 'A' : 'B');
	CString trialOptions;
	trialOptions.Format ("amiga_app_trial=1 amiga_app_slot=%c",
		target == 0U ? 'A' : 'B');
	// Slot identity in this boot's command line distinguishes the candidate
	// from the confirmed image after one-shot tryboot fallback.
	f_unlink (AmigaAppTrialPath);
	if (!WriteSmallFile ("SD:/app-trial.txt", (const char *) trialOptions)
	    || !WriteSmallFile ("SD:/tryboot.txt", (const char *) trialConfig))
		return false;
	if (!WriteSmallFile (AmigaAppTrialPath, AmigaAppTrialMarker))
	{
		f_unlink ("SD:/app-trial.txt");
		f_unlink ("SD:/tryboot.txt");
		return false;
	}
	if (!SaveState (&state))
	{
		f_unlink (AmigaAppTrialPath);
		f_unlink ("SD:/app-trial.txt");
		f_unlink ("SD:/tryboot.txt");
		return false;
	}
	return true;
}
}

#endif
