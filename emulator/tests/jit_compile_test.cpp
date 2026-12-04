#include "amiga/m68k_cpu.h"

#include <stdio.h>

namespace amiga
{
struct M68KCPUJitCompileTestAccess
{
	static bool CompileAtCurrentPC (M68KCPU &cpu, const uint32_t **code,
				unsigned *words, unsigned *instructions,
				bool *helperInstruction)
	{
		M68KCPU::JitBlock &block = cpu.m_JitBlocks[0];
		if (!cpu.CompileJitBlock (&block)) return false;
		*code = block.code;
		*words = block.words;
		*instructions = block.instructions;
		*helperInstruction = block.helperInstruction;
		return true;
	}
	static void SetPC (M68KCPU &cpu, uint32_t pc) { cpu.m_PC = pc; }
	static void SetA0 (M68KCPU &cpu, uint32_t value) { cpu.m_A[0] = value; }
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
	bus.Write32 (0U, 0x00010000U);
	bus.Write32 (4U, 0x00000100U);
	bus.Write16 (0x100U, 0x4480U); // NEG.L D0
	amiga::M68KCPU cpu (bus);
	cpu.Reset ();

	const uint32_t *code = 0;
	unsigned words = 0U, instructions = 0U;
	bool helperInstruction = false;
	if (!Check (amiga::M68KCPUJitCompileTestAccess::CompileAtCurrentPC (
			cpu, &code, &words, &instructions, &helperInstruction),
		    "NEG.L D0 compiles")) return 1;
	if (!Check (instructions == 1U, "compiled NEG.L block has one guest instruction"))
		return 1;
	// The unary helper gate precedes the direct NEG.L emitter, so current Pi
	// firmware handles NEG.L through the interpreter helper.
	bool foundHelperCall = false;
	for (unsigned i = 0U; i < words; ++i)
	{
		if (code[i] == 0xE12FFF3CU) foundHelperCall = true; // BLX r12
	}
	if (!Check (helperInstruction && foundHelperCall,
		    "NEG.L currently uses the interpreter-backed JIT helper")) return 1;

	puts ("NEG.L JIT helper dispatch check passed");
	const uint16_t directOps[] = {
		0x8081U, // OR.L D1,D0
		0x9081U, // SUB.L D1,D0
		0xB081U, // CMP.L D1,D0
		0xC081U, // AND.L D1,D0
		0xD081U, // ADD.L D1,D0
		0xB181U  // EOR.L D0,D1
	};
	for (unsigned i = 0U; i < sizeof (directOps) / sizeof (directOps[0]); ++i)
	{
		bus.Write16 (0x100U, directOps[i]);
		amiga::M68KCPU arithmeticCPU (bus);
		arithmeticCPU.Reset ();
		amiga::M68KCPUJitCompileTestAccess::SetPC (arithmeticCPU, 0x100U);
		if (!Check (amiga::M68KCPUJitCompileTestAccess::CompileAtCurrentPC (
				arithmeticCPU, &code, &words, &instructions, &helperInstruction),
			    "direct register arithmetic compiles")) return 1;
		if (!Check (!helperInstruction && instructions >= 1U,
			    "long register arithmetic starts in a direct JIT block")) return 1;
	}
	puts ("register long arithmetic direct-JIT coverage checks passed");
	bus.Write16 (0x100U, 0x4A10U); // TST.B (A0)
	bus.Write16 (0x102U, 0x66FCU); // BNE.S back to TST.B (A0)
	amiga::M68KCPU waitLoopCPU (bus);
	waitLoopCPU.Reset ();
	amiga::M68KCPUJitCompileTestAccess::SetPC (waitLoopCPU, 0x100U);
	amiga::M68KCPUJitCompileTestAccess::SetA0 (waitLoopCPU, 0x1234U);
	if (!Check (amiga::M68KCPUJitCompileTestAccess::CompileAtCurrentPC (
			waitLoopCPU, &code, &words, &instructions, &helperInstruction),
		    "custom-chip byte poll loop compiles")) return 1;
	if (!Check (!helperInstruction && instructions == 2U,
		    "TST.B (An) and its branch share a direct JIT block")) return 1;
	foundHelperCall = false;
	for (unsigned i = 0U; i < words; ++i)
	{
		if (code[i] == 0xE12FFF3CU) foundHelperCall = true; // chipset-aware byte read
	}
	if (!Check (foundHelperCall,
		    "translated byte poll uses the chipset bus read helper")) return 1;
	bool foundInlineChipRead = false;
	for (unsigned i = 0U; i < words; ++i)
	{
		if (code[i] == 0xE5D23000U) foundInlineChipRead = true; // LDRB r3,[r2]
	}
	if (!Check (foundInlineChipRead,
		    "chip-RAM byte poll includes a guarded inline read")) return 1;
	puts ("custom-chip byte-poll loop JIT check passed");
	for (unsigned condition = 2U; condition < 16U; ++condition)
	{
		bus.Write16 (0x100U, static_cast<uint16_t> (
			0x6002U | (condition << 8)));
		amiga::M68KCPU branchCPU (bus);
		branchCPU.Reset ();
		amiga::M68KCPUJitCompileTestAccess::SetPC (branchCPU, 0x100U);
		if (!Check (amiga::M68KCPUJitCompileTestAccess::CompileAtCurrentPC (
				branchCPU, &code, &words, &instructions, &helperInstruction),
			    "conditional branch compiles directly")) return 1;
		if (!Check (!helperInstruction && instructions == 1U,
			    "conditional branch remains a direct single-instruction block"))
			return 1;
		for (unsigned i = 0U; i < words; ++i)
		{
			if (!Check (code[i] != 0xE128F002U,
				    "Bcc does not rebuild ARM flags through MSR")) return 1;
		}
	}
	puts ("CCR-direct Bcc emission checks passed");
	return 0;
}
