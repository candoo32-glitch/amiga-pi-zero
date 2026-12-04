#include "amiga/ecs_chipset.h"
#include "amiga/memory_bus.h"

#include <stdio.h>

namespace
{
	bool Check (bool condition, const char *message)
	{
		if (condition) return true;
		fprintf (stderr, "FAIL: %s\n", message);
		return false;
	}

	bool CheckStandard (amiga::VideoStandard standard, uint32_t bitCycles,
			    uint32_t ackCycles)
	{
		amiga::MemoryBus bus;
		amiga::ECSChipset chipset;
		bus.SetDevices (&chipset);
		if (!bus.Initialize ({512U * 1024U, 0, 0}))
			return Check (false, "allocate chip RAM");
		chipset.Reset (standard);

		if (!Check (chipset.QueueKeyboardCode (0x35U), "accept B make"))
			return false;
		chipset.AdvanceCpuCycles (bitCycles * 24U - 1U, bus);
		if (!Check (chipset.ReadCIA (amiga::CIA::A, 12U) == 0U,
			    "SDR must not latch before the eighth rising KCLK edge"))
			return false;
		chipset.AdvanceCpuCycles (1U, bus);
		if (!Check (chipset.ReadCIA (amiga::CIA::A, 12U) == 0x95U,
			    "B make must produce active-low rotated SDR value 0x95"))
			return false;

		if (!Check (chipset.QueueKeyboardCode (0xB5U),
			    "accept B break behind the first byte"))
			return false;
		chipset.WriteCIA (amiga::CIA::A, 14U, 0x40U); // SP output: ACK low.
		chipset.AdvanceCpuCycles (ackCycles - 1U, bus);
		chipset.WriteCIA (amiga::CIA::A, 14U, 0x00U);
		chipset.AdvanceCpuCycles (1U, bus);
		chipset.AdvanceCpuCycles (bitCycles * 24U, bus);
		if (!Check (chipset.ReadCIA (amiga::CIA::A, 12U) == 0x95U,
			    "a short ACK pulse must not release the queued byte"))
			return false;

		chipset.WriteCIA (amiga::CIA::A, 14U, 0x40U);
		chipset.AdvanceCpuCycles (ackCycles, bus);
		chipset.WriteCIA (amiga::CIA::A, 14U, 0x00U);
		chipset.AdvanceCpuCycles (1U, bus); // Input mode completes the ACK.
		chipset.AdvanceCpuCycles (bitCycles * 24U - 1U, bus);
		if (!Check (chipset.ReadCIA (amiga::CIA::A, 12U) == 0x95U,
			    "queued byte must still be clocking before bit eight"))
			return false;
		chipset.AdvanceCpuCycles (1U, bus);
		if (!Check (chipset.ReadCIA (amiga::CIA::A, 12U) == 0x94U,
			    "B break must produce active-low rotated SDR value 0x94"))
			return false;
		for (unsigned i = 0; i < 32U; ++i)
			if (!chipset.QueueKeyboardCode (0x35U))
				return Check (false, "accept key while queue has space");
		return Check (!chipset.QueueKeyboardCode (0x35U),
			"reject overflow rather than silently dropping a key transition");
	}
}

int main ()
{
	// At the emulated 68000 clock, each 20 us phase rounds to 142 PAL
	// cycles or 143 NTSC cycles; the continuous 85 us ACK is 603/609 cycles.
	if (!CheckStandard (amiga::VideoStandard::PAL, 142U, 603U)) return 1;
	if (!CheckStandard (amiga::VideoStandard::NTSC, 143U, 609U)) return 1;
	puts ("keyboard serial protocol checks passed for PAL and NTSC");
	return 0;
}
