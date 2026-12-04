#include "amiga/adf_image.h"

#include <stdio.h>
#include <string.h>
#include <vector>

namespace
{
uint32_t EncodedLong (const uint16_t *track, unsigned word)
{
	return (static_cast<uint32_t> (track[word]) << 16) | track[word + 1U];
}

uint32_t ReadSparseLong (const uint16_t *track, unsigned *word)
{
	uint32_t result = EncodedLong (track, *word) & 0x55555555U;
	*word += 2U;
	return result;
}

uint32_t DecodeOddEven (uint32_t odd, uint32_t even)
{
	return ((odd & 0x55555555U) << 1) | (even & 0x55555555U);
}
}

int main ()
{
	std::vector<uint8_t> image (amiga::ADFImage::DDImageBytes);
	for (size_t i = 0; i < image.size (); ++i)
		image[i] = static_cast<uint8_t> ((i * 37U + i / 251U) & 0xFFU);
	amiga::ADFImage adf;
	if (!adf.Mount (image.data (), image.size ())) return 1;
	std::vector<uint16_t> track (amiga::ADFImage::RawTrackWords);
	if (!adf.EncodeTrack (0, track.data (), track.size ())) return 2;
	if (track[2] != 0x4489U || track[3] != 0x4489U) return 3;

	unsigned word = 4U;
	uint32_t infoOdd = ReadSparseLong (track.data (), &word);
	uint32_t infoEven = ReadSparseLong (track.data (), &word);
	uint32_t info = DecodeOddEven (infoOdd, infoEven);
	if (info != 0xFF00000BU) return 4;
	uint32_t headerChecksum = infoOdd ^ infoEven;
	for (unsigned i = 0; i < 8U; ++i)
	{
		uint32_t label = ReadSparseLong (track.data (), &word);
		if (label != 0U) return 5;
		headerChecksum ^= label;
	}
	uint32_t headerOdd = ReadSparseLong (track.data (), &word);
	uint32_t headerEven = ReadSparseLong (track.data (), &word);
	if ((headerChecksum ^ DecodeOddEven (headerOdd, headerEven)) != 0U)
		return 6;
	uint32_t dataOdd = ReadSparseLong (track.data (), &word);
	uint32_t dataEven = ReadSparseLong (track.data (), &word);
	uint32_t dataChecksum = DecodeOddEven (dataOdd, dataEven);
	uint32_t oddData[128];
	uint32_t evenData[128];
	for (unsigned i = 0; i < 128U; ++i)
	{
		oddData[i] = ReadSparseLong (track.data (), &word);
	}
	for (unsigned i = 0; i < 128U; ++i)
	{
		evenData[i] = ReadSparseLong (track.data (), &word);
	}
	for (unsigned i = 0; i < 128U; ++i)
	{
		uint32_t decoded = DecodeOddEven (oddData[i], evenData[i]);
		const uint8_t *expected = image.data () + i * 4U;
		uint32_t expectedLong = (static_cast<uint32_t> (expected[0]) << 24)
			| (static_cast<uint32_t> (expected[1]) << 16)
			| (static_cast<uint32_t> (expected[2]) << 8) | expected[3];
		if (decoded != expectedLong) return 7;
		dataChecksum ^= oddData[i] ^ evenData[i];
	}
	if (dataChecksum != 0U) return 8;
	puts ("Amiga DD track odd/even data and checksums verified");
	return 0;
}
