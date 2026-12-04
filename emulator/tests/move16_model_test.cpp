#include "amiga/m68k_cpu.h"

#include <stdio.h>

namespace
{

bool Check (bool condition, const char *message)
{
	if (!condition) fprintf (stderr, "FAIL: %s\n", message);
	return condition;
}

bool RejectMove16 (amiga::M68KCPU::Model model, uint16_t opcode)
{
	amiga::MemoryBus bus;
	if (!bus.Initialize ({512U * 1024U, 0U, 0U})) return false;
	bus.Write32 (0U, 0x00010000U); // initial supervisor stack
	bus.Write32 (4U, 0x00000100U); // reset PC
	bus.Write32 (4U * 4U, 0x00000200U); // illegal-instruction vector
	bus.Write16 (0x100U, opcode);
	bus.Write16 (0x102U, 0x4E71U); // extension/sentinel must not execute
	amiga::M68KCPU cpu (bus);
	cpu.Reset ();
	cpu.SetModel (model);
	cpu.Step ();
	return Check (cpu.LastExceptionVector () == 4U,
		      "MOVE16 raises illegal-instruction vector 4")
		&& Check (cpu.LastExceptionSite () == 0x100U,
			  "exception site remains the MOVE16 opcode")
		&& Check (cpu.LastExceptionOpcode () == opcode,
			  "fault opcode is the MOVE16 encoding")
		&& Check (cpu.ProgramCounter () == 0x200U,
			  "CPU vectors to the illegal-instruction handler");
}

}

int main ()
{
	const amiga::M68KCPU::Model models[] = {
		amiga::M68KCPU::Model::M68020,
		amiga::M68KCPU::Model::M68030
	};
	const uint16_t forms[] = {0xF600U, 0xF618U, 0xF620U};
	for (unsigned model = 0; model < sizeof models / sizeof models[0]; ++model)
		for (unsigned form = 0; form < sizeof forms / sizeof forms[0]; ++form)
			if (!RejectMove16 (models[model], forms[form])) return 1;
	puts ("MOVE16 encodings raise vector 4 on 68020 and 68030");
	return 0;
}
