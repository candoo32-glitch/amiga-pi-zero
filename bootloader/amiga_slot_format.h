#ifndef AMIGA_SLOT_FORMAT_H
#define AMIGA_SLOT_FORMAT_H

#include <stdint.h>

// Shared on-disk layout used by the recovery bootloader and the running
// emulator's remote updater. Keep this structure fixed-width and append-only.
static const uint32_t AmigaSlotStateMagic = 0x31425341U; // "ASB1"
static const uint32_t AmigaNoSlot = 0xFFFFFFFFU;
static const char AmigaAppTrialPath[] = "SD:/APPTRIAL.DAT";
static const char AmigaAppTrialMarker[] = "AMIGATR1";
static const char AmigaAppAttemptPath[] = "SD:/APPBOOT.DAT";
static const char AmigaAppAttemptMarker[] = "AMIGAAPP1\n";

struct AmigaBootState
{
	uint32_t Magic;
	uint32_t Sequence;
	uint32_t ConfirmedSlot;
	uint32_t TrialSlot;
	uint32_t TrialAttempted;
	uint32_t SlotCRC[2];
	uint32_t CRC;
};

static_assert (sizeof (AmigaBootState) == 32, "A/B state record layout changed");

#endif
