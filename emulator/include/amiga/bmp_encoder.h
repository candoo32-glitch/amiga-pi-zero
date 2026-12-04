#ifndef AMIGA_BMP_ENCODER_H
#define AMIGA_BMP_ENCODER_H

#include <stddef.h>
#include <stdint.h>

namespace amiga
{

// Size and encode a Windows 3.x 24-bit uncompressed BMP from ARGB8888 pixels.
// The output is bottom-up BGR with four-byte row alignment, as required by BMP.
size_t BMP24EncodedSize (unsigned width, unsigned height);
bool EncodeBMP24 (const uint32_t *argb, unsigned width, unsigned height,
		  void *destination, size_t capacity, size_t *written);

} // namespace amiga

#endif
