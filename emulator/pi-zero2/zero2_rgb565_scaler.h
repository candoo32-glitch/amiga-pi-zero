#ifndef AMIGA_ZERO2_RGB565_SCALER_H
#define AMIGA_ZERO2_RGB565_SCALER_H

#include <stdint.h>

namespace amiga_zero2
{
static const unsigned SourceWidth = 320U;
static const unsigned SourceHeight = 512U;
static const unsigned OutputWidth = 1440U;
static const unsigned OutputHeight = 1080U;

// Nearest-neighbor mapping used by the existing HDMI path: x=floor(x*320/1440),
// y=activeTop+floor(y*activeHeight/1080). This routine has no Circle, machine,
// framebuffer, or synchronization dependencies and writes a complete 4:3 image.
inline void ScaleRGB565 (const uint16_t *source, uint16_t *output,
			 unsigned activeTop, unsigned activeHeight)
{
	if (!source || !output) return;
	if (activeTop >= SourceHeight || activeHeight == 0U
	    || activeHeight > SourceHeight - activeTop)
	{
		activeTop = 0U;
		activeHeight = SourceHeight;
	}

	unsigned sourceY = activeTop;
	unsigned yRemainder = 0U;
	for (unsigned y = 0; y < OutputHeight; ++y)
	{
		const uint16_t *sourceRow = source + sourceY * SourceWidth;
		uint16_t *outputRow = output + y * OutputWidth;
		unsigned outputX = 0U;
		unsigned repeatRemainder = 160U; // ceil(1440/320) boundary phase
		for (unsigned x = 0; x < SourceWidth; ++x)
		{
			unsigned repeats = 4U;
			repeatRemainder += 160U;
			if (repeatRemainder >= 320U)
			{
				repeatRemainder -= 320U;
				++repeats;
			}
			uint16_t pixel = sourceRow[x];
			while (repeats--)
				outputRow[outputX++] = pixel;
		}

		yRemainder += activeHeight;
		while (yRemainder >= OutputHeight)
		{
			yRemainder -= OutputHeight;
			++sourceY;
		}
	}
}
}

#endif
