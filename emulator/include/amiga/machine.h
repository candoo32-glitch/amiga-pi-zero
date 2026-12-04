#ifndef AMIGA_MACHINE_H
#define AMIGA_MACHINE_H

#include "amiga/ecs_chipset.h"
#include "amiga/adf_image.h"
#include "amiga/m68k_cpu.h"
#include "amiga/memory_bus.h"

namespace amiga
{

// Top-level owner for the emulated CPU, address bus, and ECS clock domain.
// Video/audio sinks and accelerated CPU backends attach at this boundary.
class AmigaMachine
{
public:
	AmigaMachine ();
	bool Initialize (const MemoryConfig &memory, const void *kickstart,
			 size_t kickstartLength, VideoStandard standard);
	void Reset ();
	uint64_t RunForCycles (uint64_t cycleBudget);
	bool MountADF (const void *image, size_t length);
	void EjectADF ();
	ADFImage &Floppy () { return m_Floppy; }
	unsigned ReadAudioFrames (StereoPCMFrame *destination, unsigned capacity)
		{ return m_Chipset.ReadAudioFrames (destination, capacity); }
	unsigned ReadStreamAudioFrames (StereoPCMFrame *destination, unsigned capacity)
		{ return m_Chipset.ReadStreamAudioFrames (destination, capacity); }

	M68KCPU &CPU () { return m_CPU; }
	MemoryBus &Bus () { return m_Bus; }
	ECSChipset &Chipset () { return m_Chipset; }
	bool IsInitialized () const { return m_Initialized; }

private:
	MemoryBus m_Bus;
	ADFImage m_Floppy;
	ECSChipset m_Chipset;
	M68KCPU m_CPU;
	VideoStandard m_Standard;
	bool m_Initialized;
};

} // namespace amiga

#endif
