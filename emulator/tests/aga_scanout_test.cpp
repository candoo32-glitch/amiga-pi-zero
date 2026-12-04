#include "amiga/ecs_chipset.h"
#include "amiga/memory_bus.h"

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

	void SetPlaneWord (amiga::MemoryBus &bus, amiga::ECSChipset &chipset,
			   unsigned plane, bool set)
	{
		const uint32_t address = 0x1000U + plane * 2U;
		chipset.WriteCustom (static_cast<uint16_t> (0x0E0U + plane * 4U), 0U);
		chipset.WriteCustom (static_cast<uint16_t> (0x0E2U + plane * 4U),
				     static_cast<uint16_t> (address));
		bus.Write16 (address, set ? 0x8000U : 0U);
	}

	bool RenderPattern (bool aga, uint8_t *indices, uint32_t *palette,
			    uint32_t *argb, bool dual = false,
					unsigned planeCode = 7U,
					uint32_t *rowPalettes = 0)
	{
		amiga::MemoryBus bus;
		amiga::ECSChipset chipset;
		bus.SetDevices (&chipset);
		if (!bus.Initialize ({512U * 1024U, 0U, 0U}))
			return Check (false, "allocate chip RAM");
		chipset.SetAGAEnabled (aga);
		chipset.Reset (amiga::VideoStandard::NTSC);

		// One low-resolution word at pixel zero, with a normal 200-line DIW.
		chipset.WriteCustom (0x08EU, 0x2C81U);
		chipset.WriteCustom (0x090U, 0xF4C1U);
		chipset.WriteCustom (0x092U, 0x0038U);
		chipset.WriteCustom (0x094U, 0x00D0U);
		chipset.WriteCustom (0x100U, static_cast<uint16_t> (
			(planeCode << 12) | (dual ? 0x0400U : 0U)));
		chipset.WriteCustom (0x096U, 0x8300U); // DMA master + bitplanes.
		if (dual) chipset.WriteCustom (0x104U, 0x0040U); // PF2 in front.
		for (unsigned plane = 0; plane < 8U; ++plane)
			SetPlaneWord (bus, chipset, plane,
				      (0xA5U & (1U << plane)) != 0U);

		if (dual)
		{
			chipset.WriteCustom (static_cast<uint16_t> (
				0x180U + (aga ? 28U : 12U) * 2U), 0x0345U);
		}
		else if (aga)
		{
			chipset.WriteCustom (0x106U, 0xA000U); // palette bank 5
			chipset.WriteCustom (0x18AU, 0x0F0AU); // color 5 = #FF00AA
		}
		else
			chipset.WriteCustom (0x18AU, 0x0F0AU);

		uint8_t rowField[320U * 512U];
		memset (indices, 0, 320U * 512U);
		memset (palette, 0, 256U * sizeof (*palette));
		chipset.RenderIndexedFrame (bus, indices, palette, 320U, 512U,
					    rowField, 256U, 0, 0, rowPalettes);
		chipset.RenderFrame (bus, argb, 320U, 512U);
		return true;
	}

	bool RenderHAM8 (uint8_t *indices, uint32_t *palette, uint32_t *argb)
	{
		amiga::MemoryBus bus;
		amiga::ECSChipset chipset;
		bus.SetDevices (&chipset);
		if (!bus.Initialize ({512U * 1024U, 0U, 0U}))
			return Check (false, "allocate chip RAM for HAM8");
		chipset.SetAGAEnabled (true);
		chipset.Reset (amiga::VideoStandard::NTSC);
		chipset.WriteCustom (0x08EU, 0x2C81U);
		chipset.WriteCustom (0x090U, 0xF4C1U);
		chipset.WriteCustom (0x092U, 0x0038U);
		chipset.WriteCustom (0x094U, 0x00D0U);
		chipset.WriteCustom (0x100U, 0x7800U); // Eight bitplanes + HAM.
		chipset.WriteCustom (0x096U, 0x8300U);
		chipset.WriteCustom (0x18AU, 0x0123U); // HAM direct color 5: #112233.

		const uint8_t codes[] = {0x05U, 0xBFU, 0xC0U, 0x7FU,
					 0x40U, 0xFFU};
		const unsigned positions[] = {0U, 1U, 2U, 3U, 15U, 16U};
		uint8_t pixelCodes[17];
		memset (pixelCodes, 0x7FU, sizeof pixelCodes);
		for (unsigned i = 0; i < sizeof positions / sizeof positions[0]; ++i)
			pixelCodes[positions[i]] = codes[i];
		for (unsigned plane = 0; plane < 8U; ++plane)
		{
			const uint32_t address = 0x1000U + plane * 0x100U;
			chipset.WriteCustom (static_cast<uint16_t> (0x0E0U + plane * 4U), 0U);
			chipset.WriteCustom (static_cast<uint16_t> (0x0E2U + plane * 4U),
					     static_cast<uint16_t> (address));
			bus.Write16 (address, 0U);
			bus.Write16 (address + 2U, 0U);
			for (unsigned x = 0; x < sizeof pixelCodes; ++x)
				if (pixelCodes[x] & (1U << plane))
				{
					const uint32_t wordAddress = address + (x / 16U) * 2U;
					bus.Write16 (wordAddress, static_cast<uint16_t> (
						bus.Read16 (wordAddress) | (1U << (15U - x % 16U))));
				}
		}
		static uint8_t rowField[320U * 512U];
		memset (indices, 0, 320U * 512U);
		memset (palette, 0, 256U * sizeof (*palette));
		chipset.RenderIndexedFrame (bus, indices, palette, 320U, 512U,
					    rowField, 256U);
		chipset.RenderFrame (bus, argb, 320U, 512U);
		return true;
	}

	bool RenderHAM6 (uint8_t *indices, uint32_t *palette, uint32_t *argb)
	{
		amiga::MemoryBus bus;
		amiga::ECSChipset chipset;
		bus.SetDevices (&chipset);
		if (!bus.Initialize ({512U * 1024U, 0U, 0U}))
			return Check (false, "allocate chip RAM for HAM6");
		chipset.Reset (amiga::VideoStandard::NTSC);
		chipset.WriteCustom (0x08EU, 0x2C81U);
		chipset.WriteCustom (0x090U, 0xF4C1U);
		chipset.WriteCustom (0x092U, 0x0038U);
		chipset.WriteCustom (0x094U, 0x00D0U);
		chipset.WriteCustom (0x100U, 0x6800U); // Six bitplanes + HAM.
		chipset.WriteCustom (0x096U, 0x8300U);
		chipset.WriteCustom (0x18AU, 0x0123U);

		const uint8_t codes[] = {0x05U, 0x2FU, 0x30U, 0x1FU,
					 0x10U, 0x3FU};
		const unsigned positions[] = {0U, 1U, 2U, 3U, 15U, 16U};
		uint8_t pixelCodes[17];
		memset (pixelCodes, 0x1FU, sizeof pixelCodes);
		for (unsigned i = 0; i < sizeof positions / sizeof positions[0]; ++i)
			pixelCodes[positions[i]] = codes[i];
		for (unsigned plane = 0; plane < 6U; ++plane)
		{
			const uint32_t address = 0x1000U + plane * 0x100U;
			chipset.WriteCustom (static_cast<uint16_t> (0x0E0U + plane * 4U), 0U);
			chipset.WriteCustom (static_cast<uint16_t> (0x0E2U + plane * 4U),
					     static_cast<uint16_t> (address));
			bus.Write16 (address, 0U);
			bus.Write16 (address + 2U, 0U);
			for (unsigned x = 0; x < sizeof pixelCodes; ++x)
				if (pixelCodes[x] & (1U << plane))
				{
					const uint32_t wordAddress = address + (x / 16U) * 2U;
					bus.Write16 (wordAddress, static_cast<uint16_t> (
						bus.Read16 (wordAddress) | (1U << (15U - x % 16U))));
				}
		}
		static uint8_t rowField[320U * 512U];
		memset (indices, 0, 320U * 512U);
		memset (palette, 0, 256U * sizeof (*palette));
		chipset.RenderIndexedFrame (bus, indices, palette, 320U, 512U,
					    rowField, 64U);
		chipset.RenderFrame (bus, argb, 320U, 512U);
		return true;
	}

	bool RenderInterlacedCapturedAGA (uint8_t *indices, uint32_t *palette)
	{
		amiga::MemoryBus bus;
		amiga::ECSChipset chipset;
		bus.SetDevices (&chipset);
		if (!bus.Initialize ({512U * 1024U, 0U, 0U}))
			return Check (false, "allocate chip RAM for interlaced AGA");
		chipset.SetAGAEnabled (true);
		chipset.Reset (amiga::VideoStandard::NTSC);
		chipset.WriteCustom (0x08EU, 0x2C81U); // visible lines 44 through 243
		chipset.WriteCustom (0x090U, 0xF4C1U);
		chipset.WriteCustom (0x092U, 0x0038U);
		chipset.WriteCustom (0x094U, 0x00D0U);
		chipset.WriteCustom (0x100U, 0x7004U); // AGA eight planes + lace
		chipset.WriteCustom (0x096U, 0x8300U);

		// Make the first pixel of each fetched word use palette index 255.
		// Twenty words are fetched per 320-pixel low-resolution line.
		for (unsigned plane = 0; plane < 8U; ++plane)
		{
			const uint32_t base = 0x2000U + plane * 0x4000U;
			chipset.WriteCustom (static_cast<uint16_t> (0x0E0U + plane * 4U),
					     static_cast<uint16_t> (base >> 16));
			chipset.WriteCustom (static_cast<uint16_t> (0x0E2U + plane * 4U),
					     static_cast<uint16_t> (base));
			for (unsigned line = 0; line < 200U; ++line)
			{
				const uint32_t row = base + line * 40U;
				bus.Write16 (row, 0x8000U);
				for (unsigned word = 1U; word < 20U; ++word)
					bus.Write16 (row + word * 2U, 0U);
			}
		}

		while (chipset.FrameCount () == 0U)
			chipset.AdvanceCpuCycles (1000U, bus);
		if (!Check (chipset.FieldParity () == 1U,
			    "first NTSC interlace field has odd parity")) return false;

		// A later register snapshot differs from the visible window captured by
		// the beam. Scanout should use the lines actually fetched for this field.
		chipset.WriteCustom (0x08EU, 0x4081U);
		chipset.WriteCustom (0x090U, 0xB4C1U);
		static uint8_t rowField[320U * 512U];
		unsigned activeTop = 0U, activeHeight = 0U;
		memset (indices, 0, 320U * 512U);
		memset (palette, 0, 256U * sizeof (*palette));
		chipset.RenderIndexedFrame (bus, indices, palette, 320U, 512U,
					    rowField, 256U, &activeTop, &activeHeight);
		return Check (activeTop == 56U && activeHeight == 400U,
			      "indexed scanout exports captured interlaced active bounds")
			&& Check (indices[57U * 320U] == 0xFFU,
				  "interlaced AGA uses beam-captured 44..243 window, not final DIW");
	}
}

int main ()
{
	static uint8_t indices[320U * 512U];
	static uint32_t palette[256U];
	static uint32_t argb[320U * 512U];
	static uint32_t rowPalettes[512U * 256U];

	if (!RenderPattern (false, indices, palette, argb, false, 7U,
			    rowPalettes)) return 1;
	const unsigned activePixel = 56U * 320U;
	if (!Check (indices[activePixel] == 37U,
		    "ECS BPU=7 remains six planes and EHB index 37")) return 2;
	if (!Check (argb[activePixel] == 0xFF7F0055U,
		    "six-plane ECS EHB color remains unchanged")) return 3;
	if (!Check (rowPalettes[56U * 256U + 5U] == 0xFFFF00AAU,
		    "indexed output exposes the raster-row ECS palette")) return 24;

	if (!RenderPattern (false, indices, palette, argb, false, 1U)) return 26;
	if (!Check (indices[activePixel] == 1U && indices[activePixel + 1U] == 0U,
		    "packed one-plane ECS pixels preserve left-to-right bit order")) return 27;
	if (!RenderPattern (true, indices, palette, argb, false, 2U)) return 28;
	if (!Check (indices[activePixel] == 1U && indices[activePixel + 1U] == 0U,
		    "packed two-plane AGA pixels preserve bitplane significance")) return 29;
	if (!RenderPattern (false, indices, palette, argb, false, 3U)) return 30;
	if (!Check (indices[activePixel] == 5U && indices[activePixel + 1U] == 0U,
		    "packed three-plane ECS pixels preserve bitplane significance")) return 31;
	if (!RenderPattern (true, indices, palette, argb, false, 4U)) return 32;
	if (!Check (indices[activePixel] == 5U && indices[activePixel + 1U] == 0U,
		    "packed four-plane AGA pixels preserve bitplane significance")) return 33;

	if (!RenderPattern (true, indices, palette, argb, false, 7U,
			    rowPalettes)) return 4;
	if (!Check (indices[activePixel] == 0xA5U,
		    "AGA BPU=7 combines all eight bitplanes")) return 5;
	if (!Check (palette[0xA5U] == 0xFFFF00AAU,
		    "8-plane palette index resolves through AGA bank/LOCT palette")) return 6;
	if (!Check (argb[activePixel] == 0xFFFF00AAU,
		    "ARGB scanout resolves 8-plane pixel through AGA palette")) return 7;
	if (!Check (rowPalettes[56U * 256U + 0xA5U] == 0xFFFF00AAU,
		    "indexed output exposes the raster-row AGA palette")) return 25;

	// ECS has three planes per playfield and retains PF2's palette base of 8.
	if (!RenderPattern (false, indices, palette, argb, true, 6U)) return 8;
	if (!Check (indices[activePixel] == 12U,
		    "six-plane ECS dual playfield retains PF2 color index 8+4")) return 9;
	if (!Check (argb[activePixel] == 0xFF334455U,
		    "six-plane ECS dual playfield selects PF2 color register")) return 10;

	// AGA adds a fourth plane to each playfield; PF2 therefore starts at 16.
	if (!RenderPattern (true, indices, palette, argb, true, 7U)) return 11;
	if (!Check (indices[activePixel] == 28U,
		    "eight-plane AGA dual playfield uses PF2 palette base 16")) return 12;
	if (!Check (palette[28U] == 0xFF334455U,
		    "AGA dual-playfield index selects the banked AGA color")) return 13;
	if (!Check (argb[activePixel] == 0xFF334455U,
		    "ARGB AGA dual-playfield output selects PF2 palette color")) return 14;

	if (!RenderHAM8 (indices, palette, argb)) return 15;
	const unsigned hamPixels[] = {0U, 1U, 2U, 3U, 15U, 16U};
	const uint8_t hamCodes[] = {0x05U, 0xBFU, 0xC0U, 0x7FU, 0x40U, 0xFFU};
	const uint32_t hamColors[] = {0xFF112233U, 0xFFFF2233U, 0xFFFF0033U,
				       0xFFFF00FFU, 0xFFFF0000U, 0xFFFFFF00U};
	for (unsigned i = 0; i < sizeof hamPixels / sizeof hamPixels[0]; ++i)
	{
		if (!Check (indices[activePixel + hamPixels[i]] == hamCodes[i],
			    "indexed HAM8 stream retains each 8-bit command")) return 16;
		if (argb[activePixel + hamPixels[i]] != hamColors[i])
		{
			fprintf (stderr, "FAIL: HAM8 x=%u got=%08X expected=%08X\n",
				hamPixels[i], argb[activePixel + hamPixels[i]], hamColors[i]);
			return 17;
		}
	}
	if (!Check ((palette[255U] >> 24) == 0xFDU,
		    "indexed HAM8 output identifies HAM8 command pixels")) return 18;

	if (!RenderHAM6 (indices, palette, argb)) return 19;
	const uint8_t ham6Codes[] = {0x05U, 0x2FU, 0x30U, 0x1FU, 0x10U, 0x3FU};
	for (unsigned i = 0; i < sizeof hamPixels / sizeof hamPixels[0]; ++i)
	{
		if (!Check (indices[activePixel + hamPixels[i]] == ham6Codes[i],
			    "ECS HAM6 scanout retains six-bit command code")) return 20;
	}
	const uint32_t ham6Colors[] = {0xFF112233U, 0xFFFF2233U, 0xFFFF0033U,
					0xFFFF00FFU, 0xFFFF0000U, 0xFFFFFF00U};
	for (unsigned i = 0; i < sizeof hamPixels / sizeof hamPixels[0]; ++i)
		if (!Check (argb[activePixel + hamPixels[i]] == ham6Colors[i],
			    "ECS HAM6 direct/modify colors remain unchanged")) return 21;
	if (!Check ((palette[63U] >> 24) == 0xFEU,
		    "ECS HAM6 retains its indexed transport marker")) return 22;
	if (!RenderInterlacedCapturedAGA (indices, palette)) return 23;
	puts ("AGA indexed, dual-playfield and HAM8 scanout; ECS compatibility verified");
	return 0;
}
