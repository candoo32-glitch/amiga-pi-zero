#ifndef AMIGA_ADF_IMAGE_H
#define AMIGA_ADF_IMAGE_H

#include <stddef.h>
#include <stdint.h>

namespace amiga
{

// Sector-image view and standard double-density Amiga MFM track formatter.
// The mounted image remains owned by the caller for the lifetime of this view.
class ADFImage
{
public:
	static const size_t DDImageBytes = 901120U;
	static const unsigned SectorsPerTrack = 11U;
	static const unsigned TrackCount = 160U;
	static const unsigned RawTrackWords = 6400U;

	ADFImage () : m_Image (0), m_Length (0) {}

	bool Mount (const void *image, size_t length);
	void Eject () { m_Image = 0; m_Length = 0; }
	bool IsMounted () const { return m_Image != 0; }
	const uint8_t *ReadSector (unsigned track, unsigned sector) const;
	// Writes a circular-read-ready track as 16-bit MFM words in bus order.
	// Standard tracks contain the 11 Amiga sectors followed by a zero gap.
	bool EncodeTrack (unsigned track, uint16_t *destination,
			  size_t capacityWords) const;

private:
	const uint8_t *m_Image;
	size_t m_Length;
};

} // namespace amiga

#endif
