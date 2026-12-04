#include "amiga/indexed_video.h"

#include <stdio.h>
#include <string.h>

namespace
{
	bool Check (bool condition, const char *message)
	{
		if (condition) return true;
		fprintf (stderr, "FAIL: %s\n", message);
		return false;
	}
}

int main ()
{
	if (!Check (amiga::IndexedVideoWirePaletteEntries (64U) == 0U,
		    "ECS keeps legacy zero palette-count field")) return 1;
	if (!Check (amiga::IndexedVideoWirePaletteEntries (256U) == 256U,
		    "AGA carries an explicit 256-entry palette count")) return 2;
	if (!Check (amiga::IndexedVideoPaletteBytes (64U) == 256U
		    && amiga::IndexedVideoPaletteBytes (256U) == 1024U,
		    "palette payload size scales by entry count per field")) return 3;

	uint32_t aga[256];
	memset (aga, 0, sizeof aga);
	aga[0] = 0xFF010203U;
	aga[5] = 0xFF112233U;
	aga[255] = 0xFD000000U;
	uint32_t held = aga[0];
	const uint8_t codes[] = {0x05U, 0xBFU, 0xC0U, 0x7FU, 0x40U, 0xFFU};
	const uint32_t expected[] = {0xFF112233U, 0xFFFF2233U, 0xFFFF0033U,
				     0xFFFF00FFU, 0xFFFF0000U, 0xFFFFFF00U};
	for (unsigned i = 0; i < sizeof codes; ++i)
		if (!Check (amiga::ResolveIndexedVideoPixel (codes[i], aga, 256U,
								  &held) == expected[i],
			    "server HAM8 resolver expands direct/R/G/B codes")) return 4;

	uint32_t ecs[64];
	memset (ecs, 0, sizeof ecs);
	ecs[0] = 0xFF112233U;
	ecs[63] = 0xFE000000U;
	held = ecs[0];
	if (!Check (amiga::ResolveIndexedVideoPixel (0x2FU, ecs, 64U, &held)
		    == 0xFFFF2233U,
		    "server retains existing ECS HAM6 command handling")) return 5;
	puts ("ECS/AGA stream palette metadata and HAM resolvers verified");
	return 0;
}
