#include "amiga/ecs_chipset.h"
#include "amiga/memory_bus.h"

#include <stdio.h>

namespace
{
	struct Rig
	{
		amiga::MemoryBus bus;
		amiga::ECSChipset chipset;
		bool ready;
		Rig (bool skip) : ready (false)
		{
			bus.SetDevices (&chipset);
			ready = bus.Initialize ({512U * 1024U, 0, 0});
			if (!ready) return;
			chipset.Reset (amiga::VideoStandard::NTSC);
			chipset.SetCopperWaitSkipEnabledForTest (skip);
		}
	};

	bool Check (bool condition, const char *message)
	{
		if (condition) return true;
		fprintf (stderr, "FAIL: %s\n", message);
		return false;
	}

	void PutCopper (amiga::MemoryBus &bus, uint32_t address,
			uint16_t first, uint16_t second)
	{
		bus.Write16 (address, first);
		bus.Write16 (address + 2U, second);
	}

	bool SameState (Rig &a, Rig &b)
	{
		return a.chipset.CurrentLine () == b.chipset.CurrentLine ()
			&& a.chipset.CurrentHPos () == b.chipset.CurrentHPos ()
			&& a.chipset.FrameCount () == b.chipset.FrameCount ()
			&& a.chipset.CopperExecutionPointer ()
				== b.chipset.CopperExecutionPointer ()
			&& a.chipset.CopperDMAActive () == b.chipset.CopperDMAActive ()
			&& a.chipset.CopperWaiting () == b.chipset.CopperWaiting ()
			&& a.chipset.CopperWaitPosition ()
				== b.chipset.CopperWaitPosition ()
			&& a.chipset.CopperWaitMask () == b.chipset.CopperWaitMask ()
			&& a.chipset.CopperClockPhaseForTest ()
				== b.chipset.CopperClockPhaseForTest ()
			&& a.chipset.ReadCustom (0x180U) == b.chipset.ReadCustom (0x180U)
			&& a.chipset.ReadCustom (0x09CU) == b.chipset.ReadCustom (0x09CU)
			&& a.chipset.ReadCustom (0x002U) == b.chipset.ReadCustom (0x002U);
	}

	bool CheckPausedBlitterSkip (bool lineMode)
	{
		Rig reference (false);
		Rig optimized (true);
		if (!Check (reference.ready && optimized.ready,
			    "allocate paused blitter test chip RAM")) return false;
		reference.chipset.SetBlitterPausedPollSkipEnabledForTest (false);
		optimized.chipset.SetBlitterPausedPollSkipEnabledForTest (true);
		Rig *rigs[] = { &reference, &optimized };
		for (unsigned i = 0; i < 2U; ++i)
		{
			rigs[i]->chipset.WriteCustom (0x040U, 0U);
			rigs[i]->chipset.WriteCustom (0x042U, lineMode ? 1U : 0U);
			// One-word regular or line blit: paused until DMA is enabled.
			rigs[i]->chipset.WriteCustom (0x058U, 0x0041U);
		}
		const char *equivalence = lineMode
			? "paused line blitter beam and busy state equivalence"
			: "paused blitter beam and busy state equivalence";
		const char *polls = lineMode
			? "paused line blitter skips no-op slot polls"
			: "paused blitter skips no-op slot polls";
		for (unsigned i = 0; i < 19U; ++i)
		{
			reference.chipset.AdvanceCpuCycles (2U, reference.bus);
			optimized.chipset.AdvanceCpuCycles (2U, optimized.bus);
			if (!Check (SameState (reference, optimized), equivalence))
				return false;
		}
		if (!Check (reference.chipset.BlitterStepCountForTest () > 0U
			    && optimized.chipset.BlitterStepCountForTest () == 0U,
			    polls)) return false;
		printf ("paused %s blitter: reference=%llu no-op polls, optimized=%llu\n",
			lineMode ? "line" : "regular",
			static_cast<unsigned long long> (
				reference.chipset.BlitterStepCountForTest ()),
			static_cast<unsigned long long> (
				optimized.chipset.BlitterStepCountForTest ()));
		for (unsigned i = 0; i < 2U; ++i)
		{
			rigs[i]->chipset.WriteCustom (0x096U, 0x8240U);
			rigs[i]->chipset.AdvanceCpuCycles (40U, rigs[i]->bus);
		}
		return Check (SameState (reference, optimized),
			      "blitter resumes identically after DMA re-enable")
			&& Check ((reference.chipset.ReadCustom (0x002U) & 0x4000U) == 0U
				  && (optimized.chipset.ReadCustom (0x002U) & 0x4000U) == 0U,
				  lineMode ? "resumed one-pixel line blits complete"
					   : "resumed one-word blits complete");
	}

	bool ConfigureWait (Rig &rig, uint16_t position, uint16_t mask)
	{
		if (!Check (rig.ready, "allocate chip RAM")) return false;
		// WAIT, then a visible palette MOVE, then an unreachable WAIT.
		PutCopper (rig.bus, 0x1000U, static_cast<uint16_t> (position | 1U),
			static_cast<uint16_t> (mask & 0x7FFEU) | 0x8000U);
		PutCopper (rig.bus, 0x1004U, 0x0180U, 0x0F00U);
		PutCopper (rig.bus, 0x1008U, 0xFFFFU, 0x7FFEU);
		rig.chipset.WriteCustom (0x080U, 0x0000U);
		rig.chipset.WriteCustom (0x082U, 0x1000U);
		rig.chipset.WriteCustom (0x096U, 0x8280U); // DMA master + Copper.
		return true;
	}

	bool AdvancePair (Rig &reference, Rig &optimized, unsigned clocks)
	{
		for (unsigned i = 0; i < clocks; ++i)
		{
			reference.chipset.AdvanceCpuCycles (2U, reference.bus);
			optimized.chipset.AdvanceCpuCycles (2U, optimized.bus);
			if (!SameState (reference, optimized))
			{
				fprintf (stderr, "state mismatch at beam %u:%u vs %u:%u\n",
					reference.chipset.CurrentLine (),
					reference.chipset.CurrentHPos (),
					optimized.chipset.CurrentLine (),
					optimized.chipset.CurrentHPos ());
				return false;
			}
		}
		return true;
	}

	bool CheckWaitEquivalence (uint16_t position, uint16_t mask,
				   unsigned clocks, const char *label)
	{
		Rig reference (false);
		Rig optimized (true);
		if (!ConfigureWait (reference, position, mask)
		    || !ConfigureWait (optimized, position, mask)) return false;
		if (!Check (AdvancePair (reference, optimized, clocks), label)) return false;
		printf ("%s: reference=%llu Copper polls, skipped=%llu\n", label,
			static_cast<unsigned long long> (
				reference.chipset.CopperStepCountForTest ()),
			static_cast<unsigned long long> (
				optimized.chipset.CopperStepCountForTest ()));
		return Check (optimized.chipset.CopperStepCountForTest ()
			< reference.chipset.CopperStepCountForTest (),
			"parked WAIT must execute fewer Copper slot polls");
	}

	bool CheckControlEvents ()
	{
		Rig jump (true);
		if (!ConfigureWait (jump, 0xFFFFU, 0x7FFEU)) return false;
		PutCopper (jump.bus, 0x1100U, 0x0180U, 0x0A00U);
		jump.chipset.WriteCustom (0x084U, 0x0000U);
		jump.chipset.WriteCustom (0x086U, 0x1100U);
		jump.chipset.AdvanceCpuCycles (8U, jump.bus);
		if (!Check (jump.chipset.CopperWaiting (), "WAIT enters before COPJMP2"))
			return false;
		jump.chipset.WriteCustom (0x08AU, 0U);
		if (!Check (!jump.chipset.CopperWaiting ()
			    && jump.chipset.CopperExecutionPointer () == 0x1100U,
			    "COPJMP2 cancels cached WAIT and switches list")) return false;
		jump.chipset.AdvanceCpuCycles (8U, jump.bus);
		if (!Check (jump.chipset.ReadCustom (0x180U) == 0x0A00U,
			    "COPJMP2 target list executes")) return false;

		Rig dma (true);
		if (!ConfigureWait (dma, 0xFFFFU, 0x7FFEU)) return false;
		dma.chipset.AdvanceCpuCycles (8U, dma.bus);
		uint32_t parkedPointer = dma.chipset.CopperExecutionPointer ();
		if (!Check (dma.chipset.CopperWaiting (), "DMA test reaches parked WAIT"))
			return false;
		dma.chipset.WriteCustom (0x096U, 0x0080U); // Clear Copper DMA.
		dma.chipset.AdvanceCpuCycles (100U, dma.bus);
		if (!Check (!dma.chipset.CopperDMAActive ()
			    && dma.chipset.CopperExecutionPointer () == parkedPointer,
			    "disabled Copper DMA leaves pointer parked")) return false;
		dma.chipset.WriteCustom (0x096U, 0x8280U);
		return Check (dma.chipset.CopperDMAActive ()
			&& !dma.chipset.CopperWaiting ()
			&& dma.chipset.CopperExecutionPointer () == 0x1000U,
			"DMA re-enable reloads COP1 and cancels old WAIT");
	}
}

int main ()
{
	// Odd horizontal comparator bits are masked by the Copper; event skips must
	// resume on the same slot as the reference poller.
	if (!CheckWaitEquivalence (0x0009U, 0x7FFEU, 80U,
				   "horizontal masked WAIT equivalence")) return 1;
	// Vertical target is reached only after a line boundary.
	if (!CheckWaitEquivalence (0x0109U, 0x7FFEU, 900U,
				   "line crossing WAIT equivalence")) return 1;
	// The all-ones beam WAIT remains parked through VBlank and frame wrap; the
	// VBlank list reload must clear it identically in both modes.
	if (!CheckWaitEquivalence (0xFFFFU, 0x7FFEU, 262U * 227U + 64U,
				   "frame wrap WAIT equivalence")) return 1;
	if (!CheckControlEvents ()) return 1;
	if (!CheckPausedBlitterSkip (false)
	    || !CheckPausedBlitterSkip (true)) return 1;

	puts ("Copper WAIT skip equivalence checks passed");
	return 0;
}
