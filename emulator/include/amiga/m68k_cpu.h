#ifndef AMIGA_M68K_CPU_H
#define AMIGA_M68K_CPU_H

#include "amiga/memory_bus.h"
#include "amiga/armv6_jit.h"

namespace amiga
{

// Partial 68000/68030 execution core used to bring up Kickstart and the
// machine bus. It includes selected later-family instructions and an ARMv6
// dynrec path; MMU, FPU, cache control, and some 030 instructions are absent.
class M68KCPU
{
public:
	enum class Model : uint8_t
	{
		M68000,
		M68020,
		M68030
	};

	struct TraceEntry
	{
		uint32_t pc;
		uint32_t nextPC;
	uint32_t a0;
	uint32_t a1;
		uint32_t a7;
		uint32_t d0;
		uint32_t d1;
		uint32_t d2;
		uint32_t d5;
		uint16_t sr;
		uint16_t opcode;
		uint16_t kind; // 0: interpreter instruction, 1: translated JIT block
	};
	struct OSCallRecord
	{
		uint32_t pc;
		uint32_t returnPC;
		uint32_t libraryBase;
		int16_t vector;
		uint16_t opcode;
		uint32_t d[8];
		uint32_t a[4];
		char libraryName[32];
		char taskName[32];
		char text0[64];
		char text1[64];
		uint32_t easyArgs[4];
		char easyArgStrings[3][64];
		uint32_t stackPointer;
		uint32_t stackWords[12];
		uint32_t ioRequest;
		uint32_t ioDevice;
		uint32_t ioCommand;
		uint32_t ioErrorActual;
		uint32_t ioLength;
		uint32_t ioData;
		uint32_t ioOffset;
	};
	struct JitTransition
	{
		uint32_t blockPC;
		uint32_t fallthroughPC;
		uint32_t targetPC;
		uint32_t d0;
		uint32_t d1;
		uint16_t sr;
		uint16_t opcode;
	};
	// Preserve enough JIT-block history to diagnose a bad control-flow
	// translation across the several-KiB linear runs seen during boot. The
	// first-illegal snapshot uses the same bound and is served by /first-fault.txt.
	static const unsigned TraceCapacity = 4096U;
	static const unsigned JitTransitionCapacity = 512U;
	explicit M68KCPU (MemoryBus &bus);
	void Reset ();
	void SetModel (Model model) { m_Model = model; }
	Model GetModel () const { return m_Model; }
	unsigned Step ();

	uint32_t DataRegister (unsigned index) const { return m_D[index & 7U]; }
	uint32_t AddressRegister (unsigned index) const { return m_A[index & 7U]; }
	uint32_t ProgramCounter () const { return m_PC; }
	uint16_t StatusRegister () const { return m_SR; }
	uint32_t UserStackPointer () const { return m_USP; }
	uint32_t SupervisorStackPointer () const { return m_ISP; }
	bool Stopped () const { return m_Stopped; }
	unsigned LastExceptionVector () const { return m_LastExceptionVector; }
	uint64_t ExceptionCount () const { return m_ExceptionCount; }
	uint32_t LastExceptionSite () const { return m_LastExceptionSite; }
	uint16_t LastExceptionOpcode () const { return m_LastExceptionOpcode; }
	uint16_t LastFetchedOpcode () const { return m_LastFetchedOpcode; }
	uint64_t LineAExceptionCount () const { return m_LineAExceptionCount; }
	uint32_t FirstLineAPC () const { return m_FirstLineAPC; }
	uint16_t FirstLineAOpcode () const { return m_FirstLineAOpcode; }
	unsigned FirstLineATraceCount () const { return m_FirstLineATraceCount; }
	const TraceEntry &FirstLineATraceAt (unsigned index) const
		{ return m_FirstLineATrace[index]; }
	bool HasFirstHighFastEntry () const { return m_FirstHighFastEntryCaptured; }
	uint32_t FirstHighFastTarget () const { return m_FirstHighFastTarget; }
	const TraceEntry &FirstHighFastEntry () const { return m_FirstHighFastEntry; }
	uint16_t FirstHighFastWord (unsigned index) const
		{ return m_FirstHighFastWords[index & 7U]; }
	uint16_t FirstHighFastPriorWord (unsigned index) const
		{ return m_FirstHighFastPriorWords[index & 3U]; }
	uint32_t FirstHighFastStackAddress () const { return m_FirstHighFastStackAddress; }
	uint16_t FirstHighFastStackWord (unsigned index) const
		{ return m_FirstHighFastStackWords[index & 3U]; }
	uint64_t ExternalResetCount () const { return m_ExternalResetCount; }
	uint64_t InstructionCount () const
		{ return m_InstructionCount + m_JitAccountingPendingInstructions; }
	uint64_t BootBlockEntryCount () const { return m_BootBlockEntryCount; }
	unsigned TraceCount () const { return m_TraceCount; }
	const TraceEntry &TraceAt (unsigned chronologicalIndex) const;
	bool ActiveJitBlock () const { return m_ActiveJitBlock; }
	uint32_t ActiveJitStartPC () const { return m_ActiveJitStartPC; }
	uint32_t ActiveJitEndPC () const { return m_ActiveJitEndPC; }
	uint32_t ActiveJitCodeAddress () const { return m_ActiveJitCodeAddress; }
	unsigned ActiveJitInstructionCount () const { return m_ActiveJitInstructionCount; }
	uint64_t JitBlockExecutionCount () const
		{ return m_JitBlockExecutionCount + m_JitAccountingPendingBlocks; }
	uint64_t JitTranslatedInstructionCount () const
		{ return m_JitTranslatedInstructionCount
			+ m_JitAccountingPendingInstructions; }
	uint64_t JitHelperBlockExecutionCount () const
		{ return m_JitHelperBlockExecutionCount
			+ m_JitAccountingPendingHelperBlocks; }
	uint64_t JitHelperInstructionCount () const
		{ return m_JitHelperInstructionCount
			+ m_JitAccountingPendingHelperInstructions; }
	uint64_t JitDirectBlockExecutionCount () const
		{ return m_JitDirectBlockExecutionCount
			+ m_JitAccountingPendingDirectBlocks; }
	uint64_t JitDirectInstructionCount () const
		{ return m_JitDirectInstructionCount
			+ m_JitAccountingPendingDirectInstructions; }
	uint64_t JitDirectBlockLengthCount (unsigned instructions) const
		{ return instructions < JitDirectBlockHistogramBuckets
			? m_JitDirectBlockLengthHistogram[instructions]
				+ m_JitAccountingPendingHistogram[instructions] : 0U; }
	uint32_t LastJitGuestPC () const { return m_LastJitGuestPC; }
	uint16_t LastJitGuestOpcode () const { return m_LastJitGuestOpcode; }
	static const unsigned OSCallCapacity = 16U;
	unsigned OSCallCount () const { return m_OSCallCount; }
	const OSCallRecord &OSCallAt (unsigned index) const
		{ return m_OSCalls[(m_OSCallNext + OSCallCapacity - m_OSCallCount + index)
			% OSCallCapacity]; }
	bool HasFirstLowPCTransfer () const { return m_FirstLowPCTransferCaptured; }
	const TraceEntry &FirstLowPCTransfer () const
		{ return m_FirstLowPCTransfer; }
	uint32_t FirstLowPCDataRegister (unsigned index) const
		{ return m_FirstLowPCD[index & 7U]; }
	uint32_t FirstLowPCAddressRegister (unsigned index) const
		{ return m_FirstLowPCA[index & 7U]; }
	bool HasFirstFaultSnapshot () const { return m_FirstFaultCaptured; }
	unsigned FirstFaultTraceCount () const { return m_FirstFaultTraceCount; }
	const TraceEntry &FirstFaultTraceAt (unsigned index) const;
	unsigned FirstFaultJitTransitionCount () const
		{ return m_FirstFaultJitTransitionCount; }
	const JitTransition &FirstFaultJitTransitionAt (unsigned index) const;
	unsigned FirstFaultControlFlowCount () const
		{ return m_FirstFaultControlFlowCount; }
	const TraceEntry &FirstFaultControlFlowAt (unsigned index) const
		{ return m_FirstFaultControlFlow[index]; }
	uint32_t FirstFaultDataRegister (unsigned index) const
		{ return m_FirstFaultD[index & 7U]; }
	uint32_t FirstFaultAddressRegister (unsigned index) const
		{ return m_FirstFaultA[index & 7U]; }
	uint32_t FirstFaultPC () const { return m_FirstFaultPC; }
	uint16_t FirstFaultOpcode () const { return m_FirstFaultOpcode; }
	unsigned FirstFaultVector () const { return m_FirstFaultVector; }

private:
	friend struct M68KCPUJitAccountingTestAccess;
	friend struct M68KCPUJitCompileTestAccess;
	static const unsigned JitDirectBlockHistogramBuckets = 17U;
	struct JitBlock
	{
		uint32_t startPC;
		uint32_t endPC;
		uint32_t validationEndPC;
		uint16_t startOpcode;
		uint16_t terminalOpcode;
		uint32_t codeVersion;
		uint32_t endCodeVersion;
		uint32_t mapVersion;
		unsigned cycles;
		unsigned instructions;
		unsigned words;
		bool checked;
		bool valid;
		bool helperInstruction;
		// Generated ARM is stored in the firmware's executable text mapping.
		// Circle marks heap sections execute-never, so embedding code here (the
		// CPU object lives on the heap) causes a prefetch abort on ARM1176.
		uint32_t *code;
	};
	void AccountJitBlockExecution (const JitBlock &block);
	void RecordOSLibraryCall (uint32_t instructionPC, uint16_t opcode);
	bool CompileJitBlock (JitBlock *block);
	static uint32_t JitCompareMemoryWord (M68KCPU *cpu, uint32_t address,
					      uint32_t destination);
	static void JitReturnFromSubroutine (M68KCPU *cpu);
	static void JitWriteMemoryWord (M68KCPU *cpu, uint32_t address,
					uint32_t value);
	static void JitTestMemoryByte (M68KCPU *cpu, uint32_t address);
	static unsigned JitMovemLongStack (M68KCPU *cpu);
	static void JitBranchToSubroutine (M68KCPU *cpu, uint32_t returnPC,
					   uint32_t target);
	static unsigned JitJumpEffectiveAddress (M68KCPU *cpu);
	static unsigned JitRegisterArithmetic (M68KCPU *cpu);
	static unsigned JitMemoryArithmeticToData (M68KCPU *cpu);
	static unsigned JitImmediateStatusOperation (M68KCPU *cpu);
	static unsigned JitUnaryDataRegister (M68KCPU *cpu);
	static unsigned JitLogicMemoryToData (M68KCPU *cpu);
	static unsigned JitDataRegisterToMemory (M68KCPU *cpu);
	static unsigned JitExtendDataRegister (M68KCPU *cpu);
	static unsigned JitLinkUnlink (M68KCPU *cpu);
	static unsigned JitPushEffectiveAddress (M68KCPU *cpu);
	static unsigned JitMoveStatusToEffectiveAddress (M68KCPU *cpu);
	static unsigned JitMoveUserStackPointer (M68KCPU *cpu);
	static unsigned JitFpuSaveRestore (M68KCPU *cpu);
	static unsigned JitDynamicBitOperation (M68KCPU *cpu);
	static unsigned JitStop (M68KCPU *cpu);
	static unsigned JitMultiplyWordEffectiveAddress (M68KCPU *cpu);
	static unsigned JitMoveDataRegisterToMemory (M68KCPU *cpu);
	static unsigned JitMoveMemoryToRegister (M68KCPU *cpu);
	static unsigned JitQuickArithmeticMemory (M68KCPU *cpu);
	static unsigned JitLoadEffectiveAddress (M68KCPU *cpu);
	static unsigned JitImmediateDataOperation (M68KCPU *cpu);
	static unsigned JitMoveMemoryToMemory (M68KCPU *cpu);
	static unsigned JitTestEffectiveAddress (M68KCPU *cpu);
	static unsigned JitMovemEffectiveAddress (M68KCPU *cpu);
	static unsigned JitReturnFromException (M68KCPU *cpu);
	static unsigned JitMoveEffectiveAddressToStatus (M68KCPU *cpu);
	static unsigned JitRegisterShift (M68KCPU *cpu);
	static unsigned JitSwapDataRegister (M68KCPU *cpu);
	static unsigned JitCompareAddressRegister (M68KCPU *cpu);
	static unsigned JitAddressArithmetic (M68KCPU *cpu);
	static unsigned JitStaticBitOperation (M68KCPU *cpu);
	static unsigned JitMoveImmediateToMemory (M68KCPU *cpu);
	unsigned RunJitBlock (JitBlock *block);
	unsigned TryRunJitBlock ();
	void RecordTrace (uint32_t pc, uint32_t nextPC, uint16_t opcode,
			  uint16_t kind);
	void RecordJitTransition (uint32_t blockPC, uint32_t fallthroughPC,
				 uint32_t targetPC, uint16_t opcode);
	uint16_t Fetch16 ();
	uint32_t Fetch32 ();
	uint32_t ReadEA (unsigned mode, unsigned reg, unsigned size);
	void WriteEA (unsigned mode, unsigned reg, unsigned size, uint32_t value);
	void WriteEAAfterRead (unsigned mode, unsigned reg, unsigned size,
			       uint32_t value);
	uint32_t EffectiveAddress (unsigned mode, unsigned reg, unsigned size,
			   unsigned *cycles);
	uint32_t IndexValue (uint16_t extension) const;
	uint32_t IndexedAddress (uint32_t base, uint16_t extension);
	void SetSizedLogicFlags (uint32_t value, unsigned size);
	void SetAddFlags (uint32_t source, uint32_t destination, uint32_t result,
			  unsigned size, bool extend);
	void SetSubFlags (uint32_t source, uint32_t destination, uint32_t result,
			  unsigned size, bool extend);
	bool ConditionTrue (unsigned condition) const;
	void SetLogicFlags (uint32_t value);
	uint32_t &StackPointerForStatus (uint16_t status);
	void SetStatusRegister (uint16_t status);
	unsigned RaiseException (unsigned vector, uint32_t stackedPC);

	MemoryBus &m_Bus;
	Model m_Model;
	uint32_t m_D[8];
	uint32_t m_A[8];
	uint32_t m_PC;
	uint16_t m_SR;
	bool m_Stopped;
	uint32_t m_SFC;
	uint32_t m_DFC;
	uint32_t m_CACR;
	uint32_t m_TC;
	uint32_t m_ITT[2];
	uint32_t m_DTT[2];
	uint32_t m_USP;
	uint32_t m_VBR;
	uint32_t m_CAAR;
	uint32_t m_MSP;
	uint32_t m_ISP;
	uint32_t m_LastReadEA;
	unsigned m_LastReadEAMode;
	unsigned m_LastReadEAReg;
	unsigned m_LastReadEASize;
	bool m_LastReadEAValid;
	unsigned m_LastExceptionVector;
	uint64_t m_InstructionCount;
	uint64_t m_JitBlockExecutionCount;
	uint64_t m_JitTranslatedInstructionCount;
	uint64_t m_JitHelperBlockExecutionCount;
	uint64_t m_JitHelperInstructionCount;
	uint64_t m_JitDirectBlockExecutionCount;
	uint64_t m_JitDirectInstructionCount;
	uint32_t m_JitAccountingPendingBlocks;
	uint32_t m_JitAccountingPendingInstructions;
	uint32_t m_JitAccountingPendingHelperBlocks;
	uint32_t m_JitAccountingPendingHelperInstructions;
	uint32_t m_JitAccountingPendingDirectBlocks;
	uint32_t m_JitAccountingPendingDirectInstructions;
	uint64_t m_JitDirectBlockLengthHistogram[JitDirectBlockHistogramBuckets];
	uint32_t m_JitAccountingPendingHistogram[JitDirectBlockHistogramBuckets];
	uint32_t m_JitSelfLoopTraceCounter;
	uint32_t m_JitTraceSampleCounter;
	bool m_LastStepWasJitSelfLoop;
	uint32_t m_LastJitGuestPC;
	uint16_t m_LastJitGuestOpcode;
	OSCallRecord m_OSCalls[OSCallCapacity];
	unsigned m_OSCallNext;
	unsigned m_OSCallCount;
	TraceEntry m_FirstLowPCTransfer;
	uint32_t m_FirstLowPCD[8];
	uint32_t m_FirstLowPCA[8];
	bool m_FirstLowPCTransferCaptured;
	uint64_t m_BootBlockEntryCount;
	uint64_t m_ExceptionCount;
	uint64_t m_LineAExceptionCount;
	uint32_t m_FirstLineAPC;
	uint16_t m_FirstLineAOpcode;
	bool m_FirstLineACaptured;
	static const unsigned FirstLineATraceCapacity = 12U;
	TraceEntry m_FirstLineATrace[FirstLineATraceCapacity];
	unsigned m_FirstLineATraceCount;
	TraceEntry m_FirstHighFastEntry;
	uint32_t m_FirstHighFastTarget;
	uint16_t m_FirstHighFastWords[8];
	uint16_t m_FirstHighFastPriorWords[4];
	uint32_t m_FirstHighFastStackAddress;
	uint16_t m_FirstHighFastStackWords[4];
	bool m_FirstHighFastEntryCaptured;
	uint32_t m_LastExceptionSite;
	uint16_t m_LastExceptionOpcode;
	uint16_t m_LastFetchedOpcode;
	uint32_t m_LastInstructionPC;
	bool m_LastInstructionPCValid;
	uint64_t m_ExternalResetCount;
	TraceEntry m_Trace[TraceCapacity];
	unsigned m_TraceNext;
	unsigned m_TraceCount;
	static const unsigned ControlFlowCapacity = 128U;
	TraceEntry m_ControlFlowTrace[ControlFlowCapacity];
	unsigned m_ControlFlowNext;
	unsigned m_ControlFlowCount;
	TraceEntry m_FirstFaultControlFlow[ControlFlowCapacity];
	unsigned m_FirstFaultControlFlowCount;
	TraceEntry m_FirstFaultTrace[TraceCapacity];
	JitTransition m_JitTransitions[JitTransitionCapacity];
	JitTransition m_FirstFaultJitTransitions[JitTransitionCapacity];
	unsigned m_JitTransitionNext;
	unsigned m_JitTransitionCount;
	unsigned m_FirstFaultJitTransitionCount;
	unsigned m_FirstFaultTraceCount;
	uint32_t m_FirstFaultD[8];
	uint32_t m_FirstFaultA[8];
	uint32_t m_FirstFaultPC;
	uint16_t m_FirstFaultOpcode;
	unsigned m_FirstFaultVector;
	bool m_FirstFaultCaptured;
	bool m_FirstLineFExceptionCaptured;
	uint32_t m_PCR;
	uint32_t m_FPCR;
	uint32_t m_FPSR;
	uint32_t m_FPIAR;
	JitBlock m_JitBlocks[256];
	// Two-way, 128-set lookup keeps lookup constant-time while reducing code
	// eviction across the OS, libraries and application hot paths.
	uint8_t m_JitSetVictim[128];
	// The executable firmware mapping for the fixed JIT arena is validated once
	// during CPU construction instead of rechecking linker bounds on every block.
	bool m_JitCodeArenaExecutable;
	// Volatile fields let the fatal ARM exception handler identify an abort
	// that occurred while a generated block was executing.
	volatile bool m_ActiveJitBlock;
	volatile uint32_t m_ActiveJitStartPC;
	volatile uint32_t m_ActiveJitEndPC;
	volatile uint32_t m_ActiveJitCodeAddress;
	volatile unsigned m_ActiveJitInstructionCount;
};

} // namespace amiga

#endif
