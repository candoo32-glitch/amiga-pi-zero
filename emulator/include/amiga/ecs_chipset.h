#ifndef AMIGA_ECS_CHIPSET_H
#define AMIGA_ECS_CHIPSET_H

#include "amiga/memory_bus.h"
#include "amiga/adf_image.h"

namespace amiga
{

enum class VideoStandard : uint8_t
{
	PAL,
	NTSC
};

struct StereoPCMFrame
{
	int16_t left;
	int16_t right;
};

// ECS register and beam-timing core. DMA engines and pixel/audio synthesis
// are separate event consumers of this shared chipset clock.
class ECSChipset : public MemoryDevices
{
public:
	struct BitplaneCaptureStats
	{
		unsigned capturedLines;
		unsigned fetchedWords;
		unsigned nonzeroWords;
		unsigned firstLine;
		unsigned firstNonzeroLine;
		uint32_t firstPlanePointer;
		uint16_t firstPlaneWords[4];
		uint16_t firstNonzeroWords[4];
	};
	struct BitplaneLineStats
	{
		bool valid;
		unsigned wordCount;
		uint16_t control;
		uint16_t dmaControl;
		uint32_t pointers[8];
		uint16_t firstWords[8][4];
		unsigned nonzeroWords[8];
	};
	void GetBitplaneCaptureStats (BitplaneCaptureStats *stats) const;
	bool GetBitplaneLineStats (unsigned line, BitplaneLineStats *stats) const;
	ECSChipset ();
	~ECSChipset ();
	void Reset (VideoStandard standard);
	void ResetDevices () override;
	void SetFloppyImage (ADFImage *image);
	// Select Lisa register semantics. This currently enables the implemented
	// AGA palette, HAM8, and selected FMODE paths; it is not full AGA emulation.
	void SetAGAEnabled (bool enabled) { m_AgaEnabled = enabled; }
	uint32_t AGAPaletteEntry (unsigned index) const
		{ return index < 256U ? m_AGAPalette[index] : 0U; }

	uint16_t ReadCustom (uint16_t offset);
	void WriteCustom (uint16_t offset, uint16_t value);
	uint8_t ReadCIA (CIA cia, uint8_t reg);
	void WriteCIA (CIA cia, uint8_t reg, uint8_t value);

	void AdvanceCpuCycles (uint32_t cycles, MemoryBus &bus);
	void AdvanceAudio (uint32_t clocks, const MemoryBus &bus);
	unsigned ReadAudioFrames (StereoPCMFrame *destination, unsigned capacity);
	unsigned ReadStreamAudioFrames (StereoPCMFrame *destination, unsigned capacity);
	uint64_t AudioFramesProduced () const { return m_AudioFramesProduced; }
	unsigned AudioFramesAvailable () const { return m_AudioFrameCount; }
	unsigned StreamAudioFramesAvailable () const { return m_StreamAudioFrameCount; }
	// Browser gamepads map to the Amiga's two digital joystick ports.
	void SetJoystick (unsigned port, int8_t horizontal, int8_t vertical,
			  bool fire, bool fire2 = false);
	void SetMouse (unsigned port, int16_t deltaX, int16_t deltaY,
		       bool leftButton, bool rightButton = false);
	// Browser keyboard events are sent through the Amiga keyboard's active-low
	// KDAT/KCLK protocol into CIA-A's serial-data register.
	bool QueueKeyboardCode (uint8_t keycode);
	// Render ECS playfields and basic DMA sprites into a progressive ARGB8888
	// surface. In interlace mode successive calls weave alternating fields;
	// non-interlaced source rows are doubled vertically. DMA is not cycle-accurate.
	void RenderFrame (const MemoryBus &bus, uint32_t *argb,
			  unsigned width, unsigned height,
			  unsigned *activeTop = 0,
			  unsigned *activeHeight = 0,
			  unsigned *activeRowScale = 0);
	// Compact browser transport: palette indices (HAM6/HAM8 command codes in
	// HAM mode), an
	// ARGB palette, and an optional per-output-row field tag. Pass paletteEntries
	// >= 256 when using enabled AGA 8-plane output. HAM6/HAM8 are signalled by
	// palette entries 63/255 alpha bytes, respectively. Optional output pointers
	// return the active vertical bounds from the same raster geometry.
	void RenderIndexedFrame (const MemoryBus &bus, uint8_t *indices,
				 uint32_t *palette, unsigned width,
				 unsigned height, uint8_t *rowField = 0,
				 unsigned paletteEntries = 64U,
				 unsigned *activeTop = 0,
				 unsigned *activeHeight = 0,
				 uint32_t *rowPalettes = 0,
				 unsigned *activeRowScale = 0);
	void SetCIAInterrupt (CIA cia, uint8_t sources);
	unsigned InterruptLevel () const override;
	uint16_t CurrentLine () const { return m_Line; }
	uint16_t CurrentHPos () const { return m_HPos; }
	uint64_t FrameCount () const { return m_FrameCount; }
	unsigned FieldParity () const { return m_FieldParity; }
	uint32_t CopperPointer1 () const { return m_CopperPointer1; }
	uint32_t CopperPointer2 () const { return m_CopperPointer2; }
	uint32_t CopperExecutionPointer () const { return m_CopperPointer; }
	bool CopperDMAActive () const { return m_CopperDMAActive; }
	bool CopperWaiting () const { return m_CopperWaiting; }
	uint16_t CopperWaitPosition () const { return m_CopperWaitPosition; }
	uint16_t CopperWaitMask () const { return m_CopperWaitMask; }
#if defined(AMIGA_ECS_TESTING)
	void SetCopperWaitSkipEnabledForTest (bool enabled)
		{ m_CopperWaitSkipEnabled = enabled; }
	uint64_t CopperStepCountForTest () const { return m_CopperStepCount; }
	uint8_t CopperClockPhaseForTest () const { return m_CopperClockPhase; }
	void SetBlitterPausedPollSkipEnabledForTest (bool enabled)
		{ m_BlitPausedPollSkipEnabled = enabled; }
	uint64_t BlitterStepCountForTest () const { return m_BlitStepCount; }
#endif
	uint8_t FloppyCylinder () const { return m_DiskCylinder; }
	uint8_t FloppySide () const { return m_DiskSide; }
	bool FloppyTrackValid () const { return m_DiskTrackValid; }
	bool FloppySelected () const { return m_DiskDriveSelected; }
	bool FloppyMotorOn () const { return m_DiskMotorOn; }
	bool FloppyDMAActive () const { return m_DiskDMAActive; }
	bool FloppySyncSeen () const { return m_DiskSyncSeen; }
	uint16_t FloppyWordsRemaining () const { return m_DiskWordsRemaining; }
	uint16_t FloppyStreamIndex () const { return m_DiskStreamIndex; }
	uint32_t FloppyDMAPointer () const { return m_DiskPointer; }

private:
	static const unsigned RegisterCount = 256;
	static const unsigned CIARegisterCount = 16;
	static const unsigned AudioChannelCount = 4;
	static const unsigned AudioRingFrames = 8192;
	struct AudioChannel
	{
		uint32_t location;
		uint32_t pointer;
		uint32_t cpuCyclesToSample;
		uint32_t period;
		uint32_t bytesRemaining;
		uint16_t length;
		uint16_t dmaWord;
		uint8_t volume;
		uint8_t bytePhase;
		int8_t sample;
		bool dmaActive;
	};
	struct CIATimer
	{
		uint16_t latch;
		uint16_t counter;
		bool running;
		bool oneShot;
	};
	void SetBeamRegisters ();
	void UpdateInterruptRegisters ();
	void AdvanceCIAs (uint32_t clocks);
	void ClockCIATimer (unsigned cia, unsigned timer);
	void ClockCIATOD (unsigned cia);
	void UpdateAudioRegister (unsigned index, uint16_t value);
	void UpdateAudioDMA ();
	void UpdateCopperDMA ();
	void StepCopper (MemoryBus &bus);
	void StartBlit (unsigned width, unsigned height,
			bool restoreLineAccumulator);
	void StepBitplaneDMA (const MemoryBus &bus);
	void StepBlitter (MemoryBus &bus);
	void StepLineBlitter (MemoryBus &bus);
	void FetchAudioSample (unsigned channel, const MemoryBus &bus);
	void StepDiskDMA (MemoryBus &bus);
	void StepDiskPIO ();
	bool ReadSpriteLine (const MemoryBus &bus, unsigned sprite,
			     unsigned beamLine, uint16_t *position,
			     uint16_t *control, uint16_t *dataA,
			     uint16_t *dataB) const;
	void RenderSpriteLine (const MemoryBus &bus, unsigned line,
				   uint8_t *pixels, uint8_t *priority,
				   unsigned width, bool hires) const;
	void OverlaySpritesARGB (const MemoryBus &bus, uint32_t *argb,
			 unsigned width, unsigned height, unsigned originX, unsigned originY,
			 unsigned drawWidth, unsigned drawHeight,
			 bool hires, unsigned rowScale, unsigned sourceLineOffset,
			 bool interlaced, unsigned fieldParity) const;
	void OverlaySpritesIndexed (const MemoryBus &bus, uint8_t *indices,
			    unsigned width, unsigned height,
			    unsigned originX, unsigned originY,
			    unsigned drawWidth, unsigned drawHeight,
			    bool hires, unsigned rowScale, unsigned sourceLineOffset,
			    bool interlaced, unsigned fieldParity) const;
	void StartDiskDMA (uint16_t value);
	void UpdateFloppyControl (uint8_t pins, bool detectStep = true);
	void EncodeSelectedTrack ();
	void PushAudioFrame ();
	void StartNextKeyboardByte ();
	static uint16_t SetClear (uint16_t oldValue, uint16_t data);

	uint16_t m_Registers[RegisterCount];
	uint32_t m_AGAPalette[256]; // T:R:G:B, 8 bits per color component.
	bool m_AgaEnabled;
	uint8_t m_CIARegisters[2][CIARegisterCount];
	uint8_t m_CIAInterruptMask[2];
	uint8_t m_CIAInterruptPending[2];
	CIATimer m_CIATimers[2][2];
	uint32_t m_CIATOD[2];
	uint32_t m_CIAAlarm[2];
	uint32_t m_CIATODLatched[2];
	bool m_CIATODIsLatched[2];
	bool m_CIATODStopped[2];
	uint32_t m_CIAClockPhase;
	uint8_t m_ColorClockPhase;
	int8_t m_JoystickHorizontal[2];
	int8_t m_JoystickVertical[2];
	bool m_JoystickFire[2];
	bool m_JoystickFire2[2];
	uint8_t m_MouseX[2];
	uint8_t m_MouseY[2];
	bool m_MouseLeft[2];
	bool m_MouseRight[2];
	uint8_t m_KeyboardQueue[32];
	uint8_t m_KeyboardHead;
	uint8_t m_KeyboardCount;
	uint8_t m_KeyboardCurrentCode;
	uint8_t m_KeyboardShiftRegister;
	uint8_t m_KeyboardBitIndex;
	uint8_t m_KeyboardClockPhase;
	uint32_t m_KeyboardCyclesToEdge;
	uint32_t m_KeyboardAckCycles;
	bool m_KeyboardTransmitting;
	bool m_KeyboardWaitingAck;
	uint32_t m_BitplanePointers[8];
	// Per-raster-line bitplane addresses observed by the beam-time DMA step.
	// Renderers consume these captured row starts instead of synthesizing every
	// row from the final pointer-register snapshot.
	uint32_t m_BitplaneLinePointers[312][8];
	// Registers sampled when the raster reaches DDFSTRT. Copper programs can
	// change plane count, scroll, fetch timing, and palette between lines; a
	// frame-end register snapshot cannot faithfully render those screens.
	uint16_t m_BitplaneLineRegisters[312][RegisterCount];
	// Lisa palette sampled with the raster registers; Copper palette writes can
	// change colors between rows, so the frame-end palette is insufficient.
	uint32_t *m_BitplaneLineAGAPalette;
	bool m_BitplaneLineCaptureValid[312];
	uint8_t m_BitplaneLineWordCount[312];
	uint16_t *m_BitplaneLineWords;
	bool m_BitplaneLineFetched;
	uint32_t m_CopperPointer1;
	uint32_t m_CopperPointer2;
	uint32_t m_CopperPointer;
	uint16_t m_CopperWaitPosition;
	uint16_t m_CopperWaitMask;
	uint16_t m_CopperWaitWakeLine;
	uint16_t m_CopperWaitWakeHPos;
	uint8_t m_CopperClockPhase;
	bool m_CopperDMAActive;
	bool m_CopperWaiting;
	bool m_CopperWaitBlitter;
	bool m_CopperWaitWakeComputed;
#if defined(AMIGA_ECS_TESTING)
	bool m_CopperWaitSkipEnabled;
	uint64_t m_CopperStepCount;
	bool m_BlitPausedPollSkipEnabled;
	uint64_t m_BlitStepCount;
#endif
	uint16_t m_BlitControl0;
	uint16_t m_BlitControl1;
	uint16_t m_BlitFirstMask;
	uint16_t m_BlitLastMask;
	uint16_t m_BlitData[4];
	int16_t m_BlitModulo[4];
	uint32_t m_BlitPointer[4];
	uint16_t m_BlitWidth;
	uint16_t m_BlitHeight;
	uint16_t m_BlitX;
	uint16_t m_BlitY;
	uint16_t m_BlitPreviousA;
	uint16_t m_BlitPreviousB;
	uint8_t m_BlitClockPhase;
	bool m_BlitActive;
	bool m_BlitPreviousValid;
	bool m_BlitFillCarry;
	bool m_BlitLineDotWritten;
	AudioChannel m_Audio[AudioChannelCount];
	ADFImage *m_FloppyImage;
	uint16_t *m_DiskTrackBuffer;
	uint32_t m_DiskPointer;
	uint32_t m_DiskClockPhase;
	uint32_t m_DiskPIOClockPhase;
	uint16_t m_DiskLengthValue;
	uint16_t m_DiskWordsRemaining;
	uint16_t m_DiskSync;
	uint16_t m_DiskStreamIndex;
	uint16_t m_DiskPIOStreamIndex;
	uint8_t m_DiskCylinder;
	uint8_t m_DiskSide;
	uint8_t m_DiskControlPins;
	uint8_t m_DiskDataByte;
	bool m_DiskPIOHighByte;
	uint32_t m_DiskMotorSpinupCycles;
	uint32_t m_DiskMotorOffCycles;
	bool m_DiskDMAActive;
	bool m_DiskLengthArmed;
	bool m_DiskSyncSeen;
	bool m_DiskTrackValid;
	bool m_DiskDriveSelected;
	bool m_DiskMotorOn;
	bool m_DiskChanged;
	StereoPCMFrame m_AudioRing[AudioRingFrames];
	StereoPCMFrame m_StreamAudioRing[AudioRingFrames];
	unsigned m_AudioReadIndex;
	unsigned m_AudioWriteIndex;
	unsigned m_AudioFrameCount;
	unsigned m_StreamAudioReadIndex;
	unsigned m_StreamAudioWriteIndex;
	unsigned m_StreamAudioFrameCount;
	uint64_t m_AudioFramesProduced;
	uint32_t m_AudioSamplePhase;
	uint8_t m_AudioDMAActiveMask;
	uint16_t m_Line;
	uint16_t m_HPos;
	uint16_t m_LinesPerFrame;
	uint32_t m_LineParity;
	unsigned m_FieldParity;
	uint64_t m_FrameCount;
	VideoStandard m_Standard;
	bool m_ARGBFieldSurfaceInterlaced;
	bool m_ARGBFieldSurfaceInitialized;
	bool m_IndexedFieldSurfaceInterlaced;
	bool m_IndexedFieldSurfaceInitialized;
	unsigned m_ARGBFieldSurfaceWidth;
	unsigned m_ARGBFieldSurfaceHeight;
	unsigned m_IndexedFieldSurfaceWidth;
	unsigned m_IndexedFieldSurfaceHeight;
};

} // namespace amiga

#endif
