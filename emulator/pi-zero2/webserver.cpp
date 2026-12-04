#include "webserver.h"
#include "slot_update.h"
#include "amiga/bmp_encoder.h"
#include "amiga/indexed_video.h"
#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
#include "zero2_rgb565_scaler.h"
#endif

#include <circle/sched/mutex.h>
#include <circle/sched/scheduler.h>
#include <circle/sched/task.h>
#include <circle/timer.h>
#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
#include <circle/atomic.h>
#include <circle/memory.h>
#include <circle/multicore.h>
#endif
#include <circle/net/in.h>
#include <circle/net/socket.h>
#include <fatfs/ff.h>
#include <stdlib.h>
#include <string.h>

namespace
{
const unsigned FrameWidth = 320;
const unsigned FrameHeight = 512;
const unsigned MaxBMPSize = 54U + FrameWidth * 3U * FrameHeight;
const unsigned AudioFramesPerRequest = 4096;
const unsigned MaxContentSize = MaxBMPSize;
const unsigned MaxMultipartSize = amiga_update::MaxImageBytes + 4096U;
static const char IndexPage[] =
#include "index.h"
;
static const char DiskCatalog[] =
#include "disk_catalog.h"
;
static uint32_t FramePixels[FrameWidth * FrameHeight];
static uint16_t FramePixels565[FrameWidth * FrameHeight];
static uint8_t FrameIndices[FrameWidth * FrameHeight];
static uint32_t FrameRowPalettes[FrameHeight][amiga::AGAIndexedPaletteEntries];
static uint32_t FramePalette[amiga::AGAIndexedPaletteEntries];
static uint32_t FrameFieldPalettes[2][amiga::AGAIndexedPaletteEntries];

static uint16_t ToRGB565 (uint32_t argb)
{
	return static_cast<uint16_t> ((((argb >> 16) & 0xF8U) << 8)
		| (((argb >> 8) & 0xFCU) << 3) | ((argb & 0xF8U) >> 3));
}
static unsigned FramePaletteEntries = amiga::IndexedPaletteEntries;

static volatile unsigned PerfWindowUS;
static volatile unsigned PerfRunUS;
static volatile unsigned PerfAudioUS;
static volatile unsigned PerfCaptureUS;
static volatile unsigned PerfIndexedRenderUS;
static volatile unsigned PerfPaletteExpandUS;
static volatile unsigned PerfHDMIUS;
static volatile unsigned PerfHDMIRGBConvertUS;
static volatile unsigned PerfHDMIScaleUS;
static volatile unsigned PerfHDMISetAreaUS;
static volatile unsigned PerfHDMIVSyncUS;
static volatile unsigned PerfHDMIFlipUS;
static volatile unsigned PerfYieldUS;
static volatile unsigned PerfOtherUS;
static unsigned FrameActiveTop;
static unsigned FrameActiveHeight = FrameHeight;
static uint8_t FrameRowField[FrameHeight];
static bool FrameFieldPalettesValid;
static bool FrameLastInterlaced;
static uint32_t FrameSequence;
static uint64_t FrameAudioPTS;
static amiga::StereoPCMFrame AudioFrames[AudioFramesPerRequest];
static uint8_t AudioBytes[AudioFramesPerRequest * 4U];
static CMutex FrameMutex;
static CMutex UpdateMutex;

static bool SameRowPalettes (const uint32_t *previous)
{
	for (unsigned y = 0; y < FrameHeight; ++y)
		if (memcmp (previous + y * amiga::AGAIndexedPaletteEntries,
			    FrameRowPalettes[y], FramePaletteEntries * sizeof (uint32_t)) != 0)
			return false;
	return true;
}

class CUpdateGuard
{
public:
	CUpdateGuard () : m_Locked (UpdateMutex.TryAcquire ()) {}
	~CUpdateGuard () { if (m_Locked) UpdateMutex.Release (); }
	bool IsLocked () const { return m_Locked; }

private:
	bool m_Locked;
};

class CMachineGuard
{
public:
	CMachineGuard (CMutex *mutex) : m_Mutex (mutex)
	{
		if (m_Mutex) m_Mutex->Acquire ();
	}
	~CMachineGuard () { if (m_Mutex) m_Mutex->Release (); }

private:
	CMutex *m_Mutex;
};

static const unsigned StreamHeaderBytes = 28U;
static const unsigned StreamPaletteBytes =
	2U * amiga::AGAIndexedPaletteEntries * 4U;
static const unsigned StreamRowBytes = FrameHeight;
static const unsigned StreamPixelBytes = FrameWidth * FrameHeight;
static const unsigned StreamRowPaletteMaxBytes = 2U + FrameHeight
	* (4U + amiga::AGAIndexedPaletteEntries * 5U);
static const unsigned StreamMaxPacketBytes = 4U + StreamHeaderBytes
	+ StreamPaletteBytes + StreamRowBytes + StreamPixelBytes
	+ StreamRowPaletteMaxBytes + FrameHeight * 2U;
static const unsigned StreamAudioFrames = 1024U;

static void PutBE16 (uint8_t *p, uint16_t value)
{
	p[0] = static_cast<uint8_t> (value >> 8);
	p[1] = static_cast<uint8_t> (value);
}

static void PutBE32 (uint8_t *p, uint32_t value)
{
	p[0] = static_cast<uint8_t> (value >> 24);
	p[1] = static_cast<uint8_t> (value >> 16);
	p[2] = static_cast<uint8_t> (value >> 8);
	p[3] = static_cast<uint8_t> (value);
}

static uint32_t LoadAlignedWord (const uint8_t *p)
{
	uint32_t value;
	memcpy (&value, p, sizeof value);
	return value;
}

#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
// Capture is performed by core 0 while it owns the Amiga machine. The only
// cross-core input is this immutable, bounded snapshot; the network stack and
// socket remain on core 0. A ready snapshot may be replaced by a newer one,
// while a snapshot being encoded is never touched by the producer.
struct TVideoSnapshot
{
	uint8_t indices[StreamPixelBytes];
	uint32_t rowPalettes[FrameHeight * amiga::AGAIndexedPaletteEntries];
	uint32_t fieldPalettes[2U * amiga::AGAIndexedPaletteEntries];
	uint8_t rowField[FrameHeight];
	uint32_t sequence;
	uint64_t audioPTS;
	unsigned paletteEntries;
	unsigned activeTop;
	unsigned activeHeight;
	volatile int state;
};

// The worker receives only copied RGB565 pixels. States are FREE=0,
// WRITING=1, READY=2, SCALING=3, SCALED=4, and DISPLAY_READING=5.
struct TScaleSlot
{
	uint16_t source[FrameWidth * FrameHeight];
	uint16_t output[amiga_zero2::OutputWidth * amiga_zero2::OutputHeight];
	unsigned activeTop;
	unsigned activeHeight;
	uint32_t sequence;
	volatile int state;
};

class CZero2VideoEncoder : public CMultiCoreSupport
{
public:
	CZero2VideoEncoder ()
	: CMultiCoreSupport (CMemorySystem::Get ()), m_Snapshots (0),
	  m_ScaleSlots (0),
	  m_Packet (0), m_Previous (0), m_PreviousRowPalettes (0),
	  m_PreviousPaletteEntries (amiga::IndexedPaletteEntries),
	  m_PreviousActiveTop (0), m_PreviousActiveHeight (FrameHeight),
	  m_LastSequence (0), m_HavePrevious (false), m_Epoch (0),
	  m_WorkerEpoch (0), m_Active (0), m_OutputState (0),
	  m_OutputLength (0), m_OutputEpoch (0), m_Dropped (0)
	{
		m_Snapshots = new TVideoSnapshot[2];
		if (m_Snapshots)
			for (unsigned i = 0; i < 2U; ++i)
				m_Snapshots[i].state = 0;
		m_ScaleSlots = new TScaleSlot[2];
		if (m_ScaleSlots)
			for (unsigned i = 0; i < 2U; ++i)
				m_ScaleSlots[i].state = 0;
		m_Packet = new uint8_t[StreamMaxPacketBytes];
		m_Previous = new uint8_t[StreamPixelBytes];
		m_PreviousRowPalettes = new uint32_t[
			FrameHeight * amiga::AGAIndexedPaletteEntries];
	}

	boolean IsReady () const
	{
		return m_Snapshots && m_ScaleSlots && m_Packet && m_Previous
			&& m_PreviousRowPalettes;
	}

	void BeginClient ()
	{
		AtomicIncrement (&m_Epoch);
		AtomicSet (&m_Active, 1);
		asm volatile ("sev");
	}

	void EndClient ()
	{
		AtomicSet (&m_Active, 0);
		AtomicIncrement (&m_Epoch);
		asm volatile ("sev");
	}

	void SubmitFrame ()
	{
		if (!IsReady ()) return;
		// Replace a stale pending or completed output, but never touch a slot
		// currently being scaled or synchronously consumed by core 0.
		TScaleSlot *scaleSlot = 0;
		for (unsigned i = 0; i < 2U; ++i)
		{
			int state = AtomicGet (&m_ScaleSlots[i].state);
			if ((state == 0 || state == 2 || state == 4)
			    && AtomicCompareExchange (&m_ScaleSlots[i].state, state, 1) == state)
			{
				scaleSlot = &m_ScaleSlots[i];
				break;
			}
		}
		if (scaleSlot)
		{
			memcpy (scaleSlot->source, FramePixels565,
				sizeof scaleSlot->source);
			scaleSlot->activeTop = FrameActiveTop;
			scaleSlot->activeHeight = FrameActiveHeight;
			scaleSlot->sequence = FrameSequence;
			AtomicSet (&scaleSlot->state, 2);
			asm volatile ("sev");
		}
		else
		{
			AtomicIncrement (&m_Dropped);
		}
		if (!AtomicGet (&m_Active)) return;
		TVideoSnapshot *slot = 0;
		for (unsigned i = 0; i < 2U; ++i)
		{
			int state = AtomicGet (&m_Snapshots[i].state);
			if (state == 0 || state == 2)
			{
				if (AtomicCompareExchange (&m_Snapshots[i].state, state, 1) == state)
				{
					slot = &m_Snapshots[i];
					break;
				}
			}
		}
		if (!slot)
		{
			AtomicIncrement (&m_Dropped);
			return;
		}

		memcpy (slot->indices, FrameIndices, sizeof slot->indices);
		memcpy (slot->rowPalettes, FrameRowPalettes,
			sizeof slot->rowPalettes);
		memcpy (slot->fieldPalettes, FrameFieldPalettes,
			sizeof slot->fieldPalettes);
		memcpy (slot->rowField, FrameRowField, sizeof slot->rowField);
		slot->sequence = FrameSequence;
		slot->audioPTS = FrameAudioPTS;
		slot->paletteEntries = FramePaletteEntries;
		slot->activeTop = FrameActiveTop;
		slot->activeHeight = FrameActiveHeight;
		AtomicSet (&slot->state, 2);
		asm volatile ("sev");
	}

	unsigned TryTakePacket (const uint8_t **packet)
	{
		if (!packet) return 0;
		*packet = 0;
		if (AtomicCompareExchange (&m_OutputState, 2, 3) != 2) return 0;
		if (!AtomicGet (&m_Active)
		    || m_OutputEpoch != static_cast<unsigned> (AtomicGet (&m_Epoch)))
		{
			AtomicSet (&m_OutputState, 0);
			asm volatile ("sev");
			return 0;
		}
		*packet = m_Packet;
		return m_OutputLength;
	}

	bool AcquireScaledFrame (const uint16_t **pixels, uint32_t *sequence)
	{
		if (!pixels || !m_ScaleSlots) return false;
		*pixels = 0;
		int best = -1;
		for (unsigned i = 0; i < 2U; ++i)
			if (AtomicCompareExchange (&m_ScaleSlots[i].state, 4, 5) == 4)
			{
				if (best < 0 || static_cast<int32_t> (
					m_ScaleSlots[i].sequence
					- m_ScaleSlots[best].sequence) > 0)
				{
					if (best >= 0)
						AtomicSet (&m_ScaleSlots[best].state, 0);
					best = static_cast<int> (i);
				}
				else
					AtomicSet (&m_ScaleSlots[i].state, 0);
			}
		if (best < 0) return false;
		*pixels = m_ScaleSlots[best].output;
		m_AcquiredScaleSlot = best;
		if (sequence) *sequence = m_ScaleSlots[best].sequence;
		return true;
	}

	void ReleaseScaledFrame ()
	{
		if (m_AcquiredScaleSlot >= 0)
		{
			AtomicSet (&m_ScaleSlots[m_AcquiredScaleSlot].state, 0);
			m_AcquiredScaleSlot = -1;
			asm volatile ("sev");
		}
	}

	void ReleasePacket ()
	{
		AtomicSet (&m_OutputState, 0);
		asm volatile ("sev");
	}

	void Run (unsigned core) override
	{
		if (core != 1U) return;
		for (;;)
		{
			if (!IsReady ())
			{
				asm volatile ("wfe");
				continue;
			}
			if (ProcessScaleFrame ()) continue;
			if (!AtomicGet (&m_Active))
			{
				asm volatile ("wfe");
				continue;
			}
			unsigned epoch = static_cast<unsigned> (AtomicGet (&m_Epoch));
			if (epoch != m_WorkerEpoch)
			{
				m_WorkerEpoch = epoch;
				m_HavePrevious = false;
				m_LastSequence = 0;
			}

			TVideoSnapshot *frame = 0;
			for (unsigned i = 0; i < 2U; ++i)
			{
				if (AtomicCompareExchange (&m_Snapshots[i].state, 2, 3) == 2)
				{
					frame = &m_Snapshots[i];
					break;
				}
			}
			if (!frame)
			{
				asm volatile ("wfe");
				continue;
			}
			if (AtomicCompareExchange (&m_OutputState, 0, 1) != 0)
			{
				AtomicSet (&frame->state, 0);
				AtomicIncrement (&m_Dropped);
				continue;
			}

			unsigned bytes = EncodeFrame (*frame);
			if (epoch != static_cast<unsigned> (AtomicGet (&m_Epoch))
			    || !AtomicGet (&m_Active) || bytes == 0U)
			{
				AtomicSet (&m_OutputState, 0);
			}
			else
			{
				m_OutputLength = bytes;
				m_OutputEpoch = epoch;
				AtomicSet (&m_OutputState, 2);
			}
			AtomicSet (&frame->state, 0);
			asm volatile ("sev");
		}
	}

private:
	bool ProcessScaleFrame ()
	{
		int best = -1;
		for (unsigned i = 0; i < 2U; ++i)
			if (AtomicCompareExchange (&m_ScaleSlots[i].state, 2, 3) == 2)
			{
				best = static_cast<int> (i);
				break;
			}
		if (best < 0) return false;
		TScaleSlot &slot = m_ScaleSlots[best];
		amiga_zero2::ScaleRGB565 (slot.source, slot.output,
			slot.activeTop, slot.activeHeight);
		AtomicSet (&slot.state, 4);
		asm volatile ("sev");
		return true;
	}

	bool SameRows (const TVideoSnapshot &frame) const
	{
		for (unsigned y = 0; y < FrameHeight; ++y)
			if (memcmp (m_PreviousRowPalettes
					+ y * amiga::AGAIndexedPaletteEntries,
				    frame.rowPalettes
					+ y * amiga::AGAIndexedPaletteEntries,
				    frame.paletteEntries * sizeof (uint32_t)) != 0)
				return false;
		return true;
	}

	void CopyMetadata (const TVideoSnapshot &frame, unsigned *output,
			    uint8_t *packet, uint8_t flags, unsigned runCount)
	{
		packet[4] = 1U;
		packet[5] = static_cast<uint8_t> (flags | 8U);
		PutBE16 (packet + 6,
			amiga::IndexedVideoWirePaletteEntries (frame.paletteEntries));
		PutBE32 (packet + 8, frame.sequence);
		PutBE32 (packet + 12, static_cast<uint32_t> (frame.audioPTS >> 32));
		PutBE32 (packet + 16, static_cast<uint32_t> (frame.audioPTS));
		PutBE32 (packet + 20, runCount);
		packet[24] = 1U;
		packet[25] = 0U;
		PutBE16 (packet + 26, static_cast<uint16_t> (frame.activeTop));
		PutBE16 (packet + 28, static_cast<uint16_t> (frame.activeHeight));
		PutBE16 (packet + 30, 0U);
		*output = StreamHeaderBytes;
		if (flags & 2U)
		{
			for (unsigned field = 0; field < 2U; ++field)
				for (unsigned i = 0; i < frame.paletteEntries; ++i)
				{
					uint32_t color = frame.fieldPalettes[
						field * amiga::AGAIndexedPaletteEntries + i];
					unsigned offset = *output
						+ field * frame.paletteEntries * 4U + i * 4U;
					packet[4U + offset] = static_cast<uint8_t> (color >> 16);
					packet[5U + offset] = static_cast<uint8_t> (color >> 8);
					packet[6U + offset] = static_cast<uint8_t> (color);
					packet[7U + offset] = static_cast<uint8_t> (color >> 24);
				}
			*output += 2U * frame.paletteEntries * 4U;
		}
		if (flags & 4U)
		{
			memcpy (packet + 4U + *output, frame.rowField, StreamRowBytes);
			*output += StreamRowBytes;
		}
		if (flags & 32U)
		{
			unsigned eventCountOffset = *output;
			PutBE16 (packet + 4U + *output, 0U);
			*output += 2U;
			unsigned events = 0U;
			for (unsigned y = 0; y < FrameHeight; ++y)
			{
				const uint32_t *base = frame.fieldPalettes
					+ (frame.rowField[y] & 1U) * amiga::AGAIndexedPaletteEntries;
				const uint32_t *line = frame.rowPalettes
					+ y * amiga::AGAIndexedPaletteEntries;
				unsigned changed = 0U;
				for (unsigned i = 0; i < frame.paletteEntries; ++i)
					if (line[i] != base[i]) ++changed;
				if (!changed) continue;
				PutBE16 (packet + 4U + *output, static_cast<uint16_t> (y));
				PutBE16 (packet + 6U + *output, static_cast<uint16_t> (changed));
				*output += 4U;
				for (unsigned i = 0; i < frame.paletteEntries; ++i)
				{
					uint32_t color = line[i];
					if (color == base[i]) continue;
					packet[4U + (*output)++] = static_cast<uint8_t> (i);
					packet[4U + (*output)++] = static_cast<uint8_t> (color >> 16);
					packet[4U + (*output)++] = static_cast<uint8_t> (color >> 8);
					packet[4U + (*output)++] = static_cast<uint8_t> (color);
					packet[4U + (*output)++] = static_cast<uint8_t> (color >> 24);
				}
				++events;
			}
			PutBE16 (packet + 4U + eventCountOffset,
				static_cast<uint16_t> (events));
		}
	}

	unsigned EncodeFullIndices (const TVideoSnapshot &frame, unsigned output,
				     uint8_t *packet)
	{
		for (unsigned y = 0; y < FrameHeight; ++y)
		{
			const uint8_t *row = frame.indices + y * FrameWidth;
			unsigned encoded = 0;
			for (unsigned x = 0; x < FrameWidth; )
			{
				uint8_t value = row[x];
				unsigned run = 1U;
				while (x + run < FrameWidth && row[x + run] == value
				       && run < 255U) ++run;
				encoded += 2U;
				x += run;
			}
			bool raw = encoded >= FrameWidth;
			PutBE16 (packet + 4U + output,
				 static_cast<uint16_t> ((raw ? 0x8000U : 0U)
							 | (raw ? FrameWidth : encoded)));
			output += 2U;
			if (raw)
			{
				memcpy (packet + 4U + output, row, FrameWidth);
				output += FrameWidth;
				continue;
			}
			for (unsigned x = 0; x < FrameWidth; )
			{
				uint8_t value = row[x];
				unsigned run = 1U;
				while (x + run < FrameWidth && row[x + run] == value
				       && run < 255U) ++run;
				packet[4U + output++] = static_cast<uint8_t> (run);
				packet[4U + output++] = value;
				x += run;
			}
		}
		return output;
	}

	unsigned EncodeFrame (const TVideoSnapshot &frame)
	{
		if (!frame.sequence || (m_HavePrevious && frame.sequence == m_LastSequence))
			return 0;
		uint8_t flags = m_HavePrevious ? 0U : 1U;
		if (!m_HavePrevious || m_PreviousPaletteEntries != frame.paletteEntries
		    || memcmp (m_PreviousPalette, frame.fieldPalettes,
			       sizeof m_PreviousPalette) != 0)
			flags |= 2U;
		if (!m_HavePrevious || !SameRows (frame) || (flags & 2U))
			flags |= 32U;
		if (!m_HavePrevious || memcmp (m_PreviousRows, frame.rowField,
				       sizeof m_PreviousRows) != 0)
			flags |= 4U;
		if (!m_HavePrevious || m_PreviousActiveTop != frame.activeTop
		    || m_PreviousActiveHeight != frame.activeHeight)
			flags |= 16U;

		unsigned output;
		CopyMetadata (frame, &output, m_Packet, flags, 0U);
		unsigned runCount = 0;
		if (m_HavePrevious)
		{
			unsigned pixel = 0;
			while (pixel < StreamPixelBytes)
			{
				while (pixel + sizeof (uint32_t) <= StreamPixelBytes
				       && LoadAlignedWord (frame.indices + pixel)
					== LoadAlignedWord (m_Previous + pixel))
					pixel += sizeof (uint32_t);
				if (pixel == StreamPixelBytes) break;
				unsigned start = pixel;
				while (pixel + sizeof (uint32_t) <= StreamPixelBytes
				       && pixel - start <= 65532U - sizeof (uint32_t)
				       && LoadAlignedWord (frame.indices + pixel)
					!= LoadAlignedWord (m_Previous + pixel))
					pixel += sizeof (uint32_t);
				if (pixel + sizeof (uint32_t) > StreamPixelBytes)
					pixel = StreamPixelBytes;
				unsigned count = pixel - start;
				if (output + 6U + count > StreamMaxPacketBytes - 4U)
				{
					flags = 1U | 2U | 4U | 16U | 32U;
					CopyMetadata (frame, &output, m_Packet, flags, 0U);
					output = EncodeFullIndices (frame, output, m_Packet);
					runCount = 0;
					goto encoded;
				}
				PutBE32 (m_Packet + 4U + output, start);
				PutBE16 (m_Packet + 8U + output, static_cast<uint16_t> (count));
				memcpy (m_Packet + 10U + output, frame.indices + start, count);
				output += 6U + count;
				++runCount;
			}
		}
		else
			output = EncodeFullIndices (frame, output, m_Packet);
		PutBE32 (m_Packet + 20, runCount);
encoded:
		if (m_HavePrevious && output == StreamHeaderBytes
		    && !(flags & (2U | 4U | 16U)))
		{
			m_LastSequence = frame.sequence;
			return 0;
		}
		memcpy (m_Previous, frame.indices, StreamPixelBytes);
		m_PreviousPaletteEntries = frame.paletteEntries;
		m_PreviousActiveTop = frame.activeTop;
		m_PreviousActiveHeight = frame.activeHeight;
		memcpy (m_PreviousPalette, frame.fieldPalettes,
			sizeof m_PreviousPalette);
		memcpy (m_PreviousRowPalettes, frame.rowPalettes,
			FrameHeight * frame.paletteEntries * sizeof (uint32_t));
		memcpy (m_PreviousRows, frame.rowField, sizeof m_PreviousRows);
		m_LastSequence = frame.sequence;
		m_HavePrevious = true;
		PutBE32 (m_Packet, output);
		return output + 4U;
	}

	TVideoSnapshot *m_Snapshots;
	TScaleSlot *m_ScaleSlots;
	int m_AcquiredScaleSlot = -1;
	uint8_t *m_Packet;
	uint8_t *m_Previous;
	uint32_t *m_PreviousRowPalettes;
	uint32_t m_PreviousPalette[2U * amiga::AGAIndexedPaletteEntries];
	uint8_t m_PreviousRows[FrameHeight];
	unsigned m_PreviousPaletteEntries;
	unsigned m_PreviousActiveTop;
	unsigned m_PreviousActiveHeight;
	uint32_t m_LastSequence;
	bool m_HavePrevious;
	volatile int m_Epoch;
	unsigned m_WorkerEpoch;
	volatile int m_Active;
	volatile int m_OutputState;
	volatile unsigned m_OutputLength;
	volatile unsigned m_OutputEpoch;
	volatile int m_Dropped;
};

static CZero2VideoEncoder *s_pZero2VideoEncoder;

static CZero2VideoEncoder *GetZero2VideoEncoder ()
{
	return s_pZero2VideoEncoder;
}
#endif

// One persistent TCP connection multiplexes changed video pixels and timed
// PCM batches. Differential palette-index runs keep game updates affordable
// over the Zero W's Wi-Fi link.
class CAmigaAVStreamTask : public CTask
{
public:
	CAmigaAVStreamTask (CNetSubSystem *net, amiga::AmigaMachine *machine,
			    CMutex *machineMutex)
	: CTask (TASK_STACK_SIZE), m_Net (net), m_Machine (machine),
	  m_MachineMutex (machineMutex), m_Packet (0), m_Previous (0),
	  m_PreviousRowPalettes (0), m_PreviousPalette (), m_PreviousRows (),
	  m_PreviousPaletteEntries (amiga::IndexedPaletteEntries),
	  m_PreviousActiveTop (0U), m_PreviousActiveHeight (FrameHeight),
	  m_LastSequence (0),
	  m_HavePrevious (false), m_AudioEnabled (false), m_AudioScratch (0)
	{
#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
		m_Packet = new uint8_t[16U + StreamAudioFrames * 4U];
#else
		m_Packet = new uint8_t[StreamMaxPacketBytes];
		m_Previous = new uint8_t[StreamPixelBytes];
		m_PreviousRowPalettes = new uint32_t[
			FrameHeight * amiga::AGAIndexedPaletteEntries];
#endif
		m_AudioScratch = new amiga::StereoPCMFrame[StreamAudioFrames];
		SetName ("amiga-av-stream");
	}

	void Run () override
	{
#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
		if (!m_Net || !m_Packet || !m_AudioScratch || !GetZero2VideoEncoder ()) return;
#else
		if (!m_Net || !m_Packet || !m_Previous || !m_PreviousRowPalettes
		    || !m_AudioScratch) return;
#endif
		for (;;)
		{
			CSocket listener (m_Net, IPPROTO_TCP);
			if (listener.Bind (8081) < 0 || listener.Listen (1) < 0)
			{
				CScheduler::Get ()->MsSleep (1000U);
				continue;
			}
			for (;;)
			{
				CIPAddress remote;
				u16 port;
				CSocket *client = listener.Accept (&remote, &port);
				if (!client) { CScheduler::Get ()->Yield (); continue; }
				ServeClient (client);
				// ServeClient consumes and deletes accepted sockets on every path.
			}
		}
	}

private:
	bool ReceiveRequest (CSocket *client, char *request, unsigned capacity)
	{
		unsigned used = 0;
		client->SetOptionReceiveTimeout (5000000U);
		while (used + 1U < capacity)
		{
			int received = client->Receive (request + used, capacity - used - 1U, 0);
			if (received <= 0) return false;
			used += static_cast<unsigned> (received);
			request[used] = '\0';
			if (strstr (request, "\r\n\r\n")) return true;
		}
		return false;
	}

	void CopyFrameMetadata (unsigned *output, uint32_t sequence,
				uint64_t pts, uint8_t flags,
				unsigned runCount)
	{
		m_Packet[4] = 1U;
		m_Packet[5] = static_cast<uint8_t> (flags | 8U);
		const unsigned paletteEntries = FramePaletteEntries;
		PutBE16 (m_Packet + 6,
			amiga::IndexedVideoWirePaletteEntries (paletteEntries));
		PutBE32 (m_Packet + 8, sequence);
		PutBE32 (m_Packet + 12, static_cast<uint32_t> (pts >> 32));
		PutBE32 (m_Packet + 16, static_cast<uint32_t> (pts));
		PutBE32 (m_Packet + 20, runCount);
		// Versioned video-header extension: version, flags, active top/height,
		// reserved. Coordinates are in the fixed 320x512 raster surface.
		m_Packet[24] = 1U;
		m_Packet[25] = 0U;
		PutBE16 (m_Packet + 26, static_cast<uint16_t> (FrameActiveTop));
		PutBE16 (m_Packet + 28, static_cast<uint16_t> (FrameActiveHeight));
		PutBE16 (m_Packet + 30, 0U);
		*output = StreamHeaderBytes;
		if (flags & 2U)
		{
			for (unsigned field = 0; field < 2U; ++field)
			{
				for (unsigned i = 0; i < paletteEntries; ++i)
				{
					uint32_t color = FrameFieldPalettes[field][i];
					unsigned offset = *output
						+ field * paletteEntries * 4U + i * 4U;
					m_Packet[4U + offset] = static_cast<uint8_t> (color >> 16);
					m_Packet[5U + offset] = static_cast<uint8_t> (color >> 8);
					m_Packet[6U + offset] = static_cast<uint8_t> (color);
					m_Packet[7U + offset] = static_cast<uint8_t> (color >> 24);
				}
			}
			*output += 2U * paletteEntries * 4U;
		}
		if (flags & 4U)
		{
			memcpy (m_Packet + 4U + *output, FrameRowField, StreamRowBytes);
			*output += StreamRowBytes;
		}
		if (flags & 32U)
		{
			unsigned eventCountOffset = *output;
			PutBE16 (m_Packet + 4U + *output, 0U);
			*output += 2U;
			unsigned events = 0U;
			for (unsigned y = 0; y < FrameHeight; ++y)
			{
				const uint32_t *base = FrameFieldPalettes[FrameRowField[y] & 1U];
				const uint32_t *line = FrameRowPalettes[y];
				unsigned changed = 0U;
				for (unsigned i = 0; i < paletteEntries; ++i)
					if (line[i] != base[i]) ++changed;
				if (!changed) continue;
				PutBE16 (m_Packet + 4U + *output, static_cast<uint16_t> (y));
				PutBE16 (m_Packet + 6U + *output,
					static_cast<uint16_t> (changed));
				*output += 4U;
				for (unsigned i = 0; i < paletteEntries; ++i)
				{
					uint32_t color = line[i];
					if (color == base[i]) continue;
					m_Packet[4U + (*output)++] = static_cast<uint8_t> (i);
					m_Packet[4U + (*output)++] = static_cast<uint8_t> (color >> 16);
					m_Packet[4U + (*output)++] = static_cast<uint8_t> (color >> 8);
					m_Packet[4U + (*output)++] = static_cast<uint8_t> (color);
					m_Packet[4U + (*output)++] = static_cast<uint8_t> (color >> 24);
				}
				++events;
			}
			PutBE16 (m_Packet + 4U + eventCountOffset,
				static_cast<uint16_t> (events));
		}
	}

	unsigned EncodeFullIndices (unsigned output)
	{
		for (unsigned y = 0; y < FrameHeight; ++y)
		{
			const uint8_t *row = FrameIndices + y * FrameWidth;
			unsigned encoded = 0;
			for (unsigned x = 0; x < FrameWidth; )
			{
				uint8_t value = row[x];
				unsigned run = 1U;
				while (x + run < FrameWidth && row[x + run] == value
				       && run < 255U) ++run;
				encoded += 2U;
				x += run;
			}
			bool raw = encoded >= FrameWidth;
			PutBE16 (m_Packet + 4U + output,
				 static_cast<uint16_t> ((raw ? 0x8000U : 0U)
							 | (raw ? FrameWidth : encoded)));
			output += 2U;
			if (raw)
			{
				memcpy (m_Packet + 4U + output, row, FrameWidth);
				output += FrameWidth;
				continue;
			}
			for (unsigned x = 0; x < FrameWidth; )
			{
				uint8_t value = row[x];
				unsigned run = 1U;
				while (x + run < FrameWidth && row[x + run] == value
				       && run < 255U) ++run;
				m_Packet[4U + output++] = static_cast<uint8_t> (run);
				m_Packet[4U + output++] = value;
				x += run;
			}
		}
		return output;
	}

	unsigned BuildVideoPacket ()
	{
		FrameMutex.Acquire ();
		uint32_t sequence = FrameSequence;
		if (!sequence || (m_HavePrevious && sequence == m_LastSequence))
		{
			FrameMutex.Release ();
			return 0;
		}
		uint8_t flags = m_HavePrevious ? 0U : 1U;
		if (!m_HavePrevious
		    || m_PreviousPaletteEntries != FramePaletteEntries
		    || memcmp (m_PreviousPalette, FrameFieldPalettes,
			       sizeof m_PreviousPalette) != 0)
			flags |= 2U;
		if (!m_HavePrevious
		    || !SameRowPalettes (m_PreviousRowPalettes)
		    || (flags & 2U))
			flags |= 32U;
		if (!m_HavePrevious
		    || memcmp (m_PreviousRows, FrameRowField,
			       sizeof m_PreviousRows) != 0)
			flags |= 4U;
		if (!m_HavePrevious || m_PreviousActiveTop != FrameActiveTop
		    || m_PreviousActiveHeight != FrameActiveHeight)
			flags |= 16U;

		unsigned output;
		CopyFrameMetadata (&output, sequence, FrameAudioPTS, flags, 0U);
		unsigned runCount = 0;
		if (m_HavePrevious)
		{
			unsigned pixel = 0;
			while (pixel < StreamPixelBytes)
			{
				// The source buffers and each row are 4-byte aligned. Compare
				// four palette indices per iteration, which cuts the unchanged
				// scan's branch count by 4x on ARM1176. Delta runs may include
				// unchanged indices inside their first/last word; the browser
				// writes the current values, so the reconstructed frame stays exact.
				while (pixel + sizeof (uint32_t) <= StreamPixelBytes
				       && LoadAlignedWord (FrameIndices + pixel)
					== LoadAlignedWord (m_Previous + pixel))
					pixel += sizeof (uint32_t);
				if (pixel == StreamPixelBytes) break;
				unsigned start = pixel;
				while (pixel + sizeof (uint32_t) <= StreamPixelBytes
				       && pixel - start <= 65532U - sizeof (uint32_t)
				       && LoadAlignedWord (FrameIndices + pixel)
					!= LoadAlignedWord (m_Previous + pixel))
					pixel += sizeof (uint32_t);
				if (pixel + sizeof (uint32_t) > StreamPixelBytes)
					pixel = StreamPixelBytes;
				unsigned count = pixel - start;
				if (output + 6U + count > StreamMaxPacketBytes - 4U)
				{
					flags = 1U | 2U | 4U | 16U | 32U;
					CopyFrameMetadata (&output, sequence, FrameAudioPTS,
							  flags, 0U);
					output = EncodeFullIndices (output);
					runCount = 0;
					goto video_encoded;
				}
				PutBE32 (m_Packet + 4U + output, start);
				PutBE16 (m_Packet + 8U + output, static_cast<uint16_t> (count));
				memcpy (m_Packet + 10U + output, FrameIndices + start, count);
				output += 6U + count;
				++runCount;
			}
		}
		else
		{
			output = EncodeFullIndices (output);
		}
		PutBE32 (m_Packet + 20, runCount);
	video_encoded:
		if (m_HavePrevious && output == StreamHeaderBytes
		    && !(flags & (2U | 4U | 16U)))
		{
			m_LastSequence = sequence;
			FrameMutex.Release ();
			return 0;
		}
		memcpy (m_Previous, FrameIndices, StreamPixelBytes);
		m_PreviousPaletteEntries = FramePaletteEntries;
		m_PreviousActiveTop = FrameActiveTop;
		m_PreviousActiveHeight = FrameActiveHeight;
		memcpy (m_PreviousPalette, FrameFieldPalettes,
			sizeof m_PreviousPalette);
		for (unsigned y = 0; y < FrameHeight; ++y)
			memcpy (m_PreviousRowPalettes
				+ y * amiga::AGAIndexedPaletteEntries,
				FrameRowPalettes[y],
				FramePaletteEntries * sizeof (uint32_t));
		memcpy (m_PreviousRows, FrameRowField, sizeof m_PreviousRows);
		m_LastSequence = sequence;
		m_HavePrevious = true;
		PutBE32 (m_Packet, output);
		FrameMutex.Release ();
		return output + 4U;
	}

	unsigned BuildAudioPacket ()
	{
		if (!m_AudioEnabled) return 0;
		m_MachineMutex->Acquire ();
		amiga::ECSChipset &chipset = m_Machine->Chipset ();
		unsigned available = chipset.StreamAudioFramesAvailable ();
		if (available > StreamAudioFrames) available = StreamAudioFrames;
		uint64_t firstSample = chipset.AudioFramesProduced ()
			- chipset.StreamAudioFramesAvailable ();
		unsigned count = available
			? m_Machine->ReadStreamAudioFrames (m_AudioScratch, available) : 0U;
		m_MachineMutex->Release ();
		if (!count) return 0;
		unsigned payloadBytes = 12U + count * 4U;
		PutBE32 (m_Packet, payloadBytes);
		m_Packet[4] = 2U;
		m_Packet[5] = 0;
		PutBE16 (m_Packet + 6, static_cast<uint16_t> (count));
		PutBE32 (m_Packet + 8, static_cast<uint32_t> (firstSample >> 32));
		PutBE32 (m_Packet + 12, static_cast<uint32_t> (firstSample));
		for (unsigned i = 0; i < count; ++i)
		{
			uint16_t left = static_cast<uint16_t> (m_AudioScratch[i].left);
			uint16_t right = static_cast<uint16_t> (m_AudioScratch[i].right);
			unsigned offset = 16U + i * 4U;
			m_Packet[offset] = static_cast<uint8_t> (left);
			m_Packet[offset + 1U] = static_cast<uint8_t> (left >> 8);
			m_Packet[offset + 2U] = static_cast<uint8_t> (right);
			m_Packet[offset + 3U] = static_cast<uint8_t> (right >> 8);
		}
		return payloadBytes + 4U;
	}

	bool ServeClient (CSocket *client)
	{
		if (!client) return false;
		client->SetOptionSendTimeout (3000000U);
		char request[768];
		bool ok = ReceiveRequest (client, request, sizeof request);
		if (ok && strstr (request, "GET /video.stream") == 0)
			ok = false;
		if (ok)
		{
			m_AudioEnabled = strstr (request, "audio=1") != 0;
			m_HavePrevious = false;
			m_LastSequence = 0;
			static const char header[] =
				"HTTP/1.1 200 OK\r\n"
				"Content-Type: application/x-amiga-av-stream\r\n"
				"Access-Control-Allow-Origin: *\r\n"
				"Cache-Control: no-store, no-cache, must-revalidate\r\n"
				"Connection: close\r\n\r\n";
			ok = client->Send (header, sizeof header - 1U, 0)
				== static_cast<int> (sizeof header - 1U);
			#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
			if (ok) GetZero2VideoEncoder ()->BeginClient ();
			#endif
		}
		unsigned idleTicks = 0;
		while (ok)
		{
			// Send audio first so the browser can establish its clock anchor
			// before a larger initial video keyframe arrives.
			unsigned audio = BuildAudioPacket ();
			if (audio && client->Send (m_Packet, audio, 0)
			    != static_cast<int> (audio)) break;
			unsigned video = 0;
			const uint8_t *videoPacket = m_Packet;
			#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
			video = GetZero2VideoEncoder ()->TryTakePacket (&videoPacket);
			#else
			video = BuildVideoPacket ();
			#endif
			if (video)
			{
				int sent = client->Send (videoPacket, video, 0);
				#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
				GetZero2VideoEncoder ()->ReleasePacket ();
				#endif
				if (sent != static_cast<int> (video)) break;
			}
			if (!video && !audio)
			{
				CScheduler::Get ()->MsSleep (2U);
				if (++idleTicks >= 100U)
				{
					// A quiet desktop still needs periodic writes: otherwise a
					// disconnected browser can occupy the sole listener forever.
					PutBE32 (m_Packet, 12U);
					m_Packet[4] = 3U; // heartbeat, ignored by the browser decoder
					memset (m_Packet + 5U, 0, 8U);
					if (client->Send (m_Packet, 16U, 0) != 16) break;
					idleTicks = 0;
				}
			}
			else idleTicks = 0;
		}
		delete client;
		m_AudioEnabled = false;
		#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
		GetZero2VideoEncoder ()->EndClient ();
		#endif
		return true;
	}

	CNetSubSystem *m_Net;
	amiga::AmigaMachine *m_Machine;
	CMutex *m_MachineMutex;
	uint8_t *m_Packet;
	uint8_t *m_Previous;
	uint32_t *m_PreviousRowPalettes;
	uint32_t m_PreviousPalette[2U * amiga::AGAIndexedPaletteEntries];
	uint8_t m_PreviousRows[FrameHeight];
	unsigned m_PreviousPaletteEntries;
	unsigned m_PreviousActiveTop;
	unsigned m_PreviousActiveHeight;
	uint32_t m_LastSequence;
	bool m_HavePrevious;
	bool m_AudioEnabled;
	amiga::StereoPCMFrame *m_AudioScratch;
};

int FormValue (const char *form, const char *name, int defaultValue)
{
	if (form == 0 || name == 0) return defaultValue;
	size_t nameLength = strlen (name);
	const char *p = form;
	while ((p = strstr (p, name)) != 0)
	{
		if ((p == form || p[-1] == '&') && p[nameLength] == '=')
		{
			return atoi (p + nameLength + 1);
		}
		++p;
	}
	return defaultValue;
}

bool DecodeSourceField (const char *form, char *destination, unsigned capacity)
{
	if (form == 0 || destination == 0 || capacity < 2U) return false;
	const char *value = strstr (form, "source=");
	if (value == 0 || (value != form && value[-1] != '&')) return false;
	value += 7;
	unsigned written = 0;
	while (*value && *value != '&')
	{
		unsigned char ch = static_cast<unsigned char> (*value++);
		if (ch == '+') ch = ' ';
		else if (ch == '%')
		{
			if (value[0] == '\0' || value[1] == '\0') return false;
			unsigned char a = static_cast<unsigned char> (*value++);
			unsigned char b = static_cast<unsigned char> (*value++);
			unsigned hi = a >= '0' && a <= '9' ? a - '0'
				: a >= 'a' && a <= 'f' ? a - 'a' + 10
				: a >= 'A' && a <= 'F' ? a - 'A' + 10 : 16;
			unsigned lo = b >= '0' && b <= '9' ? b - '0'
				: b >= 'a' && b <= 'f' ? b - 'a' + 10
				: b >= 'A' && b <= 'F' ? b - 'A' + 10 : 16;
			if (hi > 15U || lo > 15U) return false;
			ch = static_cast<unsigned char> ((hi << 4) | lo);
		}
		if (written + 1U >= capacity || ch < 0x21U || ch > 0x7EU)
			return false;
		destination[written++] = static_cast<char> (ch);
	}
	destination[written] = '\0';
	if (written == 0U) return false;
	const char *slash = strchr (destination, '/');
	if (slash == 0 || slash == destination || slash[1] == '\0') return false;
	for (unsigned i = 0; i < written; ++i)
	{
		char ch = destination[i];
		if (!((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')
			|| (ch >= '0' && ch <= '9') || ch == '.' || ch == '-'
			|| ch == '_' || ch == ':' || ch == '/' || ch == '~'
			|| ch == '?' || ch == '=' || ch == '&' || ch == '%'))
			return false;
	}
	return true;
}

bool SaveSourceFile (const char *path, const char *source)
{
	FIL file;
	if (f_open (&file, path, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
		return false;
	UINT written = 0;
	unsigned length = strlen (source);
	FRESULT result = f_write (&file, source, length, &written);
	if (result == FR_OK && written == length)
		result = f_write (&file, "\r\n", 2, &written);
	FRESULT sync = f_sync (&file);
	FRESULT close = f_close (&file);
	if (result != FR_OK || sync != FR_OK || close != FR_OK || written != 2U)
		return false;
	FIL verify;
	if (f_open (&verify, path, FA_READ) != FR_OK) return false;
	char check[256];
	UINT read = 0;
	result = f_read (&verify, check, sizeof check - 1, &read);
	close = f_close (&verify);
	check[read < sizeof check ? read : sizeof check - 1] = '\0';
	return result == FR_OK && close == FR_OK && read == length + 2U
		&& memcmp (check, source, length) == 0
		&& check[length] == '\r' && check[length + 1U] == '\n';
}

static unsigned CatalogHex (char ch)
{
	if (ch >= '0' && ch <= '9') return static_cast<unsigned> (ch - '0');
	if (ch >= 'a' && ch <= 'f') return static_cast<unsigned> (ch - 'a' + 10);
	if (ch >= 'A' && ch <= 'F') return static_cast<unsigned> (ch - 'A' + 10);
	return 16U;
}

static bool DecodeCatalogQuery (const char *params, char *query,
				unsigned capacity)
{
	if (query == 0 || capacity < 2U) return false;
	query[0] = '\0';
	if (params == 0) return true;
	const char *value = strstr (params, "q=");
	if (value == 0 || (value != params && value[-1] != '&')) return true;
	value += 2;
	unsigned length = 0;
	while (*value && *value != '&')
	{
		unsigned char ch = static_cast<unsigned char> (*value++);
		if (ch == '+') ch = ' ';
		else if (ch == '%')
		{
			if (value[0] == '\0' || value[1] == '\0') return false;
			unsigned hi = CatalogHex (value[0]);
			unsigned lo = CatalogHex (value[1]);
			if (hi > 15U || lo > 15U) return false;
			ch = static_cast<unsigned char> ((hi << 4) | lo);
			value += 2;
		}
		if (ch < 0x20U || ch == 0x7FU || length + 1U >= capacity)
			return false;
		query[length++] = static_cast<char> (ch);
	}
	query[length] = '\0';
	return true;
}

static unsigned CatalogLower (unsigned char ch)
{
	return ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch;
}

static bool CatalogObjectMatches (const char *start, unsigned length,
				  const char *query)
{
	if (query[0] == '\0') return true;
	unsigned queryLength = strlen (query);
	if (queryLength > length) return false;
	for (unsigned i = 0; i + queryLength <= length; ++i)
	{
		unsigned j = 0;
		while (j < queryLength
		       && CatalogLower (static_cast<unsigned char> (start[i + j]))
			  == CatalogLower (static_cast<unsigned char> (query[j])))
			++j;
		if (j == queryLength) return true;
	}
	return false;
}

static bool BuildCatalogMatches (const char *params, u8 *buffer,
				 unsigned capacity, unsigned *length)
{
	char query[96];
	if (!DecodeCatalogQuery (params, query, sizeof query)
	    || buffer == 0 || length == 0 || capacity < 2U)
		return false;
	unsigned output = 0;
	buffer[output++] = '[';
	unsigned matches = 0;
	const char *cursor = DiskCatalog;
	while (*cursor && *cursor != '[') ++cursor;
	if (*cursor != '[') return false;
	++cursor;
	while (*cursor && *cursor != ']' && matches < 100U)
	{
		while (*cursor == ',' || *cursor == ' ' || *cursor == '\r'
		       || *cursor == '\n' || *cursor == '\t') ++cursor;
		if (*cursor == ']' || *cursor == '\0') break;
		if (*cursor != '{') return false;
		const char *start = cursor++;
		bool inString = false;
		bool escaped = false;
		while (*cursor)
		{
			char ch = *cursor;
			if (inString)
			{
				if (escaped) escaped = false;
				else if (ch == '\\') escaped = true;
				else if (ch == '"') inString = false;
			}
			else if (ch == '"') inString = true;
			else if (ch == '}') break;
			++cursor;
		}
		if (*cursor != '}') return false;
		unsigned objectLength = cursor + 1 - start;
		if (CatalogObjectMatches (start, objectLength, query))
		{
			if (output + objectLength + (matches ? 1U : 0U) + 1U > capacity)
				return false;
			if (matches) buffer[output++] = ',';
			memcpy (buffer + output, start, objectLength);
			output += objectLength;
			++matches;
		}
		++cursor;
	}
	if (output + 1U > capacity) return false;
	buffer[output++] = ']';
	*length = output;
	return true;
}
}

void StartAmigaVideoStream (CNetSubSystem *net,
			   amiga::AmigaMachine *machine,
			   CMutex *machineMutex)
{
	new CAmigaAVStreamTask (net, machine, machineMutex);
}

#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
boolean InitializeZero2VideoPipeline ()
{
	s_pZero2VideoEncoder = new CZero2VideoEncoder;
	if (!s_pZero2VideoEncoder || !s_pZero2VideoEncoder->IsReady ())
		return FALSE;
	return s_pZero2VideoEncoder->Initialize ();
}

bool AcquireZero2ScaledFrame (const uint16_t **pixels, uint32_t *sequence)
{
	return s_pZero2VideoEncoder
		&& s_pZero2VideoEncoder->AcquireScaledFrame (pixels, sequence);
}

void ReleaseZero2ScaledFrame ()
{
	if (s_pZero2VideoEncoder)
		s_pZero2VideoEncoder->ReleaseScaledFrame ();
}
#endif

CAmigaWebServer::CAmigaWebServer (CNetSubSystem *net,
				 amiga::AmigaMachine *machine,
				 CMutex *machineMutex,
				 bool kickstartReady,
				 volatile boolean *rebootRequested,
				 volatile boolean *loaderUpdateRequested,
				 volatile bool *runningTrial,
				 volatile unsigned *trialFramesReady,
				 volatile unsigned *trialVisibleChecks,
				 volatile unsigned *trialVisiblePixels,
				 volatile unsigned *trialVisibleTiles,
				 volatile unsigned *diskRequest,
				 CSocket *socket)
:
	  CHTTPDaemon (net, socket, MaxContentSize, 80, MaxMultipartSize, 30),
	m_Machine (machine),
	m_MachineMutex (machineMutex),
	m_KickstartReady (kickstartReady),
	m_RebootRequested (rebootRequested),
	m_LoaderUpdateRequested (loaderUpdateRequested),
	m_RunningTrial (runningTrial),
		m_TrialFramesReady (trialFramesReady),
		m_TrialVisibleChecks (trialVisibleChecks),
		m_TrialVisiblePixels (trialVisiblePixels),
		m_TrialVisibleTiles (trialVisibleTiles),
		m_DiskRequest (diskRequest)
{
}

void CAmigaWebServer::SetPerfMetrics (unsigned windowUS, unsigned runUS,
	unsigned audioUS, unsigned captureUS, unsigned hdmiUS,
	unsigned hdmiRGBConvertUS, unsigned hdmiScaleUS,
	unsigned hdmiSetAreaUS, unsigned hdmiVSyncUS, unsigned hdmiFlipUS,
	unsigned yieldUS, unsigned otherUS)
{
	PerfRunUS = runUS;
	PerfAudioUS = audioUS;
	PerfCaptureUS = captureUS;
	PerfHDMIUS = hdmiUS;
	PerfHDMIRGBConvertUS = hdmiRGBConvertUS;
	PerfHDMIScaleUS = hdmiScaleUS;
	PerfHDMISetAreaUS = hdmiSetAreaUS;
	PerfHDMIVSyncUS = hdmiVSyncUS;
	PerfHDMIFlipUS = hdmiFlipUS;
	PerfYieldUS = yieldUS;
	PerfOtherUS = otherUS;
	PerfWindowUS = windowUS;
}

void CAmigaWebServer::CaptureVideoFrame ()
{
	// The caller holds m_MachineMutex. Keep the field renderer and the HTTP
	// readers serialized under FrameMutex, so both fields survive client polls.
	FrameMutex.Acquire ();
	uint64_t indexedRenderUS = 0U;
	uint64_t paletteExpandUS = 0U;
	if (m_Machine->IsInitialized ())
	{
		amiga::ECSChipset &chipset = m_Machine->Chipset ();
		const uint16_t bplcon0 = chipset.ReadCustom (0x100U);
		const bool interlaced = (bplcon0 & 0x0004U) != 0;
		const bool agaEnabled = chipset.ReadCustom (0x07CU) == 0xFFF8U;
		FramePaletteEntries = agaEnabled && ((bplcon0 >> 12) & 7U) == 7U
			? amiga::AGAIndexedPaletteEntries
			: amiga::IndexedPaletteEntries;
		if (FramePaletteEntries == amiga::IndexedPaletteEntries)
			memset (FramePalette + FramePaletteEntries, 0,
				(amiga::AGAIndexedPaletteEntries - FramePaletteEntries)
					* sizeof (FramePalette[0]));
		uint64_t indexedRenderStart = CTimer::GetClockTicks64 ();
		chipset.RenderIndexedFrame (m_Machine->Bus (),
			FrameIndices, FramePalette, FrameWidth, FrameHeight,
			FrameRowField, FramePaletteEntries, &FrameActiveTop,
			&FrameActiveHeight, &FrameRowPalettes[0][0]);
		indexedRenderUS = CTimer::GetClockTicks64 () - indexedRenderStart;
		if (!FrameFieldPalettesValid || interlaced != FrameLastInterlaced)
		{
			for (unsigned field = 0; field < 2U; ++field)
				memcpy (FrameFieldPalettes[field], FramePalette,
					sizeof FramePalette);
			FrameFieldPalettesValid = true;
		}
		if (interlaced)
		{
			unsigned field = m_Machine->Chipset ().FieldParity() & 1U;
			memcpy (FrameFieldPalettes[field], FramePalette,
				sizeof FramePalette);
		}
		else
		{
			for (unsigned field = 0; field < 2U; ++field)
				memcpy (FrameFieldPalettes[field], FramePalette,
					sizeof FramePalette);
		}
		FrameLastInterlaced = interlaced;
		FrameAudioPTS = m_Machine->Chipset ().AudioFramesProduced ();
		++FrameSequence;
	}
	else
	{
		memset (FrameIndices, 0, sizeof FrameIndices);
		memset (FramePalette, 0, sizeof FramePalette);
		memset (FrameFieldPalettes, 0, sizeof FrameFieldPalettes);
		memset (FrameRowField, 0, sizeof FrameRowField);
		memset (FrameRowPalettes, 0, sizeof FrameRowPalettes);
		FramePaletteEntries = amiga::IndexedPaletteEntries;
		FrameActiveTop = 0U;
		FrameActiveHeight = FrameHeight;
		FrameFieldPalettesValid = false;
		FrameLastInterlaced = false;
	}

	uint64_t paletteExpandStart = CTimer::GetClockTicks64 ();
	for (unsigned y = 0; y < FrameHeight; ++y)
	{
		const uint32_t *palette = FrameRowPalettes[y];
		const bool ham8 = FramePaletteEntries
			>= amiga::AGAIndexedPaletteEntries
			&& (palette[255] >> 24) == 0xFDU;
		const bool ham6 = !ham8 && (palette[63] >> 24) == 0xFEU;
		uint32_t hamColor = palette[0];
		unsigned offset = y * FrameWidth;
		if (!ham8 && !ham6)
		{
			uint16_t palette565[amiga::AGAIndexedPaletteEntries];
			for (unsigned i = 0; i < FramePaletteEntries; ++i)
				palette565[i] = ToRGB565 (palette[i]);
			for (unsigned x = 0; x < FrameWidth; ++x, ++offset)
			{
				uint8_t index = FrameIndices[offset];
				FramePixels[offset] = palette[index];
				FramePixels565[offset] = palette565[index];
			}
		}
		else
		{
			for (unsigned x = 0; x < FrameWidth; ++x, ++offset)
			{
				uint32_t color = amiga::ResolveIndexedVideoPixel (
					FrameIndices[offset], palette, FramePaletteEntries,
					&hamColor);
				FramePixels[offset] = color;
				FramePixels565[offset] = ToRGB565 (color);
			}
		}
	}
	paletteExpandUS = CTimer::GetClockTicks64 () - paletteExpandStart;
	PerfIndexedRenderUS = static_cast<unsigned> (indexedRenderUS);
	PerfPaletteExpandUS = static_cast<unsigned> (paletteExpandUS);
#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
	if (s_pZero2VideoEncoder)
		s_pZero2VideoEncoder->SubmitFrame ();
#endif
	FrameMutex.Release ();
}

const uint32_t *CAmigaWebServer::GetARGBFrame () const
{
	return FramePixels;
}

const uint16_t *CAmigaWebServer::GetRGB565Frame () const
{
	return FramePixels565;
}

bool CAmigaWebServer::GetVisibleFrameStats (unsigned *variedPixelCount,
					    unsigned *occupiedTileCount) const
{
	FrameMutex.Acquire ();
	const uint32_t background = FramePixels[0];
	unsigned varied = 0;
	bool occupied[16] = {};
	for (unsigned i = 0; i < FrameWidth * FrameHeight; ++i)
	{
		if (FramePixels[i] == background) continue;
		++varied;
		unsigned x = i % FrameWidth;
		unsigned y = i / FrameWidth;
		occupied[(y * 4U / FrameHeight) * 4U
			+ x * 4U / FrameWidth] = true;
	}
	unsigned tiles = 0;
	for (unsigned i = 0; i < 16U; ++i)
		if (occupied[i]) ++tiles;
	FrameMutex.Release ();
	if (variedPixelCount != 0) *variedPixelCount = varied;
	if (occupiedTileCount != 0) *occupiedTileCount = tiles;
	return varied >= (FrameWidth * FrameHeight) / 100U && tiles >= 4U;
}

unsigned CAmigaWebServer::GetActiveRasterTop () const
{
	return FrameActiveTop;
}

unsigned CAmigaWebServer::GetActiveRasterHeight () const
{
	return FrameActiveHeight;
}

CHTTPDaemon *CAmigaWebServer::CreateWorker (CNetSubSystem *net, CSocket *socket)
{
	return new CAmigaWebServer (net, m_Machine, m_MachineMutex,
				    m_KickstartReady,
				    m_RebootRequested, m_LoaderUpdateRequested,
				    m_RunningTrial,
				    m_TrialFramesReady, m_TrialVisibleChecks,
				    m_TrialVisiblePixels, m_TrialVisibleTiles,
				    m_DiskRequest, socket);
}

THTTPStatus CAmigaWebServer::GetContent (const char *path, const char *params,
						const char *formData,
						u8 *buffer, unsigned *length,
						const char **contentType)
{
	if (path == 0 || buffer == 0 || length == 0 || contentType == 0)
	{
		return HTTPBadRequest;
	}
	if (strcmp (path, "/") == 0 || strcmp (path, "/index.html") == 0)
	{
		if (*length < sizeof IndexPage - 1) return HTTPInternalServerError;
		memcpy (buffer, IndexPage, sizeof IndexPage - 1);
		*length = sizeof IndexPage - 1;
		*contentType = "text/html; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/disk-catalog.json") == 0)
	{
		if (!BuildCatalogMatches (params, buffer, *length, length))
			return HTTPBadRequest;
		*contentType = "application/json; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/disk-source") == 0)
	{
		char source[256];
		if (!DecodeSourceField (formData, source, sizeof source))
			return HTTPBadRequest;
		if (!SaveSourceFile ("SD:/DISK.URL", source))
			return HTTPInternalServerError;
		static const char saved[] =
			"<!doctype html><meta name=viewport content='width=device-width'>"
			"<h1>ADF source saved</h1><p>Use Reload configured floppy to fetch it now.</p>"
			"<a href='/'>Back to emulator</a>";
		if (*length < sizeof saved - 1U) return HTTPInternalServerError;
		memcpy (buffer, saved, sizeof saved - 1U);
		*length = sizeof saved - 1U;
		*contentType = "text/html; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/disk-boot") == 0)
	{
		if (m_DiskRequest == 0 || *m_DiskRequest != DiskRequestNone)
			return HTTPInternalServerError;
		char source[256];
		if (!DecodeSourceField (formData, source, sizeof source))
			return HTTPBadRequest;
		if (!SaveSourceFile ("SD:/DISK.URL", source))
			return HTTPInternalServerError;
		*m_DiskRequest = DiskRequestBoot;
		static const char queued[] =
			"<!doctype html><meta name=viewport content='width=device-width'>"
			"<h1>Disk boot queued</h1><p>The ADF will be fetched and verified, "
			"then the emulated Amiga will reset and boot it.</p><a href='/'>Back to emulator</a>";
		if (*length < sizeof queued - 1U) return HTTPInternalServerError;
		memcpy (buffer, queued, sizeof queued - 1U);
		*length = sizeof queued - 1U;
		*contentType = "text/html; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/disk-eject") == 0
	    || strcmp (path, "/disk-reload") == 0)
	{
		if (m_DiskRequest == 0 || *m_DiskRequest != DiskRequestNone)
			return HTTPInternalServerError;
		*m_DiskRequest = strcmp (path, "/disk-eject") == 0
			? DiskRequestEject : DiskRequestReload;
		const char *queued = "<!doctype html><meta name=viewport content='width=device-width'>"
			"<h1>Floppy request queued</h1><p>The emulator applies it between CPU runs.</p>"
			"<a href='/'>Back to emulator</a>";
		unsigned size = strlen (queued);
		if (*length < size) return HTTPInternalServerError;
		memcpy (buffer, queued, size);
		*length = size;
		*contentType = "text/html; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/startup.txt") == 0)
	{
		FIL file;
		if (f_open (&file, "SD:/STARTUP.TXT", FA_READ) != FR_OK)
			return HTTPNotFound;
		FSIZE_t size = f_size (&file);
		if (size > *length)
		{
			f_close (&file);
			return HTTPInternalServerError;
		}
		UINT read = 0;
		FRESULT result = f_read (&file, buffer, (UINT) size, &read);
		FRESULT closeResult = f_close (&file);
		if (result != FR_OK || closeResult != FR_OK || read != size)
			return HTTPInternalServerError;
		*length = read;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/adf-status.txt") == 0)
	{
		FIL file;
		if (f_open (&file, "SD:/ADFLOAD.TXT", FA_READ) != FR_OK)
			return HTTPNotFound;
		FSIZE_t size = f_size (&file);
		if (size > *length)
		{
			f_close (&file);
			return HTTPInternalServerError;
		}
		UINT read = 0;
		FRESULT result = f_read (&file, buffer, (UINT) size, &read);
		FRESULT closeResult = f_close (&file);
		if (result != FR_OK || closeResult != FR_OK || read != size)
			return HTTPInternalServerError;
		*length = read;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/low-pc.txt") == 0)
	{
		CMachineGuard machineGuard (m_MachineMutex);
		if (!m_Machine->IsInitialized ()) return HTTPInternalServerError;
		const amiga::M68KCPU &cpu = m_Machine->CPU ();
		const amiga::MemoryBus &bus = m_Machine->Bus ();
		unsigned outputLength = 0;
		if (cpu.HasFirstLowPCTransfer ())
		{
			const amiga::M68KCPU::TraceEntry &entry = cpu.FirstLowPCTransfer ();
			CString instructionLine;
			instructionLine.Format (
				"pc=%08X next=%08X opcode=%04X sr=%04X kind=%u D0=%08X D1=%08X D2=%08X D3=%08X D4=%08X D5=%08X D6=%08X D7=%08X\n",
				entry.pc, entry.nextPC, entry.opcode, entry.sr, entry.kind,
				cpu.FirstLowPCDataRegister (0),
				cpu.FirstLowPCDataRegister (1),
				cpu.FirstLowPCDataRegister (2),
				cpu.FirstLowPCDataRegister (3),
				cpu.FirstLowPCDataRegister (4),
				cpu.FirstLowPCDataRegister (5),
				cpu.FirstLowPCDataRegister (6),
				cpu.FirstLowPCDataRegister (7));
			unsigned lineLength = instructionLine.GetLength ();
			if (lineLength > *length - outputLength)
				return HTTPInternalServerError;
			memcpy (buffer + outputLength, (const char *) instructionLine,
				lineLength);
			outputLength += lineLength;
			CString addressLine;
			addressLine.Format (
				"A0=%08X A1=%08X A2=%08X A3=%08X A4=%08X A5=%08X A6=%08X A7=%08X\n",
				cpu.FirstLowPCAddressRegister (0),
				cpu.FirstLowPCAddressRegister (1),
				cpu.FirstLowPCAddressRegister (2),
				cpu.FirstLowPCAddressRegister (3),
				cpu.FirstLowPCAddressRegister (4),
				cpu.FirstLowPCAddressRegister (5),
				cpu.FirstLowPCAddressRegister (6),
				cpu.FirstLowPCAddressRegister (7));
			lineLength = addressLine.GetLength ();
			if (lineLength > *length - outputLength)
				return HTTPInternalServerError;
			memcpy (buffer + outputLength, (const char *) addressLine,
				lineLength);
			outputLength += lineLength;
		}
		else
		{
			uint32_t pc = cpu.ProgramCounter ();
			if (pc >= 0x1000U)
			{
				static const char empty[] =
					"no high-ROM to low-PC transfer captured; guest PC is not low\n";
				outputLength = sizeof empty - 1U;
				if (outputLength > *length) return HTTPInternalServerError;
				memcpy (buffer, empty, outputLength);
			}
			else
			{
				CString liveLine;
				liveLine.Format (
					"live_pc=%08X last_jit_pc=%08X opcode=%04X A7=%08X\n",
					pc, cpu.LastJitGuestPC (), cpu.LastJitGuestOpcode (),
					cpu.AddressRegister (7));
				outputLength = liveLine.GetLength ();
				if (outputLength > *length) return HTTPInternalServerError;
				memcpy (buffer, (const char *) liveLine, outputLength);
				uint32_t first = pc >= 32U ? (pc - 32U) & ~15U : 0U;
				uint32_t end = (pc + 48U) & ~15U;
				for (uint32_t address = first; address < end; address += 16U)
				{
					CString wordLine;
					wordLine.Format (
						"%08X: %04X %04X %04X %04X %04X %04X %04X %04X\n",
						address, bus.Read16 (address),
						bus.Read16 (address + 2U), bus.Read16 (address + 4U),
						bus.Read16 (address + 6U), bus.Read16 (address + 8U),
						bus.Read16 (address + 10U), bus.Read16 (address + 12U),
						bus.Read16 (address + 14U));
					unsigned lineLength = wordLine.GetLength ();
					if (lineLength > *length - outputLength) break;
					memcpy (buffer + outputLength, (const char *) wordLine,
						lineLength);
					outputLength += lineLength;
				}
			}
		}
		*length = outputLength;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/os-calls.txt") == 0)
	{
		CMachineGuard machineGuard (m_MachineMutex);
		if (!m_Machine->IsInitialized ()) return HTTPInternalServerError;
		const amiga::M68KCPU &cpu = m_Machine->CPU ();
		const amiga::MemoryBus &bus = m_Machine->Bus ();
		static const char HexDigits[] = "0123456789ABCDEF";
		unsigned outputLength = 0;
		for (unsigned i = 0; i < cpu.OSCallCount (); ++i)
		{
			const amiga::M68KCPU::OSCallRecord &call = cpu.OSCallAt (i);
			CString line;
			line.Format (
				"n=%u pc=%06X return=%06X target=%08X A6=%08X lib=%s lvo=%d task=%s D0=%08X D1=%08X D2=%08X D3=%08X D4=%08X D5=%08X D6=%08X D7=%08X A0=%08X A1=%08X A2=%08X A3=%08X\n",
				i, call.pc, call.returnPC,
				call.libraryBase + static_cast<int32_t> (call.vector),
				call.libraryBase, call.libraryName,
				static_cast<int> (call.vector), call.taskName,
				call.d[0], call.d[1], call.d[2], call.d[3], call.d[4],
				call.d[5], call.d[6], call.d[7], call.a[0], call.a[1],
				call.a[2], call.a[3]);
			unsigned lineLength = line.GetLength ();
			if (lineLength > *length - outputLength) break;
			memcpy (buffer + outputLength, (const char *) line, lineLength);
			outputLength += lineLength;
			if (call.text0[0] || call.text1[0])
			{
				CString textLine;
				textLine.Format ("  text0=%s text1=%s\n",
					call.text0, call.text1);
				lineLength = textLine.GetLength ();
				if (lineLength > *length - outputLength) break;
				memcpy (buffer + outputLength, (const char *) textLine,
					lineLength);
				outputLength += lineLength;
			}
			if (call.libraryName[0] == 'e'
			    && (call.vector == -444 || call.vector == -456
				|| call.vector == -462))
			{
				CString ioLine;
				ioLine.Format ("  io_req=%08X device=%08X command=%04X error=%02X actual=%06X length=%08X data=%08X offset=%08X\n",
					call.ioRequest, call.ioDevice, call.ioCommand,
					call.ioErrorActual >> 24,
					call.ioErrorActual & 0x00FFFFFFU,
					call.ioLength, call.ioData, call.ioOffset);
				lineLength = ioLine.GetLength ();
				if (lineLength > *length - outputLength) break;
				memcpy (buffer + outputLength, (const char *) ioLine,
					lineLength);
				outputLength += lineLength;
			}
			if (call.vector == -588)
			{
				CString argsLine;
				argsLine.Format (
					"  easyArgs=%08X:%08X:%08X:%08X strings=%s | %s | %s\n",
					call.easyArgs[0], call.easyArgs[1], call.easyArgs[2],
					call.easyArgs[3], call.easyArgStrings[0],
					call.easyArgStrings[1], call.easyArgStrings[2]);
				lineLength = argsLine.GetLength ();
				if (lineLength > *length - outputLength) break;
				memcpy (buffer + outputLength, (const char *) argsLine,
					lineLength);
				outputLength += lineLength;
			}
			if (call.vector == -588)
			{
				CString stackLine;
				stackLine.Format (
					"  sp=%08X stack=%08X:%08X:%08X:%08X:%08X:%08X:%08X:%08X:%08X:%08X:%08X:%08X\n",
					call.stackPointer, call.stackWords[0], call.stackWords[1],
					call.stackWords[2], call.stackWords[3], call.stackWords[4],
					call.stackWords[5], call.stackWords[6], call.stackWords[7],
					call.stackWords[8], call.stackWords[9], call.stackWords[10],
					call.stackWords[11]);
				lineLength = stackLine.GetLength ();
				if (lineLength > *length - outputLength) break;
				memcpy (buffer + outputLength, (const char *) stackLine,
					lineLength);
				outputLength += lineLength;
			}
			if (call.vector == -90 || call.vector == -822
			    || call.vector == -588)
			{
				char rawA0[49], rawA1[49];
				for (unsigned byte = 0; byte < 24U; ++byte)
				{
					uint8_t value0 = bus.Read8 (call.a[0] + byte);
					uint8_t value1 = bus.Read8 (call.a[1] + byte);
					rawA0[byte * 2U] = HexDigits[value0 >> 4];
					rawA0[byte * 2U + 1U] = HexDigits[value0 & 15U];
					rawA1[byte * 2U] = HexDigits[value1 >> 4];
					rawA1[byte * 2U + 1U] = HexDigits[value1 & 15U];
				}
				rawA0[48] = rawA1[48] = '\0';
				CString rawLine;
				rawLine.Format ("  rawA0=%s rawA1=%s\n", rawA0, rawA1);
				lineLength = rawLine.GetLength ();
				if (lineLength > *length - outputLength) break;
				memcpy (buffer + outputLength, (const char *) rawLine,
					lineLength);
				outputLength += lineLength;
			}
		}
		*length = outputLength;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/debug.txt") == 0)
	{
		CMachineGuard machineGuard (m_MachineMutex);
		if (!m_Machine->IsInitialized ()) return HTTPInternalServerError;
		amiga::M68KCPU &cpu = m_Machine->CPU ();
		amiga::MemoryBus &bus = m_Machine->Bus ();
		amiga::ECSChipset &chipset = m_Machine->Chipset ();
		CString status;
		uint32_t faultSite = cpu.LastExceptionSite ();
		status.Format (
			"pc=%06X sr=%04X cpu_model=%u stopped=%u instructions_hi=%08X instructions_lo=%08X exceptions=%08X last_vector=%u last_site=%06X exception_opcode=%04X last_opcode=%04X external_resets=%08X:%08X\n"
			"fault_words=%04X:%04X:%04X:%04X:%04X\n"
			"d0=%08X d1=%08X d2=%08X d3=%08X d4=%08X d5=%08X d6=%08X d7=%08X\n"
			"a0=%08X a1=%08X a2=%08X a3=%08X a4=%08X a5=%08X a6=%08X a7=%08X\n"
			"frames_hi=%08X frames_lo=%08X beam=%04X dmacon=%04X intena=%04X intreq=%04X\n"
			"bplcon0=%04X bplcon1=%04X bplcon2=%04X diwstrt=%04X diwstop=%04X ddfstrt=%04X ddfstop=%04X\n"
			"bpl1=%04X:%04X bpl2=%04X:%04X cop1=%04X:%04X cop2=%04X:%04X color00=%04X\n"
			"jit_blocks_hi=%08X jit_blocks_lo=%08X jit_instructions_hi=%08X jit_instructions_lo=%08X\n",
			cpu.ProgramCounter (), cpu.StatusRegister (),
			static_cast<unsigned> (cpu.GetModel ()), cpu.Stopped () ? 1U : 0U,
			static_cast<u32> (cpu.InstructionCount () >> 32),
			static_cast<u32> (cpu.InstructionCount ()),
			static_cast<u32> (cpu.ExceptionCount ()),
			cpu.LastExceptionVector (), cpu.LastExceptionSite (),
			cpu.LastExceptionOpcode (), cpu.LastFetchedOpcode (),
			static_cast<u32> (cpu.ExternalResetCount () >> 32),
			static_cast<u32> (cpu.ExternalResetCount ()),
			bus.Read16 (faultSite - 4U), bus.Read16 (faultSite - 2U),
			bus.Read16 (faultSite), bus.Read16 (faultSite + 2U),
			bus.Read16 (faultSite + 4U),
			cpu.DataRegister (0), cpu.DataRegister (1), cpu.DataRegister (2),
			cpu.DataRegister (3), cpu.DataRegister (4), cpu.DataRegister (5),
			cpu.DataRegister (6), cpu.DataRegister (7),
			cpu.AddressRegister (0), cpu.AddressRegister (1),
			cpu.AddressRegister (2), cpu.AddressRegister (3),
			cpu.AddressRegister (4), cpu.AddressRegister (5),
			cpu.AddressRegister (6), cpu.AddressRegister (7),
			static_cast<u32> (chipset.FrameCount () >> 32),
			static_cast<u32> (chipset.FrameCount ()),
			chipset.ReadCustom (0x006U), chipset.ReadCustom (0x002U),
			chipset.ReadCustom (0x01CU), chipset.ReadCustom (0x01EU),
			chipset.ReadCustom (0x100U), chipset.ReadCustom (0x102U),
			chipset.ReadCustom (0x104U), chipset.ReadCustom (0x08EU),
			chipset.ReadCustom (0x090U), chipset.ReadCustom (0x092U),
			chipset.ReadCustom (0x094U), chipset.ReadCustom (0x0E0U),
			chipset.ReadCustom (0x0E2U), chipset.ReadCustom (0x0E4U),
			chipset.ReadCustom (0x0E6U), chipset.ReadCustom (0x080U),
			chipset.ReadCustom (0x082U), chipset.ReadCustom (0x084U),
			chipset.ReadCustom (0x086U), chipset.ReadCustom (0x180U),
			static_cast<u32> (cpu.JitBlockExecutionCount () >> 32),
			static_cast<u32> (cpu.JitBlockExecutionCount ()),
			static_cast<u32> (cpu.JitTranslatedInstructionCount () >> 32),
			static_cast<u32> (cpu.JitTranslatedInstructionCount ()));
		unsigned size = status.GetLength ();
		if (size > *length) return HTTPInternalServerError;
		memcpy (buffer, (const char *) status, size);
		CString jitLine;
		jitLine.Format (
			"jit_helper_blocks_hi=%08X jit_helper_blocks_lo=%08X jit_helper_ops_hi=%08X jit_helper_ops_lo=%08X jit_direct_blocks_hi=%08X jit_direct_blocks_lo=%08X jit_direct_ops_hi=%08X jit_direct_ops_lo=%08X last_jit_pc=%06X last_jit_opcode=%04X\n",
			static_cast<u32> (cpu.JitHelperBlockExecutionCount () >> 32),
			static_cast<u32> (cpu.JitHelperBlockExecutionCount ()),
			static_cast<u32> (cpu.JitHelperInstructionCount () >> 32),
			static_cast<u32> (cpu.JitHelperInstructionCount ()),
			static_cast<u32> (cpu.JitDirectBlockExecutionCount () >> 32),
			static_cast<u32> (cpu.JitDirectBlockExecutionCount ()),
			static_cast<u32> (cpu.JitDirectInstructionCount () >> 32),
			static_cast<u32> (cpu.JitDirectInstructionCount ()),
			cpu.LastJitGuestPC (), cpu.LastJitGuestOpcode ());
		unsigned jitSize = jitLine.GetLength ();
		if (jitSize > *length - size) return HTTPInternalServerError;
		memcpy (buffer + size, (const char *) jitLine, jitSize);
		size += jitSize;
		CString bootLine;
		bootLine.Format (
			"firmware_build=A1200-030-aga-direct-jit-20261128ao-capprof firmware_trial=%u trial_frames_ready=%u visible_checks=%u visible_pixels=%u visible_tiles=%u\n",
			m_RunningTrial != 0 && *m_RunningTrial ? 1U : 0U,
			m_TrialFramesReady != 0 ? *m_TrialFramesReady : 0U,
			m_TrialVisibleChecks != 0 ? *m_TrialVisibleChecks : 0U,
			m_TrialVisiblePixels != 0 ? *m_TrialVisiblePixels : 0U,
			m_TrialVisibleTiles != 0 ? *m_TrialVisibleTiles : 0U);
		unsigned bootLineSize = bootLine.GetLength ();
		if (bootLineSize > *length - size) return HTTPInternalServerError;
		memcpy (buffer + size, (const char *) bootLine, bootLineSize);
		size += bootLineSize;
		CString perfLine;
		CString captureStageLine;
		captureStageLine.Format (
			"perf_capture_us indexed_render=%u palette_expand=%u\n",
			PerfIndexedRenderUS, PerfPaletteExpandUS);
		unsigned captureStageSize = captureStageLine.GetLength ();
		if (captureStageSize > *length - size) return HTTPInternalServerError;
		memcpy (buffer + size, (const char *) captureStageLine,
			captureStageSize);
		size += captureStageSize;
		perfLine.Format (
			"perf_us window=%u run=%u audio=%u capture=%u hdmi=%u yield=%u other=%u\n",
			PerfWindowUS, PerfRunUS, PerfAudioUS,
			PerfCaptureUS, PerfHDMIUS, PerfYieldUS, PerfOtherUS);
		unsigned perfLineSize = perfLine.GetLength ();
		if (perfLineSize > *length - size) return HTTPInternalServerError;
		memcpy (buffer + size, (const char *) perfLine, perfLineSize);
		size += perfLineSize;
		CString hdmiPerfLine;
		hdmiPerfLine.Format (
			"perf_hdmi_us rgb_convert=%u scale_fill=%u setarea_dma=%u vsync=%u flip=%u\n",
			PerfHDMIRGBConvertUS, PerfHDMIScaleUS, PerfHDMISetAreaUS,
			PerfHDMIVSyncUS, PerfHDMIFlipUS);
		unsigned hdmiPerfLineSize = hdmiPerfLine.GetLength ();
		if (hdmiPerfLineSize > *length - size) return HTTPInternalServerError;
		memcpy (buffer + size, (const char *) hdmiPerfLine, hdmiPerfLineSize);
		size += hdmiPerfLineSize;
		CString diskLine;
		diskLine.Format (
			"floppy track=%u side=%u valid=%u selected=%u motor=%u dma=%u sync=%u remaining=%u stream=%u pointer=%06X dsklen=%04X dskbytr=%04X\n",
			chipset.FloppyCylinder (), chipset.FloppySide (),
			chipset.FloppyTrackValid () ? 1U : 0U,
			chipset.FloppySelected () ? 1U : 0U,
			chipset.FloppyMotorOn () ? 1U : 0U,
			chipset.FloppyDMAActive () ? 1U : 0U,
			chipset.FloppySyncSeen () ? 1U : 0U,
			chipset.FloppyWordsRemaining (), chipset.FloppyStreamIndex (),
			chipset.FloppyDMAPointer (), chipset.ReadCustom (0x024U),
			chipset.ReadCustom (0x01AU));
		unsigned diskSize = diskLine.GetLength ();
		if (diskSize > *length - size) return HTTPInternalServerError;
		memcpy (buffer + size, (const char *) diskLine, diskSize);
		size += diskSize;
		CString memoryLine;
		uint32_t listNode = cpu.FirstFaultAddressRegister (2);
		memoryLine.Format (
			"firstfault_A1=%08X A2=%08X A5=%08X execbase=%08X exec90=%08X exec9c=%08X list=%08X list0=%08X list4=%08X list8=%08X listc=%08X list10=%08X list14=%08X list18=%08X\n",
			cpu.FirstFaultAddressRegister (1), listNode,
			cpu.FirstFaultAddressRegister (5), bus.Read32 (4U),
			bus.Read32 (bus.Read32 (4U) + 0x90U),
			bus.Read32 (bus.Read32 (4U) + 0x9CU),
			bus.Read32 (0x00C00260U), bus.Read32 (listNode),
			bus.Read32 (listNode + 4U), bus.Read32 (listNode + 8U),
			bus.Read32 (listNode + 12U), bus.Read32 (listNode + 16U),
			bus.Read32 (listNode + 20U), bus.Read32 (listNode + 24U));
		unsigned memorySize = memoryLine.GetLength ();
		if (memorySize > *length - size) return HTTPInternalServerError;
		memcpy (buffer + size, (const char *) memoryLine, memorySize);
		size += memorySize;
		uint32_t sysBase = bus.Read32 (4U);
		uint32_t currentTask = bus.Read32 (sysBase + 0x114U);
		CString taskLine;
		taskLine.Format (
			"sysbase=%08X overlay=%u this_task=%08X task_28=%08X task_2c=%08X task_30=%08X task_34=%08X task_38=%08X task_3c=%08X task_40=%08X task_44=%08X task_48=%08X task_4c=%08X task_50=%08X\n",
			sysBase, bus.KickstartOverlay () ? 1U : 0U, currentTask,
			bus.Read32 (currentTask + 0x28U),
			bus.Read32 (currentTask + 0x2CU),
			bus.Read32 (currentTask + 0x30U),
			bus.Read32 (currentTask + 0x34U),
			bus.Read32 (currentTask + 0x38U),
			bus.Read32 (currentTask + 0x3CU),
			bus.Read32 (currentTask + 0x40U),
			bus.Read32 (currentTask + 0x44U),
			bus.Read32 (currentTask + 0x48U),
			bus.Read32 (currentTask + 0x4CU),
			bus.Read32 (currentTask + 0x50U));
		unsigned taskSize = taskLine.GetLength ();
		if (taskSize > *length - size) return HTTPInternalServerError;
		memcpy (buffer + size, (const char *) taskLine, taskSize);
		size += taskSize;
		uint32_t romCRC = 0xFFFFFFFFU;
		for (unsigned i = 0; i < 512U * 1024U; ++i)
		{
			romCRC ^= bus.Read8 (0x00F80000U + i);
			for (unsigned bit = 0; bit < 8U; ++bit)
				romCRC = (romCRC >> 1) ^ (0xEDB88320U
					& (0U - (romCRC & 1U)));
		}
		CString romLine;
		romLine.Format (
			"kick_crc32=%08X code_fa00d0=%04X:%04X:%04X:%04X:%04X:%04X:%04X:%04X\n",
			~romCRC, bus.Read16 (0x00FA00D0U), bus.Read16 (0x00FA00D2U),
			bus.Read16 (0x00FA00D4U), bus.Read16 (0x00FA00D6U),
			bus.Read16 (0x00FA00D8U), bus.Read16 (0x00FA00DAU),
			bus.Read16 (0x00FA00FCU), bus.Read16 (0x00FA00FEU));
		unsigned romSize = romLine.GetLength ();
		if (romSize > *length - size) return HTTPInternalServerError;
		memcpy (buffer + size, (const char *) romLine, romSize);
		size += romSize;
		amiga::ECSChipset::BitplaneCaptureStats capture;
		chipset.GetBitplaneCaptureStats (&capture);
		CString captureLine;
		captureLine.Format (
			"bitplane_lines=%u fetched_words=%u nonzero_words=%u first_line=%u p1=%06X words=%04X:%04X:%04X:%04X first_nonzero_line=%u words=%04X:%04X:%04X:%04X\n",
			capture.capturedLines, capture.fetchedWords, capture.nonzeroWords,
			capture.firstLine, capture.firstPlanePointer,
			capture.firstPlaneWords[0], capture.firstPlaneWords[1],
			capture.firstPlaneWords[2], capture.firstPlaneWords[3],
			capture.firstNonzeroLine, capture.firstNonzeroWords[0],
			capture.firstNonzeroWords[1], capture.firstNonzeroWords[2],
			capture.firstNonzeroWords[3]);
		unsigned captureSize = captureLine.GetLength ();
		if (captureSize > *length - size) return HTTPInternalServerError;
		memcpy (buffer + size, (const char *) captureLine, captureSize);
		size += captureSize;
		// Compare the actual web/HDMI presentation with the legacy ARGB
		// renderer used by the firmware health gate. Keep this diagnostic
		// read-only: it samples the last captured web frame and does not invoke
		// either renderer or alter interlace field history.
		FrameMutex.Acquire ();
		unsigned indexedNonzero = 0, webNonBackground = 0;
		bool occupiedTiles[16] = {};
		bool colors332[256] = {};
		unsigned uniqueColors332 = 0;
		const uint32_t background = FramePixels[0];
		uint32_t indexHash = 2166136261U, pixelHash = 2166136261U;
		for (unsigned pixel = 0; pixel < FrameWidth * FrameHeight; ++pixel)
		{
			uint8_t index = FrameIndices[pixel];
			uint32_t color = FramePixels[pixel];
			indexedNonzero += index != 0U;
			if (color != background)
			{
				++webNonBackground;
				unsigned x = pixel % FrameWidth;
				unsigned y = pixel / FrameWidth;
				occupiedTiles[(y * 4U / FrameHeight) * 4U
					+ x * 4U / FrameWidth] = true;
			}
			unsigned colorBin = (((color >> 21) & 7U) << 5)
				| (((color >> 13) & 7U) << 2)
				| ((color >> 6) & 3U);
			if (!colors332[colorBin])
			{
				colors332[colorBin] = true;
				++uniqueColors332;
			}
			indexHash = (indexHash ^ index) * 16777619U;
			pixelHash = (pixelHash ^ color) * 16777619U;
		}
		unsigned webTiles = 0;
		for (unsigned tile = 0; tile < 16U; ++tile)
			webTiles += occupiedTiles[tile];
		unsigned frameSequence = FrameSequence;
		unsigned activeTop = FrameActiveTop;
		unsigned activeHeight = FrameActiveHeight;
		FrameMutex.Release ();
		CString renderLine;
		renderLine.Format (
			"web_frame=%u active=%u:%u indexed_nonzero=%u web_nonbg=%u web_tiles=%u colors_332=%u index_hash=%08X pixel_hash=%08X legacy_nonbg=%u legacy_tiles=%u\n",
			frameSequence, activeTop, activeHeight, indexedNonzero,
			webNonBackground, webTiles, uniqueColors332, indexHash, pixelHash,
			m_TrialVisiblePixels != 0 ? *m_TrialVisiblePixels : 0U,
			m_TrialVisibleTiles != 0 ? *m_TrialVisibleTiles : 0U);
		unsigned renderSize = renderLine.GetLength ();
		if (renderSize > *length - size) return HTTPInternalServerError;
		memcpy (buffer + size, (const char *) renderLine, renderSize);
		*length = size + renderSize;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/write-trace.txt") == 0)
	{
		CMachineGuard machineGuard (m_MachineMutex);
		if (!m_Machine->IsInitialized ()) return HTTPInternalServerError;
		amiga::MemoryBus &bus = m_Machine->Bus ();
		CString line;
		unsigned traceCount = bus.RAMWriteTraceCount ();
		unsigned traceKept = traceCount < amiga::MemoryBus::RAMWriteTraceCapacity
			? traceCount : amiga::MemoryBus::RAMWriteTraceCapacity;
		line.Format ("ram_trace_count=%u retained=%u frozen=%u watched_write_count=%u last_watch_address=%06X last_watch_value=%02X\n",
			traceCount, traceKept,
			bus.RAMWriteTraceFrozen () ? 1U : 0U,
			static_cast<u32> (bus.WriteWatchCount ()),
			bus.LastWriteWatchAddress (), bus.LastWriteWatchValue ());
		unsigned used = line.GetLength ();
		if (used > *length) return HTTPInternalServerError;
		memcpy (buffer, (const char *) line, used);
		line.Format ("bootblock_400=%02X%02X%02X%02X:%02X%02X%02X%02X:%02X%02X%02X%02X:%02X%02X%02X%02X\n",
			bus.Read8 (0x00000400U), bus.Read8 (0x00000401U),
			bus.Read8 (0x00000402U), bus.Read8 (0x00000403U),
			bus.Read8 (0x00000404U), bus.Read8 (0x00000405U),
			bus.Read8 (0x00000406U), bus.Read8 (0x00000407U),
			bus.Read8 (0x00000408U), bus.Read8 (0x00000409U),
			bus.Read8 (0x0000040AU), bus.Read8 (0x0000040BU),
			bus.Read8 (0x0000040CU), bus.Read8 (0x0000040DU),
			bus.Read8 (0x0000040EU), bus.Read8 (0x0000040FU));
		unsigned bootSize = line.GetLength ();
		if (bootSize > *length - used) return HTTPInternalServerError;
		memcpy (buffer + used, (const char *) line, bootSize);
		used += bootSize;
		for (unsigned i = 0; i < traceKept; ++i)
		{
			amiga::MemoryBus::RAMWriteTraceEntry entry;
			if (!bus.RAMWriteTraceAt (i, &entry)) continue;
			if (entry.address < 0x00000400U
			    || entry.address >= 0x00000800U) continue;
			line.Format ("src=%s pc=%06X %08X=%02X A1=%08X A2=%08X A3=%08X A4=%08X A6=%08X A7=%08X D0=%08X D1=%08X D2=%08X D3=%08X\n",
				entry.diskDMAWrite ? "disk-dma" : "cpu", entry.instructionPC,
				entry.address, entry.value,
				entry.a1, entry.a2, entry.a3, entry.a4, entry.a6,
				entry.a7, entry.d0, entry.d1, entry.d2, entry.d3);
			unsigned size = line.GetLength ();
			if (size > *length - used) return HTTPInternalServerError;
			memcpy (buffer + used, (const char *) line, size);
			used += size;
		}
		*length = used;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/line-a.txt") == 0)
	{
		CMachineGuard machineGuard (m_MachineMutex);
		if (!m_Machine->IsInitialized ()) return HTTPInternalServerError;
		amiga::M68KCPU &cpu = m_Machine->CPU ();
		unsigned used = 0;
		CString line;
		line.Format ("linea_exceptions=%u first_pc=%06X first_opcode=%04X\n",
			static_cast<u32> (cpu.LineAExceptionCount ()), cpu.FirstLineAPC (),
			cpu.FirstLineAOpcode ());
		unsigned size = line.GetLength ();
		if (size > *length) return HTTPInternalServerError;
		memcpy (buffer, (const char *) line, size);
		used += size;
		for (unsigned i = 0; i < cpu.FirstLineATraceCount (); ++i)
		{
			const amiga::M68KCPU::TraceEntry &entry =
				cpu.FirstLineATraceAt (i);
			line.Format ("%c %06X %04X %06X SR=%04X D0=%08X D1=%08X A0=%06X A1=%06X\n",
				entry.kind == 1U ? 'J' : 'I', entry.pc, entry.opcode,
				entry.nextPC, entry.sr, entry.d0, entry.d1, entry.a0, entry.a1);
			size = line.GetLength ();
			if (size > *length - used) return HTTPInternalServerError;
			memcpy (buffer + used, (const char *) line, size);
			used += size;
		}
		*length = used;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/fast-entry.txt") == 0)
	{
		CMachineGuard machineGuard (m_MachineMutex);
		if (!m_Machine->IsInitialized ()) return HTTPInternalServerError;
		amiga::M68KCPU &cpu = m_Machine->CPU ();
		amiga::MemoryBus &bus = m_Machine->Bus ();
		CString line;
		if (!cpu.HasFirstHighFastEntry ())
			line.Format ("No transfer into high Fast RAM captured yet.\n");
		else
		{
			const amiga::M68KCPU::TraceEntry &entry = cpu.FirstHighFastEntry ();
			line.Format ("source_pc=%06X opcode=%04X target_pc=%06X SR=%04X D0=%08X D1=%08X D2=%08X A0=%06X A1=%06X\n"
				"target_prior_words=%04X:%04X:%04X:%04X\n"
				"target_words=%04X:%04X:%04X:%04X:%04X:%04X:%04X:%04X\n"
				"stack_at=%06X stack_words=%04X:%04X:%04X:%04X\n"
				"return_window_writes=%u last_write=%06X:%02X\n",
				entry.pc, entry.opcode, cpu.FirstHighFastTarget (), entry.sr,
				entry.d0, entry.d1, entry.d2, entry.a0, entry.a1,
				cpu.FirstHighFastPriorWord (0),
				cpu.FirstHighFastPriorWord (1),
				cpu.FirstHighFastPriorWord (2),
				cpu.FirstHighFastPriorWord (3),
				cpu.FirstHighFastWord (0), cpu.FirstHighFastWord (1),
				cpu.FirstHighFastWord (2), cpu.FirstHighFastWord (3),
				cpu.FirstHighFastWord (4), cpu.FirstHighFastWord (5),
				cpu.FirstHighFastWord (6), cpu.FirstHighFastWord (7),
				cpu.FirstHighFastStackAddress (),
				cpu.FirstHighFastStackWord (0),
				cpu.FirstHighFastStackWord (1),
				cpu.FirstHighFastStackWord (2),
				cpu.FirstHighFastStackWord (3),
				static_cast<u32> (bus.WriteWatchCount ()),
				bus.LastWriteWatchAddress (), bus.LastWriteWatchValue ());
		}
		unsigned size = line.GetLength ();
		if (size > *length) return HTTPInternalServerError;
		memcpy (buffer, (const char *) line, size);
		*length = size;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/trace-tail.txt") == 0)
	{
		CMachineGuard machineGuard (m_MachineMutex);
		if (!m_Machine->IsInitialized ()) return HTTPInternalServerError;
		amiga::M68KCPU &cpu = m_Machine->CPU ();
		unsigned count = cpu.TraceCount ();
		unsigned start = count > 48U ? count - 48U : 0U;
		unsigned used = 0;
		for (unsigned i = start; i < count; ++i)
		{
			const amiga::M68KCPU::TraceEntry &entry = cpu.TraceAt (i);
			CString line;
			line.Format ("%c %06X %04X %06X SR=%04X D0=%08X D1=%08X D2=%08X D5=%08X A0=%06X A1=%06X\n",
				entry.kind == 1U ? 'J' : 'I', entry.pc, entry.opcode,
				entry.nextPC, entry.sr, entry.d0, entry.d1, entry.d2,
				entry.d5, entry.a0, entry.a1);
			unsigned lineSize = line.GetLength ();
			if (lineSize > *length - used) return HTTPInternalServerError;
			memcpy (buffer + used, (const char *) line, lineSize);
			used += lineSize;
		}
		*length = used;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/trace.txt") == 0)
	{
		CMachineGuard machineGuard (m_MachineMutex);
		if (!m_Machine->IsInitialized ()) return HTTPInternalServerError;
		amiga::M68KCPU &cpu = m_Machine->CPU ();
		unsigned used = 0;
		for (unsigned i = 0; i < cpu.TraceCount (); ++i)
		{
			const amiga::M68KCPU::TraceEntry &entry = cpu.TraceAt (i);
			CString line;
			line.Format ("%c %06X %04X %06X SR=%04X D0=%08X D1=%08X D2=%08X D5=%08X A0=%06X A1=%06X\n",
				entry.kind == 1U ? 'J' : 'I', entry.pc, entry.opcode,
				entry.nextPC, entry.sr, entry.d0, entry.d1, entry.d2, entry.d5,
				entry.a0, entry.a1);
			unsigned lineSize = line.GetLength ();
			if (lineSize > *length - used) return HTTPInternalServerError;
			memcpy (buffer + used, (const char *) line, lineSize);
			used += lineSize;
		}
		*length = used;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	bool firstFaultTail = strcmp (path, "/first-fault-tail.txt") == 0;
	if (firstFaultTail || strcmp (path, "/first-fault.txt") == 0)
	{
		CMachineGuard machineGuard (m_MachineMutex);
		if (!m_Machine->IsInitialized ()) return HTTPInternalServerError;
		amiga::M68KCPU &cpu = m_Machine->CPU ();
		amiga::MemoryBus &bus = m_Machine->Bus ();
		unsigned used = 0;
		CString line;
		if (!cpu.HasFirstFaultSnapshot ())
		{
			line.Format ("No guest-exception snapshot captured yet.\n");
			unsigned size = line.GetLength ();
			if (size > *length) return HTTPInternalServerError;
			memcpy (buffer, (const char *) line, size);
			*length = size;
			*contentType = "text/plain; charset=utf-8";
			return HTTPOK;
		}
		line.Format ("first_fault_vector=%u pc=%06X opcode=%04X\n",
			cpu.FirstFaultVector (),
			cpu.FirstFaultPC (), cpu.FirstFaultOpcode ());
		unsigned size = line.GetLength ();
		if (size > *length) return HTTPInternalServerError;
		memcpy (buffer, (const char *) line, size);
		used += size;
		uint32_t faultPC = cpu.FirstFaultPC ();
		uint32_t faultEA = cpu.FirstFaultAddressRegister (4);
		line.Format ("fault_pc_words=%04X:%04X:%04X:%04X fault_a4=%06X fault_a4_long=%08X\n",
			bus.Read16 (faultPC - 4U), bus.Read16 (faultPC - 2U),
			bus.Read16 (faultPC), bus.Read16 (faultPC + 2U), faultEA,
			bus.Read32 (faultEA));
		size = line.GetLength ();
		if (size > *length - used) return HTTPInternalServerError;
		memcpy (buffer + used, (const char *) line, size);
		used += size;
		for (unsigned reg = 0; reg < 8U; ++reg)
		{
			line.Format ("D%u=%08X A%u=%08X\n", reg,
				cpu.FirstFaultDataRegister (reg), reg,
				cpu.FirstFaultAddressRegister (reg));
			size = line.GetLength ();
			if (size > *length - used) return HTTPInternalServerError;
			memcpy (buffer + used, (const char *) line, size);
			used += size;
		}
		unsigned transitionCount = cpu.FirstFaultJitTransitionCount ();
		unsigned transitionStart = firstFaultTail && transitionCount > 64U
			? transitionCount - 64U : 0U;
		unsigned controlFlowCount = cpu.FirstFaultControlFlowCount ();
		for (unsigned i = 0; i < controlFlowCount; ++i)
		{
			const amiga::M68KCPU::TraceEntry &entry =
				cpu.FirstFaultControlFlowAt (i);
			line.Format ("C from=%06X op=%04X to=%06X SR=%04X A7=%08X D0=%08X D1=%08X D2=%08X A0=%06X A1=%06X\n",
				entry.pc, entry.opcode, entry.nextPC, entry.sr, entry.a7,
				entry.d0, entry.d1, entry.d2, entry.a0, entry.a1);
			size = line.GetLength ();
			if (size > *length - used) return HTTPInternalServerError;
			memcpy (buffer + used, (const char *) line, size);
			used += size;
		}
		unsigned traceCount = cpu.FirstFaultTraceCount ();
		unsigned traceStart = firstFaultTail && traceCount > 128U
			? traceCount - 128U : 0U;
		for (unsigned i = transitionStart; i < transitionCount; ++i)
		{
			const amiga::M68KCPU::JitTransition &entry =
				cpu.FirstFaultJitTransitionAt (i);
			line.Format ("T block=%06X op=%04X fallthrough=%06X target=%06X SR=%04X D0=%08X D1=%08X\n",
				entry.blockPC, entry.opcode, entry.fallthroughPC,
				entry.targetPC, entry.sr, entry.d0, entry.d1);
			size = line.GetLength ();
			if (size > *length - used) return HTTPInternalServerError;
			memcpy (buffer + used, (const char *) line, size);
			used += size;
		}
		for (unsigned i = traceStart; i < traceCount; ++i)
		{
			const amiga::M68KCPU::TraceEntry &entry =
				cpu.FirstFaultTraceAt (i);
			line.Format ("%c %06X %04X %06X SR=%04X D0=%08X D1=%08X D2=%08X D5=%08X A0=%06X A1=%06X\n",
				entry.kind == 1U ? 'J' : 'I', entry.pc, entry.opcode,
				entry.nextPC, entry.sr, entry.d0, entry.d1, entry.d2, entry.d5,
				entry.a0, entry.a1);
			size = line.GetLength ();
			if (size > *length - used) return HTTPInternalServerError;
			memcpy (buffer + used, (const char *) line, size);
			used += size;
		}
		*length = used;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/registers.txt") == 0)
	{
		CMachineGuard machineGuard (m_MachineMutex);
		if (!m_Machine->IsInitialized ()) return HTTPInternalServerError;
		amiga::M68KCPU &cpu = m_Machine->CPU ();
		amiga::MemoryBus &bus = m_Machine->Bus ();
		CString status;
		uint64_t bootBlockEntries = cpu.BootBlockEntryCount ();
		status.Format (
			"bootblock_entries_hi=%08X bootblock_entries_lo=%08X sysbase=%08X\n"
			"bootblock_400=%08X:%08X:%08X:%08X\n"
			"D0=%08X D1=%08X D2=%08X D3=%08X D4=%08X D5=%08X D6=%08X D7=%08X\n"
			"A0=%08X A1=%08X A2=%08X A3=%08X A4=%08X A5=%08X A6=%08X A7=%08X\n",
			static_cast<u32> (bootBlockEntries >> 32),
			static_cast<u32> (bootBlockEntries), bus.Read32 (0x00000004U),
			bus.Read32 (0x00000400U), bus.Read32 (0x00000404U),
			bus.Read32 (0x00000408U), bus.Read32 (0x0000040CU),
			cpu.DataRegister (0), cpu.DataRegister (1), cpu.DataRegister (2),
			cpu.DataRegister (3), cpu.DataRegister (4), cpu.DataRegister (5),
			cpu.DataRegister (6), cpu.DataRegister (7),
			cpu.AddressRegister (0), cpu.AddressRegister (1),
			cpu.AddressRegister (2), cpu.AddressRegister (3),
			cpu.AddressRegister (4), cpu.AddressRegister (5),
			cpu.AddressRegister (6), cpu.AddressRegister (7));
		unsigned size = status.GetLength ();
		if (size > *length) return HTTPInternalServerError;
		memcpy (buffer, (const char *) status, size);
		*length = size;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/kickstart-source") == 0)
	{
		char source[256];
		if (!DecodeSourceField (formData, source, sizeof source))
			return HTTPBadRequest;
		if (!SaveSourceFile ("SD:/KICKSTART.URL", source)) return HTTPInternalServerError;
		static const char saved[] =
			"<!doctype html><meta name=viewport content='width=device-width'>"
			"<h1>Kickstart source saved</h1><p>Restart the emulator to fetch it.</p>"
			"<a href='/'>Back to emulator</a>";
		if (*length < sizeof saved - 1U) return HTTPInternalServerError;
		memcpy (buffer, saved, sizeof saved - 1U);
		*length = sizeof saved - 1U;
		*contentType = "text/html; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/kickstart-install") == 0)
	{
		const char *partHeader = 0;
		const u8 *partData = 0;
		unsigned partLength = 0;
		if (!GetMultipartFormPart (&partHeader, &partData, &partLength)
		    || partHeader == 0 || partData == 0
		    || strstr (partHeader, "name=\"rom\"") == 0
		    || strstr (partHeader, "filename=") == 0
		    || partLength != 512U * 1024U)
			return HTTPBadRequest;
		uint32_t romCRC = amiga_update::CRC32Update (0xFFFFFFFFU,
			partData, partLength) ^ 0xFFFFFFFFU;
		if (romCRC != 0x1483A091U) return HTTPBadRequest;
		CUpdateGuard update;
		if (!update.IsLocked ()) return HTTPInternalServerError;
		static const char newPath[] = "SD:/KICK.NEW";
		static const char oldPath[] = "SD:/KICK.A500.BAK";
		FIL file;
		if (f_open (&file, newPath, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
			return HTTPInternalServerError;
		unsigned offset = 0;
		bool good = true;
		while (offset < partLength)
		{
			unsigned count = partLength - offset < amiga_update::ChunkBytes
				? partLength - offset : amiga_update::ChunkBytes;
			UINT written = 0;
			if (f_write (&file, partData + offset, count, &written) != FR_OK
			    || written != count)
			{
				good = false;
				break;
			}
			offset += count;
		}
		FRESULT syncResult = f_sync (&file);
		FRESULT closeResult = f_close (&file);
		if (!good || syncResult != FR_OK || closeResult != FR_OK
		    || !amiga_update::VerifyFile (newPath, partLength, romCRC))
		{
			f_unlink (newPath);
			return HTTPInternalServerError;
		}
		FILINFO info;
		FRESULT oldResult = f_stat ("SD:/KICK.ROM", &info);
		if (oldResult != FR_OK && oldResult != FR_NO_FILE)
			return HTTPInternalServerError;
		f_unlink (oldPath);
		if (oldResult == FR_OK && f_rename ("SD:/KICK.ROM", oldPath) != FR_OK)
			return HTTPInternalServerError;
		if (f_rename (newPath, "SD:/KICK.ROM") != FR_OK)
		{
			if (oldResult == FR_OK) f_rename (oldPath, "SD:/KICK.ROM");
			return HTTPInternalServerError;
		}
		static const char done[] =
			"<!doctype html><meta name=viewport content='width=device-width'>"
			"<h1>A1200 Kickstart installed</h1>"
			"<p>512 KiB verified against CRC32 1483A091. Rebooting into the A1200 ROM.</p>";
		if (*length < sizeof done - 1U) return HTTPInternalServerError;
		memcpy (buffer, done, sizeof done - 1U);
		*length = sizeof done - 1U;
		*contentType = "text/html; charset=utf-8";
		if (m_RebootRequested != 0) *m_RebootRequested = TRUE;
		return HTTPOK;
	}
	if (strcmp (path, "/update") == 0)
	{
		const char *partHeader = 0;
		const u8 *partData = 0;
		unsigned partLength = 0;
		if (!GetMultipartFormPart (&partHeader, &partData, &partLength)
		    || partHeader == 0 || partData == 0
		    || strstr (partHeader, "name=\"firmware\"") == 0
		    || strstr (partHeader, "filename=") == 0
		    || partLength == 0 || partLength > amiga_update::MaxImageBytes)
		{
			return HTTPBadRequest;
		}
		CUpdateGuard update;
		if (!update.IsLocked ()) return HTTPInternalServerError;
		if (!amiga_update::InstallTrial (partData, partLength,
			m_RunningTrial != 0 && *m_RunningTrial))
			return HTTPInternalServerError;
		static const char done[] =
			"<!doctype html><meta name=viewport content='width=device-width'>"
			"<title>Update ready</title><h1>Trial firmware installed</h1>"
			"<p>The confirmed slot is preserved. Restart to test the new image:</p>"
			"<a href='/restart'>Restart into trial update</a>";
		if (*length < sizeof done - 1) return HTTPInternalServerError;
		memcpy (buffer, done, sizeof done - 1);
		*length = sizeof done - 1;
		*contentType = "text/html; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/loader-update") == 0)
	{
		const char *partHeader = 0;
		const u8 *partData = 0;
		unsigned partLength = 0;
		if (!GetMultipartFormPart (&partHeader, &partData, &partLength)
		    || partHeader == 0 || partData == 0
		    || strstr (partHeader, "name=\"firmware\"") == 0
		    || strstr (partHeader, "filename=") == 0
		    || partLength == 0 || partLength > amiga_update::MaxImageBytes)
			return HTTPBadRequest;
		CUpdateGuard update;
		if (!update.IsLocked () || !amiga_update::InstallLoaderTrial (partData, partLength))
			return HTTPInternalServerError;
		static const char done[] =
			"<!doctype html><meta name=viewport content='width=device-width'>"
			"<h1>Recovery loader trial verified</h1>"
			"<p>The current loader remains selected until the candidate starts.</p>"
			"<a href='/loader-restart'>Restart into recovery loader trial</a>";
		if (*length < sizeof done - 1) return HTTPInternalServerError;
		memcpy (buffer, done, sizeof done - 1);
		*length = sizeof done - 1;
		*contentType = "text/html; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/loader-restart") == 0)
	{
		static const char response[] = "<h1>Restarting into recovery loader trial</h1>";
		if (*length < sizeof response - 1) return HTTPInternalServerError;
		memcpy (buffer, response, sizeof response - 1);
		*length = sizeof response - 1;
		*contentType = "text/html; charset=utf-8";
		if (m_LoaderUpdateRequested != 0) *m_LoaderUpdateRequested = TRUE;
		return HTTPOK;
	}
	if (strcmp (path, "/restart") == 0)
	{
		static const char response[] =
			"<!doctype html><meta name=viewport content='width=device-width'>"
			"<h1>Restarting into the trial firmware</h1>";
		if (*length < sizeof response - 1) return HTTPInternalServerError;
		memcpy (buffer, response, sizeof response - 1);
		*length = sizeof response - 1;
		*contentType = "text/html; charset=utf-8";
		if (m_RebootRequested != 0) *m_RebootRequested = TRUE;
		return HTTPOK;
	}
	if (strcmp (path, "/input") == 0)
	{
		CMachineGuard machineGuard (m_MachineMutex);
		if (m_Machine->IsInitialized ())
		{
			int mouseX = FormValue (formData, "mx", 0);
			int mouseY = FormValue (formData, "my", 0);
			if (mouseX > 127) mouseX = 127;
			if (mouseX < -127) mouseX = -127;
			if (mouseY > 127) mouseY = 127;
			if (mouseY < -127) mouseY = -127;
			m_Machine->Chipset ().SetJoystick (0,
				static_cast<int8_t> (FormValue (formData, "j0x", 0)),
				static_cast<int8_t> (FormValue (formData, "j0y", 0)),
				FormValue (formData, "j0f", 0) != 0,
				FormValue (formData, "j0f2", 0) != 0);
			m_Machine->Chipset ().SetJoystick (1,
				static_cast<int8_t> (FormValue (formData, "j1x", 0)),
				static_cast<int8_t> (FormValue (formData, "j1y", 0)),
				FormValue (formData, "j1f", 0) != 0,
				FormValue (formData, "j1f2", 0) != 0);
			m_Machine->Chipset ().SetMouse (0, mouseX, mouseY,
				FormValue (formData, "mb1", 0) != 0,
				FormValue (formData, "mb2", 0) != 0);
		}
		static const char Response[] = "ok\n";
		if (*length < sizeof Response - 1) return HTTPInternalServerError;
		memcpy (buffer, Response, sizeof Response - 1);
		*length = sizeof Response - 1;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/key") == 0)
	{
		int key = FormValue (formData, "key", -1);
		int down = FormValue (formData, "down", -1);
		if (key < 0 || key > 0x7F || (down != 0 && down != 1))
			return HTTPBadRequest;
		CMachineGuard machineGuard (m_MachineMutex);
		if (!m_Machine->IsInitialized ()) return HTTPInternalServerError;
		uint8_t code = static_cast<uint8_t> (key
			| (down == 0 ? 0x80 : 0));
		if (!m_Machine->Chipset ().QueueKeyboardCode (code))
			return HTTPInternalServerError; // Queue full; client retries in order.
		static const char Response[] = "ok\n";
		if (*length < sizeof Response - 1) return HTTPInternalServerError;
		memcpy (buffer, Response, sizeof Response - 1);
		*length = sizeof Response - 1;
		*contentType = "text/plain; charset=utf-8";
		return HTTPOK;
	}
	if (strcmp (path, "/frame.bmp") == 0)
	{
		FrameMutex.Acquire ();
		size_t written = 0;
		bool ok = amiga::EncodeBMP24 (FramePixels, FrameWidth, FrameHeight,
			buffer, *length, &written);
		FrameMutex.Release ();
		if (!ok) return HTTPInternalServerError;
		*length = static_cast<unsigned> (written);
		*contentType = "image/bmp";
		return HTTPOK;
	}
	if (strcmp (path, "/frame.idx") == 0)
	{
		const unsigned paletteBytes = 64U * 4U;
		const unsigned pixelBytes = FrameWidth * FrameHeight;
		if (*length < paletteBytes + pixelBytes) return HTTPInternalServerError;
		FrameMutex.Acquire ();
		for (unsigned i = 0; i < 64U; ++i)
		{
			uint32_t color = FramePalette[i];
			buffer[i * 4U] = static_cast<uint8_t> (color >> 16);
			buffer[i * 4U + 1U] = static_cast<uint8_t> (color >> 8);
			buffer[i * 4U + 2U] = static_cast<uint8_t> (color);
			buffer[i * 4U + 3U] = static_cast<uint8_t> (color >> 24);
		}
		memcpy (buffer + paletteBytes, FrameIndices, pixelBytes);
		FrameMutex.Release ();
		*length = paletteBytes + pixelBytes;
		*contentType = "application/octet-stream";
		return HTTPOK;
	}
	if (strcmp (path, "/frame.idx2") == 0)
	{
		const unsigned paletteBytes = 2U * 64U * 4U;
		const unsigned rowBytes = FrameHeight;
		const unsigned pixelBytes = FrameWidth * FrameHeight;
		if (*length < paletteBytes + rowBytes + pixelBytes)
			return HTTPInternalServerError;
		FrameMutex.Acquire ();
		for (unsigned field = 0; field < 2U; ++field)
		{
			for (unsigned i = 0; i < 64U; ++i)
			{
				uint32_t color = FrameFieldPalettes[field][i];
				unsigned offset = field * 64U * 4U + i * 4U;
				buffer[offset] = static_cast<uint8_t> (color >> 16);
				buffer[offset + 1U] = static_cast<uint8_t> (color >> 8);
				buffer[offset + 2U] = static_cast<uint8_t> (color);
				buffer[offset + 3U] = static_cast<uint8_t> (color >> 24);
			}
		}
		memcpy (buffer + paletteBytes, FrameRowField, rowBytes);
		memcpy (buffer + paletteBytes + rowBytes, FrameIndices, pixelBytes);
		FrameMutex.Release ();
		*length = paletteBytes + rowBytes + pixelBytes;
		*contentType = "application/octet-stream";
		return HTTPOK;
	}
	if (strcmp (path, "/frame.rle") == 0)
	{
		const unsigned paletteBytes = 2U * 64U * 4U;
		const unsigned fieldBytes = FrameHeight;
		const unsigned rowLengthBytes = FrameHeight * 2U;
		const unsigned headerBytes = paletteBytes + fieldBytes + rowLengthBytes;
		const unsigned pixelBytes = FrameWidth * FrameHeight;
		if (*length < headerBytes + pixelBytes)
			return HTTPInternalServerError;

		FrameMutex.Acquire ();
		for (unsigned field = 0; field < 2U; ++field)
		{
			for (unsigned i = 0; i < 64U; ++i)
			{
				uint32_t color = FrameFieldPalettes[field][i];
				unsigned offset = field * 64U * 4U + i * 4U;
				buffer[offset] = static_cast<uint8_t> (color >> 16);
				buffer[offset + 1U] = static_cast<uint8_t> (color >> 8);
				buffer[offset + 2U] = static_cast<uint8_t> (color);
				buffer[offset + 3U] = static_cast<uint8_t> (color >> 24);
			}
		}
		memcpy (buffer + paletteBytes, FrameRowField, fieldBytes);

		unsigned output = headerBytes;
		for (unsigned y = 0; y < FrameHeight; ++y)
		{
			const uint8_t *row = FrameIndices + y * FrameWidth;
			unsigned encodedBytes = 0;
			for (unsigned x = 0; x < FrameWidth; )
			{
				uint8_t value = row[x];
				unsigned run = 1U;
				while (x + run < FrameWidth && row[x + run] == value
				       && run < 255U) ++run;
				encodedBytes += 2U;
				x += run;
			}

			bool raw = encodedBytes >= FrameWidth;
			unsigned rowDataBytes = raw ? FrameWidth : encodedBytes;
			unsigned descriptor = (raw ? 0x8000U : 0U) | rowDataBytes;
			unsigned descriptorOffset = paletteBytes + fieldBytes + y * 2U;
			buffer[descriptorOffset] = static_cast<uint8_t> (descriptor >> 8);
			buffer[descriptorOffset + 1U] = static_cast<uint8_t> (descriptor);

			if (raw)
			{
				memcpy (buffer + output, row, FrameWidth);
			}
			else
			{
				for (unsigned x = 0; x < FrameWidth; )
				{
					uint8_t value = row[x];
					unsigned run = 1U;
					while (x + run < FrameWidth && row[x + run] == value
					       && run < 255U) ++run;
					buffer[output++] = static_cast<uint8_t> (run);
					buffer[output++] = value;
					x += run;
				}
				continue;
			}
			output += rowDataBytes;
		}
		FrameMutex.Release ();
		*length = output;
		*contentType = "application/octet-stream";
		return HTTPOK;
	}
	if (strcmp (path, "/audio.pcm") == 0)
	{
		CMachineGuard machineGuard (m_MachineMutex);
		unsigned capacity = *length / 4U;
		if (capacity > AudioFramesPerRequest) capacity = AudioFramesPerRequest;
		unsigned count = m_Machine->IsInitialized ()
			? m_Machine->ReadStreamAudioFrames (AudioFrames, capacity) : 0;
		for (unsigned i = 0; i < capacity; ++i)
		{
			int16_t left = i < count ? AudioFrames[i].left : 0;
			int16_t right = i < count ? AudioFrames[i].right : 0;
			uint16_t l = static_cast<uint16_t> (left);
			uint16_t r = static_cast<uint16_t> (right);
			AudioBytes[i * 4U] = static_cast<uint8_t> (l);
			AudioBytes[i * 4U + 1U] = static_cast<uint8_t> (l >> 8);
			AudioBytes[i * 4U + 2U] = static_cast<uint8_t> (r);
			AudioBytes[i * 4U + 3U] = static_cast<uint8_t> (r >> 8);
		}
		*length = capacity * 4U;
		memcpy (buffer, AudioBytes, *length);
		*contentType = "application/octet-stream";
		return HTTPOK;
	}
	return HTTPNotFound;
}
