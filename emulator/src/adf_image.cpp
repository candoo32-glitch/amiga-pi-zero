#include "amiga/adf_image.h"

namespace amiga
{
namespace
{
class TrackWriter
{
public:
	TrackWriter (uint16_t *words, size_t capacity)
	:
		m_Words (words), m_Capacity (capacity), m_Count (0), m_PreviousRaw (0)
	{
	}

	bool EmitRaw (uint32_t raw)
	{
		// The previous data bit suppresses the clock bit at this word boundary.
		uint32_t encoded = raw & ~(m_PreviousRaw << 31);
		if (!PushWord (static_cast<uint16_t> (encoded >> 16))
		    || !PushWord (static_cast<uint16_t> (encoded)))
			return false;
		m_PreviousRaw = raw;
		return true;
	}

	bool EmitLong (uint32_t data)
	{
		uint32_t encoded = data & 0x55555555U;
		encoded |= (~((data >> 2) | data) & 0x55555555U) << 1;
		return EmitRaw (encoded);
	}

	size_t Count () const { return m_Count; }

private:
	bool PushWord (uint16_t word)
	{
		if (m_Count >= m_Capacity) return false;
		m_Words[m_Count++] = word;
		return true;
	}

	uint16_t *m_Words;
	size_t m_Capacity;
	size_t m_Count;
	uint32_t m_PreviousRaw;
};

uint32_t ReadBE32 (const uint8_t *p)
{
	return (static_cast<uint32_t> (p[0]) << 24)
		| (static_cast<uint32_t> (p[1]) << 16)
		| (static_cast<uint32_t> (p[2]) << 8) | p[3];
}

bool EmitSector (TrackWriter *writer, const uint8_t *data,
		 unsigned track, unsigned sector)
{
	// One gap longword, the two raw $4489 sync words, then the Amiga header.
	if (!writer->EmitLong (0)
	    || !writer->EmitRaw (0x44894489U)) return false;
	uint32_t info = (0xFFU << 24) | (track << 16)
		| (sector << 8) | (ADFImage::SectorsPerTrack - sector);
	const uint32_t oddMask = (info >> 1) & 0x55555555U;
	const uint32_t evenMask = info & 0x55555555U;
	if (!writer->EmitLong (oddMask) || !writer->EmitLong (evenMask))
		return false;
	for (unsigned labelLong = 0; labelLong < 8U; ++labelLong)
		if (!writer->EmitLong (0)) return false;
	// AmigaDOS XORs the encoded odd/even longs, rather than the reconstructed
	// source longwords. This is the checksum domain consumed by trackdisk.
	uint32_t headerChecksum = oddMask ^ evenMask;
	if (!writer->EmitLong ((headerChecksum >> 1) & 0x55555555U)
	    || !writer->EmitLong (headerChecksum & 0x55555555U))
		return false;

	uint32_t dataChecksum = 0;
	for (unsigned i = 0; i < 128U; ++i)
	{
		uint32_t value = ReadBE32 (data + i * 4U);
		dataChecksum ^= ((value >> 1) & 0x55555555U)
			^ (value & 0x55555555U);
	}
	if (!writer->EmitLong ((dataChecksum >> 1) & 0x55555555U)
	    || !writer->EmitLong (dataChecksum & 0x55555555U))
		return false;

	// Odd/even encoded data is laid out in two 128-longword blocks.
	for (unsigned i = 0; i < 128U; ++i)
		if (!writer->EmitLong ((ReadBE32 (data + i * 4U) >> 1)
				       & 0x55555555U)) return false;
	for (unsigned i = 0; i < 128U; ++i)
		if (!writer->EmitLong (ReadBE32 (data + i * 4U)
				       & 0x55555555U)) return false;
	return true;
}
}

bool ADFImage::Mount (const void *image, size_t length)
{
	if (image == 0 || length != DDImageBytes)
	{
		Eject ();
		return false;
	}
	m_Image = static_cast<const uint8_t *> (image);
	m_Length = length;
	return true;
}

const uint8_t *ADFImage::ReadSector (unsigned track, unsigned sector) const
{
	if (!m_Image || m_Length != DDImageBytes || track >= TrackCount
	    || sector >= SectorsPerTrack)
		return 0;
	size_t offset = (static_cast<size_t> (track) * SectorsPerTrack + sector) * 512U;
	return m_Image + offset;
}

bool ADFImage::EncodeTrack (unsigned track, uint16_t *destination,
			    size_t capacityWords) const
{
	if (!m_Image || track >= TrackCount || destination == 0
	    || capacityWords < RawTrackWords)
		return false;
	TrackWriter writer (destination, capacityWords);
	for (unsigned sector = 0; sector < SectorsPerTrack; ++sector)
	{
		if (!EmitSector (&writer, ReadSector (track, sector), track, sector))
			return false;
	}
	while (writer.Count () < RawTrackWords)
		if (!writer.EmitLong (0)) return false;
	return writer.Count () == RawTrackWords;
}

} // namespace amiga
