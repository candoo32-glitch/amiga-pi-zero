#include "amiga/ecs_chipset.h"

#include <string.h>

namespace amiga
{
namespace
{
const unsigned RegDMACONR = 0x002 / 2;
const unsigned RegVPOSR = 0x004 / 2;
const unsigned RegVHPOSR = 0x006 / 2;
const unsigned RegDENISEID = 0x07C / 2;
const unsigned RegJOY0DAT = 0x00A / 2;
const unsigned RegJOY1DAT = 0x00C / 2;
const unsigned RegPOTGOR = 0x016 / 2;
const unsigned RegSERDATR = 0x018 / 2;
const unsigned RegDSKBYTR = 0x01A / 2;
const unsigned RegDSKPTH = 0x020 / 2;
const unsigned RegDSKPTL = 0x022 / 2;
const unsigned RegDSKLEN = 0x024 / 2;
const unsigned RegADKCONR = 0x010 / 2;
const unsigned RegINTENAR = 0x01C / 2;
const unsigned RegINTREQR = 0x01E / 2;
const unsigned RegDMACON = 0x096 / 2;
const unsigned RegCOP1LCH = 0x080 / 2;
const unsigned RegCOP2LCH = 0x084 / 2;
const unsigned RegCOPJMP1 = 0x088 / 2;
const unsigned RegCOPJMP2 = 0x08A / 2;
const unsigned RegDIWSTRT = 0x08E / 2;
const unsigned RegDIWSTOP = 0x090 / 2;
const unsigned RegDDFSTRT = 0x092 / 2;
const unsigned RegDDFSTOP = 0x094 / 2;
const unsigned RegBLTCON0 = 0x040 / 2;
const unsigned RegBLTCON1 = 0x042 / 2;
const unsigned RegBLTCON0L = 0x05A / 2;
const unsigned RegBLTAPTH = 0x050 / 2;
const unsigned RegBLTAPTL = 0x052 / 2;
const unsigned RegBLTAFWM = 0x044 / 2;
const unsigned RegBLTALWM = 0x046 / 2;
const unsigned RegBLTCMOD = 0x060 / 2;
const unsigned RegBLTBMOD = 0x062 / 2;
const unsigned RegBLTAMOD = 0x064 / 2;
const unsigned RegBLTDMOD = 0x066 / 2;
const unsigned RegBLTSIZE = 0x058 / 2;
const unsigned RegBLTSIZV = 0x05C / 2;
const unsigned RegBLTSIZH = 0x05E / 2;
const unsigned RegINTENA = 0x09A / 2;
const unsigned RegINTREQ = 0x09C / 2;
const unsigned RegADKCON = 0x09E / 2;
const unsigned RegDSKSYNC = 0x07E / 2;
const unsigned RegBPLCON0 = 0x100 / 2;
const unsigned RegBPLCON1 = 0x102 / 2;
const unsigned RegBPLCON2 = 0x104 / 2;
const unsigned RegBPLCON3 = 0x106 / 2;
const unsigned RegFMODE = 0x1FC / 2;
const unsigned RegBPL1MOD = 0x108 / 2;
const unsigned RegBPL2MOD = 0x10A / 2;
const unsigned RegColor00 = 0x180 / 2;
const unsigned RegBPL1PTH = 0x0E0 / 2;
const unsigned RegSPR0PTH = 0x120 / 2;
const unsigned RegAUD0LCH = 0x0A0 / 2;
const unsigned RegDmaMaster = 1U << 9;
const unsigned RegDmaDisk = 1U << 4;
const unsigned RegDmaBitplanes = 1U << 8;
const unsigned RegDmaSprites = 1U << 5;
const unsigned RegDmaCopper = 1U << 7;
const unsigned RegDmaBlitter = 1U << 6;
const unsigned CIAICR = 13;
// Amiga DD drives report DSKRDY* only after their spindle reaches speed.
// Half a second is a practical 3.5-inch drive spin-up approximation.
const uint32_t DiskMotorSpinupCpuCycles = 3545000U;
// Short /MTR pulses do not stop a real floppy spindle instantly. Allow two
// seconds off before discarding spin-up and rotational phase.
const uint32_t DiskMotorCoastCpuCycles = 14180000U;

// Expand four adjacent bits into four byte lanes. Combining these small
// cached lookups decodes low-resolution 1–4-plane pixels four at a time.
uint32_t PlaneNibblePixels[16];
uint32_t Plane2NibblePixels[256];
bool PlaneNibblePixelsReady;

void InitializePlaneNibblePixels ()
{
	if (PlaneNibblePixelsReady) return;
	for (unsigned nibble = 0; nibble < 16U; ++nibble)
	{
		uint32_t pixels = 0;
		for (unsigned bit = 0; bit < 4U; ++bit)
		{
			unsigned value = (nibble >> (3U - bit)) & 1U;
			pixels |= static_cast<uint32_t> (value) << (bit * 8U);
		}
		PlaneNibblePixels[nibble] = pixels;
	}
	for (unsigned planes = 0; planes < 256U; ++planes)
	{
		unsigned plane0 = planes & 15U;
		unsigned plane1 = planes >> 4;
		uint32_t pixels = 0U;
		for (unsigned bit = 0; bit < 4U; ++bit)
		{
			unsigned shift = 3U - bit;
			unsigned value = ((plane0 >> shift) & 1U)
				| (((plane1 >> shift) & 1U) << 1);
			pixels |= static_cast<uint32_t> (value) << (bit * 8U);
		}
		Plane2NibblePixels[planes] = pixels;
	}
	PlaneNibblePixelsReady = true;
}

struct TPlayfieldPixel
{
	uint8_t index;
	uint8_t paletteIndex;
	uint8_t priority;
	bool halfBright;
};

uint16_t ReadScrolledPlaneWord (const MemoryBus &bus, uint32_t pointer,
				unsigned wordIndex, unsigned delay)
{
	uint32_t address = (pointer + wordIndex * 2U) & 0x00FFFFFFU;
	uint16_t current = bus.Read16 (address);
	if (delay == 0U) return current;
	if (wordIndex == 0U) return static_cast<uint16_t> (current >> delay);
	uint16_t previous = bus.Read16 ((address - 2U) & 0x00FFFFFFU);
	return static_cast<uint16_t> ((previous << (16U - delay))
		| (current >> delay));
}

uint16_t ReadScrolledPlaneWord (const uint16_t *words,
				unsigned wordIndex, unsigned delay)
{
	uint16_t current = words[wordIndex];
	if (delay == 0U || wordIndex == 0U)
		return static_cast<uint16_t> (current >> delay);
	return static_cast<uint16_t> ((words[wordIndex - 1U] << (16U - delay))
		| (current >> delay));
}

bool MapSourcePixel (unsigned sourceX, unsigned sourceWidth,
		     unsigned outputWidth, unsigned *outputX)
{
	if (sourceWidth == 0U || outputWidth == 0U || outputX == 0
	    || sourceX >= sourceWidth) return false;
	if (outputWidth >= sourceWidth)
	{
		*outputX = sourceX;
		return true;
	}
	// High-resolution ECS scanout is commonly reduced from 640 to 320
	// pixels. The center-sample formula below selects source pixels 1, 3,
	// 5, ... in that exact 2:1 case; avoid two 64-bit divisions for each
	// source pixel in this renderer hot path.
	if (sourceWidth == outputWidth * 2U)
	{
		if ((sourceX & 1U) == 0U) return false;
		*outputX = sourceX >> 1;
		return true;
	}
	unsigned mapped = static_cast<unsigned> (
		((static_cast<uint64_t> (sourceX) * 2U + 1U) * outputWidth)
		/ (static_cast<uint64_t> (sourceWidth) * 2U));
	unsigned sampledSource = static_cast<unsigned> (
		((static_cast<uint64_t> (mapped) * 2U + 1U) * sourceWidth)
		/ (static_cast<uint64_t> (outputWidth) * 2U));
	if (sourceX != sampledSource) return false;
	*outputX = mapped;
	return true;
}

unsigned GetBitplaneCount (uint16_t control, bool agaEnabled)
{
	unsigned planes = (control >> 12) & 7U;
	// BPU=7 selects eight planes only when Lisa semantics are enabled.
	if (planes == 7U) return agaEnabled ? 8U : 6U;
	return planes;
}

struct TDisplayGeometry
{
	unsigned sourceWidth;
	unsigned drawWidth;
	unsigned originX;
	unsigned originY;
	unsigned displayFirstLine;
	unsigned sourceLineOffset;
	unsigned lineCount;
	unsigned rowScale;
	unsigned fetchWords;
	unsigned firstFetchWord;
};

unsigned GetBitplaneFetchWords (const uint16_t *registers, bool hires)
{
	unsigned ddfStart = registers[RegDDFSTRT] & 0x00FCU;
	unsigned ddfStop = registers[RegDDFSTOP] & 0x00FCU;
	if (ddfStop < ddfStart) ddfStop += 0x0100U;
	unsigned distance = ddfStop - ddfStart;
	return hires ? 2U + distance / 4U : 1U + distance / 8U;
}

// Lisa's FMODE changes how many 16-bit payload words each bitplane fetch
// transfers and how far the bitplane pointer advances. Keep the renderer's
// packed-word count independent from the DMA address stride. ECS ignores
// FMODE and retains the original 16-bit fetch behavior.
unsigned GetBitplaneWordsPerFetch (const uint16_t *registers,
				   bool agaEnabled)
{
	return agaEnabled && (registers[RegFMODE] & 1U) ? 2U : 1U;
}

unsigned GetBitplaneFetchStride (const uint16_t *registers,
				 bool agaEnabled)
{
	if (!agaEnabled) return 2U;
	const bool bpl32 = (registers[RegFMODE] & 1U) != 0U;
	const bool bplagem = (registers[RegFMODE] & 2U) != 0U;
	if (bpl32) return bplagem ? 8U : 4U;
	return bplagem ? 4U : 2U;
}

unsigned GetBitplaneFetchBytes (const uint16_t *registers,
				bool agaEnabled, unsigned payloadWords)
{
	const unsigned wordsPerFetch = GetBitplaneWordsPerFetch (
		registers, agaEnabled);
	const unsigned fetches = (payloadWords + wordsPerFetch - 1U)
		/ wordsPerFetch;
	return fetches * GetBitplaneFetchStride (registers, agaEnabled);
}

TDisplayGeometry GetDisplayGeometry (const uint16_t *registers,
				     VideoStandard standard,
				     bool hires, unsigned width,
				     unsigned height)
{
	TDisplayGeometry result;
	result.sourceWidth = hires ? 640U : 320U;
	result.drawWidth = width < result.sourceWidth ? width : result.sourceWidth;
	result.originX = width > result.sourceWidth
		? (width - result.sourceWidth) / 2U : 0U;

	unsigned first = (registers[RegDIWSTRT] >> 8) & 0xFFU;
	unsigned stop = (registers[RegDIWSTOP] >> 8) & 0xFFU;
	if (stop <= first) stop += 256U;
	unsigned rasterLines = standard == VideoStandard::PAL ? 312U : 262U;
	if (first >= rasterLines) first = rasterLines - 1U;
	result.lineCount = stop - first;
	if (result.lineCount > rasterLines - first)
		result.lineCount = rasterLines - first;
	result.sourceLineOffset = 0;
	if (registers[RegBPLCON0] & 0x0004U)
	{
		// Interlaced input has two fields for every displayed source line.
		// Always weave onto separate output rows; when the full field is taller
		// than the surface, crop equally from its top and bottom instead of
		// drawing both parities over the same rows.
		result.rowScale = height >= 2U ? 2U : 1U;
		unsigned maxFieldLines = height / result.rowScale;
		if (result.lineCount > maxFieldLines)
		{
			result.sourceLineOffset = (result.lineCount - maxFieldLines) / 2U;
			first += result.sourceLineOffset;
			result.lineCount = maxFieldLines;
		}
	}
	else
	{
		if (result.lineCount > height) result.lineCount = height;
		result.rowScale = height >= result.lineCount * 2U ? 2U : 1U;
	}
	unsigned progressiveLines = result.lineCount * result.rowScale;
	if (progressiveLines > height) progressiveLines = height;
	result.originY = height > progressiveLines
		? (height - progressiveLines) / 2U : 0U;
	result.displayFirstLine = first;

	result.fetchWords = GetBitplaneFetchWords (registers, hires);
	unsigned visibleWords = result.sourceWidth / 16U;
	// Keep malformed or unset timing registers from causing an unbounded read.
	if (result.fetchWords < visibleWords) result.fetchWords = visibleWords;
	if (result.fetchWords > 64U) result.fetchWords = 64U;
	unsigned extraWords = result.fetchWords - visibleWords;
	// ECS high resolution uses two extra words for horizontal scrolling, one
	// on each side; low resolution uses its extra word at the right edge.
	result.firstFetchWord = hires ? extraWords / 2U : 0U;
	return result;
}

bool UseCapturedBitplaneLines (TDisplayGeometry *geometry,
			      const uint8_t *lineWordCount,
			      VideoStandard standard,
			      unsigned height)
{
	if (geometry == 0 || lineWordCount == 0 || height < 2U)
		return false;

	const unsigned rasterLines = standard == VideoStandard::PAL ? 312U : 262U;
	unsigned first = rasterLines;
	unsigned last = 0;
	for (unsigned line = 0; line < rasterLines; ++line)
	{
		if (lineWordCount[line] == 0U) continue;
		if (first == rasterLines) first = line;
		last = line;
	}
	if (first == rasterLines) return false;

	// The copper can move DIWSTRT/DIWSTOP during the frame. The final register
	// values do not describe the lines whose bitplane DMA actually ran. Use the
	// captured DMA extent; each line's snapshot still controls its own planes,
	// fetch window and palette. Crop only when doubled output would not fit.
	unsigned lineCount = last - first + 1U;
	const unsigned doubledLineLimit = height / 2U;
	geometry->rowScale = 2U;
	if (lineCount > doubledLineLimit)
	{
		geometry->sourceLineOffset = (lineCount - doubledLineLimit) / 2U;
		first += geometry->sourceLineOffset;
		lineCount = doubledLineLimit;
	}
	geometry->displayFirstLine = first;
	geometry->lineCount = lineCount;
	geometry->originY = (height - lineCount * 2U) / 2U;
	return true;
}

void SkipBitplaneLines (uint32_t pointers[8], unsigned planeCount,
			unsigned lineBytes, int16_t oddModulo,
			int16_t evenModulo, unsigned lines)
{
	for (unsigned plane = 0; plane < planeCount; ++plane)
	{
		int16_t modulo = (plane & 1U) ? evenModulo : oddModulo;
		pointers[plane] = static_cast<uint32_t> (pointers[plane]
			+ lines * (lineBytes + modulo)) & 0x00FFFFFFU;
	}
}

TPlayfieldPixel DecodePlayfieldPixel (const uint16_t *planeWords,
					      unsigned planeCount,
					      unsigned pixel,
					      uint16_t bplcon0,
					      uint16_t bplcon2,
					      bool agaEnabled)
{
	TPlayfieldPixel result = {0, 0, 0, false};
	const bool dualPlayfield = (bplcon0 & (1U << 10)) != 0
		&& (bplcon0 & (1U << 11)) == 0;
	unsigned raw = 0;
	if (dualPlayfield)
	{
		unsigned pf1 = 0;
		unsigned pf2 = 0;
		unsigned planesPerPlayfield = planeCount / 2U;
		for (unsigned plane = 0; plane < planeCount && plane < 8U; ++plane)
		{
			unsigned value = (planeWords[plane] >> (15U - pixel)) & 1U;
			if ((plane & 1U) == 0) pf1 |= value << (plane / 2U);
			else pf2 |= value << (plane / 2U);
		}
		bool pf2InFront = (bplcon2 & (1U << 6)) != 0;
		bool usePF2 = pf2 != 0U && (pf1 == 0U || pf2InFront);
		if (pf1 != 0U || pf2 != 0U)
		{
			unsigned pf2Base = agaEnabled && planeCount == 8U
				? (1U << planesPerPlayfield) : 8U;
			raw = usePF2 ? pf2Base + pf2 : pf1;
			unsigned priority = usePF2 ? ((bplcon2 >> 3) & 7U)
				: (bplcon2 & 7U);
			result.priority = static_cast<uint8_t> (priority < 4U ? priority : 4U);
		}
	}
	else
	{
		for (unsigned plane = 0; plane < planeCount && plane < 8U; ++plane)
			raw |= ((planeWords[plane] >> (15U - pixel)) & 1U) << plane;
		unsigned priority = (bplcon2 >> 3) & 7U;
		result.priority = static_cast<uint8_t> (priority < 4U ? priority : 4U);
		result.halfBright = planeCount == 6U && raw >= 32U;
	}
	result.index = static_cast<uint8_t> (raw);
	result.paletteIndex = static_cast<uint8_t> (
		result.halfBright ? raw - 32U : raw);
	return result;
}

uint16_t DecodeHAM6Color (uint8_t code, uint16_t held,
			  const uint16_t *registers)
{
	const unsigned command = code >> 4;
	const uint16_t data = static_cast<uint16_t> (code & 15U);
	switch (command)
	{
	case 0: return registers[data] & 0x0FFFU;
	case 1: return static_cast<uint16_t> ((held & 0x0FF0U) | data); // blue
	case 2: return static_cast<uint16_t> ((held & 0x00FFU) | (data << 8)); // red
	default: return static_cast<uint16_t> ((held & 0x0F0FU) | (data << 4)); // green
	}
}

uint32_t DecodeHAM8Color (uint8_t code, uint32_t held,
			  const uint32_t *palette)
{
	const unsigned command = code >> 6;
	const uint8_t data = static_cast<uint8_t> (code & 0x3FU);
	const uint8_t component = static_cast<uint8_t> ((data << 2) | (data >> 4));
	switch (command)
	{
	case 0: return 0xFF000000U | (palette[data] & 0x00FFFFFFU);
	case 1: return (held & 0xFFFFFF00U) | component;	// blue
	case 2: return (held & 0xFF00FFFFU) | (static_cast<uint32_t> (component) << 16);	// red
	default: return (held & 0xFFFF00FFU) | (static_cast<uint32_t> (component) << 8);	// green
	}
}
}

ECSChipset::ECSChipset ()
:
	m_AgaEnabled (false),
	m_FloppyImage (0),
	m_DiskTrackBuffer (0),
	m_DiskPointer (0),
	m_DiskClockPhase (0),
	m_DiskPIOClockPhase (0),
	m_DiskLengthValue (0),
	m_DiskWordsRemaining (0),
	m_DiskSync (0x4489U),
	m_DiskStreamIndex (0),
	m_DiskPIOStreamIndex (0),
	m_DiskCylinder (0),
	m_DiskSide (0),
	m_DiskControlPins (0xFFU),
	m_DiskDataByte (0),
	m_DiskPIOHighByte (false),
	m_DiskMotorSpinupCycles (0),
	m_DiskMotorOffCycles (DiskMotorCoastCpuCycles),
	m_DiskDMAActive (false),
	m_DiskLengthArmed (false),
	m_DiskSyncSeen (false),
	m_DiskTrackValid (false),
	m_DiskDriveSelected (false),
	m_DiskMotorOn (false),
	m_DiskChanged (false),
	m_AudioReadIndex (0),
	m_AudioWriteIndex (0),
	m_AudioFrameCount (0),
	m_StreamAudioReadIndex (0),
	m_StreamAudioWriteIndex (0),
	m_StreamAudioFrameCount (0),
	m_AudioFramesProduced (0),
	m_AudioDMAActiveMask (0),
	m_Line (0),
	m_HPos (0),
	m_LinesPerFrame (312),
	m_LineParity (0),
	m_FieldParity (0),
	m_FrameCount (0),
	m_Standard (VideoStandard::NTSC),
	m_ARGBFieldSurfaceInterlaced (false),
	m_ARGBFieldSurfaceInitialized (false),
	m_IndexedFieldSurfaceInterlaced (false),
	m_IndexedFieldSurfaceInitialized (false),
	m_ARGBFieldSurfaceWidth (0),
	m_ARGBFieldSurfaceHeight (0),
	m_IndexedFieldSurfaceWidth (0),
	m_IndexedFieldSurfaceHeight (0)
{
	m_BitplaneLineAGAPalette = new uint32_t[312U * 256U];
	m_BitplaneLineWords = new uint16_t[312U * 8U * 65U];
	Reset (VideoStandard::NTSC);
}

ECSChipset::~ECSChipset ()
{
	delete [] m_DiskTrackBuffer;
	delete [] m_BitplaneLineWords;
	delete [] m_BitplaneLineAGAPalette;
}

void ECSChipset::SetFloppyImage (ADFImage *image)
{
	if (m_FloppyImage == image) return;
	delete [] m_DiskTrackBuffer;
	m_DiskTrackBuffer = 0;
	m_FloppyImage = image;
	m_DiskTrackValid = false;
	m_DiskDMAActive = false;
	m_DiskLengthArmed = false;
	m_DiskStreamIndex = 0;
	m_DiskPIOStreamIndex = 0;
	m_DiskPIOHighByte = false;
	m_DiskClockPhase = 0;
	m_DiskPIOClockPhase = 0;
	m_DiskCylinder = 0;
	m_DiskSide = 0;
	m_DiskControlPins = 0xFFU;
	m_DiskMotorSpinupCycles = 0;
	m_DiskMotorOffCycles = DiskMotorCoastCpuCycles;
	m_DiskDriveSelected = false;
	m_DiskMotorOn = false;
	m_DiskChanged = image != 0;
	if (m_FloppyImage != 0)
	{
		m_DiskTrackBuffer = new uint16_t[ADFImage::RawTrackWords];
		EncodeSelectedTrack ();
	}
	m_Registers[RegDSKBYTR] = 0;
	m_Registers[RegDSKLEN] = 0;
}

void ECSChipset::EncodeSelectedTrack ()
{
	if (m_FloppyImage == 0 || m_DiskTrackBuffer == 0)
	{
		m_DiskTrackValid = false;
		return;
	}
	unsigned track = static_cast<unsigned> (m_DiskCylinder) * 2U + m_DiskSide;
	m_DiskTrackValid = m_FloppyImage->EncodeTrack (track, m_DiskTrackBuffer,
		ADFImage::RawTrackWords);
}

	void ECSChipset::UpdateFloppyControl (uint8_t pins, bool detectStep)
{
	uint8_t previous = m_DiskControlPins;
	bool wasMotorOn = m_DiskMotorOn;
	bool wasDriveSelected = m_DiskDriveSelected;
	m_DiskControlPins = pins;
	// CIA-B PRB bit 3 is active-low /SEL0, and bit 7 is active-low /MTR.
	// Keep them separate: the ROM can select and step a drive before turning
	// its spindle on, including when clearing the disk-change latch.
	m_DiskDriveSelected = (pins & 0x08U) == 0U;
	m_DiskMotorOn = (pins & 0x80U) == 0U;
	if (!wasDriveSelected && m_DiskDriveSelected)
	{
		// Re-lock byte reads to the spindle's current angular position when the
		// drive is selected again after having spun while deselected.
		m_DiskPIOStreamIndex = m_DiskStreamIndex;
		m_DiskPIOHighByte = m_DiskClockPhase >= 57U;
		m_DiskPIOClockPhase = static_cast<uint8_t> (
			m_DiskClockPhase >= 57U ? m_DiskClockPhase - 57U
				: m_DiskClockPhase);
	}
	if (m_DiskMotorOn != wasMotorOn)
	{
		if (m_DiskMotorOn)
		{
			if (m_DiskMotorOffCycles >= DiskMotorCoastCpuCycles)
			{
				m_DiskMotorSpinupCycles = 0;
				m_DiskClockPhase = 0;
				m_DiskPIOClockPhase = 0;
				m_DiskStreamIndex = 0;
				m_DiskPIOStreamIndex = 0;
				m_DiskPIOHighByte = false;
			}
			m_DiskMotorOffCycles = 0;
		}
		else
			m_DiskMotorOffCycles = 0;
	}
	// CIA-B PB2 drives the active-low /SIDE line: high selects side 0,
	// low selects side 1.
	uint8_t side = (pins & 0x04U) ? 0U : 1U;
	if (side != m_DiskSide)
	{
		m_DiskSide = side;
		EncodeSelectedTrack ();
	}
	if (detectStep && (previous & 0x01U) && !(pins & 0x01U)
	    && m_DiskDriveSelected)
	{
		m_DiskChanged = false;
		if (pins & 0x02U)
		{
			if (m_DiskCylinder > 0U) --m_DiskCylinder;
		}
		else if (m_DiskCylinder < 79U)
			++m_DiskCylinder;
		EncodeSelectedTrack ();
	}
}

void ECSChipset::StartDiskDMA (uint16_t value)
{
	// DSKLEN must be written twice with the same DMA-enable value.
	if (!(value & 0x8000U))
	{
		m_DiskDMAActive = false;
		m_DiskLengthArmed = false;
		m_DiskWordsRemaining = 0;
		m_DiskSyncSeen = false;
		return;
	}
	if (!m_DiskLengthArmed || m_DiskLengthValue != value)
	{
		m_DiskLengthValue = value;
		m_DiskLengthArmed = true;
		return;
	}
	m_DiskLengthArmed = false;
	// This pass implements read DMA only. Bit 14 requests disk writes.
	if (value & 0x4000U)
	{
		m_DiskDMAActive = false;
		return;
	}
	m_DiskWordsRemaining = value & 0x3FFFU;
	m_DiskPointer = ((static_cast<uint32_t> (m_Registers[RegDSKPTH]) << 16)
		| m_Registers[RegDSKPTL]) & 0x00FFFFFEU;
	m_DiskSyncSeen = false;
	m_Registers[RegDSKBYTR] &= static_cast<uint16_t> (~(1U << 12));
	m_DiskDMAActive = m_DiskWordsRemaining != 0U && m_DiskTrackValid;
	if (m_DiskDMAActive) m_Registers[RegDSKBYTR] |= 1U << 14;
	else m_Registers[RegDSKBYTR] &= static_cast<uint16_t> (~(1U << 14));
}

void ECSChipset::StepDiskDMA (MemoryBus &bus)
{
	if (!m_DiskMotorOn
	    || m_DiskMotorSpinupCycles < DiskMotorSpinupCpuCycles
	    || !m_DiskTrackValid || !m_DiskTrackBuffer)
		return;
	uint16_t dma = m_Registers[RegDMACONR];
	uint16_t word = m_DiskTrackBuffer[m_DiskStreamIndex];
	if (m_DiskDriveSelected && m_DiskDMAActive
	    && (dma & (RegDmaMaster | RegDmaDisk))
		== (RegDmaMaster | RegDmaDisk))
	{
		m_DiskDataByte = static_cast<uint8_t> (word);
		bool syncMatch = word == m_DiskSync;
		if (syncMatch)
		{
			m_Registers[RegDSKBYTR] |= 1U << 12;
			m_Registers[RegINTREQR] |= 1U << 12; // DSKSYN
		}
		else
			m_Registers[RegDSKBYTR] &= static_cast<uint16_t> (~(1U << 12));
		if ((m_Registers[RegADKCONR] & (1U << 10)) && !m_DiskSyncSeen)
			m_DiskSyncSeen = syncMatch;
		else
		{
			// WORDSYNC gates DMA until the first matching delimiter. Once DMA
			// has started, later sync words are ordinary track data.
			bus.SetDiskDMAWrite (true);
			bus.Write16 (m_DiskPointer, word);
			bus.SetDiskDMAWrite (false);
			m_DiskPointer = (m_DiskPointer + 2U) & 0x00FFFFFEU;
			m_Registers[RegDSKPTH] = static_cast<uint16_t> (m_DiskPointer >> 16);
			m_Registers[RegDSKPTL] = static_cast<uint16_t> (m_DiskPointer);
			m_Registers[RegDSKBYTR] |= 1U << 15;
			if (--m_DiskWordsRemaining == 0U)
			{
				m_DiskDMAActive = false;
				m_Registers[RegDSKBYTR] &= static_cast<uint16_t> (~(1U << 14));
				m_Registers[RegINTREQR] |= 1U << 1; // DSKBLK
			}
		}
	}
}

void ECSChipset::StepDiskPIO ()
{
	if (!m_DiskDriveSelected || !m_DiskMotorOn || !m_DiskTrackValid
	    || m_DiskMotorSpinupCycles < DiskMotorSpinupCpuCycles
	    || !m_DiskTrackBuffer)
		return;

	uint16_t word = m_DiskTrackBuffer[m_DiskPIOStreamIndex];
	uint8_t value = m_DiskPIOHighByte
		? static_cast<uint8_t> (word) : static_cast<uint8_t> (word >> 8);
	m_DiskDataByte = value;
	m_Registers[RegDSKBYTR] |= 1U << 15; // DSKBYT: byte available to the CPU.
	if (!m_DiskPIOHighByte)
		m_Registers[RegDSKBYTR] &= static_cast<uint16_t> (~(1U << 12));

	if (m_DiskPIOHighByte)
	{
		if (word == m_DiskSync)
		{
			m_Registers[RegDSKBYTR] |= 1U << 12; // WORDEQUAL
			m_Registers[RegINTREQR] |= 1U << 12; // DSKSYN
		}
		else
			m_Registers[RegDSKBYTR] &= static_cast<uint16_t> (~(1U << 12));
		m_DiskPIOStreamIndex = static_cast<uint16_t> (
			(m_DiskPIOStreamIndex + 1U) % ADFImage::RawTrackWords);
	}
	m_DiskPIOHighByte = !m_DiskPIOHighByte;
}

void ECSChipset::Reset (VideoStandard standard)
{
	memset (m_Registers, 0, sizeof m_Registers);
	memset (m_AGAPalette, 0, sizeof m_AGAPalette);
	// With no serial input attached, RXD idles high. Paula reports both
	// transmit stages empty; RBF and OVRUN remain clear until input arrives.
	m_Registers[RegSERDATR] = (1U << 13) | (1U << 12) | (1U << 11);
	memset (m_CIARegisters, 0, sizeof m_CIARegisters);
	memset (m_CIAInterruptMask, 0, sizeof m_CIAInterruptMask);
	memset (m_CIAInterruptPending, 0, sizeof m_CIAInterruptPending);
	memset (m_CIATimers, 0, sizeof m_CIATimers);
	memset (m_CIATOD, 0, sizeof m_CIATOD);
	memset (m_CIAAlarm, 0, sizeof m_CIAAlarm);
	memset (m_CIATODLatched, 0, sizeof m_CIATODLatched);
	memset (m_CIATODIsLatched, 0, sizeof m_CIATODIsLatched);
	memset (m_CIATODStopped, 0, sizeof m_CIATODStopped);
	m_CIAClockPhase = 0;
	m_ColorClockPhase = 0;
	m_DiskClockPhase = 0;
	m_DiskPIOClockPhase = 0;
	m_DiskPointer = 0;
	m_DiskLengthValue = 0;
	m_DiskWordsRemaining = 0;
	m_DiskSync = 0x4489U;
	m_DiskStreamIndex = 0;
	m_DiskPIOStreamIndex = 0;
	m_DiskPIOHighByte = false;
	m_DiskCylinder = 0;
	m_DiskSide = 0;
	m_DiskControlPins = 0xFFU;
	m_DiskDataByte = 0;
	m_DiskPIOHighByte = false;
	m_DiskDMAActive = false;
	m_DiskLengthArmed = false;
	m_DiskSyncSeen = false;
	m_DiskDriveSelected = false;
	m_DiskMotorOn = false;
	m_DiskMotorSpinupCycles = 0;
	m_DiskMotorOffCycles = DiskMotorCoastCpuCycles;
	m_DiskChanged = m_FloppyImage != 0;
	m_DiskTrackValid = m_FloppyImage != 0 && m_DiskTrackBuffer != 0
		&& m_FloppyImage->EncodeTrack (0, m_DiskTrackBuffer,
			ADFImage::RawTrackWords);
	m_Registers[RegDSKSYNC] = m_DiskSync;
	memset (m_JoystickHorizontal, 0, sizeof m_JoystickHorizontal);
	memset (m_JoystickVertical, 0, sizeof m_JoystickVertical);
	memset (m_JoystickFire, 0, sizeof m_JoystickFire);
	memset (m_JoystickFire2, 0, sizeof m_JoystickFire2);
	memset (m_MouseX, 0, sizeof m_MouseX);
	memset (m_MouseY, 0, sizeof m_MouseY);
	memset (m_MouseLeft, 0, sizeof m_MouseLeft);
	memset (m_MouseRight, 0, sizeof m_MouseRight);
	memset (m_KeyboardQueue, 0, sizeof m_KeyboardQueue);
	m_KeyboardHead = 0;
	m_KeyboardCount = 0;
	m_KeyboardCurrentCode = 0;
	m_KeyboardShiftRegister = 0;
	m_KeyboardBitIndex = 0;
	m_KeyboardClockPhase = 0;
	m_KeyboardCyclesToEdge = 0;
	m_KeyboardAckCycles = 0;
	m_KeyboardTransmitting = false;
	m_KeyboardWaitingAck = false;
	memset (m_BitplanePointers, 0, sizeof m_BitplanePointers);
	memset (m_BitplaneLinePointers, 0, sizeof m_BitplaneLinePointers);
	memset (m_BitplaneLineRegisters, 0, sizeof m_BitplaneLineRegisters);
	memset (m_BitplaneLineCaptureValid, 0,
		sizeof m_BitplaneLineCaptureValid);
	memset (m_BitplaneLineWordCount, 0, sizeof m_BitplaneLineWordCount);
	if (m_BitplaneLineAGAPalette != 0)
		memset (m_BitplaneLineAGAPalette, 0,
			312U * 256U * sizeof (m_BitplaneLineAGAPalette[0]));
	if (m_BitplaneLineWords != 0)
		memset (m_BitplaneLineWords, 0, 312U * 8U * 65U * sizeof (uint16_t));
	m_BitplaneLineFetched = false;
	m_CopperPointer1 = m_CopperPointer2 = m_CopperPointer = 0;
	m_CopperWaitPosition = m_CopperWaitMask = 0;
	m_CopperWaitWakeLine = 0;
	m_CopperWaitWakeHPos = 0xFFFFU;
	m_CopperClockPhase = 0;
	m_CopperDMAActive = m_CopperWaiting = false;
	m_CopperWaitBlitter = false;
	m_CopperWaitWakeComputed = false;
#if defined(AMIGA_ECS_TESTING)
	m_CopperWaitSkipEnabled = true;
	m_CopperStepCount = 0;
	m_BlitPausedPollSkipEnabled = true;
	m_BlitStepCount = 0;
#endif
	m_BlitControl0 = m_BlitControl1 = 0;
	m_BlitFirstMask = m_BlitLastMask = 0xFFFFU;
	memset (m_BlitData, 0, sizeof m_BlitData);
	memset (m_BlitModulo, 0, sizeof m_BlitModulo);
	memset (m_BlitPointer, 0, sizeof m_BlitPointer);
	m_BlitWidth = m_BlitHeight = m_BlitX = m_BlitY = 0;
	m_BlitPreviousA = m_BlitPreviousB = 0;
	m_BlitClockPhase = 0;
	m_BlitActive = m_BlitPreviousValid = false;
	m_BlitFillCarry = false;
	m_BlitLineDotWritten = false;
	memset (m_Audio, 0, sizeof m_Audio);
	m_AudioDMAActiveMask = 0;
	memset (m_AudioRing, 0, sizeof m_AudioRing);
	m_AudioReadIndex = m_AudioWriteIndex = m_AudioFrameCount = 0;
	memset (m_StreamAudioRing, 0, sizeof m_StreamAudioRing);
	m_StreamAudioReadIndex = m_StreamAudioWriteIndex
		= m_StreamAudioFrameCount = 0;
	m_AudioFramesProduced = 0;
	m_AudioSamplePhase = 0;
	m_Line = 0;
	m_HPos = 0;
	m_LineParity = 0;
	m_FieldParity = 0;
	m_FrameCount = 0;
	m_ARGBFieldSurfaceInitialized = false;
	m_IndexedFieldSurfaceInitialized = false;
	m_Standard = standard;
	m_LinesPerFrame = standard == VideoStandard::PAL ? 312 : 262;
	SetBeamRegisters ();
}

void ECSChipset::ResetDevices ()
{
	// The 68k RESET instruction resets external chipset devices, not the
	// emulator's lifetime/frame-health counter. Keep that counter monotonic so
	// startup health checks can span legitimate device resets.
	uint64_t frameCount = m_FrameCount;
	Reset (m_Standard);
	m_FrameCount = frameCount;
}

uint16_t ECSChipset::ReadCustom (uint16_t offset)
{
	unsigned index = (offset & 0x01FEU) >> 1;
	switch (index)
	{
	case RegDMACONR:
		return static_cast<uint16_t> ((m_Registers[index] & 0x3FFFU)
			| (m_BlitActive ? 0x4000U : 0U));
	case RegADKCONR:
	case RegINTENAR:
	case RegINTREQR:
		return m_Registers[index] & 0x7FFFU;
	case RegDSKBYTR:
	{
		uint16_t dma = m_Registers[RegDMACONR];
		bool dmaOn = m_DiskDMAActive
			&& (m_Registers[RegDSKLEN] & 0x8000U)
			&& (dma & (RegDmaMaster | RegDmaDisk))
				== (RegDmaMaster | RegDmaDisk);
		uint16_t result = static_cast<uint16_t> ((m_Registers[index] & (1U << 12))
			| (dmaOn ? 1U << 14 : 0U)
			| ((m_Registers[RegDSKLEN] & 0x4000U) ? 1U << 13 : 0U)
			| (m_Registers[index] & (1U << 15)) | m_DiskDataByte);
		m_Registers[index] &= static_cast<uint16_t> (~(1U << 15));
		return result;
	}
	case RegSERDATR:
		return m_Registers[index];
	case RegVPOSR:
	case RegVHPOSR:
		SetBeamRegisters ();
		return m_Registers[index];
	case RegDENISEID:
		// Lisa reports $F8, ECS Denise $FC. The upper byte is reserved for
		// motherboard configuration and currently models pulled-up bus lines.
		return static_cast<uint16_t> (0xFF00U
			| (m_AgaEnabled ? 0x00F8U : 0x00FCU));
	case RegJOY0DAT:
	case RegJOY1DAT:
	{
		unsigned port = index == RegJOY0DAT ? 0U : 1U;
		uint16_t data = static_cast<uint16_t> (
			(static_cast<uint16_t> (m_MouseY[port]) << 8) | m_MouseX[port]);
		if (m_JoystickHorizontal[port] < 0) data |= 1U << 8;
		if (m_JoystickHorizontal[port] > 0) data |= 1U << 9;
		if (m_JoystickVertical[port] < 0) data |= 1U;
		if (m_JoystickVertical[port] > 0) data |= 1U << 1;
		return data;
	}
	case RegPOTGOR:
	{
		// Pin 9 (second joystick button/right mouse button) is the POTY
		// input, active-low on each controller port.
		uint16_t data = 0xFFFFU;
		if (m_JoystickFire2[0] || m_MouseRight[0])
			data &= static_cast<uint16_t> (~(1U << 10));
		if (m_JoystickFire2[1] || m_MouseRight[1])
			data &= static_cast<uint16_t> (~(1U << 14));
		return data;
	}
	default:
		return m_Registers[index];
	}
}

uint16_t ECSChipset::SetClear (uint16_t oldValue, uint16_t data)
{
	uint16_t mask = data & 0x7FFFU;
	return data & 0x8000U ? oldValue | mask : oldValue & ~mask;
}

void ECSChipset::StartBlit (unsigned width, unsigned height,
			    bool restoreLineAccumulator)
{
	if (m_BlitControl1 & 0x0001U && restoreLineAccumulator)
		m_BlitPointer[0] = ((static_cast<uint32_t> (
			m_Registers[RegBLTAPTH]) << 16)
			| m_Registers[RegBLTAPTL]) & 0x00FFFFFFU;
	m_BlitWidth = static_cast<uint16_t> (width);
	m_BlitHeight = static_cast<uint16_t> (height);
	m_BlitX = m_BlitY = 0;
	m_BlitPreviousA = m_BlitPreviousB = 0;
	m_BlitPreviousValid = false;
	m_BlitClockPhase = 0;
	m_BlitFillCarry = (m_BlitControl1 & 0x0004U) != 0;
	m_BlitLineDotWritten = false;
	m_BlitActive = true;
}

void ECSChipset::WriteCustom (uint16_t offset, uint16_t value)
{
	unsigned index = (offset & 0x01FEU) >> 1;
	switch (index)
	{
	case RegDMACON:
		m_Registers[RegDMACONR] = SetClear (m_Registers[RegDMACONR], value);
		UpdateAudioDMA ();
		UpdateCopperDMA ();
		break;
	case RegINTENA:
		m_Registers[RegINTENAR] = SetClear (m_Registers[RegINTENAR], value);
		break;
	case RegINTREQ:
		m_Registers[RegINTREQR] = SetClear (m_Registers[RegINTREQR], value);
		break;
	case RegADKCON:
		m_Registers[RegADKCONR] = SetClear (m_Registers[RegADKCONR], value);
		break;
	case RegDSKLEN:
		m_Registers[index] = value;
		StartDiskDMA (value);
		break;
	case RegDSKSYNC:
		m_Registers[index] = value;
		m_DiskSync = value;
		break;
	case RegDSKPTH:
	case RegDSKPTL:
		m_Registers[index] = value;
		break;
	case RegVPOSR:
	case RegVHPOSR:
	case RegDMACONR:
	case RegADKCONR:
	case RegINTENAR:
	case RegINTREQR:
	case RegSERDATR:
		break; // Read-only register aliases.
	case RegCOPJMP1:
		m_CopperPointer = m_CopperPointer1;
		m_CopperWaiting = false;
		m_CopperWaitBlitter = false;
		m_CopperWaitWakeComputed = false;
		m_CopperClockPhase = 0;
		break;
	case RegCOPJMP2:
		m_CopperPointer = m_CopperPointer2;
		m_CopperWaiting = false;
		m_CopperWaitBlitter = false;
		m_CopperWaitWakeComputed = false;
		m_CopperClockPhase = 0;
		break;
	default:
		if (index == RegBLTCON0L)
		{
			// ECS BLTCON0L changes only the minterm byte in BLTCON0. The
			// 68000 ROM commonly writes it with a byte access to $DFF05B.
			m_Registers[index] = value & 0x00FFU;
			m_BlitControl0 = static_cast<uint16_t> (
				(m_BlitControl0 & 0xFF00U) | (value & 0x00FFU));
			m_Registers[RegBLTCON0] = m_BlitControl0;
			break;
		}
		m_Registers[index] = value;
		if (m_AgaEnabled && index >= RegColor00
		    && index < RegColor00 + 32U)
		{
			unsigned bank = (m_Registers[RegBPLCON3] >> 13) & 7U;
			unsigned color = bank * 32U + index - RegColor00;
			uint32_t old = m_AGAPalette[color];
			if (m_Registers[RegBPLCON3] & (1U << 9))
			{
				// LOCT writes the low nibble of each 8-bit RGB component;
				// the transparency/genlock bit is only written in the high set.
				m_AGAPalette[color] = (old & ~0x000F0F0FU)
					| ((static_cast<uint32_t> (value >> 8) & 0x0FU) << 16)
					| ((static_cast<uint32_t> (value >> 4) & 0x0FU) << 8)
					| (value & 0x000FU);
			}
			else
			{
				// High-nibble writes also mirror those nibbles into the low
				// set, preserving ECS 12-bit color compatibility.
				uint32_t red = (value >> 8) & 0x0FU;
				uint32_t green = (value >> 4) & 0x0FU;
				uint32_t blue = value & 0x0FU;
				m_AGAPalette[color] = ((value & 0x8000U) ? 1U << 24 : 0U)
					| ((red * 0x11U) << 16)
					| ((green * 0x11U) << 8) | (blue * 0x11U);
			}
		}
		if (index == RegBLTCON0) m_BlitControl0 = value;
		else if (index == RegBLTCON1) m_BlitControl1 = value;
		else if (index == RegBLTAFWM) m_BlitFirstMask = value;
		else if (index == RegBLTALWM) m_BlitLastMask = value;
		else if (index == RegBLTSIZE)
		{
			unsigned width = value & 0x003FU;
			unsigned height = (value >> 6) & 0x03FFU;
			if (width == 0U) width = 64U;
			if (height == 0U) height = 1024U;
			StartBlit (width, height, true);
		}
		else if (index == RegBLTSIZV)
		{
			// ECS extends the vertical count to 15 bits. BLTSIZH latches both
			// dimensions and starts the operation.
			m_Registers[index] = value & 0x7FFFU;
		}
		else if (index == RegBLTSIZH)
		{
			m_Registers[index] = value & 0x07FFU;
			unsigned width = m_Registers[RegBLTSIZH];
			unsigned height = m_Registers[RegBLTSIZV] & 0x7FFFU;
			if (width == 0U) width = 2048U;
			if (height == 0U) height = 32768U;
			StartBlit (width, height, true);
		}
		else if (index == RegBLTAMOD || index == RegBLTBMOD
			|| index == RegBLTCMOD || index == RegBLTDMOD)
		{
			unsigned channel = index == RegBLTAMOD ? 0U
				: index == RegBLTBMOD ? 1U
				: index == RegBLTCMOD ? 2U : 3U;
			m_BlitModulo[channel] = static_cast<int16_t> (value);
		}
		else if (index == 0x070U / 2U) m_BlitData[2] = value;
		else if (index == 0x072U / 2U) m_BlitData[1] = value;
		else if (index == 0x074U / 2U) m_BlitData[0] = value;
		if (index >= RegAUD0LCH && index < RegAUD0LCH + 4U * 8U)
		{
			UpdateAudioRegister (index, value);
		}
		if (index >= RegBPL1PTH && index < RegBPL1PTH
		    + (m_AgaEnabled ? 16U : 12U))
		{
			unsigned plane = (index - RegBPL1PTH) / 2U;
			if (((index - RegBPL1PTH) & 1U) == 0)
			{
				m_BitplanePointers[plane] =
					(m_BitplanePointers[plane] & 0x0000FFFFU)
					| (static_cast<uint32_t> (value) << 16);
			}
			else
			{
				m_BitplanePointers[plane] =
					(m_BitplanePointers[plane] & 0xFFFF0000U) | value;
			}
			m_BitplanePointers[plane] &= 0x00FFFFFFU;
		}
		static const unsigned BlitPointerHigh[4] = {
			0x050U / 2U, 0x04CU / 2U, 0x048U / 2U, 0x054U / 2U
		};
		for (unsigned channel = 0; channel < 4U; ++channel)
		{
			if (index == BlitPointerHigh[channel]
			    || index == BlitPointerHigh[channel] + 1U)
			{
				unsigned shift = index == BlitPointerHigh[channel] ? 16U : 0U;
				m_BlitPointer[channel] = (m_BlitPointer[channel]
					& ~(0xFFFFU << shift))
					| (static_cast<uint32_t> (value) << shift);
				m_BlitPointer[channel] &= 0x00FFFFFEU;
			}
		}
		if (index >= RegCOP1LCH && index <= RegCOP1LCH + 3U)
		{
			unsigned word = index - RegCOP1LCH;
			uint32_t *pointer = word < 2U ? &m_CopperPointer1 : &m_CopperPointer2;
			unsigned shift = (word & 1U) == 0 ? 16U : 0U;
			*pointer = (*pointer & ~(0xFFFFU << shift))
				| (static_cast<uint32_t> (value) << shift);
			*pointer &= 0x00FFFFFEU;
			UpdateCopperDMA ();
		}
		break;
	}
}

void ECSChipset::UpdateCopperDMA ()
{
	uint16_t dma = m_Registers[RegDMACONR];
	bool enabled = (dma & (RegDmaMaster | RegDmaCopper))
		== (RegDmaMaster | RegDmaCopper);
	if (enabled && !m_CopperDMAActive)
	{
		m_CopperPointer = m_CopperPointer1;
		m_CopperWaiting = false;
		m_CopperWaitBlitter = false;
		m_CopperWaitWakeComputed = false;
		m_CopperClockPhase = 0;
	}
	m_CopperDMAActive = enabled;
}

void ECSChipset::StepCopper (MemoryBus &bus)
{
	if (!m_CopperDMAActive) return;
#if defined(AMIGA_ECS_TESTING)
	++m_CopperStepCount;
#endif
	uint16_t beam = static_cast<uint16_t> (((m_Line & 0x00FFU) << 8)
		| (m_HPos & 0x00FEU));
	if (m_CopperWaiting)
	{
		if (m_CopperWaitBlitter && m_BlitActive) return;
		if ((beam & m_CopperWaitMask) < (m_CopperWaitPosition & m_CopperWaitMask))
			return;
		m_CopperWaiting = false;
		m_CopperWaitBlitter = false;
		m_CopperWaitWakeComputed = false;
	}
	uint16_t first = bus.Read16 (m_CopperPointer);
	uint16_t second = bus.Read16 ((m_CopperPointer + 2U) & 0x00FFFFFFU);
	m_CopperPointer = (m_CopperPointer + 4U) & 0x00FFFFFEU;
	if (!(first & 1U))
	{
		WriteCustom (first & 0x01FEU, second);
		return;
	}
	uint16_t mask = second & 0x7FFEU;
	bool passed = (beam & mask) >= (first & mask);
	if (second & 1U) // SKIP advances over the next instruction only on a match.
	{
		if (passed) m_CopperPointer = (m_CopperPointer + 4U) & 0x00FFFFFEU;
		return;
	}
	m_CopperWaitBlitter = !(second & 0x8000U);
	if (passed && (!m_CopperWaitBlitter || !m_BlitActive))
	{
		m_CopperWaitBlitter = false;
		return;
	}
	m_CopperWaitPosition = first;
	m_CopperWaitMask = mask;
	m_CopperWaiting = true;
	m_CopperWaitWakeComputed = false;
}

void ECSChipset::StepBlitter (MemoryBus &bus)
{
	if (!m_BlitActive) return;
#if defined(AMIGA_ECS_TESTING)
	++m_BlitStepCount;
#endif
	if (m_BlitControl1 & 0x0001U)
	{
		StepLineBlitter (bus);
		return;
	}
	uint16_t dma = m_Registers[RegDMACONR];
	if ((dma & (RegDmaMaster | RegDmaBlitter))
	    != (RegDmaMaster | RegDmaBlitter)) return;
	bool descending = (m_BlitControl1 & 0x0002U) != 0;
	uint16_t source[3];
	for (unsigned channel = 0; channel < 3U; ++channel)
	{
		unsigned enable = 1U << (11U - channel);
		source[channel] = m_BlitControl0 & enable
			? bus.Read16 (m_BlitPointer[channel]) : m_BlitData[channel];
	}
	uint16_t rawA = source[0];
	if (m_BlitX == 0U) rawA &= m_BlitFirstMask;
	if (m_BlitX + 1U == m_BlitWidth) rawA &= m_BlitLastMask;
	uint16_t previousA = m_BlitPreviousValid ? m_BlitPreviousA : m_BlitData[0];
	uint16_t previousB = m_BlitPreviousValid ? m_BlitPreviousB : m_BlitData[1];
	unsigned shiftA = (m_BlitControl0 >> 12) & 15U;
	unsigned shiftB = (m_BlitControl1 >> 12) & 15U;
	uint16_t a = descending
		? (shiftA == 0U ? rawA : static_cast<uint16_t> (
			((static_cast<uint32_t> (rawA) << 16) | previousA) >> (16U - shiftA)))
		: static_cast<uint16_t> (((static_cast<uint32_t> (previousA) << 16)
			| rawA) >> shiftA);
	uint16_t b = descending
		? (shiftB == 0U ? source[1] : static_cast<uint16_t> (
			((static_cast<uint32_t> (source[1]) << 16) | previousB) >> (16U - shiftB)))
		: static_cast<uint16_t> (((static_cast<uint32_t> (previousB) << 16)
			| source[1]) >> shiftB);
	uint16_t c = source[2];
	uint16_t result = 0;
	unsigned minterm = m_BlitControl0 & 0x00FFU;
	for (unsigned combination = 0; combination < 8U; ++combination)
	{
		if (!(minterm & (1U << combination))) continue;
		// LF bit n is minterm (A=(n>>2), B=(n>>1), C=n&1); e.g.
		// $CA implements D = AB + !A C. Keep this order in line mode too.
		uint16_t term = (combination & 4U) ? a : static_cast<uint16_t> (~a);
		term &= (combination & 2U) ? b : static_cast<uint16_t> (~b);
		term &= (combination & 1U) ? c : static_cast<uint16_t> (~c);
		result |= term;
	}
	bool inclusiveFill = (m_BlitControl1 & 0x0008U) != 0;
	bool exclusiveFill = (m_BlitControl1 & 0x0010U) != 0;
	if (inclusiveFill || exclusiveFill)
	{
		for (unsigned bit = 0; bit < 16U; ++bit)
		{
			unsigned position = descending ? 15U - bit : bit;
			uint16_t mask = static_cast<uint16_t> (1U << position);
			bool edge = (result & mask) != 0;
			bool filled = exclusiveFill ? (m_BlitFillCarry && !edge)
				: (m_BlitFillCarry || edge);
			if (filled) result |= mask;
			else result &= static_cast<uint16_t> (~mask);
			if (edge) m_BlitFillCarry = !m_BlitFillCarry;
		}
	}
	if (m_BlitControl0 & 0x0100U)
	{
		bus.Write16 (m_BlitPointer[3], result);
	}
	m_BlitPreviousA = rawA;
	m_BlitPreviousB = source[1];
	m_BlitPreviousValid = true;
	for (unsigned channel = 0; channel < 4U; ++channel)
	{
		if (m_BlitControl0 & (1U << (11U - channel)))
			m_BlitPointer[channel] = static_cast<uint32_t> (
				m_BlitPointer[channel] + (descending ? -2 : 2)) & 0x00FFFFFFU;
	}
	if (++m_BlitX < m_BlitWidth) return;
	m_BlitX = 0;
	if (++m_BlitY < m_BlitHeight)
	{
		m_BlitFillCarry = (m_BlitControl1 & 0x0004U) != 0;
		for (unsigned channel = 0; channel < 4U; ++channel)
		{
			if (m_BlitControl0 & (1U << (11U - channel)))
			{
				int32_t modulo = m_BlitModulo[channel];
				int32_t delta = descending ? -modulo : modulo;
				m_BlitPointer[channel] = static_cast<uint32_t> (
					static_cast<int32_t> (m_BlitPointer[channel]) + delta)
					& 0x00FFFFFFU;
			}
		}
		m_BlitPreviousValid = false;
		return;
	}
	m_BlitActive = false;
	m_Registers[RegINTREQR] |= 1U << 6; // BLIT
}

void ECSChipset::StepLineBlitter (MemoryBus &bus)
{
	uint16_t dma = m_Registers[RegDMACONR];
	if ((dma & (RegDmaMaster | RegDmaBlitter))
	    != (RegDmaMaster | RegDmaBlitter)) return;

	// In line mode BLTSIZE's width is fixed at two and its height is the
	// number of pixels.  BLTAPT is the signed Bresenham error accumulator;
	// BLTAMOD and BLTBMOD are the two error increments.  BLTCPT/BLTCMOD
	// address the destination playfield.  BLTDPT is used for the first pixel
	// then follows BLTCPT (the D-enable bit is ignored by the line engine).
	const bool sign = (m_BlitControl1 & 0x0040U) != 0;
	const bool singleDot = (m_BlitControl1 & 0x0002U) != 0;
	const bool steep = (m_BlitControl1 & 0x0010U) != 0; // SUD
	const bool sul = (m_BlitControl1 & 0x0008U) != 0;
	const bool aul = (m_BlitControl1 & 0x0004U) != 0;
	const bool useA = (m_BlitControl0 & 0x0800U) != 0;
	const bool useC = (m_BlitControl0 & 0x0200U) != 0;
	const unsigned aShift = (m_BlitControl0 >> 12) & 15U;
	unsigned bShift = (m_BlitControl1 >> 12) & 15U;
	const bool drawPixel = !singleDot || !m_BlitLineDotWritten;
	uint16_t sourceA = static_cast<uint16_t> (
		(m_BlitData[0] & m_BlitFirstMask) >> aShift);
	uint16_t sourceC = useC ? bus.Read16 (m_BlitPointer[2]) : m_BlitData[2];
	uint16_t lineB = static_cast<uint16_t> (
		((m_BlitData[1] >> bShift) | (m_BlitData[1] << ((16U - bShift) & 15U)))
		& 1U);
	uint16_t sourceB = lineB ? 0xFFFFU : 0U;
	uint16_t result = 0;
	unsigned minterm = m_BlitControl0 & 0x00FFU;
	for (unsigned combination = 0; combination < 8U; ++combination)
	{
		if (!(minterm & (1U << combination))) continue;
		uint16_t term = (combination & 4U) ? sourceA
			: static_cast<uint16_t> (~sourceA);
		term &= (combination & 2U) ? sourceB
			: static_cast<uint16_t> (~sourceB);
		term &= (combination & 1U) ? sourceC
			: static_cast<uint16_t> (~sourceC);
		result |= term;
	}
	if (drawPixel && useC)
	{
		bus.Write16 (m_BlitPointer[3], result);
		m_BlitLineDotWritten = true;
	}

	// The old SIGN value selects the error increment and octant movement for
	// this pixel.  Horizontal movement changes the A shift; crossing a word
	// boundary then adjusts the C address by one word.
	int overflow = 0;
	if (!sign)
	{
		if (!steep)
		{
			if (sul)
			{
				if (aShift == 0U) m_BlitPointer[2] -= 2U;
				overflow = -1;
			}
			else
			{
				if (aShift == 15U) m_BlitPointer[2] += 2U;
				overflow = 1;
			}
		}
	}
	if (steep)
	{
		if (aul)
		{
			if (aShift == 0U) m_BlitPointer[2] -= 2U;
			overflow = -1;
		}
		else
		{
			if (aShift == 15U) m_BlitPointer[2] += 2U;
			overflow = 1;
		}
	}
	m_BlitPointer[2] &= 0x00FFFFFFU;
	unsigned nextShift = (aShift + static_cast<unsigned> (overflow)) & 15U;
	m_BlitControl0 = static_cast<uint16_t> ((m_BlitControl0 & 0x0FFFU)
		| (nextShift << 12));

	// On a minor-axis step, advance the line by one scanline.  SING suppresses
	// additional dots on the same scanline for area-fill edge construction.
	bool movedY = false;
	if ((!sign && steep) || !steep)
	{
		bool decrementY = steep ? sul : aul;
		int32_t delta = decrementY ? -static_cast<int32_t> (m_BlitModulo[2])
			: static_cast<int32_t> (m_BlitModulo[2]);
		if (delta != 0)
		{
			m_BlitPointer[2] = static_cast<uint32_t> (
				static_cast<int32_t> (m_BlitPointer[2]) + delta) & 0x00FFFFFFU;
			movedY = true;
		}
	}
	if (movedY) m_BlitLineDotWritten = false;

	if (useA)
	{
		int16_t increment = sign ? m_BlitModulo[1] : m_BlitModulo[0];
		m_BlitPointer[0] = static_cast<uint16_t> (
			m_BlitPointer[0] + static_cast<int32_t> (increment));
	}
	bool nextSign = static_cast<int16_t> (m_BlitPointer[0]) < 0;
	m_BlitControl1 = static_cast<uint16_t> ((m_BlitControl1 & ~0x0040U)
		| (nextSign ? 0x0040U : 0U));
	bShift = (bShift - 1U) & 15U;
	m_BlitControl1 = static_cast<uint16_t> ((m_BlitControl1 & 0x0FFFU)
		| (bShift << 12));
	m_BlitPointer[3] = m_BlitPointer[2];

	if (++m_BlitY >= m_BlitHeight)
	{
		m_BlitActive = false;
		m_Registers[RegINTREQR] |= 1U << 6; // BLIT
	}
}

void ECSChipset::UpdateAudioRegister (unsigned index, uint16_t value)
{
	unsigned channel = (index - RegAUD0LCH) / 8U;
	unsigned reg = (index - RegAUD0LCH) % 8U;
	AudioChannel &audio = m_Audio[channel];
	switch (reg)
	{
	case 0:
		audio.location = (audio.location & 0x0000FFFFU)
			| (static_cast<uint32_t> (value) << 16);
		break;
	case 1:
		audio.location = (audio.location & 0xFFFF0000U) | value;
		break;
	case 2:
		audio.length = value;
		break;
	case 3:
		audio.period = value < 124U ? 124U : value;
		break;
	case 4:
		audio.volume = value > 64U ? 64U : static_cast<uint8_t> (value);
		break;
	case 5: // AUDxDAT supports CPU-driven audio when DMA is not enabled.
		audio.dmaWord = value;
		audio.sample = static_cast<int8_t> (value >> 8);
		audio.bytePhase = 0;
		break;
	default:
		break;
	}
	UpdateAudioDMA ();
}

void ECSChipset::UpdateAudioDMA ()
{
	uint16_t dma = m_Registers[RegDMACONR];
	for (unsigned channel = 0; channel < AudioChannelCount; ++channel)
	{
		AudioChannel &audio = m_Audio[channel];
		bool enabled = (dma & (1U << 9)) && (dma & (1U << channel));
		if (enabled && !audio.dmaActive)
		{
			audio.pointer = audio.location & 0x00FFFFFEU;
			audio.bytesRemaining = audio.length ? static_cast<uint32_t> (audio.length) * 2U
				: 131072U;
			audio.cpuCyclesToSample = (audio.period ? audio.period : 124U) * 2U;
			audio.bytePhase = 0;
			audio.dmaActive = true;
			m_AudioDMAActiveMask |= static_cast<uint8_t> (1U << channel);
		}
		else if (!enabled)
		{
			audio.dmaActive = false;
			m_AudioDMAActiveMask &= static_cast<uint8_t> (~(1U << channel));
			audio.sample = 0;
		}
	}
}

void ECSChipset::FetchAudioSample (unsigned channel, const MemoryBus &bus)
{
	AudioChannel &audio = m_Audio[channel];
	if (!audio.dmaActive) return;
	if (audio.bytesRemaining == 0)
	{
		audio.pointer = audio.location & 0x00FFFFFEU;
		audio.bytesRemaining = audio.length ? static_cast<uint32_t> (audio.length) * 2U
			: 131072U;
		m_Registers[RegINTREQR] |= static_cast<uint16_t> (1U << (7U + channel));
	}
	audio.sample = static_cast<int8_t> (bus.Read8 (audio.pointer));
	audio.pointer = (audio.pointer + 1U) & 0x00FFFFFFU;
	--audio.bytesRemaining;
}

void ECSChipset::PushAudioFrame ()
{
	int32_t left = 0;
	int32_t right = 0;
	for (unsigned channel = 0; channel < AudioChannelCount; ++channel)
	{
		int32_t mixed = static_cast<int32_t> (m_Audio[channel].sample)
			* m_Audio[channel].volume * 2;
		if (channel == 0 || channel == 3) left += mixed;
		else right += mixed;
	}
	if (m_AudioFrameCount == AudioRingFrames)
	{
		m_AudioReadIndex = (m_AudioReadIndex + 1U) % AudioRingFrames;
		--m_AudioFrameCount;
	}
	StereoPCMFrame &frame = m_AudioRing[m_AudioWriteIndex];
	frame.left = static_cast<int16_t> (left < -32768 ? -32768 : left > 32767 ? 32767 : left);
	frame.right = static_cast<int16_t> (right < -32768 ? -32768 : right > 32767 ? 32767 : right);
	if (m_StreamAudioFrameCount == AudioRingFrames)
	{
		m_StreamAudioReadIndex = (m_StreamAudioReadIndex + 1U) % AudioRingFrames;
		--m_StreamAudioFrameCount;
	}
	m_StreamAudioRing[m_StreamAudioWriteIndex] = frame;
	m_StreamAudioWriteIndex = (m_StreamAudioWriteIndex + 1U) % AudioRingFrames;
	++m_StreamAudioFrameCount;
	m_AudioWriteIndex = (m_AudioWriteIndex + 1U) % AudioRingFrames;
	++m_AudioFrameCount;
	++m_AudioFramesProduced;
}

void ECSChipset::AdvanceAudio (uint32_t clocks, const MemoryBus &bus)
{
	const uint32_t clockRate = m_Standard == VideoStandard::PAL ? 7093790U : 7159090U;
	// CPU/JIT steps usually end between 44.1 kHz sample boundaries. When no
	// Paula DMA channel is active, advance phase directly and skip the event
	// search/channel walk. The span cap bounds the 32-bit multiply; the phase
	// comparison below ensures this return path has not crossed a sample event.
	if (m_AudioDMAActiveMask == 0U && clocks <= 162U)
	{
		uint32_t phase = m_AudioSamplePhase + clocks * 44100U;
		if (phase < clockRate)
		{
			m_AudioSamplePhase = phase;
			return;
		}
	}
	while (clocks != 0)
	{
		// Both the phase and distance to the next 44.1 kHz output sample are
		// bounded by the ~7.2 MHz Amiga clock. Keep this on 32-bit arithmetic:
		// ARMv6 has no hardware 64-bit divide, and this runs for every CPU step.
		uint32_t untilOutput = (clockRate - m_AudioSamplePhase + 44099U) / 44100U;
		uint32_t step = clocks < untilOutput ? clocks : untilOutput;
		for (unsigned channel = 0; channel < AudioChannelCount; ++channel)
		{
			AudioChannel &audio = m_Audio[channel];
			if (audio.dmaActive && audio.cpuCyclesToSample < step)
			{
				step = audio.cpuCyclesToSample;
			}
		}
		m_AudioSamplePhase += step * 44100U;
		clocks -= step;
		for (unsigned channel = 0; channel < AudioChannelCount; ++channel)
		{
			AudioChannel &audio = m_Audio[channel];
			if (audio.dmaActive)
			{
				audio.cpuCyclesToSample -= step;
				if (audio.cpuCyclesToSample == 0)
				{
					FetchAudioSample (channel, bus);
					audio.cpuCyclesToSample = (audio.period ? audio.period : 124U) * 2U;
				}
			}
		}
		if (m_AudioSamplePhase >= clockRate)
		{
			m_AudioSamplePhase -= clockRate;
			PushAudioFrame ();
		}
	}
}

unsigned ECSChipset::ReadAudioFrames (StereoPCMFrame *destination, unsigned capacity)
{
	if (destination == 0) return 0;
	unsigned count = capacity < m_AudioFrameCount ? capacity : m_AudioFrameCount;
	for (unsigned i = 0; i < count; ++i)
	{
		destination[i] = m_AudioRing[m_AudioReadIndex];
		m_AudioReadIndex = (m_AudioReadIndex + 1U) % AudioRingFrames;
	}
	m_AudioFrameCount -= count;
	return count;
}

unsigned ECSChipset::ReadStreamAudioFrames (StereoPCMFrame *destination,
					    unsigned capacity)
{
	if (destination == 0) return 0;
	unsigned count = capacity < m_StreamAudioFrameCount
		? capacity : m_StreamAudioFrameCount;
	for (unsigned i = 0; i < count; ++i)
	{
		destination[i] = m_StreamAudioRing[m_StreamAudioReadIndex];
		m_StreamAudioReadIndex = (m_StreamAudioReadIndex + 1U)
			% AudioRingFrames;
	}
	m_StreamAudioFrameCount -= count;
	return count;
}

bool ECSChipset::ReadSpriteLine (const MemoryBus &bus, unsigned sprite,
				 unsigned beamLine, uint16_t *position,
				 uint16_t *control, uint16_t *dataA,
				 uint16_t *dataB) const
{
	if (sprite >= 8U || !position || !control || !dataA || !dataB) return false;
	unsigned reg = RegSPR0PTH + sprite * 2U;
	uint32_t pointer = ((static_cast<uint32_t> (m_Registers[reg]) << 16)
		| m_Registers[reg + 1U]) & 0x00FFFFFEU;
	if (pointer == 0U) return false;

	// Each sprite list may chain another control/data block at VSTOP. Bound the
	// walk so a malformed list cannot turn a frame render into an endless scan.
	for (unsigned block = 0; block < 16U; ++block)
	{
		uint16_t pos = bus.Read16 (pointer);
		uint16_t ctl = bus.Read16 ((pointer + 2U) & 0x00FFFFFFU);
		if (pos == 0U && ctl == 0U) return false;
		unsigned start = (pos >> 8) | (((ctl >> 2) & 1U) << 8);
		unsigned stop = ((ctl >> 8) & 0xFFU) | (((ctl >> 1) & 1U) << 8);
		unsigned height = (stop - start) & 0x1FFU;
		if (height != 0U && beamLine >= start && beamLine < stop)
		{
			uint32_t rowAddress = (pointer + 4U
				+ (beamLine - start) * 4U) & 0x00FFFFFFU;
			*position = pos;
			*control = ctl;
			*dataA = bus.Read16 (rowAddress);
			*dataB = bus.Read16 ((rowAddress + 2U) & 0x00FFFFFFU);
			return true;
		}
		if (height == 0U) return false;
		pointer = (pointer + 4U + height * 4U) & 0x00FFFFFEU;
	}
	return false;
}

void ECSChipset::RenderSpriteLine (const MemoryBus &bus, unsigned line,
				   uint8_t *pixels, uint8_t *priority,
				   unsigned width,
				   bool hires) const
{
	if (!pixels || !priority) return;
	memset (pixels, 0xFF, width);
	memset (priority, 0xFF, width);
	if ((m_Registers[RegDMACONR] & (RegDmaMaster | RegDmaSprites))
	    != (RegDmaMaster | RegDmaSprites)) return;
	unsigned beamLine = line + 0x2CU;
	unsigned scale = hires ? 2U : 1U;
	for (int sprite = 7; sprite >= 0; --sprite)
	{
		uint16_t pos, ctl, dataA, dataB;
		if (!ReadSpriteLine (bus, static_cast<unsigned> (sprite), beamLine,
				     &pos, &ctl, &dataA, &dataB)) continue;
		bool attached = false;
		uint16_t attachedA = 0, attachedB = 0;
		if ((sprite & 1) != 0)
		{
			attached = (ctl & 0x0080U) != 0;
			if (attached) continue; // Combined and drawn with its even channel.
		}
		else
		{
			uint16_t oddPos, oddCtl;
			attached = ReadSpriteLine (bus, static_cast<unsigned> (sprite + 1),
				beamLine, &oddPos, &oddCtl, &attachedA, &attachedB)
				&& (oddCtl & 0x0080U) != 0;
		}
		int xStart = static_cast<int> (((pos & 0x00FFU) << 1)
			| (ctl & 1U)) - 0x40;
		for (unsigned bit = 0; bit < 16U; ++bit)
		{
			unsigned color = ((dataA >> (15U - bit)) & 1U)
				| (((dataB >> (15U - bit)) & 1U) << 1);
			if (attached)
			{
				unsigned high = ((attachedA >> (15U - bit)) & 1U)
					| (((attachedB >> (15U - bit)) & 1U) << 1);
				color |= high << 2;
			}
			if (color == 0U) continue;
			unsigned paletteIndex = attached ? 16U + color
				: 16U + (static_cast<unsigned> (sprite) / 2U) * 4U + color;
			for (unsigned duplicate = 0; duplicate < scale; ++duplicate)
			{
				int x = (xStart + static_cast<int> (bit))
					* static_cast<int> (scale) + static_cast<int> (duplicate);
				if (x >= 0 && static_cast<unsigned> (x) < width)
				{
					pixels[x] = static_cast<uint8_t> (paletteIndex);
					priority[x] = static_cast<uint8_t> (sprite / 2);
				}
			}
		}
	}
}

void ECSChipset::OverlaySpritesARGB (const MemoryBus &bus, uint32_t *argb,
				     unsigned width, unsigned height, unsigned originX,
				     unsigned originY, unsigned drawWidth,
				     unsigned drawHeight, bool hires,
				     unsigned rowScale, unsigned sourceLineOffset,
				     bool interlaced, unsigned fieldParity) const
{
	uint8_t pixels[640];
	uint8_t priority[640];
	unsigned sourceWidth = hires ? 640U : 320U;
	for (unsigned y = 0; y < drawHeight; ++y)
	{
		RenderSpriteLine (bus, y + sourceLineOffset, pixels, priority,
			sourceWidth, hires);
		unsigned outputY = originY + y * rowScale
			+ (interlaced && rowScale > 1U ? fieldParity : 0U);
		if (outputY >= height) continue;
		uint32_t *row = argb + outputY * width + originX;
		for (unsigned sourceX = 0; sourceX < sourceWidth; ++sourceX)
		{
			unsigned x;
			if (!MapSourcePixel (sourceX, sourceWidth, drawWidth, &x)
			    || pixels[sourceX] == 0xFFU) continue;
			uint16_t color = m_Registers[RegColor00 + pixels[sourceX]] & 0x0FFFU;
			unsigned red = ((color >> 8) & 15U) * 17U;
			unsigned green = ((color >> 4) & 15U) * 17U;
			unsigned blue = (color & 15U) * 17U;
			row[x] = 0xFF000000U | (red << 16) | (green << 8) | blue;
		}
		if (!interlaced && rowScale > 1U && outputY + 1U < height)
			memcpy (row + width, row, drawWidth * sizeof (*row));
	}
}

void ECSChipset::OverlaySpritesIndexed (const MemoryBus &bus, uint8_t *indices,
					unsigned width, unsigned height, unsigned originX,
					unsigned originY, unsigned drawWidth,
					unsigned drawHeight, bool hires,
					unsigned rowScale, unsigned sourceLineOffset,
					bool interlaced, unsigned fieldParity) const
{
	uint8_t pixels[640];
	uint8_t priority[640];
	unsigned sourceWidth = hires ? 640U : 320U;
	for (unsigned y = 0; y < drawHeight; ++y)
	{
		RenderSpriteLine (bus, y + sourceLineOffset, pixels, priority,
			sourceWidth, hires);
		unsigned outputY = originY + y * rowScale
			+ (interlaced && rowScale > 1U ? fieldParity : 0U);
		if (outputY >= height) continue;
		uint8_t *row = indices + outputY * width + originX;
		for (unsigned sourceX = 0; sourceX < sourceWidth; ++sourceX)
		{
			unsigned x;
			if (MapSourcePixel (sourceX, sourceWidth, drawWidth, &x)
			    && pixels[sourceX] != 0xFFU)
				row[x] = pixels[sourceX];
		}
		if (!interlaced && rowScale > 1U && outputY + 1U < height)
			memcpy (row + width, row, drawWidth);
	}
}

void ECSChipset::RenderFrame (const MemoryBus &bus, uint32_t *argb,
			      unsigned width, unsigned height,
			      unsigned *activeTop, unsigned *activeHeight,
			      unsigned *activeRowScale)
{
	if (argb == 0 || width == 0 || height == 0)
	{
		return;
	}

	const uint16_t control = m_Registers[RegBPLCON0];
	const bool hires = (control & 0x8000U) != 0;
	const bool interlaced = (control & 0x0004U) != 0;
	TDisplayGeometry geometry = GetDisplayGeometry (m_Registers,
		m_Standard, hires, width, height);
	bool capturedLineGeometry = UseCapturedBitplaneLines (&geometry,
		m_BitplaneLineWordCount, m_Standard, height);
	if (activeTop) *activeTop = geometry.originY;
	if (activeHeight)
	{
		unsigned visibleHeight = geometry.lineCount * geometry.rowScale;
		if (geometry.originY + visibleHeight > height)
			visibleHeight = height - geometry.originY;
		*activeHeight = visibleHeight;
	}
	if (activeRowScale) *activeRowScale = geometry.rowScale;
	const unsigned drawWidth = geometry.drawWidth;
	const unsigned planeCount = GetBitplaneCount (control, m_AgaEnabled);
	const bool dmaEnabled =
		(m_Registers[RegDMACONR] & (RegDmaMaster | RegDmaBitplanes))
		== (RegDmaMaster | RegDmaBitplanes);
	const uint16_t background = m_Registers[RegColor00] & 0x0FFFU;
	const uint8_t br = static_cast<uint8_t> (((background >> 8) & 15U) * 17U);
	const uint8_t bg = static_cast<uint8_t> (((background >> 4) & 15U) * 17U);
	const uint8_t bb = static_cast<uint8_t> ((background & 15U) * 17U);
	const uint32_t backgroundARGB = 0xFF000000U
		| (static_cast<uint32_t> (br) << 16)
		| (static_cast<uint32_t> (bg) << 8) | bb;
	bool clearSurface = !m_ARGBFieldSurfaceInitialized
		|| interlaced != m_ARGBFieldSurfaceInterlaced
		|| width != m_ARGBFieldSurfaceWidth
		|| height != m_ARGBFieldSurfaceHeight;
	if (clearSurface)
	{
		for (unsigned i = 0; i < width * height; ++i) argb[i] = backgroundARGB;
		m_ARGBFieldSurfaceInterlaced = interlaced;
		m_ARGBFieldSurfaceInitialized = true;
		m_ARGBFieldSurfaceWidth = width;
		m_ARGBFieldSurfaceHeight = height;
	}
	else if (!interlaced)
	{
		for (unsigned i = 0; i < width * height; ++i) argb[i] = backgroundARGB;
	}
	if ((!dmaEnabled || planeCount == 0) && !capturedLineGeometry)
	{
		OverlaySpritesARGB (bus, argb, width, height, geometry.originX,
			geometry.originY, drawWidth, geometry.lineCount, hires,
			geometry.rowScale, geometry.sourceLineOffset, interlaced,
			m_FieldParity);
		return;
	}

	const unsigned activePlanes = planeCount;
	const unsigned lineBytes = GetBitplaneFetchBytes (m_Registers,
		m_AgaEnabled, geometry.fetchWords);
	uint8_t spritePixels[640];
	uint8_t spritePriority[640];
	uint8_t playfieldPixels[640];
	uint8_t playfieldPriorities[640];
	const int16_t oddModulo = static_cast<int16_t> (m_Registers[RegBPL1MOD]);
	const int16_t evenModulo = static_cast<int16_t> (m_Registers[RegBPL2MOD]);
	uint32_t pointers[8];
	memcpy (pointers, m_BitplanePointers, sizeof pointers);
	SkipBitplaneLines (pointers, activePlanes, lineBytes, oddModulo,
		evenModulo, geometry.sourceLineOffset);
	const unsigned maxY = geometry.lineCount;

	for (unsigned y = 0; y < maxY; ++y)
	{
		const unsigned physicalLine = geometry.displayFirstLine + y;
		const uint16_t *lineRegisters = physicalLine < 312U
			&& m_BitplaneLineCaptureValid[physicalLine]
			? m_BitplaneLineRegisters[physicalLine] : m_Registers;
		const uint16_t lineControl = lineRegisters[RegBPLCON0];
		const unsigned lineFetchBytes = GetBitplaneFetchBytes (lineRegisters,
			m_AgaEnabled, GetBitplaneFetchWords (lineRegisters,
				(lineControl & 0x8000U) != 0U));
		const bool lineHires = (lineControl & 0x8000U) != 0U;
		const unsigned lineSourceWidth = lineHires ? 640U : 320U;
		const unsigned lineDrawWidth = width < lineSourceWidth
			? width : lineSourceWidth;
		const unsigned lineOriginX = width > lineSourceWidth
			? (width - lineSourceWidth) / 2U : 0U;
		unsigned linePlanes = GetBitplaneCount (lineControl, m_AgaEnabled);
		if (physicalLine < 312U
		    && m_BitplaneLineCaptureValid[physicalLine]
		    && m_BitplaneLineWordCount[physicalLine] == 0U)
			linePlanes = 0U;
		if ((lineRegisters[RegDMACONR]
		     & (RegDmaMaster | RegDmaBitplanes))
		    != (RegDmaMaster | RegDmaBitplanes)) linePlanes = 0U;
		const bool lineHAM6 = linePlanes == 6U && (lineControl & 0x0800U);
		const bool lineHAM8 = m_AgaEnabled && linePlanes == 8U
			&& (lineControl & 0x0800U);
		unsigned lineWordsToDraw = GetBitplaneFetchWords (lineRegisters,
			lineHires);
		if (lineWordsToDraw < lineSourceWidth / 16U)
			lineWordsToDraw = lineSourceWidth / 16U;
		if (lineWordsToDraw > 64U) lineWordsToDraw = 64U;
		const unsigned lineFirstFetchWord = lineHires
			? (lineWordsToDraw - lineSourceWidth / 16U) / 2U : 0U;
		const bool downsampleHires2x = lineHires
			&& lineDrawWidth * 2U == lineSourceWidth;
		const unsigned firstWordToDraw = downsampleHires2x
			? lineFirstFetchWord : 0U;
		unsigned endWordToDraw = downsampleHires2x
			? firstWordToDraw + lineSourceWidth / 16U : lineWordsToDraw;
		if (endWordToDraw > lineWordsToDraw) endWordToDraw = lineWordsToDraw;
		uint16_t hamColor = lineRegisters[RegColor00] & 0x0FFFU;
		uint32_t hamColorAGA = 0xFF000000U
			| (m_AGAPalette[0] & 0x00FFFFFFU);
		unsigned lineScroll[8];
		for (unsigned plane = 0; plane < 8U; ++plane)
			lineScroll[plane] = (lineRegisters[RegBPLCON1]
				>> ((plane & 1U) ? 4U : 0U)) & 15U;
		uint32_t rowPointers[8];
		memcpy (rowPointers, pointers, sizeof rowPointers);
		if (physicalLine < 312U
		    && m_BitplaneLineCaptureValid[physicalLine])
			memcpy (rowPointers, m_BitplaneLinePointers[physicalLine],
				sizeof rowPointers);
		unsigned outputY = geometry.originY + y * geometry.rowScale
			+ (interlaced && geometry.rowScale > 1U ? m_FieldParity : 0U);
		if (outputY >= height) continue;
		uint32_t *row = argb + outputY * width + lineOriginX;
		memset (playfieldPixels, 0, lineDrawWidth);
		memset (playfieldPriorities, 0, lineDrawWidth);
		for (unsigned wordIndex = firstWordToDraw;
		     wordIndex < endWordToDraw; ++wordIndex)
		{
			uint16_t planeWords[8] = {0, 0, 0, 0, 0, 0, 0, 0};
			for (unsigned plane = 0; plane < linePlanes; ++plane)
			{
				if (physicalLine < 312U && m_BitplaneLineWords != 0
				    && m_BitplaneLineCaptureValid[physicalLine]
				    && wordIndex < m_BitplaneLineWordCount[physicalLine])
				{
					const unsigned base = (physicalLine * 8U + plane) * 65U;
					planeWords[plane] = ReadScrolledPlaneWord (
						m_BitplaneLineWords + base, wordIndex, lineScroll[plane]);
				}
				else
					planeWords[plane] = ReadScrolledPlaneWord (bus,
						rowPointers[plane], wordIndex, lineScroll[plane]);
			}
			for (unsigned bit = downsampleHires2x ? 1U : 0U;
			     bit < 16U; bit += downsampleHires2x ? 2U : 1U)
			{
				int sourceX = static_cast<int> (wordIndex * 16U + bit)
					- static_cast<int> (lineFirstFetchWord * 16U);
				if (sourceX < 0
				    || static_cast<unsigned> (sourceX) >= lineSourceWidth) continue;
				TPlayfieldPixel pixel;
				if (linePlanes == 2U && !(lineControl & (1U << 10)))
				{
					unsigned shift = 15U - bit;
					unsigned raw = ((planeWords[0] >> shift) & 1U)
						| (((planeWords[1] >> shift) & 1U) << 1);
					unsigned priority = (lineRegisters[RegBPLCON2] >> 3) & 7U;
					pixel.index = pixel.paletteIndex = static_cast<uint8_t> (raw);
					pixel.priority = static_cast<uint8_t> (
						priority < 4U ? priority : 4U);
					pixel.halfBright = false;
				}
				else
					pixel = DecodePlayfieldPixel (planeWords, linePlanes, bit,
						lineControl, lineRegisters[RegBPLCON2], m_AgaEnabled);
				uint16_t color = 0;
				if (lineHAM6)
				{
					hamColor = DecodeHAM6Color (pixel.index, hamColor,
						lineRegisters + RegColor00);
					color = hamColor;
					pixel.halfBright = false;
				}
				else if (lineHAM8)
				{
					hamColorAGA = DecodeHAM8Color (pixel.index,
						hamColorAGA, m_AGAPalette);
					pixel.halfBright = false;
				}
				else if (!(m_AgaEnabled && linePlanes == 8U))
					color = lineRegisters[RegColor00 + pixel.paletteIndex]
						& 0x0FFFU;
				unsigned x;
				if (!MapSourcePixel (static_cast<unsigned> (sourceX),
					lineSourceWidth, lineDrawWidth, &x))
					continue;
				playfieldPixels[x] = (lineHAM6 || lineHAM8) ? 1U : pixel.index;
				playfieldPriorities[x] = pixel.priority;
				if (lineHAM8)
					row[x] = hamColorAGA;
				else if (m_AgaEnabled && linePlanes == 8U)
					row[x] = 0xFF000000U | (m_AGAPalette[pixel.paletteIndex]
						& 0x00FFFFFFU);
				else
				{
					unsigned red = ((color >> 8) & 15U) * 17U;
					unsigned green = ((color >> 4) & 15U) * 17U;
					unsigned blue = (color & 15U) * 17U;
					if (pixel.halfBright)
					{
						red >>= 1;
						green >>= 1;
						blue >>= 1;
					}
					row[x] = 0xFF000000U
						| (red << 16) | (green << 8) | blue;
				}
			}
		}
		for (unsigned plane = 0; plane < linePlanes; ++plane)
		{
			int modulo = (plane & 1U) ? evenModulo : oddModulo;
			pointers[plane] = static_cast<uint32_t> (
				pointers[plane] + lineFetchBytes + modulo) & 0x00FFFFFFU;
		}
		unsigned spriteLine = y + (geometry.displayFirstLine >= 0x2CU
			? geometry.displayFirstLine - 0x2CU : 0U);
		RenderSpriteLine (bus, spriteLine, spritePixels, spritePriority,
			lineSourceWidth, lineHires);
		for (unsigned sourceX = 0; sourceX < lineSourceWidth; ++sourceX)
		{
			unsigned x;
			if (!MapSourcePixel (sourceX, lineSourceWidth, lineDrawWidth, &x)
			    || spritePixels[sourceX] == 0xFFU
			    || (playfieldPixels[x] != 0U
				&& spritePriority[sourceX] >= playfieldPriorities[x])) continue;
			uint16_t color = lineRegisters[RegColor00 + spritePixels[sourceX]]
				& 0x0FFFU;
			unsigned red = ((color >> 8) & 15U) * 17U;
			unsigned green = ((color >> 4) & 15U) * 17U;
			unsigned blue = (color & 15U) * 17U;
			row[x] = 0xFF000000U | (red << 16) | (green << 8) | blue;
		}
		if (!interlaced && geometry.rowScale > 1U && outputY + 1U < height)
			memcpy (row + width, row, lineDrawWidth * sizeof (*row));
	}
}

void ECSChipset::GetBitplaneCaptureStats (BitplaneCaptureStats *stats) const
{
	if (stats == 0) return;
	memset (stats, 0, sizeof *stats);
	stats->firstLine = 0xFFFFFFFFU;
	stats->firstNonzeroLine = 0xFFFFFFFFU;
	if (m_BitplaneLineWords == 0) return;
	for (unsigned line = 0; line < 312U; ++line)
	{
		if (!m_BitplaneLineCaptureValid[line]) continue;
		unsigned words = m_BitplaneLineWordCount[line];
		if (!words) continue;
		++stats->capturedLines;
		unsigned planes = GetBitplaneCount (
			m_BitplaneLineRegisters[line][RegBPLCON0], m_AgaEnabled);
		if (stats->firstLine == 0xFFFFFFFFU)
		{
			stats->firstLine = line;
			stats->firstPlanePointer = m_BitplaneLinePointers[line][0];
			const unsigned base = line * 8U * 65U;
			for (unsigned i = 0; i < 4U && i < words; ++i)
				stats->firstPlaneWords[i] = m_BitplaneLineWords[base + i];
		}
		for (unsigned plane = 0; plane < planes; ++plane)
		{
			const unsigned base = (line * 8U + plane) * 65U;
			for (unsigned word = 0; word < words; ++word)
			{
				++stats->fetchedWords;
				uint16_t value = m_BitplaneLineWords[base + word];
				if (!value) continue;
				++stats->nonzeroWords;
				if (stats->firstNonzeroLine == 0xFFFFFFFFU)
				{
					stats->firstNonzeroLine = line;
					for (unsigned i = 0; i < 4U && i < words; ++i)
						stats->firstNonzeroWords[i] =
							m_BitplaneLineWords[base + i];
				}
			}
		}
	}
}

bool ECSChipset::GetBitplaneLineStats (unsigned line,
					       BitplaneLineStats *stats) const
{
	if (stats == 0 || line >= 312U || m_BitplaneLineWords == 0
	    || !m_BitplaneLineCaptureValid[line])
		return false;
	memset (stats, 0, sizeof *stats);
	stats->valid = true;
	stats->wordCount = m_BitplaneLineWordCount[line];
	stats->control = m_BitplaneLineRegisters[line][RegBPLCON0];
	stats->dmaControl = m_BitplaneLineRegisters[line][RegDMACONR];
	memcpy (stats->pointers, m_BitplaneLinePointers[line],
		sizeof stats->pointers);
	for (unsigned plane = 0; plane < 8U; ++plane)
	{
		const unsigned base = (line * 8U + plane) * 65U;
		for (unsigned word = 0; word < stats->wordCount; ++word)
		{
			uint16_t value = m_BitplaneLineWords[base + word];
			if (word < 4U) stats->firstWords[plane][word] = value;
			stats->nonzeroWords[plane] += value != 0U;
		}
	}
	return true;
}

void ECSChipset::RenderIndexedFrame (const MemoryBus &bus, uint8_t *indices,
				     uint32_t *palette, unsigned width,
				     unsigned height, uint8_t *rowField,
				     unsigned paletteEntries,
				     unsigned *activeTop,
				     unsigned *activeHeight,
				     uint32_t *rowPalettes,
				     unsigned *activeRowScale)
{
	if (indices == 0 || palette == 0 || width == 0 || height == 0) return;
	InitializePlaneNibblePixels ();
	const uint16_t control = m_Registers[RegBPLCON0];
	const bool agaEightPlaneOutput = m_AgaEnabled && paletteEntries >= 256U;
	const bool agaEightPlaneActive = agaEightPlaneOutput
		&& GetBitplaneCount (control, true) == 8U;

	if (agaEightPlaneActive)
	{
		for (unsigned i = 0; i < 256U; ++i)
			palette[i] = 0xFF000000U | (m_AGAPalette[i] & 0x00FFFFFFU);
	}
	else for (unsigned i = 0; i < 32U; ++i)
	{
		uint16_t color = m_Registers[RegColor00 + i] & 0x0FFFU;
		unsigned red = ((color >> 8) & 15U) * 17U;
		unsigned green = ((color >> 4) & 15U) * 17U;
		unsigned blue = (color & 15U) * 17U;
		palette[i] = 0xFF000000U | (red << 16) | (green << 8) | blue;
		palette[i + 32U] = 0xFF000000U | ((red >> 1) << 16)
			| ((green >> 1) << 8) | (blue >> 1);
	}

	const bool hires = (control & 0x8000U) != 0;
	const bool interlaced = (control & 0x0004U) != 0;
	TDisplayGeometry geometry = GetDisplayGeometry (m_Registers,
		m_Standard, hires, width, height);
	bool capturedLineGeometry = UseCapturedBitplaneLines (&geometry,
		m_BitplaneLineWordCount, m_Standard, height);
	if (activeTop) *activeTop = geometry.originY;
	if (activeHeight)
	{
		unsigned visibleHeight = geometry.lineCount * geometry.rowScale;
		if (geometry.originY + visibleHeight > height)
			visibleHeight = height - geometry.originY;
		*activeHeight = visibleHeight;
	}
	if (activeRowScale) *activeRowScale = geometry.rowScale;
	const unsigned drawWidth = geometry.drawWidth;
	const unsigned planeCount = GetBitplaneCount (control, agaEightPlaneOutput);
	const bool dmaEnabled =
		(m_Registers[RegDMACONR] & (RegDmaMaster | RegDmaBitplanes))
		== (RegDmaMaster | RegDmaBitplanes);
	// The indexed frame path is also used for HDMI and browser capture. Avoid
	// clearing two 640-byte scratch lines and decoding eight DMA channels for
	// every raster line when sprite DMA is disabled or every sprite list is null.
	// RenderSpriteLine consults these live registers, so this predicate matches
	// the state that routine would observe.
	bool renderSprites =
		(m_Registers[RegDMACONR] & (RegDmaMaster | RegDmaSprites))
		== (RegDmaMaster | RegDmaSprites);
	if (renderSprites)
	{
		renderSprites = false;
		for (unsigned sprite = 0; sprite < 8U; ++sprite)
		{
			unsigned reg = RegSPR0PTH + sprite * 2U;
			if ((m_Registers[reg] | m_Registers[reg + 1U]) != 0U)
			{
				renderSprites = true;
				break;
			}
		}
	}
	bool clearSurface = !m_IndexedFieldSurfaceInitialized
		|| interlaced != m_IndexedFieldSurfaceInterlaced
		|| width != m_IndexedFieldSurfaceWidth
		|| height != m_IndexedFieldSurfaceHeight;
	if (clearSurface)
	{
		memset (indices, 0, width * height);
		if (rowField)
			memset (rowField, interlaced ? m_FieldParity : 0U, height);
		m_IndexedFieldSurfaceInterlaced = interlaced;
		m_IndexedFieldSurfaceInitialized = true;
		m_IndexedFieldSurfaceWidth = width;
		m_IndexedFieldSurfaceHeight = height;
	}
	else if (!interlaced)
		memset (indices, 0, width * height);
	if (rowField && !interlaced)
		memset (rowField, 0, height);
	if ((!dmaEnabled || planeCount == 0U) && !capturedLineGeometry)
	{
		if (rowField)
		{
			for (unsigned y = 0; y < geometry.lineCount; ++y)
			{
				unsigned outputY = geometry.originY + y * geometry.rowScale
					+ (interlaced && geometry.rowScale > 1U
						? m_FieldParity : 0U);
				if (outputY < height)
					rowField[outputY] = interlaced ? m_FieldParity : 0U;
			}
		}
		if (rowPalettes)
			for (unsigned y = 0; y < geometry.lineCount; ++y)
			{
				unsigned outputY = geometry.originY + y * geometry.rowScale
					+ (interlaced && geometry.rowScale > 1U
						? m_FieldParity : 0U);
				if (outputY >= height) continue;
				memcpy (rowPalettes + outputY * 256U, palette,
					paletteEntries * sizeof (palette[0]));
				if (!interlaced && geometry.rowScale > 1U
				    && outputY + 1U < height)
					memcpy (rowPalettes + (outputY + 1U)
						* 256U,
						palette, paletteEntries * sizeof (palette[0]));
			}
		if (renderSprites)
			OverlaySpritesIndexed (bus, indices, width, height, geometry.originX,
				geometry.originY, drawWidth, geometry.lineCount, hires,
				geometry.rowScale, geometry.sourceLineOffset, interlaced,
				m_FieldParity);
		return;
	}

	const unsigned activePlanes = planeCount;
	const bool ham6 = activePlanes == 6U && (control & 0x0800U) != 0;
	const bool ham8 = agaEightPlaneActive && (control & 0x0800U) != 0;
	// Alpha byte of the last palette entry is a backwards-compatible transport
	// flag: HAM6 uses 0xFE and AGA HAM8 uses 0xFD. The pixel plane carries the
	// command code; HAM8's direct colors use palette entries 0-63.
	if (ham6) palette[63] = (palette[63] & 0x00FFFFFFU) | 0xFE000000U;
	if (ham8) palette[255] = (palette[255] & 0x00FFFFFFU) | 0xFD000000U;
	// Start retained/interlaced rows with the legacy field palette. Each raster
	// row below then receives its beam-time ECS/Lisa palette snapshot.
	if (rowPalettes && (clearSurface || !interlaced))
		for (unsigned y = 0; y < height; ++y)
			memcpy (rowPalettes + y * 256U, palette,
				paletteEntries * sizeof (palette[0]));
	const unsigned lineBytes = GetBitplaneFetchBytes (m_Registers,
		m_AgaEnabled, geometry.fetchWords);
	uint8_t spritePixels[640];
	uint8_t spritePriority[640];
	uint8_t playfieldPriorities[640];
	const int16_t oddModulo = static_cast<int16_t> (m_Registers[RegBPL1MOD]);
	const int16_t evenModulo = static_cast<int16_t> (m_Registers[RegBPL2MOD]);
	uint32_t pointers[8];
	memcpy (pointers, m_BitplanePointers, sizeof pointers);
	SkipBitplaneLines (pointers, activePlanes, lineBytes, oddModulo,
		evenModulo, geometry.sourceLineOffset);
	for (unsigned y = 0; y < geometry.lineCount; ++y)
	{
		const unsigned physicalLine = geometry.displayFirstLine + y;
		const uint16_t *lineRegisters = physicalLine < 312U
			&& m_BitplaneLineCaptureValid[physicalLine]
			? m_BitplaneLineRegisters[physicalLine] : m_Registers;
		const uint16_t lineControl = lineRegisters[RegBPLCON0];
		const unsigned lineFetchBytes = GetBitplaneFetchBytes (lineRegisters,
			m_AgaEnabled, GetBitplaneFetchWords (lineRegisters,
				(lineControl & 0x8000U) != 0U));
		const bool lineHires = (lineControl & 0x8000U) != 0U;
		const unsigned lineSourceWidth = lineHires ? 640U : 320U;
		const unsigned lineDrawWidth = width < lineSourceWidth
			? width : lineSourceWidth;
		const unsigned lineOriginX = width > lineSourceWidth
			? (width - lineSourceWidth) / 2U : 0U;
		unsigned linePlanes = GetBitplaneCount (lineControl,
			agaEightPlaneOutput);
		if (physicalLine < 312U
		    && m_BitplaneLineCaptureValid[physicalLine]
		    && m_BitplaneLineWordCount[physicalLine] == 0U)
			linePlanes = 0U;
		if ((lineRegisters[RegDMACONR]
		     & (RegDmaMaster | RegDmaBitplanes))
		    != (RegDmaMaster | RegDmaBitplanes)) linePlanes = 0U;
		const bool lineHAM6 = linePlanes == 6U && (lineControl & 0x0800U);
		const bool lineHAM8 = m_AgaEnabled && linePlanes == 8U
			&& (lineControl & 0x0800U);
		unsigned lineWordsToDraw = GetBitplaneFetchWords (lineRegisters,
			lineHires);
		if (lineWordsToDraw < lineSourceWidth / 16U)
			lineWordsToDraw = lineSourceWidth / 16U;
		if (lineWordsToDraw > 64U) lineWordsToDraw = 64U;
		const unsigned lineFirstFetchWord = lineHires
			? (lineWordsToDraw - lineSourceWidth / 16U) / 2U : 0U;
		const bool downsampleHires2x = lineHires
			&& lineDrawWidth * 2U == lineSourceWidth;
		const unsigned firstWordToDraw = downsampleHires2x
			? lineFirstFetchWord : 0U;
		unsigned endWordToDraw = downsampleHires2x
			? firstWordToDraw + lineSourceWidth / 16U : lineWordsToDraw;
		if (endWordToDraw > lineWordsToDraw) endWordToDraw = lineWordsToDraw;
		uint16_t hamColor = lineRegisters[RegColor00] & 0x0FFFU;
		uint32_t hamColorAGA = 0xFF000000U
			| (m_AGAPalette[0] & 0x00FFFFFFU);
		unsigned lineScroll[8];
		for (unsigned plane = 0; plane < 8U; ++plane)
			lineScroll[plane] = (lineRegisters[RegBPLCON1]
				>> ((plane & 1U) ? 4U : 0U)) & 15U;
		uint32_t rowPointers[8];
		memcpy (rowPointers, pointers, sizeof rowPointers);
		if (physicalLine < 312U
		    && m_BitplaneLineCaptureValid[physicalLine])
			memcpy (rowPointers, m_BitplaneLinePointers[physicalLine],
				sizeof rowPointers);
		unsigned outputY = geometry.originY + y * geometry.rowScale
			+ (interlaced && geometry.rowScale > 1U ? m_FieldParity : 0U);
		if (outputY >= height) continue;
		if (rowField) rowField[outputY] = interlaced ? m_FieldParity : 0U;
		if (rowPalettes)
		{
			uint32_t *linePalette = rowPalettes
				+ outputY * 256U;
			if (m_AgaEnabled && paletteEntries >= 256U
			    && GetBitplaneCount (lineControl, true) == 8U
			    && physicalLine < 312U
			    && m_BitplaneLineAGAPalette != 0
			    && m_BitplaneLineCaptureValid[physicalLine])
			{
				for (unsigned i = 0; i < 256U; ++i)
					linePalette[i] = 0xFF000000U
						| (m_BitplaneLineAGAPalette[physicalLine * 256U + i]
							& 0x00FFFFFFU);
				if (lineHAM8)
					linePalette[255] = (linePalette[255] & 0x00FFFFFFU)
						| 0xFD000000U;
			}
			else
			{
				for (unsigned i = 0; i < 32U && i < paletteEntries; ++i)
				{
					uint16_t color = lineRegisters[RegColor00 + i] & 0x0FFFU;
					unsigned red = ((color >> 8) & 15U) * 17U;
					unsigned green = ((color >> 4) & 15U) * 17U;
					unsigned blue = (color & 15U) * 17U;
					linePalette[i] = 0xFF000000U | (red << 16)
						| (green << 8) | blue;
					if (i + 32U < paletteEntries)
						linePalette[i + 32U] = 0xFF000000U
							| ((red >> 1) << 16) | ((green >> 1) << 8)
							| (blue >> 1);
				}
				if (lineHAM6 && paletteEntries > 63U)
					linePalette[63] = (linePalette[63] & 0x00FFFFFFU)
						| 0xFE000000U;
			}
			if (!interlaced && geometry.rowScale > 1U
			    && outputY + 1U < height)
				memcpy (linePalette + 256U, linePalette,
					paletteEntries * sizeof (linePalette[0]));
		}
	uint8_t *row = indices + outputY * width + lineOriginX;
		for (unsigned wordIndex = firstWordToDraw;
		     wordIndex < endWordToDraw; ++wordIndex)
		{
			uint16_t planeWords[8] = {0, 0, 0, 0, 0, 0, 0, 0};
			for (unsigned plane = 0; plane < linePlanes; ++plane)
			{
				if (physicalLine < 312U && m_BitplaneLineWords != 0
				    && m_BitplaneLineCaptureValid[physicalLine]
				    && wordIndex < m_BitplaneLineWordCount[physicalLine])
				{
					const unsigned base = (physicalLine * 8U + plane) * 65U;
					planeWords[plane] = ReadScrolledPlaneWord (
						m_BitplaneLineWords + base, wordIndex, lineScroll[plane]);
				}
				else
					planeWords[plane] = ReadScrolledPlaneWord (bus,
						rowPointers[plane], wordIndex, lineScroll[plane]);
			}
			const bool dualPlayfield = (lineControl & (1U << 10)) != 0U
				&& (lineControl & (1U << 11)) == 0U;
			const bool packedLowPlane = linePlanes >= 1U && linePlanes <= 8U
				&& !dualPlayfield && !lineHAM6 && !lineHAM8
				&& lineSourceWidth == 320U && lineDrawWidth == 320U
				&& !downsampleHires2x && lineFirstFetchWord == 0U;
			if (packedLowPlane)
			{
				unsigned outputX = wordIndex * 16U;
				if (outputX < lineDrawWidth)
				{
					unsigned pixels = lineDrawWidth - outputX;
					if (pixels > 16U) pixels = 16U;
					unsigned groups = pixels / 4U;
					if (linePlanes == 1U)
					{
						for (unsigned group = 0; group < groups; ++group)
						{
							unsigned shift = 12U - group * 4U;
							uint32_t packed = PlaneNibblePixels[
								(planeWords[0] >> shift) & 15U];
							memcpy (row + outputX + group * 4U, &packed,
								sizeof packed);
						}
					}
					else if (linePlanes == 2U)
					{
						for (unsigned group = 0; group < groups; ++group)
						{
							unsigned shift = 12U - group * 4U;
							unsigned p0 = (planeWords[0] >> shift) & 15U;
							unsigned p1 = (planeWords[1] >> shift) & 15U;
							uint32_t packed = Plane2NibblePixels[
								p0 | (p1 << 4)];
							memcpy (row + outputX + group * 4U, &packed,
								sizeof packed);
						}
					}
					else
					{
						for (unsigned group = 0; group < groups; ++group)
						{
							unsigned shift = 12U - group * 4U;
							uint32_t packed = 0U;
							for (unsigned plane = 0; plane < linePlanes; ++plane)
							{
								packed |= PlaneNibblePixels[
									(planeWords[plane] >> shift) & 15U]
									<< plane;
							}
							memcpy (row + outputX + group * 4U, &packed,
								sizeof packed);
						}
					}
					for (unsigned pixel = (pixels & ~3U); pixel < pixels; ++pixel)
					{
						unsigned bit = 15U - pixel;
						unsigned value = 0U;
						for (unsigned plane = 0; plane < linePlanes; ++plane)
							value |= ((planeWords[plane] >> bit) & 1U) << plane;
						row[outputX + pixel] = static_cast<uint8_t> (value);
					}
					unsigned priority = (lineRegisters[RegBPLCON2] >> 3) & 7U;
					if (renderSprites)
						memset (playfieldPriorities + outputX,
							priority < 4U ? priority : 4U, pixels);
				}
				continue;
			}
			// Priority bytes are only read by the sprite compositor. The packed
			// path writes its complete priority span above, so avoid clearing this
			// scratch line for games that have no active sprites.
			if (wordIndex == firstWordToDraw && renderSprites)
				memset (playfieldPriorities, 0, lineDrawWidth);
			for (unsigned bit = downsampleHires2x ? 1U : 0U;
			     bit < 16U; bit += downsampleHires2x ? 2U : 1U)
			{
				int sourceX = static_cast<int> (wordIndex * 16U + bit)
					- static_cast<int> (lineFirstFetchWord * 16U);
				if (sourceX < 0
				    || static_cast<unsigned> (sourceX) >= lineSourceWidth) continue;
				TPlayfieldPixel pixel;
				if (linePlanes == 2U && !(lineControl & (1U << 10)))
				{
					unsigned shift = 15U - bit;
					unsigned raw = ((planeWords[0] >> shift) & 1U)
						| (((planeWords[1] >> shift) & 1U) << 1);
					unsigned priority = (lineRegisters[RegBPLCON2] >> 3) & 7U;
					pixel.index = pixel.paletteIndex = static_cast<uint8_t> (raw);
					pixel.priority = static_cast<uint8_t> (
						priority < 4U ? priority : 4U);
					pixel.halfBright = false;
				}
				else
					pixel = DecodePlayfieldPixel (planeWords, linePlanes, bit,
						lineControl, lineRegisters[RegBPLCON2], m_AgaEnabled);
				unsigned x;
				if (!MapSourcePixel (static_cast<unsigned> (sourceX),
					lineSourceWidth, lineDrawWidth, &x)) continue;
				row[x] = pixel.index;
				if (lineHAM6) hamColor = DecodeHAM6Color (pixel.index, hamColor,
					lineRegisters + RegColor00);
				if (lineHAM8) hamColorAGA = DecodeHAM8Color (pixel.index,
					hamColorAGA, m_AGAPalette);
				playfieldPriorities[x] = pixel.priority;
			}
		}
		unsigned spriteLine = y + (geometry.displayFirstLine >= 0x2CU
			? geometry.displayFirstLine - 0x2CU : 0U);
		if (renderSprites)
		{
			RenderSpriteLine (bus, spriteLine, spritePixels, spritePriority,
				lineSourceWidth, lineHires);
			for (unsigned x = 0; x < lineDrawWidth; ++x)
			{
				unsigned spriteX = downsampleHires2x ? x * 2U + 1U : x;
				if (spritePixels[spriteX] == 0xFFU
				    || ((lineHAM6 || lineHAM8 || row[x] != 0U)
					&& spritePriority[spriteX] >= playfieldPriorities[x])) continue;
				row[x] = spritePixels[spriteX];
			}
		}
		if (!interlaced && geometry.rowScale > 1U && outputY + 1U < height)
			memcpy (row + width, row, lineDrawWidth);
		for (unsigned plane = 0; plane < linePlanes; ++plane)
		{
			int modulo = (plane & 1U) ? evenModulo : oddModulo;
			pointers[plane] = static_cast<uint32_t> (
				pointers[plane] + lineFetchBytes + modulo) & 0x00FFFFFFU;
		}
	}
}

uint8_t ECSChipset::ReadCIA (CIA cia, uint8_t reg)
{
	unsigned index = cia == CIA::A ? 0 : 1;
	reg &= 0x0FU;
	if (reg >= 4U && reg <= 7U)
	{
		unsigned timer = reg >= 6U ? 1U : 0U;
		uint16_t counter = m_CIATimers[index][timer].counter;
		return static_cast<uint8_t> ((reg & 1U) ? counter >> 8 : counter);
	}
	if (reg >= 8U && reg <= 10U)
	{
		if (reg == 10U && !m_CIATODIsLatched[index])
		{
			m_CIATODLatched[index] = m_CIATOD[index];
			m_CIATODIsLatched[index] = true;
		}
		uint32_t value = m_CIATODIsLatched[index]
			? m_CIATODLatched[index] : m_CIATOD[index];
		unsigned shift = (reg - 8U) * 8U;
		uint8_t result = static_cast<uint8_t> (value >> shift);
		if (reg == 8U) m_CIATODIsLatched[index] = false;
		return result;
	}
	if (reg == CIAICR)
	{
		uint8_t pending = m_CIAInterruptPending[index];
		uint8_t result = pending;
		if (pending & m_CIAInterruptMask[index])
		{
			result |= 0x80U;
		}
		m_CIAInterruptPending[index] = 0;
		m_Registers[RegINTREQR] &= static_cast<uint16_t> (
			~(1U << (index == 0U ? 3U : 13U)));
		return result;
	}
	if (cia == CIA::A && reg == 12U)
	{
		return m_CIARegisters[index][reg];
	}
	if (reg == 0U || reg == 1U)
	{
		uint8_t direction = m_CIARegisters[index][reg + 2U];
		uint8_t external = 0xFFU;
		if (cia == CIA::A && reg == 0U)
		{
			// CIA-A PRA inputs: /CHNG, /WPRO, /TK0, /RDY, /FIR0, /FIR1.
			if (m_FloppyImage == 0 || m_DiskChanged)
				external &= static_cast<uint8_t> (~(1U << 2));
			if (m_FloppyImage != 0)
			{
				if (m_DiskCylinder == 0U)
					external &= static_cast<uint8_t> (~(1U << 4));
				external &= static_cast<uint8_t> (~(1U << 3)); // Read-only media.
				if (m_DiskDriveSelected && m_DiskMotorOn
				    && m_DiskMotorSpinupCycles >= DiskMotorSpinupCpuCycles)
					external &= static_cast<uint8_t> (~(1U << 5));
			}
			if (m_JoystickFire[0] || m_MouseLeft[0])
				external &= static_cast<uint8_t> (~0x40U);
			if (m_JoystickFire[1] || m_MouseLeft[1])
				external &= static_cast<uint8_t> (~0x80U);
		}
		return static_cast<uint8_t> ((m_CIARegisters[index][reg] & direction)
			| (external & static_cast<uint8_t> (~direction)));
	}
	return m_CIARegisters[index][reg];
}

void ECSChipset::WriteCIA (CIA cia, uint8_t reg, uint8_t value)
{
	unsigned index = cia == CIA::A ? 0 : 1;
	reg &= 0x0FU;
	if (reg == CIAICR)
	{
		uint8_t bits = value & 0x1FU;
		m_CIAInterruptMask[index] = value & 0x80U
			? m_CIAInterruptMask[index] | bits
			: m_CIAInterruptMask[index] & static_cast<uint8_t> (~bits);
		uint16_t interruptBit = static_cast<uint16_t> (
			1U << (index == 0U ? 3U : 13U));
		if (m_CIAInterruptPending[index] & m_CIAInterruptMask[index])
			m_Registers[RegINTREQR] |= interruptBit;
		else
			m_Registers[RegINTREQR] &= static_cast<uint16_t> (~interruptBit);
		return;
	}
	if (reg >= 4U && reg <= 7U)
	{
		unsigned timer = reg >= 6U ? 1U : 0U;
		CIATimer &state = m_CIATimers[index][timer];
		if (reg & 1U)
			state.latch = static_cast<uint16_t> ((state.latch & 0x00FFU)
				| (static_cast<uint16_t> (value) << 8));
		else
		{
			state.latch = static_cast<uint16_t> ((state.latch & 0xFF00U) | value);
		}
		if (!state.running)
		{
			state.counter = state.latch;
			// The 8520 starts a stopped timer when its high latch byte is
			// written in one-shot mode, even if CRA/CRB START is clear. This
			// is how Kickstart's timer.device arms each queued delay.
			if ((reg & 1U) && state.oneShot)
			{
				state.running = true;
				// Keep the guest-visible START bit in step with the hardware
				// auto-start. It is cleared again by the one-shot underflow.
				m_CIARegisters[index][timer == 0U ? 14U : 15U] |= 0x01U;
			}
		}
		return;
	}
	if (reg >= 8U && reg <= 10U)
	{
		uint32_t *target = (m_CIARegisters[index][15] & 0x80U)
			? &m_CIAAlarm[index] : &m_CIATOD[index];
		unsigned shift = (reg - 8U) * 8U;
		*target = (*target & ~(0xFFU << shift))
			| (static_cast<uint32_t> (value) << shift);
		*target &= 0x00FFFFFFU;
		if (target == &m_CIATOD[index])
		{
			m_CIATODStopped[index] = reg != 8U;
			if (reg == 8U) m_CIATODStopped[index] = false;
		}
		return;
	}
	if (reg == 14U || reg == 15U)
	{
		unsigned timer = reg == 14U ? 0U : 1U;
		CIATimer &state = m_CIATimers[index][timer];
		state.oneShot = (value & 0x08U) != 0;
		if (value & 0x10U) state.counter = state.latch;
		state.running = (value & 0x01U) != 0;
		m_CIARegisters[index][reg] = static_cast<uint8_t> (value & ~0x10U);
		return;
	}
	m_CIARegisters[index][reg] = value;
	if (cia == CIA::B && (reg == 1U || reg == 3U))
	{
		uint8_t direction = m_CIARegisters[index][3];
		uint8_t pins = static_cast<uint8_t> (
			(m_CIARegisters[index][1] & direction) | ~direction);
		UpdateFloppyControl (pins, reg == 1U);
	}
}

void ECSChipset::SetJoystick (unsigned port, int8_t horizontal,
			      int8_t vertical, bool fire, bool fire2)
{
	if (port >= 2U)
	{
		return;
	}
	m_JoystickHorizontal[port] = horizontal < 0 ? -1 : horizontal > 0 ? 1 : 0;
	m_JoystickVertical[port] = vertical < 0 ? -1 : vertical > 0 ? 1 : 0;
	m_JoystickFire[port] = fire;
	m_JoystickFire2[port] = fire2;
}

void ECSChipset::SetMouse (unsigned port, int16_t deltaX, int16_t deltaY,
			   bool leftButton, bool rightButton)
{
	if (port >= 2U) return;
	if (deltaX > 127) deltaX = 127;
	if (deltaX < -127) deltaX = -127;
	if (deltaY > 127) deltaY = 127;
	if (deltaY < -127) deltaY = -127;
	m_MouseX[port] = static_cast<uint8_t> (m_MouseX[port] + deltaX);
	m_MouseY[port] = static_cast<uint8_t> (m_MouseY[port] + deltaY);
	m_MouseLeft[port] = leftButton;
	m_MouseRight[port] = rightButton;
}

bool ECSChipset::QueueKeyboardCode (uint8_t keycode)
{
	if (m_KeyboardCount >= sizeof m_KeyboardQueue) return false;
	unsigned tail = (m_KeyboardHead + m_KeyboardCount)
		% sizeof m_KeyboardQueue;
	m_KeyboardQueue[tail] = keycode;
	++m_KeyboardCount;
	if (!m_KeyboardTransmitting && !m_KeyboardWaitingAck)
		StartNextKeyboardByte ();
	return true;
}

void ECSChipset::StartNextKeyboardByte ()
{
	if (m_KeyboardCount == 0U) return;
	m_KeyboardCurrentCode = m_KeyboardQueue[m_KeyboardHead];
	m_KeyboardHead = static_cast<uint8_t> (
		(m_KeyboardHead + 1U) % sizeof m_KeyboardQueue);
	--m_KeyboardCount;
	m_KeyboardShiftRegister = 0;
	m_KeyboardBitIndex = 0;
	m_KeyboardClockPhase = 0;
	// KDAT changes 20 us before KCLK falls; one further 20 us low phase
	// ends at KCLK's rising edge, where CIA-A CNT samples KDAT.
	m_KeyboardCyclesToEdge = m_Standard == VideoStandard::PAL ? 142U : 143U;
	m_KeyboardTransmitting = true;
	m_KeyboardWaitingAck = false;
	m_KeyboardAckCycles = 0;
}

void ECSChipset::SetCIAInterrupt (CIA cia, uint8_t sources)
{
	unsigned index = cia == CIA::A ? 0 : 1;
	m_CIAInterruptPending[index] |= sources & 0x1FU;
	if (m_CIAInterruptPending[index] & m_CIAInterruptMask[index])
	{
		unsigned interruptBit = cia == CIA::A ? 3U : 13U;
		m_Registers[RegINTREQR] |= static_cast<uint16_t> (1U << interruptBit);
	}
}

void ECSChipset::StepBitplaneDMA (const MemoryBus &bus)
{
	// Capture the DDF fetch window at its beam position. Individual Agnus bus
	// slots are not arbitrated yet, but row contents and pointer/modulo updates
	// are now observed at beam time rather than synthesized after a frame.
	const unsigned displayLine = m_Line;
	if (displayLine >= 312U) return;
	memcpy (m_BitplaneLineRegisters[displayLine], m_Registers,
		sizeof m_Registers);
	if (m_BitplaneLineAGAPalette != 0)
		memcpy (m_BitplaneLineAGAPalette + displayLine * 256U, m_AGAPalette,
			256U * sizeof (m_BitplaneLineAGAPalette[0]));
	m_BitplaneLineCaptureValid[displayLine] = true;
	m_BitplaneLineWordCount[displayLine] = 0;
	memset (m_BitplaneLinePointers[displayLine], 0,
		sizeof m_BitplaneLinePointers[displayLine]);
	const uint16_t dma = m_Registers[RegDMACONR];
	const uint16_t control = m_Registers[RegBPLCON0];
	unsigned planes = GetBitplaneCount (control, m_AgaEnabled);
	if (planes == 0U
	    || (dma & (RegDmaMaster | RegDmaBitplanes))
		!= (RegDmaMaster | RegDmaBitplanes))
		return;

	unsigned first = (m_Registers[RegDIWSTRT] >> 8) & 0xFFU;
	unsigned stop = (m_Registers[RegDIWSTOP] >> 8) & 0xFFU;
	if (stop <= first) stop += 256U;
	unsigned line = m_Line;
	if (line < first) line += 256U;
	if (line < first || line >= stop || line >= 312U) return;

	const bool hires = (control & 0x8000U) != 0U;
	unsigned words = GetBitplaneFetchWords (m_Registers, hires);
	if (words > 64U) words = 64U;
	const unsigned wordsPerFetch = GetBitplaneWordsPerFetch (m_Registers,
		m_AgaEnabled);
	const unsigned fetchStride = GetBitplaneFetchStride (m_Registers,
		m_AgaEnabled);
	const unsigned fetchBytes = GetBitplaneFetchBytes (m_Registers,
		m_AgaEnabled, words);
	for (unsigned plane = 0; plane < planes; ++plane)
	{
		m_BitplaneLinePointers[displayLine][plane] = m_BitplanePointers[plane];
		if (m_BitplaneLineWords != 0)
		{
			const unsigned base = (displayLine * 8U + plane) * 65U;
			for (unsigned word = 0; word < words; ++word)
			{
				const unsigned fetch = word / wordsPerFetch;
				const unsigned lane = word % wordsPerFetch;
				m_BitplaneLineWords[base + word] = bus.Read16 (
					(m_BitplanePointers[plane] + fetch * fetchStride
						+ lane * 2U) & 0x00FFFFFFU);
			}
		}
	}
	m_BitplaneLineWordCount[displayLine] = static_cast<uint8_t> (words);
	for (unsigned plane = 0; plane < planes; ++plane)
	{
		const int16_t modulo = static_cast<int16_t> (
			m_Registers[(plane & 1U) ? RegBPL1MOD + 1U : RegBPL1MOD]);
		m_BitplanePointers[plane] = static_cast<uint32_t> (
			m_BitplanePointers[plane] + fetchBytes + modulo) & 0x00FFFFFFU;
		const unsigned pointerRegister = RegBPL1PTH + plane * 2U;
		m_Registers[pointerRegister] = static_cast<uint16_t> (
			m_BitplanePointers[plane] >> 16);
		m_Registers[pointerRegister + 1U] = static_cast<uint16_t> (
			m_BitplanePointers[plane]);
	}
}

void ECSChipset::AdvanceCpuCycles (uint32_t cycles, MemoryBus &bus)
{
	// CIA-A's CNT/SP pins are clocked by the keyboard, not by the CIA's
	// internal timer clock. Model the external edges against the emulated
	// 68000 clock: 20 us setup + 20 us low + 20 us high per bit.
	uint32_t remaining = cycles;
	while (remaining != 0U && m_KeyboardTransmitting)
	{
		if (remaining < m_KeyboardCyclesToEdge)
		{
			m_KeyboardCyclesToEdge -= remaining;
			remaining = 0;
			break;
		}
		remaining -= m_KeyboardCyclesToEdge;
		if (m_KeyboardClockPhase == 0U)
		{
			// KCLK falls after KDAT has been stable for 20 us.
			m_KeyboardClockPhase = 1U;
			m_KeyboardCyclesToEdge = m_Standard == VideoStandard::PAL
				? 142U : 143U;
		}
		else if (m_KeyboardClockPhase == 1U)
		{
			// Rising KCLK clocks the active-low KDAT level into CIA-A SDR.
			uint8_t bit = m_KeyboardBitIndex < 7U
				? static_cast<uint8_t> (6U - m_KeyboardBitIndex) : 7U;
			uint8_t wireBit = (m_KeyboardCurrentCode & (1U << bit))
				? 0U : 1U;
			m_KeyboardShiftRegister = static_cast<uint8_t> (
				(m_KeyboardShiftRegister << 1) | wireBit);
			++m_KeyboardBitIndex;
			m_KeyboardClockPhase = 2U;
			m_KeyboardCyclesToEdge = m_Standard == VideoStandard::PAL
				? 142U : 143U;
		}
		else
		{
			if (m_KeyboardBitIndex == 8U)
			{
				m_KeyboardTransmitting = false;
				m_KeyboardWaitingAck = true;
				m_KeyboardAckCycles = 0;
				m_CIARegisters[0][12] = m_KeyboardShiftRegister;
				SetCIAInterrupt (CIA::A, 1U << 3);
			}
			else
			{
				m_KeyboardClockPhase = 0U;
				m_KeyboardCyclesToEdge = m_Standard == VideoStandard::PAL
					? 142U : 143U;
			}
		}
	}
	// The Amiga acknowledges a received byte by changing CIA-A CRA bit 6 to
	// make SP/KDAT an output, holding it for >=85 us, then returning it to
	// input. Like a physical keyboard, do not send the next queued byte until
	// that host handshake has completed.
	if (m_KeyboardWaitingAck)
	{
		const bool spOutput = (m_CIARegisters[0][14] & 0x40U) != 0U;
		const uint32_t ackCyclesRequired = m_Standard == VideoStandard::PAL
			? 603U : 609U;
		if (spOutput)
		{
			uint32_t left = ackCyclesRequired - m_KeyboardAckCycles;
			m_KeyboardAckCycles += cycles < left ? cycles : left;
		}
		else if (m_KeyboardAckCycles >= ackCyclesRequired)
		{
			m_KeyboardWaitingAck = false;
			StartNextKeyboardByte ();
		}
		else
		{
			// The acknowledgement is one continuous low pulse; separated
			// short pulses do not add together to satisfy the 85 us minimum.
			m_KeyboardAckCycles = 0;
		}
	}
	if (m_DiskMotorOn
	    && m_DiskMotorSpinupCycles < DiskMotorSpinupCpuCycles)
	{
		uint32_t remaining = DiskMotorSpinupCpuCycles
			- m_DiskMotorSpinupCycles;
		m_DiskMotorSpinupCycles += cycles < remaining ? cycles : remaining;
	}
	else if (!m_DiskMotorOn
		 && m_DiskMotorOffCycles < DiskMotorCoastCpuCycles)
	{
		uint32_t remaining = DiskMotorCoastCpuCycles - m_DiskMotorOffCycles;
		m_DiskMotorOffCycles += cycles < remaining ? cycles : remaining;
		if (m_DiskMotorOffCycles == DiskMotorCoastCpuCycles)
		{
			m_DiskMotorSpinupCycles = 0;
			m_DiskPIOClockPhase = 0;
			m_DiskPIOStreamIndex = 0;
			m_DiskStreamIndex = 0;
			m_DiskClockPhase = 0;
			m_DiskPIOHighByte = false;
		}
	}
	AdvanceCIAs (cycles);
	// MC68000 cycle counts are at 7M; Denise/Agnus beam and DMA timing is at
	// the 3.55 MHz color clock. Preserve the half-cycle between CPU steps.
	uint32_t clockTotal = static_cast<uint32_t> (m_ColorClockPhase) + cycles;
	uint32_t clocks = clockTotal / 2U;
	m_ColorClockPhase = static_cast<uint8_t> (clockTotal & 1U);
	unsigned ddfStart = m_Registers[RegDDFSTRT] & 0x00FCU;
	unsigned ddfStop = m_Registers[RegDDFSTOP] & 0x00FCU;
	if (ddfStop < ddfStart) ddfStop += 0x0100U;
	while (clocks != 0)
	{
		// Denise latches the line's bitplane words at DDFSTRT. Reading them at
		// DDFSTOP lets CPU or copper writes made during the fetch window leak
		// into earlier pixels, and samples pointers too late for a line whose
		// display registers change while DMA is active.
		if (!m_BitplaneLineFetched && m_HPos == ddfStart)
		{
			StepBitplaneDMA (bus);
			m_BitplaneLineFetched = true;
		}
		// Alternating 227/228-clock lines represent the ECS 227.5-clock
		// horizontal period without accumulating fractional phase error.
		unsigned lineLength = (m_LineParity & 1U) ? 228U : 227U;
		unsigned toBoundary = lineLength - m_HPos;
		// Copper still consumes slots every four color clocks while executing
		// instructions. While parked at a beam WAIT, however, polling every
		// slot is unnecessary: find the first slot on this raster line whose
		// masked beam value passes the guest's actual WAIT comparator, then
		// advance directly to it. A wait-for-blitter remains on the old slot
		// cadence while the blitter is active because its completion is itself
		// a bus event and must be observed in order.
		bool copperWaitBlitterActive = m_CopperWaiting
			&& m_CopperWaitBlitter && m_BlitActive;
		bool copperSkipWaitPolling = false;
#if defined(AMIGA_ECS_TESTING)
		copperSkipWaitPolling = m_CopperWaitSkipEnabled
			&& m_CopperDMAActive && m_CopperWaiting
			&& !copperWaitBlitterActive;
#else
		copperSkipWaitPolling = m_CopperDMAActive && m_CopperWaiting
			&& !copperWaitBlitterActive;
#endif
		bool copperSlotRequired = m_CopperDMAActive
			&& !copperSkipWaitPolling;
		unsigned toCopperSlot = copperSlotRequired
			? 4U - m_CopperClockPhase : clocks;
		bool copperWaitWakeFound = false;
		unsigned copperWaitWakeHPos = 0xFFFFU;
		if (copperSkipWaitPolling)
		{
			if (!m_CopperWaitWakeComputed || m_CopperWaitWakeLine != m_Line)
			{
				m_CopperWaitWakeComputed = true;
				m_CopperWaitWakeLine = m_Line;
				m_CopperWaitWakeHPos = 0xFFFFU;
				unsigned firstSlot = (4U - (m_CopperClockPhase & 3U)) & 3U;
				if (firstSlot == 0U) firstSlot = 4U;
				for (unsigned distance = firstSlot;
				     distance <= toBoundary; distance += 4U)
				{
					uint16_t beam = static_cast<uint16_t> (
						((m_Line & 0x00FFU) << 8)
						| ((m_HPos + distance) & 0x00FEU));
					if ((beam & m_CopperWaitMask)
					    >= (m_CopperWaitPosition & m_CopperWaitMask))
					{
						m_CopperWaitWakeHPos = static_cast<uint16_t> (
							m_HPos + distance);
						break;
					}
				}
			}
			if (m_CopperWaitWakeHPos != 0xFFFFU
			    && m_CopperWaitWakeHPos >= m_HPos)
			{
				copperWaitWakeFound = true;
				copperWaitWakeHPos = m_CopperWaitWakeHPos;
			}
		}
		// An idle blitter owns no bus slots. Advancing the beam in two-clock
		// slices solely to call StepBlitter()'s inactive fast-return needlessly
		// multiplies the hot-loop work on the Zero W. Keep its slot phase only
		// while a blit is actually in progress; StartBlit resets the phase.
		bool blitterCanRun = m_BlitActive
			&& (m_Registers[RegDMACONR]
			    & (RegDmaMaster | RegDmaBlitter))
				== (RegDmaMaster | RegDmaBlitter);
#if defined(AMIGA_ECS_TESTING)
		if (m_BlitActive && !m_BlitPausedPollSkipEnabled)
			blitterCanRun = true;
#endif
		unsigned toBlitterSlot = blitterCanRun
			? 2U - m_BlitClockPhase : clocks;
		unsigned step = clocks < toBoundary ? clocks : toBoundary;
		if (!m_BitplaneLineFetched && ddfStart > m_HPos
		    && ddfStart < lineLength && step > ddfStart - m_HPos)
			step = ddfStart - m_HPos;
		if (step > toCopperSlot) step = toCopperSlot;
		if (copperWaitWakeFound && step > copperWaitWakeHPos - m_HPos)
			step = copperWaitWakeHPos - m_HPos;
		if (step > toBlitterSlot) step = toBlitterSlot;
		unsigned copperPhaseTotal = m_CopperClockPhase;
		bool copperSlotDue = false;
		if (m_CopperDMAActive)
		{
			copperPhaseTotal += step;
			if (copperSlotRequired && copperPhaseTotal >= 4U)
			{
				copperPhaseTotal -= 4U;
				copperSlotDue = true;
			}
			else if (copperSkipWaitPolling && copperWaitWakeFound
				 && m_HPos + step == copperWaitWakeHPos
				 && (copperPhaseTotal & 3U) == 0U)
			{
				copperSlotDue = true;
			}
			// Parked WAITs can span several Copper slots. Preserve their phase
			// modulo four without issuing the intermediate polls.
			m_CopperClockPhase = static_cast<uint8_t> (
				copperPhaseTotal & 3U);
		}
		m_HPos = static_cast<uint16_t> (m_HPos + step);
		clocks -= step;
		if (!m_BitplaneLineFetched && m_HPos == ddfStart)
		{
			StepBitplaneDMA (bus);
			m_BitplaneLineFetched = true;
		}
		bool diskSpinning = m_DiskMotorOn
			&& m_DiskMotorSpinupCycles >= DiskMotorSpinupCpuCycles
			&& m_DiskTrackValid && m_DiskTrackBuffer;
		if (diskSpinning && m_DiskDriveSelected)
		{
			m_DiskPIOClockPhase += step;
			while (m_DiskPIOClockPhase >= 57U)
			{
				m_DiskPIOClockPhase -= 57U;
				StepDiskPIO ();
			}
		}
		if (diskSpinning)
		{
			m_DiskClockPhase += step;
			while (m_DiskClockPhase >= 114U)
			{
				m_DiskClockPhase -= 114U;
				StepDiskDMA (bus);
				m_DiskStreamIndex = static_cast<uint16_t> (
					(m_DiskStreamIndex + 1U)
					% ADFImage::RawTrackWords);
				// Keep the parallel PIO byte reader in phase even across periods
				// when the drive was deselected.
				m_DiskPIOStreamIndex = m_DiskStreamIndex;
				m_DiskPIOHighByte = false;
			}
		}
		if (m_BlitActive && blitterCanRun)
		{
			m_BlitClockPhase = static_cast<uint8_t> (m_BlitClockPhase + step);
			if (m_BlitClockPhase == 2U)
			{
				m_BlitClockPhase = 0;
				StepBlitter (bus);
			}
		}
		else if (m_BlitActive)
		{
			// Both regular and line blitters are paused while either required
			// DMA enable is clear. Their handlers return without changing state,
			// so don't split beam advancement into two-clock no-op calls. Preserve
			// the slot phase for the instant the CPU re-enables DMA.
			m_BlitClockPhase = static_cast<uint8_t> (
				(m_BlitClockPhase + step) & 1U);
		}
		if (copperSlotDue && m_CopperDMAActive
		    && (!m_CopperWaiting || !m_CopperWaitBlitter || !m_BlitActive))
		{
			m_CopperWaitWakeComputed = false;
			StepCopper (bus);
			// Copper MOVE instructions can alter the DMA display window within
			// this CPU-cycle batch, so refresh the cached bounds at that event.
			ddfStart = m_Registers[RegDDFSTRT] & 0x00FCU;
			ddfStop = m_Registers[RegDDFSTOP] & 0x00FCU;
			if (ddfStop < ddfStart) ddfStop += 0x0100U;
		}
		if (m_HPos == lineLength)
		{
			m_HPos = 0;
			m_BitplaneLineFetched = false;
			++m_LineParity;
			++m_Line;
			if (m_Line == (m_Standard == VideoStandard::PAL ? 256U : 240U))
			{
				m_Registers[RegINTREQR] |= 1U << 5; // VERTB
				// Agnus reloads the first copper list at the start of each
				// vertical blank. Kickstart's system list uses this to reach
				// COP2LC after a prior frame's end-of-list wait; without the
				// reload, later LoadView copper lists remain parked forever.
				m_CopperPointer = m_CopperPointer1;
				m_CopperWaiting = false;
				m_CopperWaitBlitter = false;
				m_CopperWaitWakeComputed = false;
			}
			if (m_Line >= m_LinesPerFrame)
			{
				m_Line = 0;
				bool interlaced = (m_Registers[RegBPLCON0] & 0x0004U) != 0;
				if (interlaced)
				{
					m_FieldParity ^= 1U;
					m_LinesPerFrame = static_cast<uint16_t> (
						(m_Standard == VideoStandard::PAL ? 312U : 262U)
						+ m_FieldParity);
				}
				else
				{
					m_FieldParity = 0;
					m_LinesPerFrame = m_Standard == VideoStandard::PAL ? 312U : 262U;
				}
				++m_FrameCount;
				ClockCIATOD (0U);
				ClockCIATOD (1U);
			}
			UpdateInterruptRegisters ();
			SetBeamRegisters ();
		}
	}
}

void ECSChipset::ClockCIATOD (unsigned cia)
{
	if (m_CIATODStopped[cia]) return;
	m_CIATOD[cia] = (m_CIATOD[cia] + 1U) & 0x00FFFFFFU;
	if (m_CIATOD[cia] == m_CIAAlarm[cia])
	{
		m_CIAInterruptPending[cia] |= 1U << 2;
		if (m_CIAInterruptPending[cia] & m_CIAInterruptMask[cia])
			m_Registers[RegINTREQR] |= static_cast<uint16_t> (
				1U << (cia == 0U ? 3U : 13U));
	}
}

void ECSChipset::AdvanceCIAs (uint32_t clocks)
{
	// Both CIAs receive the Amiga E clock, one tenth of the 7M CPU clock.
	// When every timer is stopped, only the fractional divider phase changes.
	// Avoid iterating every E-clock tick through four no-op timer checks; keep
	// the exact phase so the first subsequent timer start remains cycle-aligned.
	if (!m_CIATimers[0][0].running && !m_CIATimers[0][1].running
	    && !m_CIATimers[1][0].running && !m_CIATimers[1][1].running)
	{
		m_CIAClockPhase = static_cast<uint32_t> (
			(static_cast<uint64_t> (m_CIAClockPhase) + clocks) % 10U);
		return;
	}
	uint64_t total = static_cast<uint64_t> (m_CIAClockPhase) + clocks;
	uint32_t ticks = static_cast<uint32_t> (total / 10U);
	m_CIAClockPhase = static_cast<uint32_t> (total % 10U);
	while (ticks-- != 0)
	{
		for (unsigned cia = 0; cia < 2U; ++cia)
		{
			ClockCIATimer (cia, 0U);
			// Timer B counts E-clock pulses in its default input mode. Cascade
			// modes are clocked from timer A underflow below.
			if (((m_CIARegisters[cia][15] >> 5) & 3U) == 0U)
				ClockCIATimer (cia, 1U);
		}
	}
}

void ECSChipset::ClockCIATimer (unsigned cia, unsigned timer)
{
	CIATimer &state = m_CIATimers[cia][timer];
	if (!state.running) return;
	if (state.counter == 0U)
	{
		state.counter = state.latch;
		m_CIAInterruptPending[cia] |= static_cast<uint8_t> (1U << timer);
		if (state.oneShot)
		{
			state.running = false;
			m_CIARegisters[cia][timer == 0U ? 14U : 15U] &=
				static_cast<uint8_t> (~0x01U);
		}
		if (timer == 0U && ((m_CIARegisters[cia][15] >> 5) & 3U) == 2U)
			ClockCIATimer (cia, 1U);
		if (m_CIAInterruptPending[cia] & m_CIAInterruptMask[cia])
			m_Registers[RegINTREQR] |= static_cast<uint16_t> (
				1U << (cia == 0U ? 3U : 13U));
	}
	else
	{
		--state.counter;
	}
}

void ECSChipset::SetBeamRegisters ()
{
	// ECS VPOSR exposes Agnus identity in bits 14..8, LOF in bit 15,
	// and V10..V8 in bits 2..0. Each successive raster field alternates parity.
	m_Registers[RegVPOSR] = static_cast<uint16_t> (
		(m_FieldParity << 15)
		| (m_Standard == VideoStandard::PAL ? 0x2000U : 0x3000U)
		| ((m_Line >> 8) & 0x0007U));
	m_Registers[RegVHPOSR] = static_cast<uint16_t> (((m_Line & 0xFFU) << 8)
		| (m_HPos & 0xFFU));
}

void ECSChipset::UpdateInterruptRegisters ()
{
	m_Registers[RegINTENAR] &= 0x7FFFU;
	m_Registers[RegINTREQR] &= 0x7FFFU;
}

unsigned ECSChipset::InterruptLevel () const
{
	uint16_t pending = m_Registers[RegINTREQR] & m_Registers[RegINTENAR];
	if (!(pending && (m_Registers[RegINTENAR] & 0x4000U))) return 0;
	if (pending & 0x6000U) return 6;
	if (pending & 0x1800U) return 5;
	if (pending & 0x0780U) return 4;
	if (pending & 0x0070U) return 3;
	if (pending & 0x0008U) return 2;
	if (pending & 0x0007U) return 1;
	return 0;
}

} // namespace amiga
