#include "amiga/m68k_cpu.h"

#include <stdio.h>

namespace
{
	bool Check (bool condition, const char *message)
	{
		if (condition) return true;
		fprintf (stderr, "FAIL: %s\n", message);
		return false;
	}

	bool RejectMOVEC (amiga::M68KCPU::Model model, uint16_t opcode,
			  uint16_t extension)
	{
		amiga::MemoryBus bus;
		if (!bus.Initialize ({512U * 1024U, 0U, 0U})) return false;
		bus.Write32 (0U, 0x00010000U);
		bus.Write32 (4U, 0x00000100U);
		bus.Write32 (4U * 4U, 0x00000200U);
		bus.Write16 (0x100U, opcode);
		bus.Write16 (0x102U, extension);
		amiga::M68KCPU cpu (bus);
		cpu.Reset ();
		cpu.SetModel (model);
		cpu.Step ();
		return Check (cpu.LastExceptionVector () == 4U,
			      "unsupported MOVEC raises illegal-instruction vector")
			&& Check (cpu.LastExceptionSite () == 0x100U,
				  "MOVEC exception site is its opcode")
			&& Check (cpu.ProgramCounter () == 0x200U,
				  "unsupported MOVEC vectors to the illegal handler");
	}

	bool Check68030CACR ()
	{
		amiga::MemoryBus bus;
		if (!bus.Initialize ({512U * 1024U, 0U, 0U}))
			return Check (false, "allocate chip RAM");
		bus.Write32 (0U, 0x00010000U);
		bus.Write32 (4U, 0x00000100U);
		// MOVEQ #$12,D0; MOVEC D0,CACR; MOVEQ #0,D0; MOVEC CACR,D0
		bus.Write16 (0x100U, 0x7012U);
		bus.Write16 (0x102U, 0x4E7BU);
		bus.Write16 (0x104U, 0x0002U);
		bus.Write16 (0x106U, 0x7000U);
		bus.Write16 (0x108U, 0x4E7AU);
		bus.Write16 (0x10AU, 0x0002U);
		amiga::M68KCPU cpu (bus);
		cpu.Reset ();
		cpu.SetModel (amiga::M68KCPU::Model::M68030);
		for (unsigned i = 0; i < 4U; ++i) cpu.Step ();
		return Check (cpu.LastExceptionVector () == 0U,
			      "68030 MOVEC CACR does not fault")
			&& Check (cpu.DataRegister (0U) == 0x12U,
				  "68030 CACR value round-trips through MOVEC");
	}
}

int main ()
{
	if (!Check68030CACR ()) return 1;
	// TC, ITT0, and PCR are not MOVEC registers on a 68030. The 030's MMU
	// registers use PMMU instructions; 040/060 control registers must not be
	// silently presented as empty storage.
	if (!RejectMOVEC (amiga::M68KCPU::Model::M68030, 0x4E7BU, 0x0003U)) return 1;
	if (!RejectMOVEC (amiga::M68KCPU::Model::M68030, 0x4E7AU, 0x0004U)) return 1;
	if (!RejectMOVEC (amiga::M68KCPU::Model::M68030, 0x4E7AU, 0x0808U)) return 1;
	if (!RejectMOVEC (amiga::M68KCPU::Model::M68000, 0x4E7AU, 0x0002U)) return 1;
	puts ("MOVEC control-register model checks passed");
	return 0;
}
