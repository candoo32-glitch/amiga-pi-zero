#include "amiga/m68k_cpu.h"

#include <stdio.h>

namespace amiga
{
struct M68KCPUJitAccountingTestAccess
{
	static void Record (M68KCPU &cpu, uint32_t pc, unsigned instructions,
			    bool helper)
	{
		M68KCPU::JitBlock block = {};
		block.startPC = pc;
		block.startOpcode = cpu.m_Bus.Read16 (pc);
		block.instructions = instructions;
		block.helperInstruction = helper;
		cpu.AccountJitBlockExecution (block);
	}
};
}

namespace
{
	bool Check (bool condition, const char *message)
	{
		if (condition) return true;
		fprintf (stderr, "FAIL: %s\n", message);
		return false;
	}
}

int main ()
{
	amiga::MemoryBus bus;
	if (!bus.Initialize ({512U * 1024U, 0U, 0U})) return 1;
	bus.Write16 (0x100U, 0x4E71U);
	bus.Write16 (0x200U, 0x7001U);
	amiga::M68KCPU cpu (bus);
	cpu.Reset ();

	amiga::M68KCPUJitAccountingTestAccess::Record (cpu, 0x100U, 2U, false);
	amiga::M68KCPUJitAccountingTestAccess::Record (cpu, 0x100U, 2U, false);
	amiga::M68KCPUJitAccountingTestAccess::Record (cpu, 0x200U, 3U, false);
	amiga::M68KCPUJitAccountingTestAccess::Record (cpu, 0x200U, 1U, true);
	if (!Check (cpu.JitBlockExecutionCount () == 4U,
		    "all dispatched JIT blocks are counted")) return 1;
	if (!Check (cpu.JitTranslatedInstructionCount () == 8U,
		    "combined guest instruction total includes helper blocks")) return 1;
	if (!Check (cpu.JitDirectBlockExecutionCount () == 3U
		    && cpu.JitDirectInstructionCount () == 7U,
		    "direct ARM blocks and their guest instructions are separate")) return 1;
	if (!Check (cpu.JitHelperBlockExecutionCount () == 1U
		    && cpu.JitHelperInstructionCount () == 1U,
		    "single-instruction helper dispatch is accounted separately")) return 1;
	if (!Check (cpu.JitDirectBlockLengthCount (2U) == 2U
		    && cpu.JitDirectBlockLengthCount (3U) == 1U
		    && cpu.JitDirectBlockLengthCount (0U) == 0U,
		    "direct block length histogram records executed lengths")) return 1;
	if (!Check (cpu.LastJitGuestPC () == 0x200U
		    && cpu.LastJitGuestOpcode () == 0x7001U,
		    "last guest JIT PC and opcode are recorded")) return 1;

	cpu.Reset ();
	if (!Check (cpu.JitBlockExecutionCount () == 0U
		    && cpu.JitTranslatedInstructionCount () == 0U
		    && cpu.JitDirectBlockExecutionCount () == 0U
		    && cpu.JitDirectInstructionCount () == 0U
		    && cpu.JitHelperBlockExecutionCount () == 0U
		    && cpu.JitHelperInstructionCount () == 0U
		    && cpu.JitDirectBlockLengthCount (2U) == 0U
		    && cpu.LastJitGuestPC () == 0U
		    && cpu.LastJitGuestOpcode () == 0U,
		    "CPU reset clears JIT accounting for the next disk run")) return 1;
	puts ("JIT execution accounting checks passed");
	return 0;
}
