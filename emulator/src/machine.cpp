#include "amiga/machine.h"

namespace amiga
{

AmigaMachine::AmigaMachine ()
:
	m_CPU (m_Bus),
	m_Standard (VideoStandard::NTSC),
	m_Initialized (false)
{
	m_Bus.SetDevices (&m_Chipset);
}

bool AmigaMachine::Initialize (const MemoryConfig &memory, const void *kickstart,
			       size_t kickstartLength, VideoStandard standard)
{
	m_Initialized = false;
	m_Chipset.SetFloppyImage (0);
	m_Floppy.Eject ();
	if (!m_Bus.Initialize (memory))
	{
		return false;
	}
	m_Chipset.Reset (standard);
	if (!m_Bus.LoadKickstart (kickstart, kickstartLength))
	{
		return false;
	}
	m_Standard = standard;
	m_CPU.Reset ();
	m_Initialized = true;
	return true;
}

bool AmigaMachine::MountADF (const void *image, size_t length)
{
	if (!m_Floppy.Mount (image, length))
	{
		m_Chipset.SetFloppyImage (0);
		return false;
	}
	m_Chipset.SetFloppyImage (&m_Floppy);
	return true;
}

void AmigaMachine::EjectADF ()
{
	m_Chipset.SetFloppyImage (0);
	m_Floppy.Eject ();
}

void AmigaMachine::Reset ()
{
	if (!m_Initialized)
	{
		return;
	}
	m_Chipset.Reset (m_Standard);
	m_Bus.SetKickstartOverlay (true);
	m_CPU.Reset ();
}

uint64_t AmigaMachine::RunForCycles (uint64_t cycleBudget)
{
	if (!m_Initialized)
	{
		return 0;
	}

	uint64_t elapsed = 0;
	while (elapsed < cycleBudget)
	{
		// STOP suspends guest instruction execution until an unmasked interrupt.
		// Advancing it through Step() one four-cycle unit at a time used to call
		// the complete ECS/audio clock path thousands of times per RunForCycles
		// budget. Batch chipset time while stopped, checking interrupts at most
		// every 64 68k cycles (under 9 us at NTSC); a pending interrupt still
		// enters through Step() before any further idle time is consumed.
		if (m_CPU.Stopped ())
		{
			unsigned level = m_Bus.InterruptLevel ();
			unsigned mask = (m_CPU.StatusRegister () >> 8) & 7U;
			if (level == 0U || (level != 7U && level <= mask))
			{
				uint64_t remaining = cycleBudget - elapsed;
				unsigned idleCycles = remaining < 64U
					? static_cast<unsigned> (remaining) : 64U;
				m_Chipset.AdvanceCpuCycles (idleCycles, m_Bus);
				m_Chipset.AdvanceAudio (idleCycles, m_Bus);
				elapsed += idleCycles;
				continue;
			}
		}
		unsigned stepCycles = m_CPU.Step ();
		if (stepCycles == 0)
		{
			break;
		}
		m_Chipset.AdvanceCpuCycles (stepCycles, m_Bus);
		m_Chipset.AdvanceAudio (stepCycles, m_Bus);
		elapsed += stepCycles;
	}
	return elapsed;
}

} // namespace amiga
