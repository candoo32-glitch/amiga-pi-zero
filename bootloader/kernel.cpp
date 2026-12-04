#include "kernel.h"
#include "amiga_slot_format.h"
#include <circle/usb/usbserial.h>
#include <circle/fs/fsdef.h>
#include <circle/sched/scheduler.h>
#include <circle/sched/mutex.h>
#include <circle/sched/task.h>
#include <circle/net/httpdaemon.h>
#include <circle/net/mdnspublisher.h>
#include <circle/net/mdnsdaemon.h>
#include <circle/chainboot.h>
#include <circle/bcmwatchdog.h>
#include <circle/bcmpropertytags.h>
#include <circle/string.h>
#include <circle/util.h>

namespace
{
static const char From[] = "usb-update";
static const char NetFrom[] = "wifi-update";
static const char UpdateTemp[] = "SD:/UPDATE.TMP";
static const char *const SlotPath[2] = {"SD:/SLOT_A.IMG", "SD:/SLOT_B.IMG"};
static const char *const StatePath[2] = {"SD:/BOOT0.DAT", "SD:/BOOT1.DAT"};
static const char *const LoaderPath[2] = {"SD:/LOADER_A.IMG", "SD:/LOADER_B.IMG"};
static const char *const LoaderConfigPath[] = {"kernel=LOADER_A.IMG", "kernel=LOADER_B.IMG"};
static const char LoaderTrybootConfig[] = "SD:/tryboot.txt";
static const char AppTrialCommandLine[] = "SD:/app-trial.txt";
static const char LoaderTrialMarkerPath[] = "SD:/LOADER.TRIAL";
static const char LoaderTrialMarkerText[] = "AMIGALTR1\n";
static const char LoaderTrialCommandLine[] = "SD:/loader-trial.txt";
static const char LoaderTrialCommandLineText[] = "amiga_loader_trial=1";
static const char LoaderTrialOption[] = "amiga_loader_trial";
static const char LoaderConfigTemp[] = "SD:/CONFIG.NEW";
static const char LoaderConfigBackup[] = "SD:/CONFIG.OLD";
static const char LoaderActivePath[] = "SD:/LOADER.ACTIVE";
static const char ConfirmPath[] = "SD:/BOOT.OK";
static const char AppCrashPath[] = "SD:/CRASH.TXT";
static const char RecoveryStatusPath[] = "SD:/RECOVERY.TXT";
// Keep the last failure independent from RECOVERY.TXT, which is overwritten
// by live WLAN/DHCP status while recovery is running.
static const char BootFailurePath[] = "SD:/BOOT-FAIL.TXT";
static const unsigned MaxImageSize = 16 * 1024 * 1024;
static const unsigned MaxMultipartSize = MaxImageSize + 4096;
static const unsigned HeaderSize = 16;
static const unsigned ChunkSize = 1024;
// Framed USB updates stop for an ACK after each block, so a larger block
// improves throughput without allowing the host to overrun the CDC receive
// ring. Legacy protocol keeps its original 1 KiB pacing.
static const unsigned USBFrameChunkSize = 4096;
static const u64 ReadTimeoutUS = 30000000;
static const unsigned char AppMagicV1[8] = {'A','M','I','G','A','U','P','1'};
static const unsigned char LoaderMagicV1[8] = {'A','M','I','G','A','L','D','1'};
static const unsigned char AppMagicV2[8] = {'A','M','I','G','A','U','P','2'};
static const unsigned char LoaderMagicV2[8] = {'A','M','I','G','A','L','D','2'};
static const unsigned char StatusMagicV1[8] = {'A','M','I','G','A','S','T','1'};
static volatile boolean RebootForTrial = FALSE;
static volatile boolean RebootWithTryboot = FALSE;
static volatile boolean BootConfirmedRequested = FALSE;
static u64 RebootRequestedAt = 0;
static u8 *PendingImage = 0;
static CmDNSPublisher *MDNSPublisher = 0;
class COTAWebServer;
static COTAWebServer *HTTPServer = 0;
static CMutex UpdateMutex;

typedef AmigaBootState BootState;
static const u32 StateMagic = AmigaSlotStateMagic;
static const u32 NoSlot = AmigaNoSlot;

static const unsigned char ConfirmMagic[8] = {'A','M','I','G','A','B','T','1'};

class CLoaderTrialWatchdogTask : public CTask
{
public:
	CLoaderTrialWatchdogTask (CBcmWatchdog *Watchdog,
				  const volatile boolean *TrialActive)
	: CTask (TASK_STACK_SIZE), m_Watchdog (Watchdog),
	  m_TrialActive (TrialActive)
	{
		SetName ("loader-trial-guard");
	}

	void Run (void) override
	{
		u64 StartedAt = CTimer::GetClockTicks64 ();
		while (*m_TrialActive)
		{
			u64 Now = CTimer::GetClockTicks64 ();
			if (Now - StartedAt >= 60000000U)
			{
				// Normal config still selects the previous loader. Let the hardware
				// reset consume the trial and boot that known-good config.
				m_Watchdog->Restart ();
			}
			m_Watchdog->Start (CBcmWatchdog::MaxTimeoutSeconds);
			CScheduler::Get ()->MsSleep (1000U);
		}
		Terminate ();
	}

private:
	CBcmWatchdog *m_Watchdog;
	const volatile boolean *m_TrialActive;
};

static void WriteRecoveryStatus (const char *Status);

static unsigned ReadLE32 (const unsigned char *p)
{
	return (unsigned) p[0] | ((unsigned) p[1] << 8)
		| ((unsigned) p[2] << 16) | ((unsigned) p[3] << 24);
}

static unsigned CRC32Update (unsigned CRC, const unsigned char *Data, unsigned Length)
{
	for (unsigned i = 0; i < Length; ++i)
	{
		CRC ^= Data[i];
		for (unsigned bit = 0; bit < 8; ++bit)
		{
			CRC = (CRC >> 1) ^ (0xEDB88320U & (0U - (CRC & 1U)));
		}
	}
	return CRC;
}

class CUpdateGuard
{
public:
	CUpdateGuard () : m_Locked (UpdateMutex.TryAcquire ()) {}
	~CUpdateGuard () { if (m_Locked) UpdateMutex.Release (); }
	boolean IsLocked () const { return m_Locked; }

private:
	boolean m_Locked;
};

static boolean VerifyStagedFile (unsigned Size, unsigned ExpectedCRC);

static int ReadLoaderSlot (const char *Path)
{
	FIL File;
	if (f_open (&File, Path, FA_READ) != FR_OK) return -1;
	char Text[512];
	UINT Read = 0;
	FRESULT Result = f_read (&File, Text, sizeof Text - 1, &Read);
	f_close (&File);
	if (Result != FR_OK) return -1;
	Text[Read] = '\0';
	if (strstr (Text, LoaderConfigPath[0]) != 0) return 0;
	if (strstr (Text, LoaderConfigPath[1]) != 0) return 1;
	return -1;
}

static boolean WriteTextFile (const char *Path, const char *Text)
{
	if (Path == 0 || Text == 0) return FALSE;
	FIL File;
	if (f_open (&File, Path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK) return FALSE;
	UINT Written = 0;
	unsigned Length = strlen (Text);
	FRESULT WriteResult = f_write (&File, Text, Length, &Written);
	FRESULT SyncResult = f_sync (&File);
	FRESULT CloseResult = f_close (&File);
	if (WriteResult != FR_OK || SyncResult != FR_OK || CloseResult != FR_OK
	    || Written != Length) return FALSE;
	FIL Verify;
	if (f_open (&Verify, Path, FA_READ) != FR_OK) return FALSE;
	char Buffer[256];
	UINT Read = 0;
	FRESULT ReadResult = f_read (&Verify, Buffer, sizeof Buffer - 1, &Read);
	FRESULT VerifyClose = f_close (&Verify);
	Buffer[Read < sizeof Buffer ? Read : sizeof Buffer - 1] = '\0';
	return ReadResult == FR_OK && VerifyClose == FR_OK && Read == Length
		&& memcmp (Buffer, Text, Length) == 0;
}

static boolean WriteLoaderConfig (unsigned Slot)
{
	if (Slot > 1) return FALSE;
	CString Config;
	Config.Format ("arm_64bit=0\nkernel=LOADER_%c.IMG\nenable_uart=1\ndisable_splash=1\n",
		Slot == 0 ? 'A' : 'B');
	if (!WriteTextFile (LoaderConfigTemp, Config)) return FALSE;
	f_unlink (LoaderConfigBackup);
	if (f_rename ("SD:/config.txt", LoaderConfigBackup) != FR_OK) return FALSE;
	if (f_rename (LoaderConfigTemp, "SD:/config.txt") != FR_OK)
	{
		f_rename (LoaderConfigBackup, "SD:/config.txt");
		return FALSE;
	}
	return TRUE;
}

static boolean WriteTrybootConfig (unsigned Slot)
{
	if (Slot > 1) return FALSE;
	// The marker is the authoritative trial signal after FAT is mounted. It
	// remains available even if firmware does not pass the custom cmdline.
	if (!WriteTextFile (LoaderTrialMarkerPath, LoaderTrialMarkerText)) return FALSE;
	// cmdline names a separate FAT file. Keep this marker present before
	// publishing tryboot.txt, otherwise the firmware may reject the trial
	// configuration before Circle can identify and promote the candidate.
	if (!WriteTextFile (LoaderTrialCommandLine,
			    LoaderTrialCommandLineText)) return FALSE;
	CString Config;
	Config.Format ("arm_64bit=0\nkernel=LOADER_%c.IMG\ncmdline=loader-trial.txt\n"
		"enable_uart=1\ndisable_splash=1\n", Slot == 0 ? 'A' : 'B');
	return WriteTextFile (LoaderTrybootConfig, Config);
}

static boolean WriteAppTrybootConfig (unsigned Slot)
{
	if (Slot > 1) return FALSE;
	CString Options;
	Options.Format ("amiga_app_trial=1 amiga_app_slot=%c",
		Slot == 0 ? 'A' : 'B');
	if (!WriteTextFile (AppTrialCommandLine, Options)) return FALSE;
	CString Config;
	Config.Format ("arm_64bit=0\nkernel=SLOT_%c.IMG\ncmdline=app-trial.txt\n"
		"enable_uart=1\ndisable_splash=1\n", Slot == 0 ? 'A' : 'B');
	return WriteTextFile (LoaderTrybootConfig, Config);
}

// Start a confirmed application through the Pi firmware's one-shot tryboot.
// Keep config.txt pointing at the confirmed recovery loader so a failed app
// reset returns to recovery instead of repeating the application boot.
static boolean WriteConfirmedAppTrybootConfig (unsigned Slot)
{
	if (Slot > 1) return FALSE;
	CString Options;
	Options.Format ("amiga_app_slot=%c", Slot == 0 ? 'A' : 'B');
	CString OptionsPath;
	OptionsPath.Format ("SD:/app-slot-%c.txt", Slot == 0 ? 'A' : 'B');
	if (!WriteTextFile ((const char *) OptionsPath, (const char *) Options))
		return FALSE;
	CString Config;
	Config.Format ("arm_64bit=0\nkernel=SLOT_%c.IMG\ncmdline=app-slot-%c.txt\n"
		"enable_uart=1\ndisable_splash=1\n",
		Slot == 0 ? 'A' : 'B', Slot == 0 ? 'A' : 'B');
	return WriteTextFile (LoaderTrybootConfig, Config);
}

static boolean RequestTrybootReboot (void)
{
	CBcmPropertyTags Tags;
	TPropertyTagSimple SetFlags;
	memset (&SetFlags, 0, sizeof SetFlags);
	SetFlags.nValue = 1;       // one-shot tryboot request
	if (!Tags.GetTag (0x00038064, &SetFlags, sizeof SetFlags,
			  sizeof SetFlags.nValue))
	{
		return FALSE;
	}

	// A successful SET transaction only confirms the mailbox exchange. Query
	// the firmware's current reboot flags as a separate transaction so we do
	// not reset into the normal slot when the one-shot bit was not retained.
	TPropertyTagSimple ReadFlags;
	memset (&ReadFlags, 0, sizeof ReadFlags);
	// Circle's GetTag treats the request length as the size of the value
	// buffer firmware should fill. A zero request length is rejected by
	// GetTag even when the property response itself is valid, which made every
	// tryboot request fail before reset. Request the 32-bit reboot-flags value.
	if (!Tags.GetTag (0x00030064, &ReadFlags, sizeof ReadFlags,
			  sizeof ReadFlags.nValue))
	{
		return FALSE;
	}
	if ((ReadFlags.nValue & 1U) == 0)
	{
		return FALSE;
	}

	// Mirror the OS reboot sequence: notify VideoCore after arming tryboot so
	// firmware can prepare reboot state before the BCM watchdog reset.
	struct TNotifyRebootTag
	{
		TPropertyTag Tag;
		u32 EndTag;
	} PACKED;
	TNotifyRebootTag Notify;
	memset (&Notify, 0, sizeof Notify);
	Notify.Tag.nTagId = 0x00030048;
	if (!Tags.GetTags (&Notify, sizeof Notify))
	{
		return FALSE;
	}

	WriteRecoveryStatus ("Tryboot flag verified; firmware notified; resetting for one-shot boot\r\n");
	return TRUE;
}

static boolean PromoteLoaderTrial (void)
{
	int Slot = ReadLoaderSlot (LoaderTrybootConfig);
	if (Slot < 0 || Slot > 1) return FALSE;
	if (!WriteLoaderConfig ((unsigned) Slot)) return FALSE;
	if (!WriteTextFile (LoaderActivePath, LoaderConfigPath[Slot])) return FALSE;
	// Config promotion is durable before the marker is removed. If cleanup
	// fails, repeating promotion on the next boot is harmless and recoverable.
	f_unlink (LoaderTrialMarkerPath);
	WriteRecoveryStatus (Slot == 0
		? "Loader trial A confirmed; normal boot now uses LOADER_A.IMG\r\n"
		: "Loader trial B confirmed; normal boot now uses LOADER_B.IMG\r\n");
	return TRUE;
}

static boolean HasLoaderTrialMarker (void)
{
	FIL File;
	if (f_open (&File, LoaderTrialMarkerPath, FA_READ) != FR_OK) return FALSE;
	char Text[sizeof LoaderTrialMarkerText];
	UINT Read = 0;
	FRESULT Result = f_read (&File, Text, sizeof Text - 1, &Read);
	FRESULT CloseResult = f_close (&File);
	Text[Read < sizeof Text ? Read : sizeof Text - 1] = '\0';
	return Result == FR_OK && CloseResult == FR_OK
		&& Read == sizeof LoaderTrialMarkerText - 1
		&& memcmp (Text, LoaderTrialMarkerText, Read) == 0;
}

static boolean HasAppAttemptMarker (void)
{
	FIL File;
	if (f_open (&File, AmigaAppAttemptPath, FA_READ) != FR_OK) return FALSE;
	// Presence is enough: a reset during marker creation can leave a partial
	// file, and that must fail closed into recovery instead of relaunching a loop.
	f_close (&File);
	return TRUE;
}

static void WriteRecoveryStatus (const char *Status)
{
	if (Status == 0)
	{
		return;
	}
	FIL File;
	if (f_open (&File, RecoveryStatusPath, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
	{
		return;
	}
	UINT Written = 0;
	if (f_write (&File, Status, strlen (Status), &Written) == FR_OK)
	{
		f_sync (&File);
	}
	f_close (&File);
}

static void WriteBootFailure (const char *Status)
{
	if (Status == 0) return;
	FIL File;
	if (f_open (&File, BootFailurePath, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
		return;
	UINT Written = 0;
	unsigned Length = strlen (Status);
	if (f_write (&File, Status, Length, &Written) == FR_OK
	    && Written == Length)
		f_sync (&File);
	f_close (&File);
}

static boolean ReadStateRecord (unsigned Index, BootState *State)
{
	FIL File;
	if (f_open (&File, StatePath[Index], FA_READ) != FR_OK)
	{
		return FALSE;
	}
	UINT Read = 0;
	FRESULT Result = f_read (&File, State, sizeof *State, &Read);
	FRESULT CloseResult = f_close (&File);
	if (Result != FR_OK || CloseResult != FR_OK || Read != sizeof *State
	    || State->Magic != StateMagic || State->ConfirmedSlot > 1
	    || (State->TrialSlot != NoSlot && State->TrialSlot > 1)
	    || State->TrialAttempted > 1)
	{
		return FALSE;
	}
	unsigned CRC = CRC32Update (0xFFFFFFFFU,
		(const unsigned char *) State, sizeof *State - sizeof State->CRC) ^ 0xFFFFFFFFU;
	return CRC == State->CRC;
}

static boolean LoadBootState (BootState *State, int *RecordIndex)
{
	BootState A, B;
	boolean ValidA = ReadStateRecord (0, &A);
	boolean ValidB = ReadStateRecord (1, &B);
	if (!ValidA && !ValidB)
	{
		State->Magic = StateMagic;
		State->Sequence = 0;
		State->ConfirmedSlot = 0;
		State->TrialSlot = NoSlot;
		State->TrialAttempted = 0;
		State->SlotCRC[0] = State->SlotCRC[1] = 0;
		State->CRC = 0;
		*RecordIndex = -1;
		return FALSE;
	}
	*RecordIndex = ValidA && (!ValidB || (s32) (A.Sequence - B.Sequence) > 0) ? 0 : 1;
	*State = *RecordIndex == 0 ? A : B;
	return TRUE;
}

static boolean SaveBootState (BootState *State)
{
	BootState Current;
	int CurrentIndex;
	LoadBootState (&Current, &CurrentIndex);
	State->Magic = StateMagic;
	State->Sequence = Current.Sequence + 1;
	State->CRC = CRC32Update (0xFFFFFFFFU,
		(const unsigned char *) State, sizeof *State - sizeof State->CRC) ^ 0xFFFFFFFFU;
	unsigned TargetIndex = CurrentIndex < 0 ? 0 : 1U - (unsigned) CurrentIndex;
	FIL File;
	if (f_open (&File, StatePath[TargetIndex], FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
	{
		return FALSE;
	}
	UINT Written = 0;
    FRESULT WriteResult = f_write (&File, State, sizeof *State, &Written);
	FRESULT SyncResult = f_sync (&File);
	FRESULT CloseResult = f_close (&File);
	if (WriteResult != FR_OK || SyncResult != FR_OK || CloseResult != FR_OK
	    || Written != sizeof *State)
	{
		return FALSE;
	}
	BootState Verify;
	return ReadStateRecord (TargetIndex, &Verify)
		&& memcmp (&Verify, State, sizeof *State) == 0;
}

static boolean VerifyFile (const char *Path, unsigned Size, unsigned ExpectedCRC)
{
	FIL File;
	if (f_open (&File, Path, FA_READ) != FR_OK || f_size (&File) != Size)
	{
		return FALSE;
	}
	unsigned char Buffer[ChunkSize];
	unsigned Remaining = Size;
	unsigned CRC = 0xFFFFFFFFU;
	boolean Good = TRUE;
	while (Remaining != 0)
	{
		unsigned ThisChunk = Remaining < sizeof Buffer ? Remaining : sizeof Buffer;
		UINT Read = 0;
		if (f_read (&File, Buffer, ThisChunk, &Read) != FR_OK || Read != ThisChunk)
		{
			Good = FALSE;
			break;
		}
		CRC = CRC32Update (CRC, Buffer, Read);
		Remaining -= Read;
	}
	FRESULT CloseResult = f_close (&File);
	return Good && CloseResult == FR_OK && (CRC ^ 0xFFFFFFFFU) == ExpectedCRC;
}

static u8 *LoadSlotImage (unsigned Slot, unsigned ExpectedCRC, unsigned *Size)
{
	FIL File;
	if (Slot > 1 || f_open (&File, SlotPath[Slot], FA_READ) != FR_OK)
	{
		return 0;
	}
	FSIZE_t FileSize = f_size (&File);
	if (FileSize == 0 || FileSize > MaxImageSize)
	{
		f_close (&File);
		return 0;
	}
	u8 *Image = new u8[(unsigned) FileSize];
	if (Image == 0)
	{
		f_close (&File);
		return 0;
	}
	UINT Read = 0;
	FRESULT Result = f_read (&File, Image, (UINT) FileSize, &Read);
	FRESULT CloseResult = f_close (&File);
	unsigned CRC = Result == FR_OK && Read == FileSize
		? CRC32Update (0xFFFFFFFFU, Image, (unsigned) FileSize) ^ 0xFFFFFFFFU : 0;
	if (Result != FR_OK || CloseResult != FR_OK || Read != FileSize || CRC != ExpectedCRC)
	{
		delete [] Image;
		return 0;
	}
	*Size = (unsigned) FileSize;
	return Image;
}

static boolean WriteSlotFromUpdate (unsigned Slot, unsigned Size, unsigned CRC)
{
	if (Slot > 1 || !VerifyStagedFile (Size, CRC))
	{
		return FALSE;
	}
	FIL Source, Dest;
	if (f_open (&Source, UpdateTemp, FA_READ) != FR_OK)
	{
		return FALSE;
	}
	if (f_open (&Dest, SlotPath[Slot], FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
	{
		f_close (&Source);
		return FALSE;
	}
	unsigned char Buffer[ChunkSize];
	unsigned Remaining = Size;
	boolean Good = TRUE;
	while (Remaining != 0)
	{
		unsigned ThisChunk = Remaining < sizeof Buffer ? Remaining : sizeof Buffer;
		UINT Read = 0, Written = 0;
		if (f_read (&Source, Buffer, ThisChunk, &Read) != FR_OK || Read != ThisChunk
		    || f_write (&Dest, Buffer, ThisChunk, &Written) != FR_OK || Written != ThisChunk)
		{
			Good = FALSE;
			break;
		}
		Remaining -= ThisChunk;
	}
	FRESULT SourceClose = f_close (&Source);
	FRESULT SyncResult = f_sync (&Dest);
	FRESULT DestClose = f_close (&Dest);
	return Good && SourceClose == FR_OK && SyncResult == FR_OK && DestClose == FR_OK
		&& VerifyFile (SlotPath[Slot], Size, CRC);
}

static boolean WriteLoaderFromUpdate (unsigned Slot, unsigned Size, unsigned CRC)
{
	if (Slot > 1 || !VerifyStagedFile (Size, CRC)) return FALSE;
	FIL Source, Dest;
	if (f_open (&Source, UpdateTemp, FA_READ) != FR_OK) return FALSE;
	if (f_open (&Dest, LoaderPath[Slot], FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
	{
		f_close (&Source);
		return FALSE;
	}
	unsigned char Buffer[ChunkSize];
	unsigned Remaining = Size;
	boolean Good = TRUE;
	while (Remaining != 0)
	{
		unsigned ThisChunk = Remaining < sizeof Buffer ? Remaining : sizeof Buffer;
		UINT Read = 0, Written = 0;
		if (f_read (&Source, Buffer, ThisChunk, &Read) != FR_OK || Read != ThisChunk
		    || f_write (&Dest, Buffer, ThisChunk, &Written) != FR_OK || Written != ThisChunk)
		{
			Good = FALSE;
			break;
		}
		Remaining -= ThisChunk;
	}
	FRESULT SourceClose = f_close (&Source);
	FRESULT SyncResult = f_sync (&Dest);
	FRESULT DestClose = f_close (&Dest);
	return Good && SourceClose == FR_OK && SyncResult == FR_OK
		&& DestClose == FR_OK && VerifyFile (LoaderPath[Slot], Size, CRC);
}

static boolean PrepareTrialBoot (unsigned Size, unsigned CRC)
{
	// The caller holds UpdateMutex from the beginning of staging through the
	// final state-record commit, preventing concurrent USB and HTTP updates from
	// interleaving writes to UPDATE.TMP or the inactive slot.
	f_unlink (ConfirmPath);
	f_unlink (AppCrashPath);
	BootState State;
	int RecordIndex;
	LoadBootState (&State, &RecordIndex);
	unsigned TrialSlot = 1U - State.ConfirmedSlot;
	if (!WriteSlotFromUpdate (TrialSlot, Size, CRC))
	{
		return FALSE;
	}
	State.TrialSlot = TrialSlot;
	// The application candidate is selected directly by the Pi firmware on the
	// one-shot tryboot. Mark it attempted before reset so a failed app returns to
	// this recovery loader, which can clear the trial without chainbooting it.
	State.TrialAttempted = 1;
	State.SlotCRC[TrialSlot] = CRC;
	f_unlink (AmigaAppTrialPath);
	if (!WriteAppTrybootConfig (TrialSlot) || !SaveBootState (&State))
	{
		return FALSE;
	}
	if (!WriteTextFile (AmigaAppTrialPath, AmigaAppTrialMarker))
	{
		WriteRecoveryStatus ("Cannot persist app trial identity; staying in recovery\r\n");
		return FALSE;
	}
	unsigned LoadedSize = 0;
	u8 *VerifiedImage = LoadSlotImage (TrialSlot, CRC, &LoadedSize);
	if (VerifiedImage == 0)
	{
		return FALSE;
	}
	delete [] VerifiedImage;
	// Boot the candidate after a full Pi firmware reset. This avoids carrying
	// initialized USB, WLAN, display, and interrupt devices across a chainboot.
	RebootRequestedAt = CTimer::GetClockTicks64 ();
	RebootForTrial = TRUE;
	RebootWithTryboot = TRUE;
	return TRUE;
}

static boolean PrepareLoaderTrial (unsigned Size, unsigned CRC)
{
	// config.txt names the confirmed loader. Only its opposite slot is replaced.
	int ActiveSlot = ReadLoaderSlot ("SD:/config.txt");
	if (ActiveSlot < 0 || ActiveSlot > 1) return FALSE;
	unsigned TrialSlot = 1U - (unsigned) ActiveSlot;
	if (!WriteLoaderFromUpdate (TrialSlot, Size, CRC)
	    || !WriteTrybootConfig (TrialSlot))
	{
		return FALSE;
	}
	// The Pi firmware consumes this one-shot flag on the next reset. If the new
	// loader fails before promoting itself, normal config.txt still boots the
	// previous confirmed loader.
	RebootWithTryboot = TRUE;
	RebootRequestedAt = CTimer::GetClockTicks64 ();
	RebootForTrial = TRUE;
	return TRUE;
}

static boolean HasConfirmationMarker (void)
{
	FIL File;
	if (f_open (&File, ConfirmPath, FA_READ) != FR_OK)
	{
		return FALSE;
	}
	unsigned char Marker[sizeof ConfirmMagic];
	UINT Read = 0;
	FRESULT Result = f_read (&File, Marker, sizeof Marker, &Read);
	FRESULT CloseResult = f_close (&File);
	return Result == FR_OK && CloseResult == FR_OK && Read == sizeof Marker
		&& memcmp (Marker, ConfirmMagic, sizeof Marker) == 0;
}

static boolean HasAppCrashReport (void)
{
	FIL File;
	if (f_open (&File, AppCrashPath, FA_READ) != FR_OK) return FALSE;
	return f_close (&File) == FR_OK;
}

static boolean SelectBootImage (void)
{
	BootState State;
	int RecordIndex;
	LoadBootState (&State, &RecordIndex);
	if (State.TrialSlot != NoSlot && State.TrialAttempted && HasConfirmationMarker ())
	{
		State.ConfirmedSlot = State.TrialSlot;
		State.TrialSlot = NoSlot;
		State.TrialAttempted = 0;
		if (!SaveBootState (&State))
		{
			return FALSE;
		}
		f_unlink (ConfirmPath);
		f_unlink (AmigaAppTrialPath);
		f_unlink (AmigaAppAttemptPath);
	}
	else
	{
		f_unlink (ConfirmPath);
	}
	if (State.TrialSlot != NoSlot)
	{
		if (State.TrialAttempted)
		{
			State.TrialSlot = NoSlot;
			State.TrialAttempted = 0;
			f_unlink (AmigaAppTrialPath);
			f_unlink (AmigaAppAttemptPath);
			if (!SaveBootState (&State))
			{
				return FALSE;
			}
			if (HasAppCrashReport ())
			{
				WriteBootFailure ("Trial app failed; see /crash.txt for its recorded error.\r\n");
				WriteRecoveryStatus ("Trial app crashed; rolled back and stayed in recovery\r\n");
			}
			else
			{
				WriteBootFailure ("Trial app reset before confirmation; rolled back to recovery.\r\n");
				WriteRecoveryStatus ("Trial app failed health/startup; rolled back and stayed in recovery\r\n");
			}
			// A trial that resets without a confirmation marker is a failed
			// startup even if it died before it could persist CRASH.TXT. Never
			// immediately relaunch the confirmed image here: that image can be
			// the same crashing build and would create an endless Pi boot loop.
			return FALSE;
		}
		else
		{
			State.TrialAttempted = 1;
			if (!SaveBootState (&State))
			{
				return FALSE;
			}
			unsigned Size = 0;
			PendingImage = LoadSlotImage (State.TrialSlot,
				State.SlotCRC[State.TrialSlot], &Size);
			if (PendingImage != 0)
			{
				if (!WriteTextFile (AmigaAppTrialPath,
						    AmigaAppTrialMarker))
				{
					WriteRecoveryStatus ("Cannot persist app trial identity; staying in recovery\r\n");
					return FALSE;
				}
				if (!WriteTextFile (AmigaAppAttemptPath,
						    AmigaAppAttemptMarker))
				{
					WriteRecoveryStatus ("Cannot persist app boot guard; staying in recovery\r\n");
					return FALSE;
				}
				// If a trial image hangs before confirming, reset into the recovery
				// path. The application renews this short watchdog while it runs.
				CBcmWatchdog Watchdog;
				Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
				EnableChainBoot (PendingImage, Size);
				return TRUE;
			}
			State.TrialSlot = NoSlot;
			State.TrialAttempted = 0;
			f_unlink (AmigaAppTrialPath);
			if (!SaveBootState (&State))
			{
				return FALSE;
			}
		}
	}
	if (State.TrialSlot == NoSlot)
	{
		f_unlink (AmigaAppTrialPath);
	}
	if (HasAppAttemptMarker ())
	{
		f_unlink (AmigaAppAttemptPath);
		WriteBootFailure ("Confirmed app reset before its startup health check completed.\r\n");
		WriteRecoveryStatus ("Previous app reset before video health confirmation; staying in recovery\r\n");
		return FALSE;
	}
	unsigned Size = 0;
	PendingImage = LoadSlotImage (State.ConfirmedSlot,
		State.SlotCRC[State.ConfirmedSlot], &Size);
	if (PendingImage == 0)
	{
		return FALSE;
	}
	if (!WriteTextFile (AmigaAppAttemptPath, AmigaAppAttemptMarker))
	{
		WriteRecoveryStatus ("Cannot persist app boot guard; staying in recovery\r\n");
		return FALSE;
	}
	EnableChainBoot (PendingImage, Size);
	return TRUE;
}

// Explicit recovery action: retry only the recorded confirmed application.
// The existing app-attempt marker still sends a failed retry back to recovery
// on the next reset, so this cannot create an unattended boot loop.
static boolean BootConfirmedImage (void)
{
	BootState State;
	int RecordIndex;
	if (!LoadBootState (&State, &RecordIndex)
	    || State.TrialSlot != NoSlot || State.ConfirmedSlot > 1U)
	{
		return FALSE;
	}
	unsigned Size = 0;
	PendingImage = LoadSlotImage (State.ConfirmedSlot,
		State.SlotCRC[State.ConfirmedSlot], &Size);
	if (PendingImage == 0) return FALSE;
	f_unlink (AmigaAppTrialPath);
	f_unlink (AmigaAppAttemptPath);
	if (!WriteTextFile (AmigaAppAttemptPath, AmigaAppAttemptMarker))
	{
		delete [] PendingImage;
		PendingImage = 0;
		return FALSE;
	}
	// Loading the image above verifies its length and CRC before we schedule
	// it. The actual handoff must be a firmware reset: chainbooting retains the
	// loader's USB/Wi-Fi initialization and cannot provide a reliable fallback.
	delete [] PendingImage;
	PendingImage = 0;
	return WriteConfirmedAppTrybootConfig (State.ConfirmedSlot);
}

static CUSBSerialDevice *GetUSBSerial (CUSBCDCGadget *USB)
{
	USB->UpdatePlugAndPlay ();
	return static_cast<CUSBSerialDevice *> (
		CDeviceNameService::Get ()->GetDevice ("utty", 1, FALSE));
}

static boolean ReadExact (CUSBCDCGadget *USB, void *Buffer, unsigned Length)
{
	unsigned char *Out = static_cast<unsigned char *> (Buffer);
	unsigned Have = 0;
	u64 LastProgress = CTimer::GetClockTicks64 ();
	while (Have < Length)
	{
		CUSBSerialDevice *Serial = GetUSBSerial (USB);
		if (Serial == 0)
		{
			return FALSE;
		}
		int Result = Serial->Read (Out + Have, Length - Have);
		if (Result < 0)
		{
			return FALSE;
		}
		if (Result == 0)
		{
			if (CTimer::GetClockTicks64 () - LastProgress > ReadTimeoutUS)
			{
				return FALSE;
			}
			CScheduler::Get ()->Yield ();
			continue;
		}
		Have += (unsigned) Result;
		LastProgress = CTimer::GetClockTicks64 ();
	}
	return TRUE;
}

static void Reply (CUSBSerialDevice *Serial, const char *Text)
{
	Serial->Write (Text, strlen (Text));
}

static boolean VerifyStagedFile (unsigned Size, unsigned ExpectedCRC)
{
	FIL File;
	if (f_open (&File, UpdateTemp, FA_READ) != FR_OK)
	{
		return FALSE;
	}

	if (f_size (&File) != Size)
	{
		f_close (&File);
		return FALSE;
	}

	unsigned char Buffer[ChunkSize];
	unsigned Remaining = Size;
	unsigned CRC = 0xFFFFFFFFU;
	boolean Good = TRUE;
	while (Remaining != 0)
	{
		unsigned ThisChunk = Remaining < sizeof Buffer ? Remaining : sizeof Buffer;
		UINT Read = 0;
		if (f_read (&File, Buffer, ThisChunk, &Read) != FR_OK || Read != ThisChunk)
		{
			Good = FALSE;
			break;
		}
		CRC = CRC32Update (CRC, Buffer, Read);
		Remaining -= Read;
	}

	FRESULT CloseResult = f_close (&File);
	return Good && CloseResult == FR_OK && (CRC ^ 0xFFFFFFFFU) == ExpectedCRC;
}

static boolean StageBuffer (const u8 *Data, unsigned Size)
{
	if (Data == 0 || Size == 0 || Size > MaxImageSize)
	{
		return FALSE;
	}

	FIL File;
	if (f_open (&File, UpdateTemp, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
	{
		return FALSE;
	}

	unsigned Remaining = Size;
	unsigned Offset = 0;
	unsigned CRC = 0xFFFFFFFFU;
	boolean Good = TRUE;
	while (Remaining != 0)
	{
		unsigned ThisChunk = Remaining < ChunkSize ? Remaining : ChunkSize;
		UINT Written = 0;
		if (f_write (&File, Data + Offset, ThisChunk, &Written) != FR_OK
		    || Written != ThisChunk)
		{
			Good = FALSE;
			break;
		}
		CRC = CRC32Update (CRC, Data + Offset, ThisChunk);
		Offset += ThisChunk;
		Remaining -= ThisChunk;
	}

	FRESULT SyncResult = f_sync (&File);
	FRESULT CloseResult = f_close (&File);
	CRC ^= 0xFFFFFFFFU;
	Good = Good && SyncResult == FR_OK && CloseResult == FR_OK
		&& VerifyStagedFile (Size, CRC);
	if (!Good)
	{
		f_unlink (UpdateTemp);
	}
	return Good;
}

class COTAWebServer : public CHTTPDaemon
{
public:
	COTAWebServer (CNetSubSystem *Net, volatile boolean *BootConfirmed,
		       CSocket *Socket = 0)
	: CHTTPDaemon (Net, Socket, 2048, 8080, MaxMultipartSize, 30),
	  m_Net (Net), m_BootConfirmed (BootConfirmed)
	{
	}

	CHTTPDaemon *CreateWorker (CNetSubSystem *Net, CSocket *Socket) override
	{
		return new COTAWebServer (Net, m_BootConfirmed, Socket);
	}

	THTTPStatus GetContent (const char *Path, const char *, const char *,
				u8 *Buffer, unsigned *Length,
				const char **ContentType) override
	{
		static const char Page[] =
			"<!doctype html><meta name=viewport content='width=device-width'>"
			"<title>Amiga 500 Firmware</title><h1>Amiga 500</h1>"
			"<p>Upload a Circle kernel image to the inactive slot.</p>"
			"<form action='/update' method='post' enctype='multipart/form-data'>"
			"<input type='file' name='firmware' accept='.img' required>"
			"<button>Install trial update</button></form>"
			"<p>Read-back verified; one trial boot is allowed before rollback. "
			"The trial application must write BOOT.OK after it is healthy.</p>"
			"<form action='/boot-confirmed' method='post'>"
			"<button>Retry confirmed emulator slot</button></form>"
			"<p>This launches only the confirmed slot; a failed retry returns here.</p>"
			"<h2>Recovery bootloader update</h2><p>The Pi tryboot flag selects the candidate once; "
			"normal config remains on the current loader until the candidate starts.</p>"
			"<form action='/loader-update' method='post' enctype='multipart/form-data'>"
			"<input type='file' name='firmware' accept='.img' required>"
			"<button>Install recovery loader trial</button></form>"
			"<p><a href='/startup.txt'>Recovery startup report</a> · "
			"<a href='/app-startup.txt'>Last app startup report</a> · "
			"<a href='/crash.txt'>Last app crash report</a> · "
			"<a href='/boot-failure.txt'>Last boot failure</a> · "
			"<a href='/boot-state.txt'>A/B boot state</a></p>";
		static const char Done[] =
			"<!doctype html><meta name=viewport content='width=device-width'>"
			"<title>Trial update installed</title>"
			"<h1>Trial update installed and read-back verified</h1>"
			"<p>The device will reboot into the trial slot.</p>";

		if (strcmp (Path, "/") == 0 || strcmp (Path, "/index.html") == 0)
		{
			return CopyResponse (Page, sizeof Page - 1, Buffer, Length, ContentType);
		}
		if (strcmp (Path, "/startup.txt") == 0
		    || strcmp (Path, "/app-startup.txt") == 0)
		{
			FIL File;
			const char *PrimaryPath = strcmp (Path, "/app-startup.txt") == 0
				? "SD:/STARTUP.TXT" : RecoveryStatusPath;
			const char *FallbackPath = strcmp (Path, "/app-startup.txt") == 0
				? RecoveryStatusPath : "SD:/STARTUP.TXT";
			if (f_open (&File, PrimaryPath, FA_READ) != FR_OK
			    && f_open (&File, FallbackPath, FA_READ) != FR_OK)
			{
				return HTTPNotFound;
			}
			FSIZE_t Size = f_size (&File);
			if (Size > *Length)
			{
				f_close (&File);
				return HTTPInternalServerError;
			}
			UINT Read = 0;
			FRESULT Result = f_read (&File, Buffer, (UINT) Size, &Read);
			FRESULT CloseResult = f_close (&File);
			if (Result != FR_OK || CloseResult != FR_OK || Read != Size)
			{
				return HTTPInternalServerError;
			}
			*Length = Read;
			*ContentType = "text/plain; charset=utf-8";
			return HTTPOK;
		}
		if (strcmp (Path, "/crash.txt") == 0)
		{
			FIL File;
			if (f_open (&File, AppCrashPath, FA_READ) != FR_OK)
				return HTTPNotFound;
			FSIZE_t Size = f_size (&File);
			if (Size > *Length)
			{
				f_close (&File);
				return HTTPInternalServerError;
			}
			UINT Read = 0;
			FRESULT Result = f_read (&File, Buffer, (UINT) Size, &Read);
			FRESULT CloseResult = f_close (&File);
			if (Result != FR_OK || CloseResult != FR_OK || Read != Size)
				return HTTPInternalServerError;
			*Length = Read;
			*ContentType = "text/plain; charset=utf-8";
			return HTTPOK;
		}
		if (strcmp (Path, "/boot-failure.txt") == 0)
		{
			FIL File;
			if (f_open (&File, BootFailurePath, FA_READ) != FR_OK)
				return HTTPNotFound;
			FSIZE_t Size = f_size (&File);
			if (Size > *Length)
			{
				f_close (&File);
				return HTTPInternalServerError;
			}
			UINT Read = 0;
			FRESULT Result = f_read (&File, Buffer, (UINT) Size, &Read);
			FRESULT CloseResult = f_close (&File);
			if (Result != FR_OK || CloseResult != FR_OK || Read != Size)
				return HTTPInternalServerError;
			*Length = Read;
			*ContentType = "text/plain; charset=utf-8";
			return HTTPOK;
		}
		if (strcmp (Path, "/boot-state.txt") == 0)
		{
			BootState State;
			int RecordIndex;
			LoadBootState (&State, &RecordIndex);
			CString Status;
			Status.Format ("record=%d sequence=%u confirmed=%u trial=%u attempted=%u\n"
				"slot_a_crc=%8.8X slot_b_crc=%8.8X active_loader=%d\n",
				RecordIndex, State.Sequence, State.ConfirmedSlot, State.TrialSlot,
				State.TrialAttempted, State.SlotCRC[0], State.SlotCRC[1],
				ReadLoaderSlot ("SD:/config.txt"));
			unsigned Size = strlen (Status);
			if (Size > *Length) return HTTPInternalServerError;
			memcpy (Buffer, (const char *) Status, Size);
			*Length = Size;
			*ContentType = "text/plain; charset=utf-8";
			return HTTPOK;
		}
		if (strcmp (Path, "/boot-confirmed") == 0)
		{
			if (m_BootConfirmed == 0 || *m_BootConfirmed)
				return HTTPInternalServerError;
			*m_BootConfirmed = TRUE;
			static const char Response[] =
				"<!doctype html><meta name=viewport content='width=device-width'>"
				"<h1>Starting confirmed emulator slot</h1>"
				"<p>If startup fails, the recovery loader will return automatically.</p>";
			return CopyResponse (Response, sizeof Response - 1,
				Buffer, Length, ContentType);
		}
		boolean LoaderUpdate = strcmp (Path, "/loader-update") == 0;
		if (!LoaderUpdate && strcmp (Path, "/update") != 0)
		{
			return HTTPNotFound;
		}

		const char *PartHeader = 0;
		const u8 *PartData = 0;
		unsigned PartLength = 0;
		if (!GetMultipartFormPart (&PartHeader, &PartData, &PartLength)
		    || PartHeader == 0 || PartData == 0
		    || strstr (PartHeader, "name=\"firmware\"") == 0
		    || strstr (PartHeader, "filename=") == 0
		    || PartLength == 0 || PartLength > MaxImageSize)
		{
			return HTTPBadRequest;
		}
		CUpdateGuard Update;
		if (!Update.IsLocked ())
		{
			return HTTPInternalServerError;
		}

		if (!StageBuffer (PartData, PartLength))
		{
			return HTTPInternalServerError;
		}
		unsigned CRC = CRC32Update (0xFFFFFFFFU, PartData, PartLength) ^ 0xFFFFFFFFU;
		if (LoaderUpdate
		    ? !PrepareLoaderTrial (PartLength, CRC)
		    : !PrepareTrialBoot (PartLength, CRC))
		{
			return HTTPInternalServerError;
		}
		return CopyResponse (Done, sizeof Done - 1, Buffer, Length, ContentType);
	}

private:
	static THTTPStatus CopyResponse (const char *Text, unsigned TextLength,
					 u8 *Buffer, unsigned *Length,
					 const char **ContentType)
	{
		if (Buffer == 0 || Length == 0 || *Length < TextLength)
		{
			return HTTPInternalServerError;
		}
		memcpy (Buffer, Text, TextLength);
		*Length = TextLength;
		*ContentType = "text/html; charset=utf-8";
		return HTTPOK;
	}

	CNetSubSystem *m_Net;
	volatile boolean *m_BootConfirmed;
};
}

CKernel::CKernel (void)
: m_Screen (m_Options.GetWidth (), m_Options.GetHeight ()),
  m_Timer (&m_Interrupt),
  m_Logger (m_Options.GetLogLevel (), &m_Timer),
  m_EMMC (&m_Interrupt, &m_Timer, &m_ActLED),
  // pid.codes reserves VID:PID 1209:0001 for USB test devices. Do not ship
  // this development identity in a released product; obtain a project PID.
	// Use a distinct development PID from the legacy on-card loader so a
	// tryboot attempt can be identified from the host's USB enumeration.
	  // Distinguish this recovery build from the currently cycling loader.
	  m_USB (&m_Interrupt, 0x1209, 0x000D),
  m_WLAN ("SD:/firmware/"),
  m_Net (0, 0, 0, 0, "amiga500", NetDeviceTypeWLAN),
  m_WPASupplicant ("SD:/wpa_supplicant.conf"),
  m_BootReady (FALSE),
  m_USBReady (FALSE),
	  m_DisplayReady (FALSE),
	  m_LoaderTrial (FALSE)
{
	const char *TrialOption = m_Options.GetAppOptionString (LoaderTrialOption);
	m_LoaderTrial = TrialOption != 0 && TrialOption[0] == '1'
		&& (TrialOption[1] == '\0' || TrialOption[1] == '\r'
			|| TrialOption[1] == '\n');
	m_ActLED.Blink (5);
}

boolean CKernel::Initialize (void)
{
	// Cover the entire early boot path. The marker on FAT is checked later,
	// after mounting; do not depend on command-line parsing to arm rollback.
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);

	if (!m_Interrupt.Initialize ()) return FALSE;
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	// Enumerate the trial identity before display setup, SD, and timer startup.
	// This distinguishes a candidate that entered Circle from one the Pi
	// firmware never loaded, even if HDMI/framebuffer initialization stalls.
	m_USBReady = m_USB.Initialize ();
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	m_DisplayReady = m_Screen.Initialize ();
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	if (!m_Logger.Initialize (m_DisplayReady ? &m_Screen : 0)) return FALSE;
	if (!m_Timer.Initialize ()) return FALSE;
	if (!m_EMMC.Initialize ())
	{
		return FALSE;
	}
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	if (!m_DisplayReady)
	{
		m_Logger.Write (From, LogWarning,
			"No HDMI framebuffer; continuing headless");
	}

	if (!m_USBReady)
	{
		m_Logger.Write (From, LogWarning,
			"USB CDC unavailable; continuing with Wi-Fi updater");
	}

	if (f_mount (&m_FileSystem, "SD:", 1) != FR_OK)
	{
		m_Logger.Write (From, LogError, "Cannot mount FAT volume SD:");
		return FALSE;
	}
	boolean PreviousLoaderTrialFailed = FALSE;
	if (!m_LoaderTrial && HasLoaderTrialMarker ())
	{
		// The Pi firmware has returned to the normal config, so the one-shot
		// candidate did not complete its handoff. Do not let this confirmed
		// loader mistake the shared marker for proof that it is the candidate.
		f_unlink (LoaderTrialMarkerPath);
		PreviousLoaderTrialFailed = TRUE;
		WriteRecoveryStatus ("Recovery-loader trial failed before startup; staying in recovery\r\n");
	}
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	WriteRecoveryStatus ("Recovery bootloader: SD mounted; checking firmware slots\r\n");

	m_Logger.Write (From, LogNotice, "Amiga Zero USB updater ready");
	// A candidate recovery loader must validate its own recovery path before
	// any application slot is chain-booted. A known-bad app must not prevent the
	// loader from promoting itself and bringing up USB/Wi-Fi recovery.
	m_BootReady = (m_LoaderTrial || PreviousLoaderTrialFailed)
		? FALSE : SelectBootImage ();
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	if (m_LoaderTrial)
	{
		// Do not promote on SD mount alone. The loader's purpose is Wi-Fi OTA;
		// leave the one-shot trial pending until its HTTP recovery listener is
		// actually bound. Run() refreshes the watchdog while networking starts and
		// reboots to the prior config if recovery never becomes available.
		WriteRecoveryStatus ("Loader trial active; waiting for HTTP recovery service before promotion\r\n");
	}
	else if (!m_BootReady)
	{
		// The recovery service can wait indefinitely once startup has completed.
		m_Watchdog.Stop ();
	}
	if (m_BootReady)
	{
		WriteRecoveryStatus ("Verified application slot selected; chainbooting\r\n");
		m_Logger.Write (From, LogNotice, "Starting selected kernel slot");
		return TRUE;
	}
	WriteRecoveryStatus ("No bootable application slot; starting Wi-Fi recovery updater\r\n");
	if (m_LoaderTrial)
	{
		// Wi-Fi firmware and SDIO bring-up can yield for longer than the BCM
		// watchdog's 15-second maximum. A separate cooperative task services it
		// through that work and rolls back after the bounded trial window.
		if (new CLoaderTrialWatchdogTask (&m_Watchdog, &m_LoaderTrial) == 0)
		{
			WriteRecoveryStatus ("Cannot allocate loader-trial guard; leaving trial to watchdog rollback\r\n");
			return FALSE;
		}
	}

	boolean WLANOK = m_WLAN.Initialize ();
	if (WLANOK)
	{
		WriteRecoveryStatus ("WLAN driver initialized; starting network stack\r\n");
		WLANOK = m_Net.Initialize (FALSE);
	}
	if (WLANOK)
	{
		WriteRecoveryStatus ("Network stack initialized; starting WPA supplicant\r\n");
		WLANOK = m_WPASupplicant.Initialize ();
	}
	if (!WLANOK)
	{
		WriteRecoveryStatus ("WLAN/network initialization failed; USB recovery remains available\r\n");
		m_Logger.Write (NetFrom, LogError,
				"WLAN initialization failed; USB update remains available");
	}
	return TRUE;
}

TShutdownMode CKernel::Run (void)
{
	if (m_BootReady)
	{
		return ShutdownReboot;
	}
	WriteRecoveryStatus ("Recovery updater active; waiting for WLAN association and HTTP server\r\n");
	m_Logger.Write (From, LogNotice, "Waiting for USB CDC host; stage file: %s", UpdateTemp);
	boolean HTTPStarted = FALSE;
	boolean HTTPListenerReportDone = FALSE;
	boolean PreviousNetRunning = FALSE;
	boolean NetStateKnown = FALSE;
	u64 HTTPStartTicks = 0;
	u64 LastNetworkReportTicks = 0;
	for (;;)
	{
		if (BootConfirmedRequested)
		{
			// Let the recovery page finish its response before chainbooting.
			CScheduler::Get ()->MsSleep (2000);
			BootConfirmedRequested = FALSE;
			if (BootConfirmedImage ())
			{
				WriteRecoveryStatus ("Confirmed app verified; arming one-shot firmware boot\r\n");
				m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
				if (RequestTrybootReboot ())
					m_Watchdog.Restart ();
				m_Watchdog.Stop ();
				WriteRecoveryStatus ("Firmware reboot request failed; recovery remains active\r\n");
			}
			WriteRecoveryStatus ("Confirmed app slot verification failed; staying in recovery\r\n");
		}
		if (RebootForTrial
		    && CTimer::GetClockTicks64 () - RebootRequestedAt >= 2000000)
		{
			if (RebootWithTryboot)
			{
				// Circle's mailbox read waits forever if VideoCore never replies.
				// Arm the hardware watchdog first so a mailbox fault cannot strand
				// the Pi with USB enumerated but Wi-Fi and HTTP dead.
				m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
				if (!RequestTrybootReboot ())
				{
					m_Watchdog.Stop ();
					WriteRecoveryStatus ("Tryboot reboot request failed; staying in recovery updater\r\n");
					m_Logger.Write (From, LogError, "Cannot set Pi tryboot reboot flag");
					RebootWithTryboot = FALSE;
					RebootForTrial = FALSE;
					continue;
				}
			}
			// Restart directly through the BCM watchdog. This avoids depending on
			// the generic Circle EXIT_REBOOT path to perform the reset after an OTA
			// update; the one-shot tryboot flag is already staged above.
			m_Watchdog.Restart ();
		}

		boolean NetRunning = m_Net.IsRunning ();
		if (!NetStateKnown || NetRunning != PreviousNetRunning)
		{
			if (!NetRunning && HTTPStarted)
			{
				WriteRecoveryStatus ("WLAN/DHCP link lost after HTTP listener start; saved online report is stale\r\n");
			}
			else if (!NetRunning)
			{
				WriteRecoveryStatus ("WLAN/DHCP is not currently available; USB recovery remains active\r\n");
			}
			else if (HTTPStarted)
			{
				WriteRecoveryStatus ("WLAN/DHCP recovered; HTTP listener remains started; verify with a client request\r\n");
			}
			PreviousNetRunning = NetRunning;
			NetStateKnown = TRUE;
		}

		if (!HTTPStarted && NetRunning)
		{
			CString IPString;
			m_Net.GetConfig ()->GetIPAddress ()->Format (&IPString);
		HTTPServer = new COTAWebServer (&m_Net, &BootConfirmedRequested);
			HTTPStartTicks = CTimer::GetClockTicks64 ();
			MDNSPublisher = new CmDNSPublisher (&m_Net);
			static const char *HTTPServiceInfo[] = {
				"path=/", "firmware-update=true", 0
			};
			if (MDNSPublisher->PublishService ("Amiga 500 Firmware",
				"_http._tcp", 8080, HTTPServiceInfo))
			{
				CString Hostname = CmDNSDaemon::Get ()->GetHostname ();
			}
			else
			{
				m_Logger.Write (NetFrom, LogWarning,
					"mDNS service publish failed for HTTP listener at %s:8080",
					(const char *) IPString);
			}
			HTTPStarted = TRUE;
		}
		if (HTTPStarted && !HTTPListenerReportDone && HTTPServer != 0)
		{
			if (HTTPServer->IsListening ())
			{
				CString IPString;
				CString Hostname = CmDNSDaemon::Get ()->GetHostname ();
				m_Net.GetConfig ()->GetIPAddress ()->Format (&IPString);
				CString Status;
				Status.Format (
					"WLAN/DHCP active at %s; HTTP socket bound on port 8080 at http://%s.local:8080/; verify with a client request\r\n",
					(const char *) IPString, (const char *) Hostname);
				WriteRecoveryStatus (Status);
				m_Logger.Write (NetFrom, LogNotice,
					"HTTP socket bound on port 8080: http://%s.local:8080/ (%s)",
					(const char *) Hostname, (const char *) IPString);
				HTTPListenerReportDone = TRUE;
				if (m_LoaderTrial)
				{
					if (!PromoteLoaderTrial ())
					{
						WriteRecoveryStatus ("HTTP recovery is available, but loader promotion failed; rebooting to prior loader\r\n");
						m_Watchdog.Restart ();
					}
					m_LoaderTrial = FALSE;
					m_Watchdog.Stop ();
				}
			}
			else if (CTimer::GetClockTicks64 () - HTTPStartTicks >= 5000000)
			{
				WriteRecoveryStatus ("WLAN/DHCP active, but HTTP socket did not bind/listen on port 8080\r\n");
				m_Logger.Write (NetFrom, LogError,
					"HTTP socket failed to bind/listen on port 8080");
				HTTPListenerReportDone = TRUE;
			}
		}
		if (HTTPListenerReportDone && NetRunning
		    && CTimer::GetClockTicks64 () - LastNetworkReportTicks >= 5000000)
		{
			CString IPString;
			m_Net.GetConfig ()->GetIPAddress ()->Format (&IPString);
			CString Status;
			Status.Format (
				"WLAN link=%s DHCP=bound HTTP-socket=%s ip=%s\r\n",
				m_WLAN.IsLinkUp () ? "up" : "down",
				HTTPServer != 0 && HTTPServer->IsListening () ? "bound" : "down",
				(const char *) IPString);
			WriteRecoveryStatus (Status);
			LastNetworkReportTicks = CTimer::GetClockTicks64 ();
		}

		CUSBSerialDevice *Serial = m_USBReady ? GetUSBSerial (&m_USB) : 0;
		if (Serial == 0)
		{
			CScheduler::Get ()->Yield ();
			continue;
		}

		unsigned char Header[HeaderSize];
		if (!ReadExact (&m_USB, Header, sizeof Header))
		{
			continue;
		}
		// CDC is a byte stream and may retain a short tail across host reopen or
		// device re-enumeration. Search for a command magic and slide one byte at
		// a time. This resynchronizes even when stale data precedes a command by
		// more than half a header, instead of permanently shifting every update.
		unsigned Scanned = 0;
		for (;;)
		{
			boolean HasMagic = memcmp (Header, StatusMagicV1, sizeof StatusMagicV1) == 0
				|| memcmp (Header, AppMagicV2, sizeof AppMagicV2) == 0
				|| memcmp (Header, LoaderMagicV2, sizeof LoaderMagicV2) == 0
				|| memcmp (Header, AppMagicV1, sizeof AppMagicV1) == 0
				|| memcmp (Header, LoaderMagicV1, sizeof LoaderMagicV1) == 0;
			if (HasMagic)
			{
				break;
			}
			if (Scanned++ >= 256)
			{
				Reply (Serial, "ERR sync\n");
				break;
			}
			memmove (Header, Header + 1, sizeof Header - 1);
			if (!ReadExact (&m_USB, Header + sizeof Header - 1, 1))
			{
				Scanned = 257;
				break;
			}
		}
		if (Scanned > 256)
		{
			continue;
		}
		Serial = GetUSBSerial (&m_USB);
		if (Serial == 0)
		{
			continue;
		}
		if (memcmp (Header, StatusMagicV1, sizeof StatusMagicV1) == 0)
		{
			Reply (Serial, "STATUS\n");
			FIL StatusFile;
			if (f_open (&StatusFile, RecoveryStatusPath, FA_READ) == FR_OK)
			{
				char StatusBuffer[512];
				UINT Read = 0;
				FRESULT ReadResult = f_read (&StatusFile, StatusBuffer,
							     sizeof StatusBuffer, &Read);
				FRESULT CloseResult = f_close (&StatusFile);
				if (ReadResult == FR_OK && CloseResult == FR_OK && Read != 0)
				{
					Serial->Write (StatusBuffer, Read);
				}
			}
			Reply (Serial, "\nEND\n");
			continue;
		}

		boolean AppUpdateV2 = memcmp (Header, AppMagicV2, sizeof AppMagicV2) == 0;
		boolean LoaderUpdateV2 = memcmp (Header, LoaderMagicV2,
			sizeof LoaderMagicV2) == 0;
		boolean AppUpdateV1 = memcmp (Header, AppMagicV1, sizeof AppMagicV1) == 0;
		boolean LoaderUpdateV1 = memcmp (Header, LoaderMagicV1,
			sizeof LoaderMagicV1) == 0;
		boolean AppUpdate = AppUpdateV1 || AppUpdateV2;
		boolean LoaderUpdate = LoaderUpdateV1 || LoaderUpdateV2;
		boolean FramedUpdate = AppUpdateV2 || LoaderUpdateV2;
		unsigned ImageSize = ReadLE32 (Header + 8);
		unsigned ExpectedCRC = ReadLE32 (Header + 12);
		if ((!AppUpdate && !LoaderUpdate) || ImageSize == 0 || ImageSize > MaxImageSize)
		{
			CString Error;
			Error.Format ("ERR header %8.8X %8.8X %8.8X %8.8X\n",
				ReadLE32 (Header), ReadLE32 (Header + 4),
				ReadLE32 (Header + 8), ReadLE32 (Header + 12));
			Reply (Serial, Error);
			continue;
		}
		CUpdateGuard Update;
		if (!Update.IsLocked ())
		{
			Reply (Serial, "ERR busy\n");
			continue;
		}

		FIL File;
		if (f_open (&File, UpdateTemp, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
		{
			Reply (Serial, "ERR storage\n");
			continue;
		}
		Reply (Serial, "READY\n");

		unsigned char Buffer[USBFrameChunkSize];
		unsigned Remaining = ImageSize;
		unsigned CRC = 0xFFFFFFFFU;
		boolean Good = TRUE;
		const char *TransferError = "receive";
		while (Remaining != 0)
		{
			unsigned ReceiveChunkSize = FramedUpdate ? USBFrameChunkSize : ChunkSize;
			unsigned ThisChunk = Remaining < ReceiveChunkSize ? Remaining : ReceiveChunkSize;
			if (FramedUpdate)
			{
				unsigned char FrameHeader[10];
				if (!ReadExact (&m_USB, FrameHeader, sizeof FrameHeader))
				{
					Good = FALSE;
					break;
				}
				unsigned Offset = ReadLE32 (FrameHeader);
				unsigned FrameLength = (unsigned) FrameHeader[4]
					| ((unsigned) FrameHeader[5] << 8);
				unsigned FrameCRC = ReadLE32 (FrameHeader + 6);
				if (FrameLength == 0U || FrameLength > sizeof Buffer
				    || !ReadExact (&m_USB, Buffer, FrameLength))
				{
					Good = FALSE;
					break;
				}
				if (Offset != ImageSize - Remaining || FrameLength != ThisChunk)
				{
					Good = FALSE;
					TransferError = "frame";
					break;
				}
				unsigned ChunkCRC = CRC32Update (0xFFFFFFFFU, Buffer, FrameLength)
					^ 0xFFFFFFFFU;
				if (ChunkCRC != FrameCRC)
				{
					Good = FALSE;
					TransferError = "chunk_crc";
					break;
				}
			}
			else if (!ReadExact (&m_USB, Buffer, ThisChunk))
			{
				Good = FALSE;
				break;
			}
			UINT Written = 0;
			if (f_write (&File, Buffer, ThisChunk, &Written) != FR_OK
			    || Written != ThisChunk)
			{
				Good = FALSE;
				TransferError = "storage";
				break;
			}
			CRC = CRC32Update (CRC, Buffer, ThisChunk);
			Remaining -= ThisChunk;
			if (FramedUpdate)
			{
				CString Ack;
				Ack.Format ("ACK %u\n", ImageSize - Remaining);
				Reply (Serial, Ack);
			}
		}

		FRESULT SyncResult = f_sync (&File);
		FRESULT CloseResult = f_close (&File);
		CRC ^= 0xFFFFFFFFU;
		if (Good && (SyncResult != FR_OK || CloseResult != FR_OK))
		{
			Good = FALSE;
			TransferError = "sync";
		}
		if (Good && CRC != ExpectedCRC)
		{
			Good = FALSE;
			TransferError = "crc";
		}
		if (Good && !VerifyStagedFile (ImageSize, ExpectedCRC))
		{
			Good = FALSE;
			TransferError = "verify";
		}
		Serial = GetUSBSerial (&m_USB);
		if (Serial == 0)
		{
			if (!Good)
			{
				f_unlink (UpdateTemp);
			}
			continue;
		}
		if (Good)
		{
			boolean Prepared = LoaderUpdate
				? PrepareLoaderTrial (ImageSize, ExpectedCRC)
				: PrepareTrialBoot (ImageSize, ExpectedCRC);
			if (Prepared)
			{
				m_Logger.Write (From, LogNotice, LoaderUpdate
					? "Installed trial bootloader (%u bytes, CRC32 %8.8X)"
					: "Installed trial kernel (%u bytes, CRC32 %8.8X)", ImageSize, CRC);
				Serial->Write ("OK\n", 3);
			}
			else
			{
				m_Logger.Write (From, LogError, "Cannot install verified update to trial slot");
				Reply (Serial, "ERR install\n");
			}
		}
		else
		{
			m_Logger.Write (From, LogError, "USB update failed during %s (CRC %8.8X expected %8.8X)",
				TransferError, CRC, ExpectedCRC);
			f_unlink (UpdateTemp);
			CString Status;
			Status.Format ("USB update failed during %s (CRC %8.8X expected %8.8X)\r\n",
				TransferError, CRC, ExpectedCRC);
			WriteRecoveryStatus (Status);
			CString Error;
			Error.Format ("ERR %s\n", TransferError);
			Reply (Serial, Error);
		}
	}

	return ShutdownHalt;
}
