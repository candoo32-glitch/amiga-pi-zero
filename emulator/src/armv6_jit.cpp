#include "amiga/armv6_jit.h"

namespace amiga
{

Armv6JitEmitter::Armv6JitEmitter (uint32_t *buffer, size_t capacityWords)
:
	m_Buffer (buffer),
	m_CapacityWords (capacityWords),
	m_WordsWritten (0),
	m_Failed (buffer == 0 && capacityWords != 0)
{
}

bool Armv6JitEmitter::EncodeRotatedImmediate (uint32_t value, uint16_t *encoded) const
{
	for (unsigned rotate = 0; rotate < 16; ++rotate)
	{
		unsigned shift = rotate * 2;
		uint32_t candidate = shift == 0 ? value
			: (value << shift) | (value >> (32 - shift));
		if ((candidate & ~0xFFU) == 0)
		{
			*encoded = static_cast<uint16_t> ((rotate << 8) | candidate);
			return true;
		}
	}
	return false;
}

bool Armv6JitEmitter::Emit (uint32_t instruction, ArmCondition condition)
{
	if (m_Failed || !ValidCondition (condition) || m_Buffer == 0
	    || m_WordsWritten >= m_CapacityWords)
	{
		m_Failed = true;
		return false;
	}
	m_Buffer[m_WordsWritten++] = (static_cast<uint32_t> (condition) << 28)
		| (instruction & 0x0FFFFFFFU);
	return true;
}

bool Armv6JitEmitter::EmitDataProcessingImmediate (unsigned opcode,
							  unsigned rd, unsigned rn,
							  uint32_t value, bool setFlags,
							  ArmCondition condition)
{
	uint16_t immediate;
	if (opcode >= 16 || !ValidRegister (rd) || !ValidRegister (rn)
	    || !EncodeRotatedImmediate (value, &immediate))
	{
		m_Failed = true;
		return false;
	}
	uint32_t instruction = 0x02000000U | (opcode << 21)
		| (setFlags ? 1U << 20 : 0) | (rn << 16) | (rd << 12) | immediate;
	return Emit (instruction, condition);
}

bool Armv6JitEmitter::EmitMovImmediate (unsigned rd, uint32_t value,
						ArmCondition condition)
{
	return EmitDataProcessingImmediate (13, rd, 0, value, false, condition);
}

bool Armv6JitEmitter::EmitLoadImmediate (unsigned rd, uint32_t value,
						ArmCondition condition)
{
	if (!ValidRegister (rd))
	{
		m_Failed = true;
		return false;
	}

	bool emitted = false;
	for (unsigned byte = 0; byte < 4; ++byte)
	{
		uint32_t part = value & (0xFFU << (byte * 8));
		if (part == 0 && (emitted || value != 0))
		{
			continue;
		}
		if (!EmitDataProcessingImmediate (emitted ? 12 : 13, rd,
			emitted ? rd : 0, part, false, condition))
		{
			return false;
		}
		emitted = true;
	}
	return emitted;
}

bool Armv6JitEmitter::EmitAddImmediate (unsigned rd, unsigned rn, uint32_t value,
						ArmCondition condition, bool setFlags)
{
	return EmitDataProcessingImmediate (4, rd, rn, value, setFlags, condition);
}

bool Armv6JitEmitter::EmitSubImmediate (unsigned rd, unsigned rn, uint32_t value,
						ArmCondition condition, bool setFlags)
{
	return EmitDataProcessingImmediate (2, rd, rn, value, setFlags, condition);
}

bool Armv6JitEmitter::EmitCompareImmediate (unsigned rn, uint32_t value,
						   ArmCondition condition)
{
	return EmitDataProcessingImmediate (10, 0, rn, value, true, condition);
}

bool Armv6JitEmitter::EmitTestImmediate (unsigned rn, uint32_t value,
						ArmCondition condition)
{
	return EmitDataProcessingImmediate (8, 0, rn, value, true, condition);
}

bool Armv6JitEmitter::EmitAndImmediate (unsigned rd, unsigned rn, uint32_t value,
					       ArmCondition condition)
{
	return EmitDataProcessingImmediate (0, rd, rn, value, false, condition);
}

bool Armv6JitEmitter::EmitEorImmediate (unsigned rd, unsigned rn, uint32_t value,
					       ArmCondition condition)
{
	return EmitDataProcessingImmediate (1, rd, rn, value, false, condition);
}

bool Armv6JitEmitter::EmitOrImmediate (unsigned rd, unsigned rn, uint32_t value,
				      ArmCondition condition)
{
	return EmitDataProcessingImmediate (12, rd, rn, value, false, condition);
}

bool Armv6JitEmitter::EmitBitClearImmediate (unsigned rd, unsigned rn,
					     uint32_t value,
					     ArmCondition condition)
{
	return EmitDataProcessingImmediate (14, rd, rn, value, false, condition);
}

bool Armv6JitEmitter::EmitMoveRegister (unsigned rd, unsigned rm,
						ArmCondition condition)
{
	if (!ValidRegister (rd) || !ValidRegister (rm))
	{
		m_Failed = true;
		return false;
	}
	return Emit (0x01A00000U | (rd << 12) | rm, condition);
}

bool Armv6JitEmitter::EmitLogicalShiftLeftImmediate (unsigned rd, unsigned rm,
							    unsigned shift,
							    bool setFlags,
							    ArmCondition condition)
{
	if (!ValidRegister (rd) || !ValidRegister (rm) || shift == 0U || shift > 31U)
	{
		m_Failed = true;
		return false;
	}
	uint32_t instruction = 0x01A00000U | (setFlags ? 1U << 20 : 0U)
		| (rd << 12) | (shift << 7) | rm;
	return Emit (instruction, condition);
}

bool Armv6JitEmitter::EmitLogicalShiftRightImmediate (unsigned rd,
								 unsigned rm,
								 unsigned shift,
								 ArmCondition condition)
{
	if (!ValidRegister (rd) || !ValidRegister (rm) || shift == 0U || shift > 31U)
	{
		m_Failed = true;
		return false;
	}
	// MOV Rd, Rm, LSR #shift (ARM-state data-processing encoding).
	uint32_t instruction = 0x01A00020U | (rd << 12) | (shift << 7) | rm;
	return Emit (instruction, condition);
}

bool Armv6JitEmitter::EmitArithmeticShiftRightImmediate (unsigned rd,
								unsigned rm,
								unsigned shift,
								ArmCondition condition)
{
	if (!ValidRegister (rd) || !ValidRegister (rm) || shift == 0U || shift > 31U)
	{
		m_Failed = true;
		return false;
	}
	// MOV Rd, Rm, ASR #shift (ARM-state data-processing encoding).
	uint32_t instruction = 0x01A00040U | (rd << 12) | (shift << 7) | rm;
	return Emit (instruction, condition);
}

bool Armv6JitEmitter::EmitDataProcessingRegister (unsigned opcode,
							 unsigned rd,
							 unsigned rn,
							 unsigned rm,
							 bool setFlags,
							 ArmCondition condition)
{
	if (opcode >= 16U || !ValidRegister (rd) || !ValidRegister (rn)
	    || !ValidRegister (rm))
	{
		m_Failed = true;
		return false;
	}
	uint32_t instruction = (opcode << 21) | (setFlags ? 1U << 20 : 0)
		| (rn << 16) | (rd << 12) | rm;
	return Emit (instruction, condition);
}

bool Armv6JitEmitter::EmitMultiply (unsigned rd, unsigned rm, unsigned rs,
					   bool setFlags, ArmCondition condition)
{
	if (!ValidRegister (rd) || !ValidRegister (rm) || !ValidRegister (rs)
	    || rd == rm)
	{
		m_Failed = true;
		return false;
	}
	// ARM-state MUL{S} Rd, Rm, Rs. Rd must not alias Rm on ARMv6.
	uint32_t instruction = 0x00000090U | (setFlags ? 1U << 20 : 0U)
		| (rd << 16) | (rs << 8) | rm;
	return Emit (instruction, condition);
}

bool Armv6JitEmitter::EmitLongMultiply (unsigned rdLo, unsigned rdHi,
						unsigned rm, unsigned rs,
						bool isSigned, bool setFlags,
						ArmCondition condition)
{
	if (!ValidRegister (rdLo) || !ValidRegister (rdHi)
	    || !ValidRegister (rm) || !ValidRegister (rs)
	    || rdLo == rdHi)
	{
		m_Failed = true;
		return false;
	}
	// UMULL/SMULL RdLo, RdHi, Rm, Rs (ARM-state long multiply).
	uint32_t instruction = (isSigned ? 0x00C00090U : 0x00800090U)
		| (setFlags ? 1U << 20 : 0U) | (rdHi << 16) | (rdLo << 12)
		| (rs << 8) | rm;
	return Emit (instruction, condition);
}

bool Armv6JitEmitter::EmitMoveFromCPSR (unsigned rd, ArmCondition condition)
{
	if (!ValidRegister (rd))
	{
		m_Failed = true;
		return false;
	}
	return Emit (0x010F0000U | (rd << 12), condition);
}

bool Armv6JitEmitter::EmitMoveToCPSRFlags (unsigned rm, ArmCondition condition)
{
	if (!ValidRegister (rm))
	{
		m_Failed = true;
		return false;
	}
	return Emit (0x0128F000U | rm, condition);
}

bool Armv6JitEmitter::EmitLoadStoreImmediate (bool load, unsigned rd, unsigned rn,
						      uint16_t offset, bool add,
						      ArmCondition condition)
{
	if (!ValidRegister (rd) || !ValidRegister (rn) || offset > 0x0FFFU)
	{
		m_Failed = true;
		return false;
	}
	uint32_t instruction = 0x05000000U | (add ? 1U << 23 : 0)
		| (1U << 24) | (load ? 1U << 20 : 0) | (rn << 16)
		| (rd << 12) | offset;
	return Emit (instruction, condition);
}

bool Armv6JitEmitter::EmitByteLoadStoreImmediate (bool load, unsigned rd,
							 unsigned rn, uint16_t offset,
							 bool add,
							 ArmCondition condition)
{
	if (!ValidRegister (rd) || !ValidRegister (rn) || offset > 0x0FFFU)
	{
		m_Failed = true;
		return false;
	}
	uint32_t instruction = 0x05400000U | (add ? 1U << 23 : 0)
		| (1U << 24) | (load ? 1U << 20 : 0) | (rn << 16)
		| (rd << 12) | offset;
	return Emit (instruction, condition);
}

bool Armv6JitEmitter::EmitHalfwordLoadStoreImmediate (bool load, unsigned rd,
						      unsigned rn, uint8_t offset,
						      bool add, ArmCondition condition)
{
	if (!ValidRegister (rd) || !ValidRegister (rn))
	{
		m_Failed = true;
		return false;
	}
	uint32_t instruction = (load ? 0x01D000B0U : 0x01C000B0U)
		| (1U << 24) | (add ? 1U << 23 : 0) | (1U << 22)
		| (rn << 16) | (rd << 12)
		| ((static_cast<uint32_t> (offset) & 0xF0U) << 4)
		| (static_cast<uint32_t> (offset) & 0x0FU);
	return Emit (instruction, condition);
}

bool Armv6JitEmitter::EmitBranchDisplacement (int32_t displacementFromPcPlus8,
						      ArmCondition condition)
{
	if ((displacementFromPcPlus8 & 3) != 0
	    || displacementFromPcPlus8 < -33554432
	    || displacementFromPcPlus8 > 33554428)
	{
		m_Failed = true;
		return false;
	}
	uint32_t instruction = 0x0A000000U
		| ((static_cast<uint32_t> (displacementFromPcPlus8 / 4) & 0x00FFFFFFU));
	return Emit (instruction, condition);
}

bool Armv6JitEmitter::EmitBranchPlaceholder (ArmCondition condition,
						     size_t *instructionIndex)
{
	if (instructionIndex == 0 || m_Failed || m_Buffer == 0
	    || !ValidCondition (condition) || m_WordsWritten >= m_CapacityWords)
	{
		m_Failed = true;
		return false;
	}
	*instructionIndex = m_WordsWritten;
	return Emit (0x0A000000U, condition);
}

bool Armv6JitEmitter::PatchBranch (size_t instructionIndex, size_t targetIndex)
{
	if (m_Failed || m_Buffer == 0 || instructionIndex >= m_WordsWritten
	    || targetIndex > m_WordsWritten)
	{
		m_Failed = true;
		return false;
	}
	int64_t displacement = (static_cast<int64_t> (targetIndex)
		- static_cast<int64_t> (instructionIndex) - 2) * 4;
	if ((displacement & 3) != 0 || displacement < -33554432
	    || displacement > 33554428)
	{
		m_Failed = true;
		return false;
	}
	m_Buffer[instructionIndex] = (m_Buffer[instructionIndex] & 0xFF000000U)
		| (0x0A000000U | (static_cast<uint32_t> (displacement / 4)
			& 0x00FFFFFFU));
	return true;
}

bool Armv6JitEmitter::EmitBranchExchange (unsigned rm, ArmCondition condition)
{
	if (!ValidRegister (rm))
	{
		m_Failed = true;
		return false;
	}
	return Emit (0x012FFF10U | rm, condition);
}

bool Armv6JitEmitter::EmitBranchLinkExchange (unsigned rm, ArmCondition condition)
{
	if (!ValidRegister (rm))
	{
		m_Failed = true;
		return false;
	}
	return Emit (0x012FFF30U | rm, condition); // BLX Rm
}

bool Armv6JitEmitter::EmitPushRegisters (uint16_t registerMask)
{
	// Allow LR for aligned helper-call save frames; reject SP and PC.
	if (registerMask == 0U || (registerMask & 0xA000U) != 0U)
	{
		m_Failed = true;
		return false;
	}
	return Emit (0xE92D0000U | registerMask, ArmCondition::AL); // STMDB sp!,{}
}

bool Armv6JitEmitter::EmitPopRegisters (uint16_t registerMask)
{
	if (registerMask == 0U || (registerMask & 0xA000U) != 0U)
	{
		m_Failed = true;
		return false;
	}
	return Emit (0xE8BD0000U | registerMask, ArmCondition::AL); // LDMIA sp!,{}
}

void Armv6JitPublish (void *address, size_t length)
{
	if (address == 0 || length == 0)
	{
		return;
	}

#if defined(__arm__)
	// ARM1176 cache lines are 32 bytes. Clean each D-cache line by MVA so
	// subsequent I-cache refills see the generated instructions in RAM.
	uintptr_t first = reinterpret_cast<uintptr_t> (address) & ~uintptr_t (31);
	uintptr_t end = reinterpret_cast<uintptr_t> (address) + length;
	for (uintptr_t line = first; line < end; line += 32)
	{
		asm volatile ("mcr p15, 0, %0, c7, c10, 1" : : "r" (line) : "memory");
	}
	uint32_t zero = 0;
	// Drain buffered data writes, invalidate instruction and branch-prediction
	// state, then flush the prefetch pipeline before entering generated code.
	asm volatile ("mcr p15, 0, %0, c7, c10, 4\n"
		      "mcr p15, 0, %0, c7, c5, 0\n"
		      "mcr p15, 0, %0, c7, c5, 6\n"
		      "mcr p15, 0, %0, c7, c5, 4\n"
		      : : "r" (zero) : "memory");
#else
	(void) address;
	(void) length;
#endif
}

} // namespace amiga
