#include "amiga/ecs_chipset.h"

#include <stdio.h>

int main ()
{
	amiga::ECSChipset chipset;
	chipset.Reset (amiga::VideoStandard::NTSC);
	if (chipset.ReadCustom (0x07CU) != 0xFFFCU) return 1;
	chipset.WriteCustom (0x186U, 0x0ABCU);
	if (chipset.AGAPaletteEntry (3U) != 0U) return 2;

	chipset.SetAGAEnabled (true);
	chipset.Reset (amiga::VideoStandard::NTSC);
	if (chipset.ReadCustom (0x07CU) != 0xFFF8U) return 3;

	// LOCT=0 writes T and expands each 4-bit component to 8 bits.
	chipset.WriteCustom (0x106U, 0x0000U);
	chipset.WriteCustom (0x186U, 0x8ABCU);
	if (chipset.AGAPaletteEntry (3U) != 0x01AABBCCU) return 4;

	// BANK selects one of eight 32-entry palette windows for CPU/Copper writes.
	chipset.WriteCustom (0x106U, 0x6000U);
	chipset.WriteCustom (0x186U, 0x8123U);
	if (chipset.AGAPaletteEntry (99U) != 0x01112233U) return 5;

	// LOCT=1 replaces only the low component nibbles and leaves T/high nibbles.
	chipset.WriteCustom (0x106U, 0x6200U);
	chipset.WriteCustom (0x186U, 0x0F0EU);
	if (chipset.AGAPaletteEntry (99U) != 0x011F203EU) return 6;
	puts ("AGA palette bank and LOCT writes verified");
	return 0;
}
