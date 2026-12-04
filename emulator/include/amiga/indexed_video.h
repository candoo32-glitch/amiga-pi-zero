#ifndef AMIGA_INDEXED_VIDEO_H
#define AMIGA_INDEXED_VIDEO_H

#include <stdint.h>

namespace amiga
{

static const unsigned IndexedPaletteEntries = 64U;
static const unsigned AGAIndexedPaletteEntries = 256U;

inline unsigned IndexedVideoPaletteBytes (unsigned entries)
{
	return entries == IndexedPaletteEntries || entries == AGAIndexedPaletteEntries
		? entries * 4U : 0U;
}

inline uint16_t IndexedVideoWirePaletteEntries (unsigned entries)
{
	return entries == IndexedPaletteEntries ? 0U
		: entries == AGAIndexedPaletteEntries
			? static_cast<uint16_t> (entries) : 0U;
}

inline uint32_t ResolveIndexedVideoPixel (uint8_t code,
					 const uint32_t *palette,
					 unsigned entries,
					 uint32_t *heldColor)
{
	if (palette == 0 || heldColor == 0 || entries < IndexedPaletteEntries)
		return 0xFF000000U;

	if (entries >= AGAIndexedPaletteEntries
	    && (palette[255] >> 24) == 0xFDU)
	{
		unsigned command = code >> 6;
		uint8_t data = code & 0x3FU;
		uint8_t component = static_cast<uint8_t> ((data << 2) | (data >> 4));
		switch (command)
		{
		case 0: *heldColor = palette[data]; break;
		case 1: *heldColor = (*heldColor & 0xFFFFFF00U) | component; break;
		case 2: *heldColor = (*heldColor & 0xFF00FFFFU)
			| (static_cast<uint32_t> (component) << 16); break;
		default: *heldColor = (*heldColor & 0xFFFF00FFU)
			| (static_cast<uint32_t> (component) << 8); break;
		}
		return *heldColor;
	}

	if ((palette[63] >> 24) == 0xFEU)
	{
		unsigned command = code >> 4;
		uint8_t component = static_cast<uint8_t> ((code & 15U) * 17U);
		if (command == 0U) *heldColor = palette[code & 15U];
		else if (command == 1U)
			*heldColor = (*heldColor & 0xFFFFFF00U) | component;
		else if (command == 2U)
			*heldColor = (*heldColor & 0xFF00FFFFU)
				| (static_cast<uint32_t> (component) << 16);
		else
			*heldColor = (*heldColor & 0xFFFF00FFU)
				| (static_cast<uint32_t> (component) << 8);
		return *heldColor;
	}

	return code < entries ? palette[code] : palette[0];
}

}

#endif
