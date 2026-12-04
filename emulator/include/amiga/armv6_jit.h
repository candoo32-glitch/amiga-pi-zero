#ifndef AMIGA_ARMV6_JIT_H
#define AMIGA_ARMV6_JIT_H

#include <stddef.h>
#include <stdint.h>

namespace amiga
{

enum class ArmCondition : uint8_t
{
	EQ = 0, NE = 1, CS = 2, CC = 3,
	MI = 4, PL = 5, VS = 6, VC = 7,
	HI = 8, LS = 9, GE = 10, LT = 11,
	GT = 12, LE = 13, AL = 14
};

// ARM-state ARMv6 instruction encoder for generated 68k blocks. It writes
// words into caller-owned executable memory; cache maintenance and execution
// remain the machine backend's responsibility.
class Armv6JitEmitter
{
public:
	Armv6JitEmitter (uint32_t *buffer, size_t capacityWords);

	bool EmitMovImmediate (unsigned rd, uint32_t value,
			       ArmCondition condition = ArmCondition::AL);
	// Materialize any 32-bit value with MOV/ORR ARM rotated-immediate ops.
	bool EmitLoadImmediate (unsigned rd, uint32_t value,
				ArmCondition condition = ArmCondition::AL);
	bool EmitAddImmediate (unsigned rd, unsigned rn, uint32_t value,
			       ArmCondition condition = ArmCondition::AL,
			       bool setFlags = false);
	bool EmitSubImmediate (unsigned rd, unsigned rn, uint32_t value,
			       ArmCondition condition = ArmCondition::AL,
			       bool setFlags = false);
	bool EmitCompareImmediate (unsigned rn, uint32_t value,
				   ArmCondition condition = ArmCondition::AL);
	bool EmitTestImmediate (unsigned rn, uint32_t value,
				ArmCondition condition = ArmCondition::AL);
	bool EmitAndImmediate (unsigned rd, unsigned rn, uint32_t value,
			       ArmCondition condition = ArmCondition::AL);
	bool EmitEorImmediate (unsigned rd, unsigned rn, uint32_t value,
			       ArmCondition condition = ArmCondition::AL);
	bool EmitOrImmediate (unsigned rd, unsigned rn, uint32_t value,
			      ArmCondition condition = ArmCondition::AL);
	bool EmitBitClearImmediate (unsigned rd, unsigned rn, uint32_t value,
				    ArmCondition condition = ArmCondition::AL);
	bool EmitMoveRegister (unsigned rd, unsigned rm,
			       ArmCondition condition = ArmCondition::AL);
	bool EmitLogicalShiftLeftImmediate (unsigned rd, unsigned rm,
					    unsigned shift, bool setFlags,
					    ArmCondition condition = ArmCondition::AL);
	bool EmitLogicalShiftRightImmediate (unsigned rd, unsigned rm,
					     unsigned shift,
					     ArmCondition condition = ArmCondition::AL);
	bool EmitArithmeticShiftRightImmediate (unsigned rd, unsigned rm,
						unsigned shift,
						ArmCondition condition = ArmCondition::AL);
	bool EmitDataProcessingRegister (unsigned opcode, unsigned rd, unsigned rn,
					 unsigned rm, bool setFlags,
					 ArmCondition condition = ArmCondition::AL);
	bool EmitMultiply (unsigned rd, unsigned rm, unsigned rs, bool setFlags,
			   ArmCondition condition = ArmCondition::AL);
	bool EmitLongMultiply (unsigned rdLo, unsigned rdHi, unsigned rm,
			       unsigned rs, bool isSigned, bool setFlags,
			       ArmCondition condition = ArmCondition::AL);
	bool EmitMoveFromCPSR (unsigned rd,
			       ArmCondition condition = ArmCondition::AL);
	bool EmitMoveToCPSRFlags (unsigned rm,
				  ArmCondition condition = ArmCondition::AL);
	bool EmitLoadStoreImmediate (bool load, unsigned rd, unsigned rn,
				      uint16_t offset, bool add,
				      ArmCondition condition = ArmCondition::AL);
	bool EmitByteLoadStoreImmediate (bool load, unsigned rd, unsigned rn,
					 uint16_t offset, bool add,
					 ArmCondition condition = ArmCondition::AL);
	bool EmitHalfwordLoadStoreImmediate (bool load, unsigned rd, unsigned rn,
					     uint8_t offset, bool add,
					     ArmCondition condition = ArmCondition::AL);
	bool EmitBranchDisplacement (int32_t displacementFromPcPlus8,
				     ArmCondition condition = ArmCondition::AL);
	bool EmitBranchPlaceholder (ArmCondition condition, size_t *instructionIndex);
	bool PatchBranch (size_t instructionIndex, size_t targetIndex);
	bool EmitBranchExchange (unsigned rm,
				 ArmCondition condition = ArmCondition::AL);
	bool EmitBranchLinkExchange (unsigned rm,
				     ArmCondition condition = ArmCondition::AL);
	bool EmitPushRegisters (uint16_t registerMask);
	bool EmitPopRegisters (uint16_t registerMask);

	size_t WordsWritten () const { return m_WordsWritten; }
	size_t BytesWritten () const { return m_WordsWritten * sizeof (uint32_t); }
	bool Failed () const { return m_Failed; }

private:
	bool EmitDataProcessingImmediate (unsigned opcode, unsigned rd, unsigned rn,
					 uint32_t value, bool setFlags,
					 ArmCondition condition);
	bool EncodeRotatedImmediate (uint32_t value, uint16_t *encoded) const;
	bool Emit (uint32_t instruction, ArmCondition condition);
	static bool ValidRegister (unsigned reg) { return reg < 16; }
	static bool ValidCondition (ArmCondition condition)
	{
		return static_cast<unsigned> (condition) < 15;
	}

	uint32_t *m_Buffer;
	size_t m_CapacityWords;
	size_t m_WordsWritten;
	bool m_Failed;
};

// Make writes to generated code visible to the ARM1176 instruction fetch
// path. The caller owns and aligns executable storage and must not publish
// while another core/thread is executing the same region.
void Armv6JitPublish (void *address, size_t length);

} // namespace amiga

#endif
