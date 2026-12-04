#include "amiga/bmp_encoder.h"

#include <string.h>

namespace amiga
{
namespace
{
void WriteLE16 (uint8_t *destination, uint16_t value)
{
	destination[0] = static_cast<uint8_t> (value);
	destination[1] = static_cast<uint8_t> (value >> 8);
}

void WriteLE32 (uint8_t *destination, uint32_t value)
{
	destination[0] = static_cast<uint8_t> (value);
	destination[1] = static_cast<uint8_t> (value >> 8);
	destination[2] = static_cast<uint8_t> (value >> 16);
	destination[3] = static_cast<uint8_t> (value >> 24);
}
}

size_t BMP24EncodedSize (unsigned width, unsigned height)
{
	if (width == 0 || height == 0)
	{
		return 0;
	}
	uint64_t rowBytes = (static_cast<uint64_t> (width) * 3U + 3U) & ~3ULL;
	uint64_t fileBytes = 54U + rowBytes * height;
	return fileBytes <= 0xFFFFFFFFULL ? static_cast<size_t> (fileBytes) : 0;
}

bool EncodeBMP24 (const uint32_t *argb, unsigned width, unsigned height,
		  void *destination, size_t capacity, size_t *written)
{
	if (written) *written = 0;
	size_t fileBytes = BMP24EncodedSize (width, height);
	if (argb == 0 || destination == 0 || written == 0 || fileBytes == 0
	    || capacity < fileBytes)
	{
		return false;
	}

	uint8_t *output = static_cast<uint8_t *> (destination);
	memset (output, 0, 54);
	output[0] = 'B';
	output[1] = 'M';
	WriteLE32 (output + 2, static_cast<uint32_t> (fileBytes));
	WriteLE32 (output + 10, 54U);
	WriteLE32 (output + 14, 40U);
	WriteLE32 (output + 18, width);
	WriteLE32 (output + 22, height);
	WriteLE16 (output + 26, 1U);
	WriteLE16 (output + 28, 24U);
	WriteLE32 (output + 34, static_cast<uint32_t> (fileBytes - 54U));
	WriteLE32 (output + 38, 2835U); // 72 DPI
	WriteLE32 (output + 42, 2835U);

	const size_t rowBytes = (static_cast<size_t> (width) * 3U + 3U) & ~size_t (3U);
	for (unsigned y = 0; y < height; ++y)
	{
		uint8_t *row = output + 54U + static_cast<size_t> (height - 1U - y) * rowBytes;
		const uint32_t *source = argb + static_cast<size_t> (y) * width;
		for (unsigned x = 0; x < width; ++x)
		{
			uint32_t pixel = source[x];
			row[x * 3U] = static_cast<uint8_t> (pixel);
			row[x * 3U + 1U] = static_cast<uint8_t> (pixel >> 8);
			row[x * 3U + 2U] = static_cast<uint8_t> (pixel >> 16);
		}
		memset (row + static_cast<size_t> (width) * 3U, 0,
			rowBytes - static_cast<size_t> (width) * 3U);
	}

	*written = fileBytes;
	return true;
}

} // namespace amiga
