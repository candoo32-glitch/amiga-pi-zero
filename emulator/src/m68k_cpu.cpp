#include "amiga/m68k_cpu.h"

#include <string.h>

#ifndef AMIGA_JIT_FULL_TRACE
#define AMIGA_JIT_FULL_TRACE 0
#endif
#ifndef AMIGA_TRACE_SAMPLE_SHIFT
#define AMIGA_TRACE_SAMPLE_SHIFT 6
#endif

// Circle's Pi 1 MMU maps memory after the loaded kernel text as execute-never.
// Keep this linker symbol available to validate the fixed JIT arena at runtime
// before branching into generated ARM instructions.
extern "C" uint8_t _etext;
extern "C" uint8_t _start;

namespace amiga
{
namespace
{
const uint16_t FlagExtend = 0x10U;
const uint16_t FlagNegative = 0x08U;
const uint16_t FlagZero = 0x04U;
const uint16_t FlagOverflow = 0x02U;
const uint16_t FlagCarry = 0x01U;
const uint16_t ConditionMask = FlagNegative | FlagZero | FlagOverflow | FlagCarry;
// A 32-entry cache thrashes on real Amiga workloads that interleave library,
// filesystem, and game code. Keep 2-way lookup but retain 256 translated
// blocks; the 256 KiB executable arena is bounded and remains in the firmware
// text mapping required by the ARM1176 MMU.
const unsigned JitBlockCount = 256U;
const unsigned JitBlockSetCount = JitBlockCount / 2U;
const unsigned JitCodeWords = 256U;
// Circle maps heap memory execute-never on the Pi Zero's ARM1176 MMU. Keep
// generated blocks in the executable firmware image; the emitter maintains
// the instruction/data cache coherency before each entry.
#if defined(AMIGA_HOST_JIT_TEST)
__attribute__ ((aligned (32), used))
#else
__attribute__ ((section (".text.amiga_jit"), aligned (32), used))
#endif
uint32_t JitCodeArena[JitBlockCount][JitCodeWords];

bool IsJitCodeArenaExecutable ()
{
#if defined(__arm__) && !defined(__aarch64__)
	uintptr_t arenaStart = reinterpret_cast<uintptr_t> (&JitCodeArena[0][0]);
	uintptr_t arenaEnd = arenaStart + sizeof JitCodeArena;
	uintptr_t executableStart = reinterpret_cast<uintptr_t> (&_start);
	uintptr_t executableEnd = reinterpret_cast<uintptr_t> (&_etext);
	return (arenaStart & (sizeof (uint32_t) - 1U)) == 0U
		&& arenaEnd >= arenaStart && arenaStart >= executableStart
		&& arenaEnd <= executableEnd;
#else
	return true;
#endif
}
// The target 68060 has a full 32-bit address bus. Keep the complete
// effective address through CPU arithmetic; the motherboard bus map decides
// which physical regions exist. Truncating here aliases 0x01000000+ probes
// back into low chip RAM (including vectors such as SysBase at $4).
const uint32_t AddressMask = 0xFFFFFFFFU;

uint32_t SizeMask (unsigned size)
{
	return size == 1U ? 0xFFU : size == 2U ? 0xFFFFU : 0xFFFFFFFFU;
}

uint32_t SignBit (unsigned size)
{
	return size == 1U ? 0x80U : size == 2U ? 0x8000U : 0x80000000U;
}

uint32_t SignExtend (uint32_t value, unsigned size)
{
	if (size == 1U) return static_cast<uint32_t> (static_cast<int32_t> (static_cast<int8_t> (value)));
	if (size == 2U) return static_cast<uint32_t> (static_cast<int32_t> (static_cast<int16_t> (value)));
	return value;
}

bool IsDataSourceEA (unsigned mode, unsigned reg)
{
	return mode <= 6U || (mode == 7U && reg <= 4U);
}

bool IsDataAlterableEA (unsigned mode, unsigned reg)
{
	return mode == 0U || (mode >= 2U && mode <= 6U)
		|| (mode == 7U && reg <= 1U);
}

bool IsDataAddressingEA (unsigned mode, unsigned reg)
{
	// CMPI reads its destination, so 68020+ PC-relative data addressing is
	// valid even though those modes are not data-alterable destinations.
	return mode == 0U || (mode >= 2U && mode <= 6U)
		|| (mode == 7U && reg <= 3U);
}

bool IsJitControlFlowOpcode (uint16_t opcode)
{
	if ((opcode & 0xF000U) == 0x6000U       // Bcc / BRA / BSR
	    || (opcode & 0xF0F8U) == 0x50C8U    // DBcc
	    || (opcode & 0xFFC0U) == 0x4E80U   // JSR
	    || (opcode & 0xFFC0U) == 0x4EC0U   // JMP
	    || (opcode & 0xFFF0U) == 0x4E40U)  // TRAP
		return true;
	return opcode == 0x4E72U || opcode == 0x4E73U
		|| opcode == 0x4E74U || opcode == 0x4E75U
		|| opcode == 0x4E77U;
}

uint8_t DecimalAdd (uint8_t destination, uint8_t source, bool extend,
		    bool &carry, bool &overflow)
{
	unsigned binary = static_cast<unsigned> (destination)
		+ static_cast<unsigned> (source) + (extend ? 1U : 0U);
	unsigned adjusted = binary;
	if ((destination & 0x0FU) + (source & 0x0FU) + (extend ? 1U : 0U) > 9U)
		adjusted += 6U;
	carry = adjusted > 0x99U;
	if (carry) adjusted += 0x60U;
	uint8_t result = static_cast<uint8_t> (adjusted);
	overflow = ((~(destination ^ source) & (destination ^ result) & 0x80U) != 0);
	return result;
}

uint8_t DecimalSubtract (uint8_t destination, uint8_t source, bool extend,
			 bool &carry, bool &overflow)
{
	unsigned borrow = extend ? 1U : 0U;
	int adjusted = static_cast<int> (destination) - static_cast<int> (source)
		- static_cast<int> (borrow);
	if ((destination & 0x0FU) < (source & 0x0FU) + borrow) adjusted -= 6;
	carry = static_cast<unsigned> (destination)
		< static_cast<unsigned> (source) + borrow;
	if (carry) adjusted -= 0x60;
	uint8_t result = static_cast<uint8_t> (adjusted);
	overflow = (((destination ^ source) & (destination ^ result) & 0x80U) != 0);
	return result;
}
}

uint32_t M68KCPU::IndexValue (uint16_t extension) const
{
	unsigned reg = (extension >> 12) & 7U;
	uint32_t value = (extension & 0x8000U) ? m_A[reg] : m_D[reg];
	if (!(extension & 0x0800U)) value = SignExtend (value, 2U);
	return value << ((extension >> 9) & 3U);
}

uint32_t M68KCPU::IndexedAddress (uint32_t base, uint16_t extension)
{
	uint32_t index = IndexValue (extension);
	if (!(extension & 0x0100U))
		return (base + index + static_cast<int8_t> (extension & 0xFFU)) & AddressMask;
	// Full extension words are available on the 68020 and later. They add
	// scaled indexes, suppression, displacement widths, and memory indirect
	// addressing used by optimized 68020/030/040/060 software.
	if (extension & 0x0008U) return 0; // reserved full-format bit
	if (extension & 0x0040U) index = 0;
	if (extension & 0x0080U) base = 0;
	int32_t baseDisplacement = 0;
	unsigned baseSize = (extension >> 4) & 3U;
	if (baseSize == 2U)
		baseDisplacement = static_cast<int16_t> (Fetch16 ());
	else if (baseSize == 3U)
		baseDisplacement = static_cast<int32_t> (Fetch32 ());
	uint32_t baseWithDisplacement = static_cast<uint32_t> (
		base + baseDisplacement) & AddressMask;
	unsigned indirect = extension & 7U;
	if (indirect == 0U)
		return (baseWithDisplacement + index) & AddressMask;
	if (indirect == 4U) return 0; // reserved indirect-selection encoding
	int32_t outerDisplacement = 0;
	if (indirect == 2U || indirect == 6U)
		outerDisplacement = static_cast<int16_t> (Fetch16 ());
	else if (indirect == 3U || indirect == 7U)
		outerDisplacement = static_cast<int32_t> (Fetch32 ());
	uint32_t pointerAddress = baseWithDisplacement;
	if (indirect <= 3U) pointerAddress = (pointerAddress + index) & AddressMask;
	uint32_t pointer = m_Bus.Read32 (pointerAddress) & AddressMask;
	if (indirect >= 5U) pointer = (pointer + index) & AddressMask;
	return static_cast<uint32_t> (pointer + outerDisplacement) & AddressMask;
}

M68KCPU::M68KCPU (MemoryBus &bus)
:
	m_Bus (bus),
	m_Model (Model::M68000),
	m_PC (0),
	m_SR (0x2700U),
	m_Stopped (false),
	m_SFC (0),
	m_DFC (0),
	m_CACR (0),
	m_TC (0),
	m_USP (0),
	m_VBR (0),
	m_CAAR (0),
	m_MSP (0),
	m_ISP (0),
	m_LastReadEA (0),
	m_LastReadEAMode (0),
	m_LastReadEAReg (0),
	m_LastReadEASize (0),
	m_LastReadEAValid (false),
	m_LastExceptionVector (0),
	m_InstructionCount (0),
	m_JitBlockExecutionCount (0),
	m_JitTranslatedInstructionCount (0),
	m_JitHelperBlockExecutionCount (0),
	m_JitHelperInstructionCount (0),
	m_JitDirectBlockExecutionCount (0),
	m_JitDirectInstructionCount (0),
	m_JitAccountingPendingBlocks (0),
	m_JitAccountingPendingInstructions (0),
	m_JitAccountingPendingHelperBlocks (0),
	m_JitAccountingPendingHelperInstructions (0),
	m_JitAccountingPendingDirectBlocks (0),
	m_JitAccountingPendingDirectInstructions (0),
	m_JitSelfLoopTraceCounter (0),
	m_JitTraceSampleCounter (0),
	m_LastStepWasJitSelfLoop (false),
	m_LastJitGuestPC (0),
	m_LastJitGuestOpcode (0),
	m_OSCallNext (0),
	m_OSCallCount (0),
	m_FirstLowPCTransfer {},
	m_FirstLowPCTransferCaptured (false),
	m_BootBlockEntryCount (0),
	m_ExceptionCount (0),
	m_LineAExceptionCount (0),
	m_FirstLineAPC (0),
	m_FirstLineAOpcode (0),
	m_FirstLineACaptured (false),
	m_FirstLineATraceCount (0),
	m_FirstHighFastEntry {},
	m_FirstHighFastTarget (0),
	m_FirstHighFastWords {},
	m_FirstHighFastStackAddress (0),
	m_FirstHighFastStackWords {},
	m_FirstHighFastEntryCaptured (false),
	m_LastExceptionSite (0),
	m_LastExceptionOpcode (0),
	m_LastFetchedOpcode (0),
	m_LastInstructionPC (0),
	m_LastInstructionPCValid (false),
	m_ExternalResetCount (0),
	m_TraceNext (0),
	m_TraceCount (0),
	m_ControlFlowNext (0),
	m_ControlFlowCount (0),
	m_FirstFaultControlFlowCount (0),
	m_JitTransitionNext (0),
	m_JitTransitionCount (0),
	m_FirstFaultJitTransitionCount (0),
	m_FirstFaultTraceCount (0),
	m_FirstFaultPC (0),
	m_FirstFaultOpcode (0),
	m_FirstFaultVector (0),
	m_FirstFaultCaptured (false),
	m_FirstLineFExceptionCaptured (false),
	m_PCR (0),
	m_FPCR (0),
	m_FPSR (0),
	m_FPIAR (0),
	m_JitCodeArenaExecutable (false),
	m_ActiveJitBlock (false),
	m_ActiveJitStartPC (0),
	m_ActiveJitEndPC (0),
	m_ActiveJitCodeAddress (0),
	m_ActiveJitInstructionCount (0)
{
	memset (m_D, 0, sizeof m_D);
	memset (m_A, 0, sizeof m_A);
	m_Bus.SetInstructionRegisters (m_D, m_A);
	memset (m_ITT, 0, sizeof m_ITT);
	memset (m_DTT, 0, sizeof m_DTT);
	memset (m_JitBlocks, 0, sizeof m_JitBlocks);
	memset (m_JitSetVictim, 0, sizeof m_JitSetVictim);
	memset (m_JitDirectBlockLengthHistogram, 0,
		sizeof m_JitDirectBlockLengthHistogram);
	memset (m_JitAccountingPendingHistogram, 0,
		sizeof m_JitAccountingPendingHistogram);
	m_JitSelfLoopTraceCounter = 0;
	m_JitTraceSampleCounter = 0;
	m_LastStepWasJitSelfLoop = false;
	memset (m_OSCalls, 0, sizeof m_OSCalls);
	memset (m_FirstLowPCD, 0, sizeof m_FirstLowPCD);
	memset (m_FirstLowPCA, 0, sizeof m_FirstLowPCA);
	memset (m_Trace, 0, sizeof m_Trace);
	memset (m_ControlFlowTrace, 0, sizeof m_ControlFlowTrace);
	memset (m_FirstFaultControlFlow, 0, sizeof m_FirstFaultControlFlow);
	memset (m_FirstFaultTrace, 0, sizeof m_FirstFaultTrace);
	memset (m_JitTransitions, 0, sizeof m_JitTransitions);
	memset (m_FirstFaultJitTransitions, 0,
		sizeof m_FirstFaultJitTransitions);
	memset (m_FirstFaultD, 0, sizeof m_FirstFaultD);
	memset (m_FirstFaultA, 0, sizeof m_FirstFaultA);
	for (unsigned i = 0; i < JitBlockCount; ++i)
		m_JitBlocks[i].code = JitCodeArena[i];
	m_JitCodeArenaExecutable = IsJitCodeArenaExecutable ();
}

void M68KCPU::Reset ()
{
	memset (m_D, 0, sizeof m_D);
	memset (m_A, 0, sizeof m_A);
	m_SR = 0x2700U;
	m_Stopped = false;
	m_SFC = m_DFC = m_CACR = m_TC = 0;
	memset (m_ITT, 0, sizeof m_ITT);
	memset (m_DTT, 0, sizeof m_DTT);
	m_USP = m_VBR = m_CAAR = m_MSP = m_ISP = m_PCR = 0;
	m_LastReadEAValid = false;
	m_LastExceptionVector = 0;
	m_InstructionCount = 0;
	m_JitBlockExecutionCount = 0;
	m_JitTranslatedInstructionCount = 0;
	m_JitHelperBlockExecutionCount = 0;
	m_JitHelperInstructionCount = 0;
	m_JitDirectBlockExecutionCount = 0;
	m_JitDirectInstructionCount = 0;
	m_JitAccountingPendingBlocks = 0;
	m_JitAccountingPendingInstructions = 0;
	m_JitAccountingPendingHelperBlocks = 0;
	m_JitAccountingPendingHelperInstructions = 0;
	m_JitAccountingPendingDirectBlocks = 0;
	m_JitAccountingPendingDirectInstructions = 0;
	m_JitSelfLoopTraceCounter = 0;
	m_JitTraceSampleCounter = 0;
	m_LastStepWasJitSelfLoop = false;
	memset (m_JitDirectBlockLengthHistogram, 0,
		sizeof m_JitDirectBlockLengthHistogram);
	memset (m_JitAccountingPendingHistogram, 0,
		sizeof m_JitAccountingPendingHistogram);
	m_LastJitGuestPC = 0;
	m_LastJitGuestOpcode = 0;
	m_OSCallNext = m_OSCallCount = 0;
	memset (m_OSCalls, 0, sizeof m_OSCalls);
	memset (&m_FirstLowPCTransfer, 0, sizeof m_FirstLowPCTransfer);
	memset (m_FirstLowPCD, 0, sizeof m_FirstLowPCD);
	memset (m_FirstLowPCA, 0, sizeof m_FirstLowPCA);
	m_FirstLowPCTransferCaptured = false;
	m_BootBlockEntryCount = 0;
	m_ExceptionCount = 0;
	m_LineAExceptionCount = 0;
	m_FirstLineAPC = 0;
	m_FirstLineAOpcode = 0;
	m_FirstLineACaptured = false;
	m_FirstLineATraceCount = 0;
	memset (m_FirstLineATrace, 0, sizeof m_FirstLineATrace);
	memset (&m_FirstHighFastEntry, 0, sizeof m_FirstHighFastEntry);
	m_FirstHighFastTarget = 0;
	memset (m_FirstHighFastWords, 0, sizeof m_FirstHighFastWords);
	memset (m_FirstHighFastPriorWords, 0, sizeof m_FirstHighFastPriorWords);
	m_FirstHighFastStackAddress = 0;
	memset (m_FirstHighFastStackWords, 0,
		sizeof m_FirstHighFastStackWords);
	m_FirstHighFastEntryCaptured = false;
	m_LastExceptionSite = 0;
	m_LastExceptionOpcode = 0;
	m_LastFetchedOpcode = 0;
	m_LastInstructionPC = 0;
	m_LastInstructionPCValid = false;
	m_ExternalResetCount = 0;
	// Amiga boot blocks are DMA-loaded to chip RAM at $400. Keep the watch on
	// that canonical address for both A500 and A1200 memory configurations.
	m_Bus.SetWriteWatchRegion (0x00000400U, 1024U);
	m_TraceNext = m_TraceCount = 0;
	memset (m_Trace, 0, sizeof m_Trace);
	m_ControlFlowNext = m_ControlFlowCount = 0;
	m_FirstFaultControlFlowCount = 0;
	memset (m_ControlFlowTrace, 0, sizeof m_ControlFlowTrace);
	memset (m_FirstFaultControlFlow, 0, sizeof m_FirstFaultControlFlow);
	m_FirstFaultTraceCount = 0;
	m_JitTransitionNext = m_JitTransitionCount = 0;
	m_FirstFaultJitTransitionCount = 0;
	memset (m_JitTransitions, 0, sizeof m_JitTransitions);
	memset (m_FirstFaultJitTransitions, 0,
		sizeof m_FirstFaultJitTransitions);
	m_FirstFaultPC = 0;
	m_FirstFaultOpcode = 0;
	m_FirstFaultVector = 0;
	m_FirstFaultCaptured = false;
	m_FirstLineFExceptionCaptured = false;
	memset (m_FirstFaultTrace, 0, sizeof m_FirstFaultTrace);
	memset (m_FirstFaultD, 0, sizeof m_FirstFaultD);
	memset (m_FirstFaultA, 0, sizeof m_FirstFaultA);
	m_FPCR = m_FPSR = m_FPIAR = 0;
	m_ActiveJitBlock = false;
	m_ActiveJitStartPC = m_ActiveJitEndPC = m_ActiveJitCodeAddress = 0;
	m_ActiveJitInstructionCount = 0;
	memset (m_JitBlocks, 0, sizeof m_JitBlocks);
	memset (m_JitSetVictim, 0, sizeof m_JitSetVictim);
	for (unsigned i = 0; i < JitBlockCount; ++i)
		m_JitBlocks[i].code = JitCodeArena[i];
	// Kickstart 2.x+ ROMs begin with the $1111/$1114 ROM identifier and a
	// JMP reset stub, not a conventional initial SSP longword. The real Amiga
	// startup establishes a usable stack as part of its early cold-start path.
	// Provide the configured chip-RAM top until that code takes ownership.
	uint32_t initialStack = m_Bus.Read32 (0);
	uint16_t romId = m_Bus.Read16 (0);
	uint16_t resetOpcode = m_Bus.Read16 (2);
	if ((romId == 0x1111U || romId == 0x1114U) && resetOpcode == 0x4EF9U)
	{
		initialStack = 2U * 1024U * 1024U;
	}
	m_A[7] = initialStack & AddressMask;
	m_ISP = m_A[7];
	m_PC = m_Bus.Read32 (4) & 0xFFFFFFFFU;
}

const M68KCPU::TraceEntry &M68KCPU::TraceAt (unsigned chronologicalIndex) const
{
	static const TraceEntry empty = {};
	if (chronologicalIndex >= m_TraceCount) return empty;
	unsigned first = (m_TraceNext + TraceCapacity - m_TraceCount)
		% TraceCapacity;
	return m_Trace[(first + chronologicalIndex) % TraceCapacity];
}

const M68KCPU::TraceEntry &M68KCPU::FirstFaultTraceAt (unsigned index) const
{
	static const TraceEntry empty = {};
	return index < m_FirstFaultTraceCount ? m_FirstFaultTrace[index] : empty;
}

const M68KCPU::JitTransition &M68KCPU::FirstFaultJitTransitionAt (
	unsigned index) const
{
	static const JitTransition empty = {};
	return index < m_FirstFaultJitTransitionCount
		? m_FirstFaultJitTransitions[index] : empty;
}

void M68KCPU::RecordTrace (uint32_t pc, uint32_t nextPC, uint16_t opcode,
			  uint16_t kind)
{
	TraceEntry &entry = m_Trace[m_TraceNext];
	entry.pc = pc;
	entry.nextPC = nextPC;
	entry.a0 = m_A[0];
	entry.a1 = m_A[1];
	entry.a7 = m_A[7];
	entry.d0 = m_D[0];
	entry.d1 = m_D[1];
	entry.d2 = m_D[2];
	entry.d5 = m_D[5];
	entry.sr = m_SR;
	entry.opcode = opcode;
	entry.kind = kind;
	m_TraceNext = (m_TraceNext + 1U) % TraceCapacity;
	if (m_TraceCount < TraceCapacity) ++m_TraceCount;
}

void M68KCPU::RecordJitTransition (uint32_t blockPC,
	uint32_t fallthroughPC, uint32_t targetPC, uint16_t opcode)
{
	JitTransition &entry = m_JitTransitions[m_JitTransitionNext];
	entry.blockPC = blockPC;
	entry.fallthroughPC = fallthroughPC;
	entry.targetPC = targetPC;
	entry.d0 = m_D[0];
	entry.d1 = m_D[1];
	entry.sr = m_SR;
	entry.opcode = opcode;
	m_JitTransitionNext = (m_JitTransitionNext + 1U)
		% JitTransitionCapacity;
	if (m_JitTransitionCount < JitTransitionCapacity)
		++m_JitTransitionCount;
}

void M68KCPU::AccountJitBlockExecution (const JitBlock &block)
{
	// This records entry into generated ARM code. Helper blocks execute a JIT
	// dispatch stub and then one C++ interpreter helper; direct blocks contain
	// guest operations emitted as ARM instructions. Keep exact counters in
	// 32-bit pending accumulators and fold them into the public 64-bit totals in
	// batches, avoiding repeated multiword updates on ARM1176.
	m_LastJitGuestPC = block.startPC;
	m_LastJitGuestOpcode = block.startOpcode;
	++m_JitAccountingPendingBlocks;
	m_JitAccountingPendingInstructions += block.instructions;
	if (block.helperInstruction)
	{
		++m_JitAccountingPendingHelperBlocks;
		m_JitAccountingPendingHelperInstructions += block.instructions;
	}
	else
	{
		++m_JitAccountingPendingDirectBlocks;
		m_JitAccountingPendingDirectInstructions += block.instructions;
		if (block.instructions < JitDirectBlockHistogramBuckets)
			++m_JitAccountingPendingHistogram[block.instructions];
	}
	if (m_JitAccountingPendingBlocks < 256U) return;
	m_JitBlockExecutionCount += m_JitAccountingPendingBlocks;
	m_JitTranslatedInstructionCount += m_JitAccountingPendingInstructions;
	m_JitHelperBlockExecutionCount += m_JitAccountingPendingHelperBlocks;
	m_JitHelperInstructionCount += m_JitAccountingPendingHelperInstructions;
	m_JitDirectBlockExecutionCount += m_JitAccountingPendingDirectBlocks;
	m_JitDirectInstructionCount += m_JitAccountingPendingDirectInstructions;
	for (unsigned i = 0; i < JitDirectBlockHistogramBuckets; ++i)
	{
		m_JitDirectBlockLengthHistogram[i] +=
			m_JitAccountingPendingHistogram[i];
		m_JitAccountingPendingHistogram[i] = 0U;
	}
	m_InstructionCount += m_JitAccountingPendingInstructions;
	m_JitAccountingPendingBlocks = 0U;
	m_JitAccountingPendingInstructions = 0U;
	m_JitAccountingPendingHelperBlocks = 0U;
	m_JitAccountingPendingHelperInstructions = 0U;
	m_JitAccountingPendingDirectBlocks = 0U;
	m_JitAccountingPendingDirectInstructions = 0U;
}

void M68KCPU::RecordOSLibraryCall (uint32_t instructionPC, uint16_t opcode)
{
	// Library calls through JSR (d16,A6) carry the LVO in the extension word.
	// Preserve only OS alert/requester vectors so this trace stays bounded and
	// does not turn ordinary library traffic into a large per-instruction cost.
	if ((opcode & 0xFFF8U) != 0x4EA8U || (opcode & 7U) != 6U) return;
	int16_t vector = static_cast<int16_t> (m_Bus.Read16 (
		(instructionPC + 2U) & AddressMask));
	if (vector != -108 && vector != -90 && vector != -588
	    && vector != -822 && vector != -210 && vector != -444
	    && vector != -456 && vector != -462) return;

	OSCallRecord &record = m_OSCalls[m_OSCallNext];
	memset (&record, 0, sizeof record);
	record.pc = instructionPC & AddressMask;
	record.returnPC = (instructionPC + 4U) & AddressMask;
	record.libraryBase = m_A[6] & AddressMask;
	record.vector = vector;
	record.opcode = opcode;
	memcpy (record.d, m_D, sizeof record.d);
	memcpy (record.a, m_A, sizeof record.a);
	auto copyString = [this] (char *destination, uint32_t address,
				 unsigned capacity)
	{
		if (capacity == 0U) return;
		address &= AddressMask;
		unsigned i = 0;
		for (; i + 1U < capacity; ++i)
		{
			uint8_t value = m_Bus.Read8 ((address + i) & AddressMask);
			if (value == 0U || value == 0xFFU) break;
			destination[i] = value >= 32U && value < 127U
				? static_cast<char> (value) : ' ';
		}
		destination[i] = '\0';
	};
	uint32_t execBase = m_Bus.Read32 (4U) & AddressMask;
	uint32_t currentTask = m_Bus.Read32 ((execBase + 0x114U) & AddressMask)
		& AddressMask;
	uint32_t libraryName = m_Bus.Read32 ((record.libraryBase + 10U)
		& AddressMask) & AddressMask;
	copyString (record.libraryName, libraryName, sizeof record.libraryName);
	bool isExec = strcmp (record.libraryName, "exec.library") == 0;
	bool isIntuition = strcmp (record.libraryName, "intuition.library") == 0;
	bool trackdiskIO = false;
	if (isExec && (vector == -444 || vector == -456 || vector == -462))
	{
		record.ioRequest = record.a[1] & AddressMask;
		if (vector == -444)
			copyString (record.text0, record.a[0], sizeof record.text0);
		else
		{
			record.ioDevice = m_Bus.Read32 (
				(record.ioRequest + 20U) & AddressMask) & AddressMask;
			uint32_t deviceName = m_Bus.Read32 (
				(record.ioDevice + 10U) & AddressMask) & AddressMask;
			copyString (record.text0, deviceName, sizeof record.text0);
			record.ioCommand = m_Bus.Read16 (
				(record.ioRequest + 28U) & AddressMask);
			record.ioErrorActual =
				(static_cast<uint32_t> (m_Bus.Read8 (
					(record.ioRequest + 31U) & AddressMask)) << 24)
				| (m_Bus.Read32 ((record.ioRequest + 32U) & AddressMask)
					& 0x00FFFFFFU);
			record.ioLength = m_Bus.Read32 (
				(record.ioRequest + 36U) & AddressMask);
			record.ioData = m_Bus.Read32 (
				(record.ioRequest + 40U) & AddressMask) & AddressMask;
			record.ioOffset = m_Bus.Read32 (
				(record.ioRequest + 44U) & AddressMask);
		}
		trackdiskIO = strcmp (record.text0, "trackdisk.device") == 0;
	}
	if ((!isExec || vector != -108)
	    && !trackdiskIO
	    && (!isIntuition || (vector != -90 && vector != -588
		&& vector != -822 && vector != -210)))
		return;
	uint32_t taskName = m_Bus.Read32 ((currentTask + 10U) & AddressMask)
		& AddressMask;
	copyString (record.taskName, taskName, sizeof record.taskName);
	if (vector == -90 || vector == -822)
		copyString (record.text0, record.a[0], sizeof record.text0);
	else if (vector == -588)
	{
		uint32_t easyStruct = record.a[1] & AddressMask;
		// EasyStruct contains 32-bit fields: size, flags, title, text,
		// gadgets. The two string pointers are therefore at +8 and +12.
		copyString (record.text0,
			m_Bus.Read32 ((easyStruct + 8U) & AddressMask),
			sizeof record.text0);
		copyString (record.text1,
			m_Bus.Read32 ((easyStruct + 12U) & AddressMask),
			sizeof record.text1);
		// EasyRequestArgs receives its formatting argument array in A3.
		// Retain the words and the string arguments at capture time because
		// the requester may later reuse the caller's stack storage.
		uint32_t args = record.a[3] & AddressMask;
		for (unsigned i = 0; i < 4U; ++i)
			record.easyArgs[i] = m_Bus.Read32 ((args + 4U * i) & AddressMask);
		copyString (record.easyArgStrings[0], record.easyArgs[0], 64U);
		copyString (record.easyArgStrings[1], record.easyArgs[1], 64U);
		copyString (record.easyArgStrings[2], record.easyArgs[3], 64U);
	}
	record.stackPointer = m_A[7] & AddressMask;
	for (unsigned i = 0; i < 12U; ++i)
		record.stackWords[i] = m_Bus.Read32 (
			(record.stackPointer + 4U * i) & AddressMask);
	m_OSCallNext = (m_OSCallNext + 1U) % OSCallCapacity;
	if (m_OSCallCount < OSCallCapacity) ++m_OSCallCount;
}

uint16_t M68KCPU::Fetch16 ()
{
	uint16_t value = m_Bus.Read16 (m_PC);
	m_PC = (m_PC + 2U) & 0xFFFFFFFFU;
	return value;
}

uint32_t M68KCPU::Fetch32 ()
{
	uint32_t value = m_Bus.Read32 (m_PC);
	m_PC = (m_PC + 4U) & 0xFFFFFFFFU;
	return value;
}

uint32_t M68KCPU::EffectiveAddress (unsigned mode, unsigned reg, unsigned size,
				   unsigned *cycles)
{
	if (cycles) *cycles = 0;
	if (mode == 2U) return m_A[reg] & AddressMask;
	if (mode == 3U)
	{
		uint32_t address = m_A[reg] & AddressMask;
		m_A[reg] = (m_A[reg] + (size == 1U && reg == 7U ? 2U : size)) & AddressMask;
		return address;
	}
	if (mode == 4U)
	{
		m_A[reg] = (m_A[reg] - (size == 1U && reg == 7U ? 2U : size)) & AddressMask;
		return m_A[reg];
	}
	if (mode == 5U)
		return (m_A[reg] + static_cast<int16_t> (Fetch16 ())) & AddressMask;
	if (mode == 6U)
	{
		uint32_t base = m_A[reg] & AddressMask;
		return IndexedAddress (base, Fetch16 ());
	}
	if (mode == 7U)
	{
		switch (reg)
		{
		case 0: return static_cast<uint32_t> (static_cast<int32_t> (static_cast<int16_t> (Fetch16 ()))) & AddressMask;
		case 1: return Fetch32 () & AddressMask;
		case 2:
		{
			uint32_t base = m_PC;
			return (base + static_cast<int16_t> (Fetch16 ())) & AddressMask;
		}
		case 3:
		{
			uint32_t base = m_PC;
			return IndexedAddress (base, Fetch16 ());
		}
		default: break;
		}
	}
	if (cycles) *cycles = 4;
	return 0;
}

uint32_t M68KCPU::ReadEA (unsigned mode, unsigned reg, unsigned size)
{
	m_LastReadEAValid = false;
	uint32_t mask = SizeMask (size);
	if (mode == 0U) return m_D[reg] & mask;
	if (mode == 1U) return m_A[reg] & mask;
	if (mode == 7U && reg == 4U)
	{
		if (size == 4U) return Fetch32 ();
		uint16_t immediate = Fetch16 ();
		return immediate & mask;
	}
	unsigned extraCycles;
	uint32_t address = EffectiveAddress (mode, reg, size, &extraCycles);
	(void) extraCycles;
	m_LastReadEA = address;
	m_LastReadEAMode = mode;
	m_LastReadEAReg = reg;
	m_LastReadEASize = size;
	m_LastReadEAValid = true;
	if (size == 1U) return m_Bus.Read8 (address);
	if (size == 2U) return m_Bus.Read16 (address);
	return m_Bus.Read32 (address);
}

void M68KCPU::WriteEA (unsigned mode, unsigned reg, unsigned size, uint32_t value)
{
	uint32_t mask = SizeMask (size);
	value &= mask;
	if (mode == 0U)
	{
		m_D[reg] = (m_D[reg] & ~mask) | value;
		return;
	}
	if (mode == 1U)
	{
		if (size == 2U) m_A[reg] = SignExtend (value, 2U);
		else if (size == 4U) m_A[reg] = value;
		return;
	}
	unsigned extraCycles;
	uint32_t address = EffectiveAddress (mode, reg, size, &extraCycles);
	(void) extraCycles;
	if (size == 1U) m_Bus.Write8 (address, static_cast<uint8_t> (value));
	else if (size == 2U) m_Bus.Write16 (address, static_cast<uint16_t> (value));
	else m_Bus.Write32 (address, value);
}

void M68KCPU::WriteEAAfterRead (unsigned mode, unsigned reg, unsigned size,
				uint32_t value)
{
	if (mode == 0U)
	{
		m_LastReadEAValid = false;
		WriteEA (mode, reg, size, value);
		return;
	}
	if (m_LastReadEAValid && m_LastReadEAMode == mode
	    && m_LastReadEAReg == reg && m_LastReadEASize == size)
	{
		uint32_t address = m_LastReadEA;
		m_LastReadEAValid = false;
		if (size == 1U) m_Bus.Write8 (address, static_cast<uint8_t> (value));
		else if (size == 2U) m_Bus.Write16 (address, static_cast<uint16_t> (value));
		else m_Bus.Write32 (address, value);
		return;
	}
	m_LastReadEAValid = false;
	uint32_t address;
	uint32_t amount = size == 1U && reg == 7U ? 2U : size;
	switch (mode)
	{
	case 2U:
		address = m_A[reg];
		break;
	case 3U:
		// ReadEA already performed the postincrement; write to the address
		// that the read used without applying the increment a second time.
		address = (m_A[reg] - amount) & AddressMask;
		break;
	case 4U:
		// ReadEA already performed the predecrement.
		address = m_A[reg];
		break;
	case 5U:
		address = (m_A[reg]
			+ static_cast<int16_t> (m_Bus.Read16 ((m_PC - 2U) & AddressMask)))
			& AddressMask;
		break;
	case 6U:
	{
		uint16_t extension = m_Bus.Read16 ((m_PC - 2U) & AddressMask);
		unsigned indexReg = (extension >> 12) & 7U;
		uint32_t index = (extension & 0x8000U) ? m_A[indexReg] : m_D[indexReg];
		if (!(extension & 0x0800U)) index = SignExtend (index, 2U);
		address = (m_A[reg] + index
			+ static_cast<int8_t> (extension & 0xFFU)) & AddressMask;
		break;
	}
	case 7U:
		switch (reg)
		{
		case 0U:
			address = static_cast<uint32_t> (static_cast<int32_t> (
				static_cast<int16_t> (m_Bus.Read16 ((m_PC - 2U) & AddressMask))))
				& AddressMask;
			break;
		case 1U:
			address = m_Bus.Read32 ((m_PC - 4U) & AddressMask) & AddressMask;
			break;
		case 2U:
		{
			uint32_t extensionAddress = (m_PC - 2U) & AddressMask;
			address = (extensionAddress + static_cast<int16_t> (
				m_Bus.Read16 (extensionAddress))) & AddressMask;
			break;
		}
		case 3U:
		{
			uint32_t extensionAddress = (m_PC - 2U) & AddressMask;
			uint16_t extension = m_Bus.Read16 (extensionAddress);
			unsigned indexReg = (extension >> 12) & 7U;
			uint32_t index = (extension & 0x8000U) ? m_A[indexReg] : m_D[indexReg];
			if (!(extension & 0x0800U)) index = SignExtend (index, 2U);
			address = (extensionAddress + index
				+ static_cast<int8_t> (extension & 0xFFU)) & AddressMask;
			break;
		}
		default:
			WriteEA (mode, reg, size, value);
			return;
		}
		break;
	default:
		WriteEA (mode, reg, size, value);
		return;
	}
	if (size == 1U) m_Bus.Write8 (address, static_cast<uint8_t> (value));
	else if (size == 2U) m_Bus.Write16 (address, static_cast<uint16_t> (value));
	else m_Bus.Write32 (address, value);
}

void M68KCPU::SetSizedLogicFlags (uint32_t value, unsigned size)
{
	uint32_t mask = SizeMask (size);
	uint32_t sign = SignBit (size);
	value &= mask;
	m_SR &= static_cast<uint16_t> (~ConditionMask);
	if (value == 0) m_SR |= FlagZero;
	if (value & sign) m_SR |= FlagNegative;
}

void M68KCPU::SetAddFlags (uint32_t source, uint32_t destination,
			   uint32_t result, unsigned size, bool extend)
{
	uint32_t mask = SizeMask (size), sign = SignBit (size);
	uint64_t carry = static_cast<uint64_t> (destination & mask)
		+ (source & mask) + (extend && (m_SR & FlagExtend) ? 1U : 0U);
	uint32_t value = result & mask;
	m_SR &= static_cast<uint16_t> (~(ConditionMask | FlagExtend));
	if (value == 0) m_SR |= FlagZero;
	if (value & sign) m_SR |= FlagNegative;
	if ((~(destination ^ source) & (destination ^ value) & sign) != 0) m_SR |= FlagOverflow;
	if (carry > mask) m_SR |= FlagCarry | FlagExtend;
}

void M68KCPU::SetSubFlags (uint32_t source, uint32_t destination,
			   uint32_t result, unsigned size, bool extend)
{
	uint32_t mask = SizeMask (size), sign = SignBit (size);
	uint64_t rhs = static_cast<uint64_t> (source & mask)
		+ (extend && (m_SR & FlagExtend) ? 1U : 0U);
	uint32_t value = result & mask;
	m_SR &= static_cast<uint16_t> (~(ConditionMask | FlagExtend));
	if (value == 0) m_SR |= FlagZero;
	if (value & sign) m_SR |= FlagNegative;
	if (((destination ^ source) & (destination ^ value) & sign) != 0) m_SR |= FlagOverflow;
	if (rhs > (destination & mask)) m_SR |= FlagCarry | FlagExtend;
}

bool M68KCPU::ConditionTrue (unsigned condition) const
{
	bool n = (m_SR & FlagNegative) != 0;
	bool z = (m_SR & FlagZero) != 0;
	bool v = (m_SR & FlagOverflow) != 0;
	bool c = (m_SR & FlagCarry) != 0;
	switch (condition & 15U)
	{
	case 0: return true;
	case 1: return false;
	case 2: return !c && !z;
	case 3: return c || z;
	case 4: return !c;
	case 5: return c;
	case 6: return !z;
	case 7: return z;
	case 8: return !v;
	case 9: return v;
	case 10: return !n;
	case 11: return n;
	case 12: return n == v;
	case 13: return n != v;
	case 14: return !z && n == v;
	default: return z || n != v;
	}
}

void M68KCPU::SetLogicFlags (uint32_t value)
{
	m_SR &= static_cast<uint16_t> (~ConditionMask);
	if (value == 0) m_SR |= FlagZero;
	if (value & 0x80000000U) m_SR |= FlagNegative;
}

__attribute__ ((noinline)) unsigned M68KCPU::RaiseException (
	unsigned vector, uint32_t stackedPC)
{
	m_LastExceptionVector = vector;
	++m_ExceptionCount;
	if (vector == 10U)
	{
		++m_LineAExceptionCount;
		if (!m_FirstLineACaptured)
		{
			m_FirstLineACaptured = true;
			m_FirstLineAPC = stackedPC & AddressMask;
			m_FirstLineAOpcode = m_LastFetchedOpcode;
			m_FirstLineATraceCount = m_TraceCount;
			if (m_FirstLineATraceCount > FirstLineATraceCapacity)
				m_FirstLineATraceCount = FirstLineATraceCapacity;
			unsigned start = (m_TraceNext + TraceCapacity - m_FirstLineATraceCount)
				% TraceCapacity;
			for (unsigned i = 0; i < m_FirstLineATraceCount; ++i)
				m_FirstLineATrace[i] = m_Trace[(start + i) % TraceCapacity];
		}
	}
	// Keep the guest instruction address here. Recording the host return
	// address made exception traces look like arbitrary RAM/ROM locations and
	// obscured repeated guest-side startup faults.
	m_LastExceptionSite = stackedPC & AddressMask;
	m_LastExceptionOpcode = vector == 4U || vector == 8U || vector == 11U
		? m_Bus.Read16 (stackedPC & AddressMask) : m_LastFetchedOpcode;
	// Kickstart 3.1 deliberately takes a privilege exception at this exact ROM
	// instruction to enter Supervisor() callback mode. Preserve other vector-8
	// faults: suppressing all privilege exceptions can hide the first failure
	// in a game task. Vectors 24-31 are hardware interrupt entry.
	bool supervisorTrampoline = vector == 8U
		&& (stackedPC & AddressMask) == 0x00F80BE0U;
	if (!supervisorTrampoline && (vector < 24U || vector > 31U)
	    && !m_FirstFaultCaptured)
	{
		if (vector == 4U) m_Bus.FreezeRAMWriteTrace ();
		m_FirstFaultCaptured = true;
		if (vector == 11U) m_FirstLineFExceptionCaptured = true;
		m_FirstFaultVector = vector;
		m_FirstFaultPC = m_LastExceptionSite;
		m_FirstFaultOpcode = m_LastExceptionOpcode;
		m_FirstFaultTraceCount = m_TraceCount;
		for (unsigned i = 0; i < m_TraceCount; ++i)
			m_FirstFaultTrace[i] = TraceAt (i);
		if (m_TraceCount != 0U)
		{
			TraceEntry &last = m_FirstFaultTrace[m_TraceCount - 1U];
			last.nextPC = m_PC;
			last.a0 = m_A[0];
			last.a1 = m_A[1];
			last.a7 = m_A[7];
		}
		m_FirstFaultJitTransitionCount = m_JitTransitionCount;
		unsigned firstTransition = (m_JitTransitionNext
			+ JitTransitionCapacity - m_JitTransitionCount)
			% JitTransitionCapacity;
		for (unsigned i = 0; i < m_JitTransitionCount; ++i)
			m_FirstFaultJitTransitions[i] = m_JitTransitions[
				(firstTransition + i) % JitTransitionCapacity];
		m_FirstFaultControlFlowCount = m_ControlFlowCount;
		unsigned firstControlFlow = (m_ControlFlowNext
			+ ControlFlowCapacity - m_ControlFlowCount) % ControlFlowCapacity;
		for (unsigned i = 0; i < m_ControlFlowCount; ++i)
			m_FirstFaultControlFlow[i] = m_ControlFlowTrace[
				(firstControlFlow + i) % ControlFlowCapacity];
		memcpy (m_FirstFaultD, m_D, sizeof m_D);
		memcpy (m_FirstFaultA, m_A, sizeof m_A);
	}
	uint16_t oldStatus = m_SR;
	SetStatusRegister (static_cast<uint16_t> ((m_SR | 0x2000U) & ~0x1000U));
	// A 68000 normal exception frame contains SR and PC only. Later CPUs
	// append a format/vector-offset word.
	if (m_Model != Model::M68000)
	{
		m_A[7] = (m_A[7] - 2U) & AddressMask;
		m_Bus.Write16 (m_A[7], static_cast<uint16_t> (vector * 4U));
	}
	m_A[7] = (m_A[7] - 4U) & 0xFFFFFFFFU;
	m_Bus.Write32 (m_A[7], stackedPC & 0xFFFFFFFFU);
	m_A[7] = (m_A[7] - 2U) & 0xFFFFFFFFU;
	m_Bus.Write16 (m_A[7], oldStatus);
	StackPointerForStatus (m_SR) = m_A[7];
	m_Stopped = false;
	m_PC = m_Bus.Read32 ((m_VBR + vector * 4U) & AddressMask) & AddressMask;
	if (vector == 10U && m_FirstLineACaptured
	    && m_FirstLineAPC == (stackedPC & AddressMask)
	    && m_FirstLineATraceCount != 0U)
	{
		TraceEntry &last = m_FirstLineATrace[m_FirstLineATraceCount - 1U];
		last.nextPC = m_PC;
		last.a0 = m_A[0];
		last.a1 = m_A[1];
	}
	return 34;
}

uint32_t &M68KCPU::StackPointerForStatus (uint16_t status)
{
	if (!(status & 0x2000U)) return m_USP;
	// The MC68000 has a single supervisor stack pointer. Bit 12 is not an
	// MSP/ISP selector until the 68020, so all supervisor modes use the SSP.
	if (m_Model == Model::M68000) return m_ISP;
	return status & 0x1000U ? m_MSP : m_ISP;
}

void M68KCPU::SetStatusRegister (uint16_t status)
{
	// The MC68000 has one supervisor stack pointer (SSP). SR bit 12 is
	// reserved on this model; treating it as the 68020 master/interrupt
	// stack selector lets Kickstart switch A7 into an uninitialized MSP.
	if (m_Model == Model::M68000) status &= static_cast<uint16_t> (~0x1000U);
	StackPointerForStatus (m_SR) = m_A[7] & AddressMask;
	m_SR = status;
	m_A[7] = StackPointerForStatus (m_SR) & AddressMask;
}

uint32_t M68KCPU::JitCompareMemoryWord (M68KCPU *cpu, uint32_t address,
					uint32_t destination)
{
	if (cpu == 0) return 0U;
	uint32_t source = cpu->m_Bus.Read16 (address);
	uint16_t oldExtend = cpu->m_SR & FlagExtend;
	cpu->SetSubFlags (source, destination, destination - source, 2U, false);
	cpu->m_SR = (cpu->m_SR & ~FlagExtend) | oldExtend;
	return 0U;
}

void M68KCPU::JitReturnFromSubroutine (M68KCPU *cpu)
{
	if (cpu == 0) return;
	cpu->m_PC = cpu->m_Bus.Read32 (cpu->m_A[7]) & AddressMask;
	cpu->m_A[7] = (cpu->m_A[7] + 4U) & AddressMask;
}

void M68KCPU::JitWriteMemoryWord (M68KCPU *cpu, uint32_t address,
				 uint32_t value)
{
	if (cpu != 0) cpu->m_Bus.Write16 (address, static_cast<uint16_t> (value));
}

void M68KCPU::JitTestMemoryByte (M68KCPU *cpu, uint32_t address)
{
	if (cpu != 0) cpu->SetSizedLogicFlags (cpu->m_Bus.Read8 (address), 1U);
}

unsigned M68KCPU::JitMovemLongStack (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	uint16_t registerMask = cpu->m_Bus.Read16 ((cpu->m_PC + 2U) & AddressMask);
	bool memoryToRegisters = (opcode & 0x0400U) != 0U;
	unsigned transferred = 0U;
	uint32_t address = cpu->m_A[7] & AddressMask;
	if (memoryToRegisters)
	{
		for (unsigned bit = 0; bit < 16U; ++bit)
		{
			if ((registerMask & (1U << bit)) == 0U) continue;
			uint32_t value = cpu->m_Bus.Read32 (address);
			if (bit < 8U) cpu->m_D[bit] = value;
			else cpu->m_A[bit - 8U] = value;
			address = (address + 4U) & AddressMask;
			++transferred;
		}
		cpu->m_A[7] = address;
	}
	else
	{
		uint32_t baseBefore = address;
		for (unsigned bit = 0; bit < 16U; ++bit)
		{
			if ((registerMask & (1U << bit)) == 0U) continue;
			unsigned regIndex = 15U - bit;
			address = (address - 4U) & AddressMask;
			uint32_t value = regIndex < 8U ? cpu->m_D[regIndex]
				: cpu->m_A[regIndex - 8U];
			// The predecrement encoding reverses register-mask order. If A7
			// itself is selected, the stored value is its entry value.
			if (regIndex == 15U) value = baseBefore;
			cpu->m_Bus.Write32 (address, value);
			++transferred;
		}
		cpu->m_A[7] = address;
	}
	cpu->m_PC = (cpu->m_PC + 4U) & AddressMask;
	return 8U + transferred * 4U;
}

void M68KCPU::JitBranchToSubroutine (M68KCPU *cpu, uint32_t returnPC,
					    uint32_t target)
{
	if (cpu == 0) return;
	cpu->m_A[7] = (cpu->m_A[7] - 4U) & AddressMask;
	cpu->m_Bus.Write32 (cpu->m_A[7], returnPC);
	cpu->m_PC = target & AddressMask;
}

unsigned M68KCPU::JitJumpEffectiveAddress (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint32_t instructionPC = cpu->m_PC;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned mode = (opcode >> 3) & 7U;
	unsigned reg = opcode & 7U;
	unsigned extraCycles = 0U;
	// EffectiveAddress fetches extension words from m_PC. The opcode has
	// already been decoded, so advance past it before resolving the target.
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t target = cpu->EffectiveAddress (mode, reg, 4U, &extraCycles);
	bool subroutine = (opcode & 0xFFC0U) == 0x4E80U;
	if (subroutine)
	{
		cpu->RecordOSLibraryCall (instructionPC, opcode);
		cpu->m_A[7] = (cpu->m_A[7] - 4U) & AddressMask;
		cpu->m_Bus.Write32 (cpu->m_A[7], cpu->m_PC);
	}
	cpu->m_PC = target & AddressMask;
	return (subroutine ? 16U : 8U) + extraCycles;
}

unsigned M68KCPU::JitRegisterArithmetic (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned operation = opcode >> 12;
	unsigned opmode = (opcode >> 6) & 7U;
	bool reverseDirection = opmode >= 4U;
	unsigned sizeCode = reverseDirection ? opmode - 4U : opmode;
	unsigned size = sizeCode == 0U ? 1U : sizeCode == 1U ? 2U : 4U;
	unsigned sourceReg = reverseDirection ? (opcode >> 9) & 7U : opcode & 7U;
	unsigned destinationReg = reverseDirection ? opcode & 7U
		: (opcode >> 9) & 7U;
	uint32_t source = cpu->m_D[sourceReg] & SizeMask (size);
	uint32_t destination = cpu->m_D[destinationReg] & SizeMask (size);
	bool logic = operation == 8U || operation == 12U
		|| (operation == 11U && reverseDirection);
	uint32_t result = operation == 8U ? destination | source
		: operation == 12U ? destination & source
		: operation == 11U && reverseDirection ? destination ^ source
		: operation == 9U ? destination - source
		: operation == 13U ? destination + source : destination - source;
	uint16_t oldExtend = cpu->m_SR & FlagExtend;
	if (logic) cpu->SetSizedLogicFlags (result, size);
	else if (operation == 9U || operation == 11U)
		cpu->SetSubFlags (source, destination, result, size, false);
	else
		cpu->SetAddFlags (source, destination, result, size, false);
	if (operation == 11U && !reverseDirection)
		cpu->m_SR = (cpu->m_SR & ~FlagExtend) | oldExtend;
	if (operation != 11U || reverseDirection)
	{
		uint32_t mask = SizeMask (size);
		cpu->m_D[destinationReg] = (cpu->m_D[destinationReg] & ~mask)
			| (result & mask);
	}
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	return 4U;
}

unsigned M68KCPU::JitMemoryArithmeticToData (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned operation = opcode >> 12;
	unsigned opmode = (opcode >> 6) & 7U;
	unsigned size = opmode == 0U ? 1U : opmode == 1U ? 2U : 4U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned sourceReg = opcode & 7U;
	unsigned destinationReg = (opcode >> 9) & 7U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t source = cpu->ReadEA (mode, sourceReg, size);
	uint32_t destination = cpu->m_D[destinationReg] & SizeMask (size);
	uint32_t result = operation == 9U ? destination - source
		: operation == 13U ? destination + source : destination - source;
	uint16_t oldExtend = cpu->m_SR & FlagExtend;
	if (operation == 9U || operation == 11U)
		cpu->SetSubFlags (source, destination, result, size, false);
	else
		cpu->SetAddFlags (source, destination, result, size, false);
	if (operation == 11U)
		cpu->m_SR = (cpu->m_SR & ~FlagExtend) | oldExtend;
	else
	{
		uint32_t mask = SizeMask (size);
		cpu->m_D[destinationReg] = (cpu->m_D[destinationReg] & ~mask)
			| (result & mask);
	}
	return 8U;
}

unsigned M68KCPU::JitImmediateStatusOperation (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint32_t instructionPC = cpu->m_PC;
	uint16_t opcode = cpu->m_Bus.Read16 (instructionPC);
	bool toCCR = (opcode & 0x00FFU) == 0x003CU;
	bool toSR = (opcode & 0x00FFU) == 0x007CU;
	if (toSR && !(cpu->m_SR & 0x2000U))
		return cpu->RaiseException (8U, instructionPC);
	uint16_t immediate = cpu->m_Bus.Read16 ((instructionPC + 2U) & AddressMask);
	cpu->m_PC = (instructionPC + 4U) & AddressMask;
	uint16_t mask = toCCR ? 0x00FFU : 0xFFFFU;
	uint16_t value = toCCR ? static_cast<uint16_t> (cpu->m_SR & 0x00FFU)
		: cpu->m_SR;
unsigned operation = opcode >> 8;
	if (operation == 0U) value = static_cast<uint16_t> (value | immediate);
	else if (operation == 2U) value = static_cast<uint16_t> (value & immediate);
	else value = static_cast<uint16_t> (value ^ immediate);
	if (toCCR)
		cpu->m_SR = static_cast<uint16_t> ((cpu->m_SR & 0xFF00U)
			| (value & mask));
	else cpu->SetStatusRegister (value);
	return 20U;
}

unsigned M68KCPU::JitUnaryDataRegister (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned operation = opcode >> 8;
	unsigned sizeCode = (opcode >> 6) & 3U;
	if (sizeCode == 3U) return cpu->RaiseException (4U, cpu->m_PC);
	unsigned size = sizeCode == 0U ? 1U : sizeCode == 1U ? 2U : 4U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned reg = opcode & 7U;
	if (!IsDataAlterableEA (mode, reg))
		return cpu->RaiseException (4U, cpu->m_PC);
	uint32_t mask = SizeMask (size);
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	if (operation == 0x42U)
	{
		cpu->WriteEA (mode, reg, size, 0U);
		cpu->SetSizedLogicFlags (0U, size);
	}
	else if (operation == 0x40U)
	{
		uint32_t value = cpu->ReadEA (mode, reg, size) & mask;
		bool extend = (cpu->m_SR & FlagExtend) != 0U;
		bool oldZero = (cpu->m_SR & FlagZero) != 0U;
		uint64_t subtrahend = static_cast<uint64_t> (value)
			+ (extend ? 1U : 0U);
		uint32_t result = static_cast<uint32_t> (0U - subtrahend) & mask;
		uint32_t sign = SignBit (size);
		cpu->m_SR &= static_cast<uint16_t> (
			~(ConditionMask | FlagExtend));
		if (result & sign) cpu->m_SR |= FlagNegative;
		if (result == 0U && oldZero) cpu->m_SR |= FlagZero;
		if (value == sign && !extend) cpu->m_SR |= FlagOverflow;
		if (subtrahend != 0U)
			cpu->m_SR |= FlagCarry | FlagExtend;
		cpu->WriteEAAfterRead (mode, reg, size, result);
		return mode == 0U ? (size == 4U ? 6U : 4U)
			: (size == 4U ? 12U : 8U);
	}
	else
	{
		uint32_t value = cpu->ReadEA (mode, reg, size);
		if (operation == 0x44U)
		{
			uint32_t result = 0U - value;
			cpu->WriteEAAfterRead (mode, reg, size, result);
			cpu->SetSubFlags (value, 0U, result, size, false);
		}
		else if (operation == 0x46U)
		{
			uint32_t result = (~value) & mask;
			cpu->WriteEAAfterRead (mode, reg, size, result);
			cpu->SetSizedLogicFlags (result, size);
		}
		else cpu->SetSizedLogicFlags (value, size);
	}
	return mode == 0U ? 4U : 8U;
}

unsigned M68KCPU::JitLogicMemoryToData (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned operation = opcode >> 12;
	unsigned opmode = (opcode >> 6) & 7U;
	unsigned size = opmode == 0U ? 1U : opmode == 1U ? 2U : 4U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned sourceReg = opcode & 7U;
	unsigned destinationReg = (opcode >> 9) & 7U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t source = cpu->ReadEA (mode, sourceReg, size);
	uint32_t mask = SizeMask (size);
	uint32_t destination = cpu->m_D[destinationReg] & mask;
	uint32_t result = operation == 8U ? (destination | source)
		: (destination & source);
	cpu->m_D[destinationReg] = (cpu->m_D[destinationReg] & ~mask)
		| (result & mask);
	cpu->SetSizedLogicFlags (result, size);
	return 8U;
}

unsigned M68KCPU::JitDataRegisterToMemory (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned operation = opcode >> 12;
	unsigned opmode = (opcode >> 6) & 7U;
	unsigned size = opmode == 4U ? 1U : opmode == 5U ? 2U : 4U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned eaReg = opcode & 7U;
	unsigned sourceReg = (opcode >> 9) & 7U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t destination = cpu->ReadEA (mode, eaReg, size);
	uint32_t source = cpu->m_D[sourceReg] & SizeMask (size);
	uint32_t result = operation == 8U ? destination | source
		: operation == 12U ? destination & source
		: operation == 11U ? destination ^ source
		: operation == 9U ? destination - source : destination + source;
	cpu->WriteEAAfterRead (mode, eaReg, size, result);
	if (operation == 9U)
		cpu->SetSubFlags (source, destination, result, size, false);
	else if (operation == 13U)
		cpu->SetAddFlags (source, destination, result, size, false);
	else cpu->SetSizedLogicFlags (result, size);
	return 8U;
}

unsigned M68KCPU::JitExtendDataRegister (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned reg = opcode & 7U;
	unsigned size = (opcode & 0xFFF8U) == 0x4880U ? 2U : 4U;
	int32_t value = size == 2U
		? static_cast<int32_t> (static_cast<int8_t> (cpu->m_D[reg]))
		: static_cast<int32_t> (static_cast<int16_t> (cpu->m_D[reg]));
	if ((opcode & 0xFFF8U) == 0x49C0U)
	{
		value = static_cast<int8_t> (cpu->m_D[reg]);
		size = 4U;
	}
	uint32_t mask = SizeMask (size);
	cpu->m_D[reg] = (cpu->m_D[reg] & ~mask)
		| (static_cast<uint32_t> (value) & mask);
	cpu->SetSizedLogicFlags (static_cast<uint32_t> (value), size);
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	return 4U;
}

unsigned M68KCPU::JitLinkUnlink (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned reg = opcode & 7U;
	if ((opcode & 0xFFF8U) == 0x4E50U)
	{
		int16_t displacement = static_cast<int16_t> (
			cpu->m_Bus.Read16 ((cpu->m_PC + 2U) & AddressMask));
		uint32_t oldRegister = cpu->m_A[reg];
		cpu->m_A[7] = (cpu->m_A[7] - 4U) & AddressMask;
		cpu->m_Bus.Write32 (cpu->m_A[7], oldRegister);
		cpu->m_A[reg] = cpu->m_A[7];
		cpu->m_A[7] = static_cast<uint32_t> (cpu->m_A[7] + displacement)
			& AddressMask;
		cpu->m_PC = (cpu->m_PC + 4U) & AddressMask;
		return 16U;
	}
	cpu->m_A[7] = cpu->m_A[reg] & AddressMask;
	cpu->m_A[reg] = cpu->m_Bus.Read32 (cpu->m_A[7]) & AddressMask;
	cpu->m_A[7] = (cpu->m_A[7] + 4U) & AddressMask;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	return 12U;
}

unsigned M68KCPU::JitPushEffectiveAddress (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned mode = (opcode >> 3) & 7U;
	unsigned reg = opcode & 7U;
	unsigned extraCycles = 0U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t address = cpu->EffectiveAddress (mode, reg, 4U, &extraCycles);
	cpu->m_A[7] = (cpu->m_A[7] - 4U) & AddressMask;
	cpu->m_Bus.Write32 (cpu->m_A[7], address);
	return 12U + extraCycles;
}

unsigned M68KCPU::JitMoveStatusToEffectiveAddress (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint32_t instructionPC = cpu->m_PC;
	uint16_t opcode = cpu->m_Bus.Read16 (instructionPC);
	if (!(cpu->m_SR & 0x2000U))
		return cpu->RaiseException (8U, instructionPC);
	unsigned mode = (opcode >> 3) & 7U;
	unsigned reg = opcode & 7U;
	if (!IsDataAlterableEA (mode, reg))
		return cpu->RaiseException (4U, instructionPC);
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	cpu->WriteEA (mode, reg, 2U, cpu->m_SR);
	return mode == 0U ? 6U : 8U;
}

unsigned M68KCPU::JitMoveUserStackPointer (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint32_t instructionPC = cpu->m_PC;
	uint16_t opcode = cpu->m_Bus.Read16 (instructionPC);
	if (!(cpu->m_SR & 0x2000U))
		return cpu->RaiseException (8U, instructionPC);
	unsigned reg = opcode & 7U;
	if (opcode & 8U) cpu->m_A[reg] = cpu->m_USP & AddressMask;
	else cpu->m_USP = cpu->m_A[reg] & AddressMask;
	cpu->m_PC = (instructionPC + 2U) & AddressMask;
	return 4U;
}

unsigned M68KCPU::JitFpuSaveRestore (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned mode = (opcode >> 3) & 7U;
	unsigned reg = opcode & 7U;
	if (mode < 2U || (mode == 7U && reg > 1U))
		return cpu->RaiseException (4U, cpu->m_PC);
	unsigned extraCycles = 0U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t address = cpu->EffectiveAddress (mode, reg, 4U, &extraCycles);
	(void) extraCycles;
	if ((opcode & 0xFFC0U) == 0xF300U)
		cpu->m_Bus.Write32 (address, 0x00180000U);
	return 12U;
}

unsigned M68KCPU::JitDynamicBitOperation (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned bitRegister = (opcode >> 9) & 7U;
	unsigned operation = (opcode >> 6) & 3U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned reg = opcode & 7U;
	if (operation == 0U ? !IsDataSourceEA (mode, reg)
			   : !IsDataAlterableEA (mode, reg))
		return cpu->RaiseException (4U, cpu->m_PC);
	unsigned size = mode == 0U ? 4U : 1U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t value = cpu->ReadEA (mode, reg, size);
	unsigned bit = cpu->m_D[bitRegister] % (size * 8U);
	uint32_t mask = 1U << bit;
	cpu->m_SR &= static_cast<uint16_t> (~FlagZero);
	if ((value & mask) == 0U) cpu->m_SR |= FlagZero;
	if (operation != 0U)
	{
		if (operation == 1U) value ^= mask;
		else if (operation == 2U) value &= ~mask;
		else value |= mask;
		cpu->WriteEAAfterRead (mode, reg, size, value);
	}
	return mode == 0U ? (operation == 0U ? 6U : 8U)
		: (operation == 0U ? 8U : 12U);
}

unsigned M68KCPU::JitStop (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint32_t instructionPC = cpu->m_PC;
	if (!(cpu->m_SR & 0x2000U))
		return cpu->RaiseException (8U, instructionPC);
	uint16_t nextSR = cpu->m_Bus.Read16 ((instructionPC + 2U) & AddressMask);
	cpu->m_PC = (instructionPC + 4U) & AddressMask;
	cpu->SetStatusRegister (nextSR);
	cpu->m_Stopped = true;
	return 4U;
}

unsigned M68KCPU::JitMultiplyWordEffectiveAddress (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned opmode = (opcode >> 6) & 7U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned eaReg = opcode & 7U;
	unsigned dataReg = (opcode >> 9) & 7U;
	if (!IsDataSourceEA (mode, eaReg) || mode == 1U)
		return cpu->RaiseException (4U, cpu->m_PC);
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t source = cpu->ReadEA (mode, eaReg, 2U);
	uint32_t result;
	if (opmode == 3U)
		result = (cpu->m_D[dataReg] & 0xFFFFU) * (source & 0xFFFFU);
	else
		result = static_cast<uint32_t> (static_cast<int32_t> (
			static_cast<int16_t> (cpu->m_D[dataReg]))
			* static_cast<int32_t> (static_cast<int16_t> (source)));
	cpu->m_D[dataReg] = result;
	cpu->SetLogicFlags (result);
	return 70U;
}

unsigned M68KCPU::JitMoveDataRegisterToMemory (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned group = opcode >> 12;
	unsigned size = group == 1U ? 1U : group == 3U ? 2U : 4U;
	unsigned sourceMode = (opcode >> 3) & 7U;
	unsigned sourceReg = opcode & 7U;
	unsigned destinationMode = (opcode >> 6) & 7U;
	unsigned destinationReg = (opcode >> 9) & 7U;
	uint32_t value = (sourceMode == 1U ? cpu->m_A[sourceReg]
		: cpu->m_D[sourceReg]) & SizeMask (size);
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	cpu->WriteEA (destinationMode, destinationReg, size, value);
	cpu->SetSizedLogicFlags (value, size);
	return size == 4U ? 12U : 8U;
}

unsigned M68KCPU::JitMoveMemoryToRegister (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned group = opcode >> 12;
	unsigned size = group == 1U ? 1U : group == 3U ? 2U : 4U;
	unsigned sourceMode = (opcode >> 3) & 7U;
	unsigned sourceReg = opcode & 7U;
	unsigned destinationMode = (opcode >> 6) & 7U;
	unsigned destinationReg = (opcode >> 9) & 7U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t value = cpu->ReadEA (sourceMode, sourceReg, size);
	if (destinationMode == 1U)
		cpu->m_A[destinationReg] = size == 2U ? SignExtend (value, 2U) : value;
	else
	{
		uint32_t mask = SizeMask (size);
		cpu->m_D[destinationReg] = (cpu->m_D[destinationReg] & ~mask)
			| (value & mask);
		cpu->SetSizedLogicFlags (value, size);
	}
	return size == 4U ? 12U : 8U;
}

unsigned M68KCPU::JitQuickArithmeticMemory (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned sizeCode = (opcode >> 6) & 3U;
	unsigned size = sizeCode == 0U ? 1U : sizeCode == 1U ? 2U : 4U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned reg = opcode & 7U;
	unsigned quick = (opcode >> 9) & 7U;
	if (quick == 0U) quick = 8U;
	bool subtract = (opcode & 0x0100U) != 0U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	if (mode == 1U)
	{
		cpu->m_A[reg] = (subtract ? cpu->m_A[reg] - quick
			: cpu->m_A[reg] + quick) & AddressMask;
		return 8U;
	}
	uint32_t destination = cpu->ReadEA (mode, reg, size);
	uint32_t result = subtract ? destination - quick : destination + quick;
	if (subtract) cpu->SetSubFlags (quick, destination, result, size, false);
	else cpu->SetAddFlags (quick, destination, result, size, false);
	cpu->WriteEAAfterRead (mode, reg, size, result);
	return mode == 0U ? 4U : 8U;
}

unsigned M68KCPU::JitLoadEffectiveAddress (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned mode = (opcode >> 3) & 7U;
	unsigned reg = opcode & 7U;
	unsigned destinationReg = (opcode >> 9) & 7U;
	unsigned extraCycles = 0U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	cpu->m_A[destinationReg] = cpu->EffectiveAddress (mode, reg, 4U,
		&extraCycles);
	return 4U + extraCycles;
}

unsigned M68KCPU::JitImmediateDataOperation (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned operation = (opcode >> 8) & 15U;
	unsigned sizeCode = (opcode >> 6) & 3U;
	unsigned size = sizeCode == 0U ? 1U : sizeCode == 1U ? 2U : 4U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned reg = opcode & 7U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t source = size == 4U ? cpu->Fetch32 ()
		: cpu->Fetch16 () & SizeMask (size);
	uint32_t destination = cpu->ReadEA (mode, reg, size);
	uint32_t result = destination;
	if (operation == 0U) result = destination | source;
	else if (operation == 2U) result = destination & source;
	else if (operation == 4U || operation == 12U) result = destination - source;
	else if (operation == 6U) result = destination + source;
	else if (operation == 10U) result = destination ^ source;
	if (operation == 4U || operation == 12U)
	{
		uint16_t oldExtend = cpu->m_SR & FlagExtend;
		cpu->SetSubFlags (source, destination, result, size, false);
		if (operation == 12U)
			cpu->m_SR = (cpu->m_SR & ~FlagExtend) | oldExtend;
	}
	else if (operation == 6U)
		cpu->SetAddFlags (source, destination, result, size, false);
	else cpu->SetSizedLogicFlags (result, size);
	if (operation != 12U) cpu->WriteEAAfterRead (mode, reg, size, result);
	return mode == 0U ? 8U : 16U;
}

unsigned M68KCPU::JitMoveMemoryToMemory (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned group = opcode >> 12;
	unsigned size = group == 1U ? 1U : group == 3U ? 2U : 4U;
	unsigned sourceMode = (opcode >> 3) & 7U;
	unsigned sourceReg = opcode & 7U;
	unsigned destinationMode = (opcode >> 6) & 7U;
	unsigned destinationReg = (opcode >> 9) & 7U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t value = cpu->ReadEA (sourceMode, sourceReg, size);
	cpu->WriteEA (destinationMode, destinationReg, size, value);
	cpu->SetSizedLogicFlags (value, size);
	return size == 4U ? 12U : 8U;
}

unsigned M68KCPU::JitTestEffectiveAddress (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned sizeCode = (opcode >> 6) & 3U;
	unsigned size = sizeCode == 0U ? 1U : sizeCode == 1U ? 2U : 4U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned reg = opcode & 7U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t value = cpu->ReadEA (mode, reg, size);
	cpu->SetSizedLogicFlags (value, size);
	return mode == 0U ? 4U : 8U;
}

unsigned M68KCPU::JitMovemEffectiveAddress (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint16_t registerMask = cpu->Fetch16 ();
	bool longSize = (opcode & 0x0040U) != 0U;
	bool memoryToRegisters = (opcode & 0x0400U) != 0U;
	unsigned size = longSize ? 4U : 2U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned eaReg = opcode & 7U;
	bool predecrement = !memoryToRegisters && mode == 4U;
	bool postincrement = memoryToRegisters && mode == 3U;
	uint32_t address;
	unsigned extraCycles = 0U;
	uint32_t baseBefore = cpu->m_A[eaReg];
	if (predecrement || postincrement) address = baseBefore & AddressMask;
	else address = cpu->EffectiveAddress (mode, eaReg, size, &extraCycles);
	(void) extraCycles;
	unsigned transferred = 0U;
	if (memoryToRegisters)
	{
		for (unsigned bit = 0; bit < 16U; ++bit)
		{
			if ((registerMask & (1U << bit)) == 0U) continue;
			uint32_t value = size == 4U ? cpu->m_Bus.Read32 (address)
				: SignExtend (cpu->m_Bus.Read16 (address), 2U);
			if (bit < 8U) cpu->m_D[bit] = value;
			else cpu->m_A[bit - 8U] = value;
			address = (address + size) & AddressMask;
			++transferred;
		}
		if (postincrement) cpu->m_A[eaReg] = address;
	}
	else if (predecrement)
	{
		for (unsigned bit = 0; bit < 16U; ++bit)
		{
			if ((registerMask & (1U << bit)) == 0U) continue;
			unsigned regIndex = 15U - bit;
			address = (address - size) & AddressMask;
			uint32_t value = regIndex < 8U ? cpu->m_D[regIndex]
				: cpu->m_A[regIndex - 8U];
			if (regIndex == eaReg + 8U) value = baseBefore;
			if (size == 4U) cpu->m_Bus.Write32 (address, value);
			else cpu->m_Bus.Write16 (address, static_cast<uint16_t> (value));
			++transferred;
		}
		cpu->m_A[eaReg] = address;
	}
	else
	{
		for (unsigned bit = 0; bit < 16U; ++bit)
		{
			if ((registerMask & (1U << bit)) == 0U) continue;
			uint32_t value = bit < 8U ? cpu->m_D[bit] : cpu->m_A[bit - 8U];
			if (size == 4U) cpu->m_Bus.Write32 (address, value);
			else cpu->m_Bus.Write16 (address, static_cast<uint16_t> (value));
			address = (address + size) & AddressMask;
			++transferred;
		}
	}
	return 8U + transferred * 4U;
}

unsigned M68KCPU::JitReturnFromException (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	if ((cpu->m_SR & 0x2000U) == 0U)
		return cpu->RaiseException (8U, cpu->m_PC);
	uint32_t stack = cpu->m_A[7] & AddressMask;
	uint16_t restoredStatus = cpu->m_Bus.Read16 (stack);
	uint32_t restoredPC = cpu->m_Bus.Read32 ((stack + 2U) & AddressMask);
	if (cpu->m_Model == Model::M68000)
	{
		// Kickstart 3.1's Exec Supervisor trampoline at $F80BE0 synthesizes
		// the 68010-style 8-byte frame (SR, PC=$F80C0C, format/vector=$0020)
		// before using RTE. Keep architectural 68000 frames at six bytes, but
		// consume this exact ROM shim frame in full so its following RTS sees
		// the caller's return address instead of the leftover vector word.
		bool kickstartSupervisorFrame = restoredPC == 0x00F80C0CU
			&& cpu->m_Bus.Read16 ((stack + 6U) & AddressMask) == 0x0020U;
		cpu->m_A[7] = (stack + (kickstartSupervisorFrame ? 8U : 6U))
			& AddressMask;
		cpu->SetStatusRegister (restoredStatus);
		cpu->m_PC = restoredPC & AddressMask;
		return 20U;
	}
	unsigned frameFormat = cpu->m_Bus.Read16 ((stack + 6U) & AddressMask) >> 12;
	unsigned frameBytes;
	switch (frameFormat)
	{
	case 0U: // Normal four-word frame.
	case 1U: frameBytes = 8U; break; // Throwaway frame.
	case 2U: case 3U: frameBytes = 12U; break;
	case 4U: frameBytes = 16U; break;
	case 7U: frameBytes = 60U; break; // 68020/030 access-error frame.
	default: return cpu->RaiseException (14U, cpu->m_PC);
	}
	cpu->m_A[7] = (stack + frameBytes) & AddressMask;
	cpu->SetStatusRegister (restoredStatus);
	cpu->m_PC = restoredPC & AddressMask;
	return 20U + (frameBytes > 8U ? (frameBytes - 8U) / 2U : 0U);
}

unsigned M68KCPU::JitMoveEffectiveAddressToStatus (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	if ((cpu->m_SR & 0x2000U) == 0U)
		return cpu->RaiseException (8U, cpu->m_PC);
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned mode = (opcode >> 3) & 7U;
	unsigned reg = opcode & 7U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint16_t value = static_cast<uint16_t> (cpu->ReadEA (mode, reg, 2U));
	cpu->SetStatusRegister (value);
	return mode == 0U ? 12U : 16U;
}

unsigned M68KCPU::JitRegisterShift (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned sizeCode = (opcode >> 6) & 3U;
	unsigned size = sizeCode == 0U ? 1U : sizeCode == 1U ? 2U : 4U;
	unsigned reg = opcode & 7U;
	unsigned count = (opcode & 0x0020U)
		? (cpu->m_D[(opcode >> 9) & 7U] & 63U) : ((opcode >> 9) & 7U);
	if (count == 0U && !(opcode & 0x0020U)) count = 8U;
	bool left = (opcode & 0x0100U) != 0U;
	unsigned type = (opcode >> 3) & 3U;
	uint32_t mask = SizeMask (size), sign = SignBit (size);
	uint32_t value = cpu->m_D[reg] & mask;
	bool carry = false, overflow = false;
	bool extend = (cpu->m_SR & FlagExtend) != 0U;
	for (unsigned i = 0; i < count; ++i)
	{
		bool oldSign = (value & sign) != 0U;
		if (left)
		{
			carry = oldSign;
			value = (value << 1) & mask;
			if (type == 0U && oldSign != ((value & sign) != 0U)) overflow = true;
			if (type == 2U) value |= extend ? 1U : 0U;
			else if (type == 3U) value |= carry ? 1U : 0U;
		}
		else
		{
			carry = (value & 1U) != 0U;
			value >>= 1;
			if (type == 0U && oldSign) value |= sign;
			if (type == 2U && extend) value |= sign;
			else if (type == 3U && carry) value |= sign;
		}
		if (type != 3U) extend = carry;
	}
	cpu->m_D[reg] = (cpu->m_D[reg] & ~mask) | (value & mask);
	cpu->m_SR &= static_cast<uint16_t> (~(ConditionMask | FlagOverflow));
	if (value == 0U) cpu->m_SR |= FlagZero;
	if (value & sign) cpu->m_SR |= FlagNegative;
	if (overflow) cpu->m_SR |= FlagOverflow;
	if (carry) cpu->m_SR |= FlagCarry;
	if (type != 3U)
	{
		cpu->m_SR &= static_cast<uint16_t> (~FlagExtend);
		if (extend) cpu->m_SR |= FlagExtend;
	}
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	return 6U + count * 2U;
}

unsigned M68KCPU::JitSwapDataRegister (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned reg = opcode & 7U;
	uint32_t value = cpu->m_D[reg];
	value = (value << 16) | (value >> 16);
	cpu->m_D[reg] = value;
	cpu->SetLogicFlags (value);
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	return 4U;
}

unsigned M68KCPU::JitCompareAddressRegister (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned opmode = (opcode >> 6) & 7U;
	unsigned size = opmode == 3U ? 2U : 4U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned sourceReg = opcode & 7U;
	unsigned destinationReg = (opcode >> 9) & 7U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t source = cpu->ReadEA (mode, sourceReg, size);
	if (size == 2U) source = SignExtend (source, 2U);
	uint32_t destination = cpu->m_A[destinationReg];
	uint16_t oldExtend = cpu->m_SR & FlagExtend;
	cpu->SetSubFlags (source, destination, destination - source, 4U, false);
	cpu->m_SR = (cpu->m_SR & ~FlagExtend) | oldExtend;
	return mode == 0U ? 8U : 12U;
}

unsigned M68KCPU::JitAddressArithmetic (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned operation = opcode >> 12;
	unsigned opmode = (opcode >> 6) & 7U;
	unsigned size = opmode == 3U ? 2U : 4U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned sourceReg = opcode & 7U;
	unsigned destinationReg = (opcode >> 9) & 7U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t source = cpu->ReadEA (mode, sourceReg, size);
	if (size == 2U) source = SignExtend (source, 2U);
	cpu->m_A[destinationReg] = (operation == 9U
		? cpu->m_A[destinationReg] - source
		: cpu->m_A[destinationReg] + source) & AddressMask;
	return mode == 0U ? 8U : 12U;
}

unsigned M68KCPU::JitStaticBitOperation (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned operation = (opcode >> 6) & 3U;
	unsigned mode = (opcode >> 3) & 7U;
	unsigned reg = opcode & 7U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	unsigned bitNumber = cpu->Fetch16 ();
	unsigned size = mode == 0U ? 4U : 1U;
	uint32_t value = cpu->ReadEA (mode, reg, size);
	unsigned bit = bitNumber % (size * 8U);
	uint32_t mask = 1U << bit;
	cpu->m_SR &= static_cast<uint16_t> (~FlagZero);
	if ((value & mask) == 0U) cpu->m_SR |= FlagZero;
	if (operation != 0U)
	{
		if (operation == 1U) value ^= mask;
		else if (operation == 2U) value &= ~mask;
		else value |= mask;
		cpu->WriteEAAfterRead (mode, reg, size, value);
	}
	return mode == 0U ? 8U : 12U;
}

unsigned M68KCPU::JitMoveImmediateToMemory (M68KCPU *cpu)
{
	if (cpu == 0) return 0U;
	uint16_t opcode = cpu->m_Bus.Read16 (cpu->m_PC);
	unsigned group = opcode >> 12;
	unsigned size = group == 1U ? 1U : group == 3U ? 2U : 4U;
	unsigned destinationMode = (opcode >> 6) & 7U;
	unsigned destinationReg = (opcode >> 9) & 7U;
	cpu->m_PC = (cpu->m_PC + 2U) & AddressMask;
	uint32_t value = cpu->ReadEA (7U, 4U, size);
	cpu->WriteEA (destinationMode, destinationReg, size, value);
	cpu->SetSizedLogicFlags (value, size);
	return size == 4U ? 12U : 8U;
}

bool M68KCPU::CompileJitBlock (JitBlock *block)
{
	if (block == 0 || block->code == 0) return false;
	block->checked = true;
	block->valid = false;
	block->startPC = m_PC;
	block->endPC = (m_PC + 1U) & AddressMask;
	block->validationEndPC = block->endPC;
	block->helperInstruction = false;
	block->codeVersion = m_Bus.CodeVersion (block->startPC);
	block->endCodeVersion = m_Bus.CodeVersion (block->endPC);
	block->mapVersion = m_Bus.MapVersion ();
	block->cycles = 0;
	block->words = 0;
	Armv6JitEmitter emitter (block->code,
		JitCodeWords - 9U); // reserve PUSH + up to eight D-register loads
	uint32_t pc = m_PC;
	unsigned instructionCount = 0;
	bool dynamicCycles = false;
	bool pcWrittenByBranch = false;
	bool helperInstruction = false;
	const uintptr_t objectAddress = reinterpret_cast<uintptr_t> (this);
	const unsigned dataOffset = static_cast<unsigned> (
		reinterpret_cast<uintptr_t> (&m_D[0]) - objectAddress);
	const unsigned addressOffset = static_cast<unsigned> (
		reinterpret_cast<uintptr_t> (&m_A[0]) - objectAddress);
	const unsigned statusOffset = static_cast<unsigned> (
		reinterpret_cast<uintptr_t> (&m_SR) - objectAddress);
	const unsigned pcOffset = static_cast<unsigned> (
		reinterpret_cast<uintptr_t> (&m_PC) - objectAddress);
	uint8_t dataRegisterMask = 0U;
	uint8_t dataRegisterWriteMask = 0U;
	uint8_t dataRegisterPreloadMask = 0U;
	uint8_t dataRegisterSeenMask = 0U;
	uint8_t dataRegisterLastInstruction[8] = {};
	// Promote a guest D register to ARM R4-R11 only if it is accessed by more
	// than one guest instruction in this block. Single-instruction accesses stay
	// as ordinary context loads/stores so they do not pay cache setup overhead.
	auto emitContextLoadStore = [&] (bool load, unsigned rd, unsigned rn,
		uint16_t offset, bool add) -> bool {
		if (rn == 0U && offset >= dataOffset
		    && offset < dataOffset + 8U * sizeof (uint32_t)
		    && ((offset - dataOffset) % sizeof (uint32_t)) == 0U)
		{
			unsigned guestReg = (offset - dataOffset) / sizeof (uint32_t);
			uint8_t bit = static_cast<uint8_t> (1U << guestReg);
			unsigned hostReg = 4U + guestReg;
			if ((dataRegisterMask & bit) == 0U
			    && (dataRegisterSeenMask & bit) != 0U
			    && dataRegisterLastInstruction[guestReg] != instructionCount)
			{
				bool foundFirst = false;
				for (size_t index = 0; index < emitter.WordsWritten (); ++index)
				{
					uint32_t word = block->code[index];
					bool immediateTransfer = (word & 0x0C000000U) == 0x04000000U
						&& (word & 0x02000000U) == 0U
						&& (word & 0x01800000U) == 0x01800000U
						&& (word & 0x00600000U) == 0U
						&& ((word >> 16) & 15U) == 0U
						&& (word & 0xFFFU) == offset;
					if (!immediateTransfer) continue;
					bool isLoad = (word & 0x00100000U) != 0U;
					unsigned scratchReg = (word >> 12) & 15U;
					if (!foundFirst)
					{
						foundFirst = true;
						if (isLoad)
							dataRegisterPreloadMask = static_cast<uint8_t> (
								dataRegisterPreloadMask | bit);
					}
					if (!isLoad)
						dataRegisterWriteMask = static_cast<uint8_t> (
							dataRegisterWriteMask | bit);
					unsigned moveDestination = isLoad ? scratchReg : hostReg;
					unsigned moveSource = isLoad ? hostReg : scratchReg;
					block->code[index] = (word & 0xF0000000U) | 0x01A00000U
						| (moveDestination << 12) | moveSource;
				}
				if (!foundFirst) return false;
				dataRegisterMask = static_cast<uint8_t> (
					dataRegisterMask | bit);
			}
			dataRegisterLastInstruction[guestReg] = static_cast<uint8_t> (
				instructionCount);
			if ((dataRegisterMask & bit) != 0U)
			{
				if (!load)
					dataRegisterWriteMask = static_cast<uint8_t> (
						dataRegisterWriteMask | bit);
				return load ? emitter.EmitMoveRegister (rd, hostReg)
					    : emitter.EmitMoveRegister (hostReg, rd);
			}
			dataRegisterSeenMask = static_cast<uint8_t> (
				dataRegisterSeenMask | bit);
			return emitter.EmitLoadStoreImmediate (load, rd, rn, offset, add);
		}
		return emitter.EmitLoadStoreImmediate (load, rd, rn, offset, add);
	};
	auto emitDataRegisterSpills = [&] () -> bool {
		for (unsigned guestReg = 0; guestReg < 8U; ++guestReg)
		{
			if ((dataRegisterWriteMask & (1U << guestReg)) == 0U) continue;
			if (!emitter.EmitLoadStoreImmediate (false, 4U + guestReg, 0,
				static_cast<uint16_t> (dataOffset
					+ guestReg * sizeof (uint32_t)), true)) return false;
		}
		return true;
	};
	for (unsigned i = 0; i < 16U; ++i)
	{
		uint16_t opcode = m_Bus.Read16 (pc);
		if (instructionCount == 0U) block->startOpcode = opcode;
		block->terminalOpcode = opcode;
		if (instructionCount == 0U && (opcode & 0xF000U) == 0U
		    && (opcode & 0x0F00U) == 0x0800U
		    && IsDataAlterableEA ((opcode >> 3) & 7U, opcode & 7U))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitStaticBitOperation));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		unsigned compareGroup = opcode >> 12;
		unsigned compareOpmode = (opcode >> 6) & 7U;
		unsigned compareMode = (opcode >> 3) & 7U;
		if (instructionCount == 0U
		    && (compareGroup == 9U || compareGroup == 13U)
		    && (compareOpmode == 3U || compareOpmode == 7U)
		    && IsDataSourceEA (compareMode, opcode & 7U))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitAddressArithmetic));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && compareGroup == 11U
		    && (compareOpmode == 3U || compareOpmode == 7U)
		    && (compareMode != 0U || compareOpmode == 3U))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitCompareAddressRegister));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && (opcode & 0xFFF8U) == 0x4840U)
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitSwapDataRegister));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && (opcode & 0xF000U) == 0xE000U
		    && (opcode & 0x00C0U) != 0x00C0U)
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitRegisterShift));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && (opcode & 0xFFC0U) == 0x46C0U
		    && IsDataSourceEA ((opcode >> 3) & 7U, opcode & 7U)
		    && ((opcode >> 3) & 7U) != 1U)
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (
					&M68KCPU::JitMoveEffectiveAddressToStatus));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && (opcode & 0xFFC0U) == 0x40C0U
		    && IsDataAlterableEA ((opcode >> 3) & 7U, opcode & 7U))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (
					&M68KCPU::JitMoveStatusToEffectiveAddress));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && (opcode & 0xFFF0U) == 0x4E60U)
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitMoveUserStackPointer));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U
		    && ((opcode & 0xFFC0U) == 0xF300U
			|| (opcode & 0xFFC0U) == 0xF340U)
		    && (((opcode >> 3) & 7U) >= 2U)
		    && ((((opcode >> 3) & 7U) != 7U)
			|| ((opcode & 7U) <= 1U)))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitFpuSaveRestore));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && (opcode & 0xF100U) == 0x0100U)
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitDynamicBitOperation));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && (opcode & 0xFF00U) == 0x4A00U
		    && ((opcode >> 6) & 3U) < 3U
		    && (opcode & 0xFFF0U) != 0x4A10U
		    && IsDataAlterableEA ((opcode >> 3) & 7U, opcode & 7U))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitTestEffectiveAddress));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && (opcode & 0xFB80U) == 0x4880U)
		{
			bool memoryToRegisters = (opcode & 0x0400U) != 0U;
			unsigned eaMode = (opcode >> 3) & 7U;
			unsigned eaReg = opcode & 7U;
			bool validEA = eaMode == 2U || eaMode == 5U || eaMode == 6U
				|| (eaMode == 3U && memoryToRegisters)
				|| (eaMode == 4U && !memoryToRegisters)
				|| (eaMode == 7U
				    && (memoryToRegisters ? eaReg <= 3U : eaReg <= 1U));
			if (validEA)
			{
				uint32_t helper = static_cast<uint32_t> (
					reinterpret_cast<uintptr_t> (
						&M68KCPU::JitMovemEffectiveAddress));
				bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
					reinterpret_cast<uintptr_t> (this)))
					&& emitter.EmitLoadImmediate (12, helper)
					&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
					&& emitter.EmitBranchLinkExchange (12)
					&& emitter.EmitMoveRegister (1, 0)
					&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
					&& emitter.EmitMoveRegister (0, 1);
				if (!emitted) return false;
				block->cycles = 0U;
				helperInstruction = true;
				pcWrittenByBranch = true;
				dynamicCycles = true;
				instructionCount = 1U;
				break;
			}
		}
		if (instructionCount == 0U && opcode == 0x4E73U)
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitReturnFromException));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		unsigned moveTop = opcode >> 12;
		unsigned moveSourceMode = (opcode >> 3) & 7U;
		unsigned moveSourceReg = opcode & 7U;
		unsigned moveDestinationMode = (opcode >> 6) & 7U;
		bool moveByte = moveTop == 1U;
		bool moveOpcodeGroup = moveTop == 1U || moveTop == 2U || moveTop == 3U;
		bool registerDestination = moveDestinationMode == 0U
			|| moveDestinationMode == 1U;
		bool memorySource = moveSourceMode >= 2U
			&& !(moveSourceMode == 7U && moveSourceReg == 4U);
		bool immediateMemoryDestination = moveSourceMode == 7U
			&& moveSourceReg == 4U && moveDestinationMode >= 2U
			&& IsDataAlterableEA (moveDestinationMode, (opcode >> 9) & 7U);
		if (instructionCount == 0U && moveOpcodeGroup
		    && immediateMemoryDestination && opcode != 0x33FCU)
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitMoveImmediateToMemory));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && moveOpcodeGroup && memorySource
		    && moveDestinationMode >= 2U
		    && IsDataSourceEA (moveSourceMode, moveSourceReg)
		    && IsDataAlterableEA (moveDestinationMode,
			(opcode >> 9) & 7U))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitMoveMemoryToMemory));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		unsigned immediateOperation = (opcode >> 8) & 15U;
		bool immediateAlu = immediateOperation == 0U
			|| immediateOperation == 2U || immediateOperation == 4U
			|| immediateOperation == 6U || immediateOperation == 10U
			|| immediateOperation == 12U;
		unsigned immediateMode = (opcode >> 3) & 7U;
		unsigned immediateReg = opcode & 7U;
		bool immediateEAValid = immediateOperation == 12U
			? IsDataAddressingEA (immediateMode, immediateReg)
			: IsDataAlterableEA (immediateMode, immediateReg);
		if (instructionCount == 0U && (opcode & 0xF000U) == 0U
		    && immediateAlu && ((opcode >> 6) & 3U) < 3U
		    && immediateEAValid)
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (
					&M68KCPU::JitImmediateDataOperation));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && (opcode & 0xF1C0U) == 0x41C0U)
		{
			unsigned eaMode = (opcode >> 3) & 7U;
			unsigned eaReg = opcode & 7U;
			if (eaMode >= 2U && eaMode != 3U && eaMode != 4U
			    && !(eaMode == 7U && eaReg > 3U))
			{
				uint32_t helper = static_cast<uint32_t> (
					reinterpret_cast<uintptr_t> (
						&M68KCPU::JitLoadEffectiveAddress));
				bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
					reinterpret_cast<uintptr_t> (this)))
					&& emitter.EmitLoadImmediate (12, helper)
					&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
					&& emitter.EmitBranchLinkExchange (12)
					&& emitter.EmitMoveRegister (1, 0)
					&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
					&& emitter.EmitMoveRegister (0, 1);
				if (!emitted) return false;
				block->cycles = 0U;
				helperInstruction = true;
				pcWrittenByBranch = true;
				dynamicCycles = true;
				instructionCount = 1U;
				break;
			}
		}
		unsigned quickSizeCode = (opcode >> 6) & 3U;
		unsigned quickMode = (opcode >> 3) & 7U;
		unsigned quickReg = opcode & 7U;
		if (instructionCount == 0U && moveTop == 5U
		    && quickSizeCode < 3U
		    && (quickMode == 1U ? quickSizeCode >= 1U
			: IsDataAlterableEA (quickMode, quickReg)))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (
					&M68KCPU::JitQuickArithmeticMemory));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && moveOpcodeGroup && registerDestination
		    && IsDataSourceEA (moveSourceMode, moveSourceReg)
		    && !(moveByte && (moveSourceMode == 1U
			|| moveDestinationMode == 1U)))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (
					&M68KCPU::JitMoveMemoryToRegister));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		unsigned moveGroup = moveTop;
		unsigned moveDestinationReg = (opcode >> 9) & 7U;
		if (instructionCount == 0U && moveSourceMode <= 1U
		    && (moveGroup == 1U || moveGroup == 2U || moveGroup == 3U)
		    && !(moveGroup == 1U && moveSourceMode == 1U)
		    && moveDestinationMode >= 2U
		    && !(moveDestinationMode == 7U && moveDestinationReg > 1U))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (
					&M68KCPU::JitMoveDataRegisterToMemory));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		unsigned arithmeticGroup = opcode >> 12;
		unsigned arithmeticMode = (opcode >> 3) & 7U;
		unsigned arithmeticOpMode = (opcode >> 6) & 7U;
		bool directRegisterArithmetic = arithmeticMode == 0U
			&& ((arithmeticOpMode == 2U
				&& (arithmeticGroup == 8U || arithmeticGroup == 9U
					|| arithmeticGroup == 11U || arithmeticGroup == 12U
					|| arithmeticGroup == 13U))
				|| (arithmeticGroup == 11U && arithmeticOpMode == 6U));
		if (instructionCount == 0U && arithmeticMode == 0U
		    && (arithmeticOpMode <= 2U
			|| (arithmeticOpMode >= 4U && arithmeticOpMode <= 6U))
		    && (arithmeticGroup == 8U || arithmeticGroup == 9U
			|| arithmeticGroup == 11U || arithmeticGroup == 12U
			|| arithmeticGroup == 13U)
		    && !directRegisterArithmetic) // remaining logical/arithmetic helpers
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitRegisterArithmetic));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && arithmeticGroup == 12U
		    && (arithmeticOpMode == 3U || arithmeticOpMode == 7U)
		    && arithmeticMode != 0U
		    && IsDataSourceEA (arithmeticMode, opcode & 7U)
		    && arithmeticMode != 1U)
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (
					&M68KCPU::JitMultiplyWordEffectiveAddress));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && arithmeticMode >= 2U
		    && arithmeticOpMode <= 2U
		    && (arithmeticGroup == 9U || arithmeticGroup == 11U
			|| arithmeticGroup == 13U)
		    && IsDataSourceEA (arithmeticMode, opcode & 7U))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (
					&M68KCPU::JitMemoryArithmeticToData));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && arithmeticMode >= 2U
		    && arithmeticOpMode >= 4U && arithmeticOpMode <= 6U
	    && (arithmeticGroup == 8U || arithmeticGroup == 9U
		|| arithmeticGroup == 11U || arithmeticGroup == 12U
		|| arithmeticGroup == 13U)
		    && IsDataAlterableEA (arithmeticMode, opcode & 7U))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitDataRegisterToMemory));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && arithmeticMode >= 2U
		    && arithmeticOpMode <= 2U
		    && (arithmeticGroup == 8U || arithmeticGroup == 12U)
		    && IsDataSourceEA (arithmeticMode, opcode & 7U))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitLogicMemoryToData));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		bool immediateStatus = (opcode & 0xFF00U) == 0x0000U
			|| (opcode & 0xFF00U) == 0x0200U
			|| (opcode & 0xFF00U) == 0x0A00U;
		if (instructionCount == 0U && immediateStatus
		    && ((opcode & 0x00FFU) == 0x003CU
			|| (opcode & 0x00FFU) == 0x007CU))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (
					&M68KCPU::JitImmediateStatusOperation));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U
		    && (opcode & 0xFB80U) == 0x4880U
		    && (opcode & 0x0040U) != 0U
		    && (((opcode >> 3) & 7U) == 3U
			|| ((opcode >> 3) & 7U) == 4U)) // MOVEM.L (A7)+ / regs,-(A7)
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitMovemLongStack));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U
		    && ((opcode & 0xFFC0U) == 0x4E80U
			|| (opcode & 0xFFC0U) == 0x4EC0U)) // JSR/JMP control EA
		{
			unsigned mode = (opcode >> 3) & 7U;
			unsigned reg = opcode & 7U;
			if (mode < 2U || mode == 3U || mode == 4U
			    || (mode == 7U && reg > 3U)) break;
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitJumpEffectiveAddress));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if ((opcode & 0xFFF0U) == 0x4A10U) // TST.B (An) / (An)+
		{
			unsigned addressReg = opcode & 7U;
			bool postIncrement = (opcode & 0xFFF8U) == 0x4A18U;
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitTestMemoryByte));
			uint16_t addressRegisterOffset = static_cast<uint16_t> (
				addressOffset + addressReg * sizeof (uint32_t));
			uint32_t expectedAddress = m_A[addressReg];
			bool inlineChipRead = !postIncrement
				&& m_Bus.ChipRamData () != 0
				&& (!m_Bus.KickstartOverlay ()
				    || expectedAddress >= 0x00080000U)
				&& expectedAddress < 0x00200000U;
			bool emitted = false;
			if (inlineChipRead)
			{
				uint32_t chipOffset = expectedAddress
					% static_cast<uint32_t> (m_Bus.ChipRamSize ());
				uint32_t chipByte = static_cast<uint32_t> (
					reinterpret_cast<uintptr_t> (m_Bus.ChipRamData ()))
					+ chipOffset;
				size_t fallbackBranch = 0U, doneBranch = 0U;
				emitted = emitContextLoadStore (true, 1, 0,
					addressRegisterOffset, true)
					&& emitter.EmitLoadImmediate (2, expectedAddress)
					&& emitter.EmitDataProcessingRegister (10U, 0, 1, 2, true)
					&& emitter.EmitBranchPlaceholder (ArmCondition::NE,
						&fallbackBranch)
					&& emitter.EmitLoadImmediate (2, chipByte)
					&& emitter.EmitByteLoadStoreImmediate (true, 3, 2, 0U, true)
					&& emitter.EmitLogicalShiftLeftImmediate (3, 3, 24U, true)
					&& emitter.EmitHalfwordLoadStoreImmediate (true, 2, 0,
						static_cast<uint8_t> (statusOffset), true)
					&& emitter.EmitBitClearImmediate (2, 2, ConditionMask)
					&& emitter.EmitOrImmediate (2, 2, FlagNegative,
						ArmCondition::MI)
					&& emitter.EmitOrImmediate (2, 2, FlagZero,
						ArmCondition::EQ)
					&& emitter.EmitHalfwordLoadStoreImmediate (false, 2, 0,
						static_cast<uint8_t> (statusOffset), true)
					&& emitter.EmitBranchPlaceholder (ArmCondition::AL,
						&doneBranch)
					&& emitter.PatchBranch (fallbackBranch,
						emitter.WordsWritten ())
					&& emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
						reinterpret_cast<uintptr_t> (this)))
					&& emitter.EmitLoadImmediate (12, helper)
					&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
					&& emitter.EmitBranchLinkExchange (12)
					&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
					&& emitter.PatchBranch (doneBranch, emitter.WordsWritten ());
			}
			else
			{
				emitted = emitContextLoadStore (true, 1, 0,
					addressRegisterOffset, true)
					&& emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
						reinterpret_cast<uintptr_t> (this)))
					&& emitter.EmitLoadImmediate (12, helper)
					&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
					&& emitter.EmitBranchLinkExchange (12)
					&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14));
			}
			if (emitted && postIncrement)
			{
				emitted = emitContextLoadStore (true, 1, 0,
					addressRegisterOffset, true)
					&& emitter.EmitAddImmediate (1, 1,
						addressReg == 7U ? 2U : 1U)
					&& emitContextLoadStore (false, 1, 0,
						addressRegisterOffset, true);
			}
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += 8U;
			++instructionCount;
			continue;
		}
		if (opcode == 0x33FCU) // MOVE.W #imm,abs.L
		{
			uint32_t value = m_Bus.Read16 ((pc + 2U) & AddressMask);
			uint32_t address = m_Bus.Read32 ((pc + 4U) & AddressMask);
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitWriteMemoryWord));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (1, address)
				&& emitter.EmitLoadImmediate (2, value)
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitHalfwordLoadStoreImmediate (true, 3, 0,
					static_cast<uint8_t> (statusOffset), true)
				&& emitter.EmitBitClearImmediate (3, 3, ConditionMask)
				&& emitter.EmitLoadImmediate (1, value)
				&& emitter.EmitLogicalShiftLeftImmediate (1, 1, 16U, true)
				&& emitter.EmitOrImmediate (3, 3, FlagNegative, ArmCondition::MI)
				&& emitter.EmitOrImmediate (3, 3, FlagZero, ArmCondition::EQ)
				&& emitter.EmitHalfwordLoadStoreImmediate (false, 3, 0,
					static_cast<uint8_t> (statusOffset), true);
			if (!emitted) return false;
			pc = (pc + 8U) & AddressMask;
			block->cycles += 8U;
			++instructionCount;
			break; // a bus write can modify code that would otherwise be translated
		}
		if (opcode == 0x4E75U) // RTS; return address and stack are runtime state
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitReturnFromSubroutine));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14));
			if (!emitted) return false;
			block->cycles += 16U;
			++instructionCount;
			pcWrittenByBranch = true;
			break;
		}
		if ((opcode & 0xF1F8U) == 0xB058U) // CMP.W (An)+,Dn
		{
			unsigned addressReg = opcode & 7U;
			unsigned dataReg = (opcode >> 9) & 7U;
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitCompareMemoryWord));
			bool emitted = emitContextLoadStore (true, 1, 0,
				static_cast<uint16_t> (addressOffset
					+ addressReg * sizeof (uint32_t)), true)
				&& emitContextLoadStore (true, 2, 0,
					static_cast<uint16_t> (dataOffset
						+ dataReg * sizeof (uint32_t)), true)
				&& emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
					reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				// Keep an 8-byte aligned AAPCS frame. The bus helper may clobber
				// caller-saved registers, while promoted Dn values live in R4-R11.
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitContextLoadStore (true, 1, 0,
					static_cast<uint16_t> (addressOffset
						+ addressReg * sizeof (uint32_t)), true)
				&& emitter.EmitAddImmediate (1, 1, 2U)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (addressOffset
						+ addressReg * sizeof (uint32_t)), true);
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += 8U;
			++instructionCount;
			continue;
		}
		if (opcode == 0x4E71U) // NOP
		{
			pc = (pc + 2U) & AddressMask;
			block->cycles += 4U;
			++instructionCount;
			continue;
		}
		if (opcode == 0x4EF9U) // JMP abs.L
		{
			uint32_t target = m_Bus.Read32 ((pc + 2U) & AddressMask);
			uint32_t nextPC = (pc + 6U) & AddressMask;
			bool emitted = emitter.EmitLoadImmediate (1, target)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (pcOffset), true);
			if (!emitted) return false;
			pc = nextPC;
			block->cycles += 12U;
			++instructionCount;
			pcWrittenByBranch = true;
			break;
		}
		if ((opcode & 0xF100U) == 0x7000U) // MOVEQ #imm,Dn
		{
			unsigned reg = (opcode >> 9) & 7U;
			uint32_t immediate = static_cast<uint32_t> (static_cast<int32_t> (
				static_cast<int8_t> (opcode & 0xFFU)));
			bool emitted = emitter.EmitLoadImmediate (1, immediate)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (dataOffset + reg * sizeof (uint32_t)), true)
				&& emitter.EmitHalfwordLoadStoreImmediate (true, 2, 0,
					static_cast<uint8_t> (statusOffset), true)
				&& emitter.EmitBitClearImmediate (2, 2, ConditionMask)
				&& emitter.EmitCompareImmediate (1, 0)
				&& emitter.EmitOrImmediate (2, 2, FlagNegative, ArmCondition::MI)
				&& emitter.EmitOrImmediate (2, 2, FlagZero, ArmCondition::EQ)
				&& emitter.EmitHalfwordLoadStoreImmediate (false, 2, 0,
					static_cast<uint8_t> (statusOffset), true);
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += 12U;
			++instructionCount;
			continue;
		}
		if ((opcode & 0xF0F8U) == 0x50C8U) // DBcc Dn,disp16
		{
			unsigned condition = (opcode >> 8) & 15U;
			unsigned reg = opcode & 7U;
			uint32_t branchBase = (pc + 2U) & AddressMask;
			int16_t displacement = static_cast<int16_t> (
				m_Bus.Read16 (branchBase));
			uint32_t nextPC = (branchBase + 2U) & AddressMask;
			uint32_t branchTarget = (branchBase + displacement) & AddressMask;
			static const ArmCondition BranchCondition[16] = {
				ArmCondition::AL, ArmCondition::AL,
				ArmCondition::HI, ArmCondition::LS,
				// 68k condition indices are CC then CS here. Since the guest
				// stores C as borrow and ARM C is no-borrow, map CC to ARM CS.
				ArmCondition::CS, ArmCondition::CC,
				ArmCondition::NE, ArmCondition::EQ,
				ArmCondition::VC, ArmCondition::VS,
				ArmCondition::PL, ArmCondition::MI,
				ArmCondition::GE, ArmCondition::LT,
				ArmCondition::GT, ArmCondition::LE
			};
			bool emitted = true;
			if (condition >= 2U)
			{
				// DBcc tests the entry CCR, then decrements only when false.
				// Move guest N/Z/V and inverted borrow-C into ARM APSR first.
				emitted = emitter.EmitHalfwordLoadStoreImmediate (true, 1, 0,
					static_cast<uint8_t> (statusOffset), true)
					&& emitter.EmitAndImmediate (2, 1,
						FlagNegative | FlagZero)
					&& emitter.EmitLogicalShiftLeftImmediate (2, 2, 28U, false)
					&& emitter.EmitAndImmediate (3, 1, FlagOverflow)
					&& emitter.EmitLogicalShiftLeftImmediate (3, 3, 27U, false)
					&& emitter.EmitAndImmediate (12, 1, FlagCarry)
					&& emitter.EmitEorImmediate (12, 12, FlagCarry)
					&& emitter.EmitLogicalShiftLeftImmediate (12, 12, 29U, false)
					&& emitter.EmitDataProcessingRegister (12U, 2, 2, 3, false)
					&& emitter.EmitDataProcessingRegister (12U, 2, 2, 12, false)
					&& emitter.EmitMoveToCPSRFlags (2);
			}
			size_t skipDecrementBranch = 0;
			bool hasSkipDecrementBranch = condition != 1U;
			if (emitted && hasSkipDecrementBranch)
			{
				ArmCondition conditionTrue = condition == 0U
					? ArmCondition::AL : BranchCondition[condition];
				emitted = emitter.EmitBranchPlaceholder (conditionTrue,
					&skipDecrementBranch);
			}
			size_t expiredBranch = 0;
			size_t nonExpiredExitBranch = 0;
			emitted = emitted
				&& emitContextLoadStore (true, 1, 0,
					static_cast<uint16_t> (dataOffset + reg * sizeof (uint32_t)), true)
				&& emitter.EmitLoadImmediate (3, 0xFFFFU)
				&& emitter.EmitDataProcessingRegister (0U, 2, 1, 3, false)
				&& emitter.EmitSubImmediate (2, 2, 1U, ArmCondition::AL, true)
				// DBcc decrements only the low word. Keep Dn's upper word intact,
				// including the 0000 -> FFFF expiration case.
				// 0xFFFF is not encodable as one ARMv6 logical immediate.
				// Shifts isolate the low word without disturbing SUB's carry,
				// which distinguishes an expired counter below.
				&& emitter.EmitLogicalShiftLeftImmediate (2, 2, 16U, false)
				&& emitter.EmitLogicalShiftRightImmediate (2, 2, 16U)
				&& emitter.EmitDataProcessingRegister (14U, 1, 1, 3, false)
				&& emitter.EmitDataProcessingRegister (12U, 1, 1, 2, false)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (dataOffset + reg * sizeof (uint32_t)), true)
				&& emitter.EmitBranchPlaceholder (ArmCondition::CC, &expiredBranch)
				&& emitter.EmitLoadImmediate (1, branchTarget)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (pcOffset), true)
				&& emitDataRegisterSpills ()
				&& emitter.EmitMovImmediate (0, block->cycles + 10U)
				&& emitter.EmitBranchPlaceholder (ArmCondition::AL,
					&nonExpiredExitBranch);
			size_t expiredLabel = emitter.WordsWritten ();
			emitted = emitted
				&& emitter.EmitLoadImmediate (1, nextPC)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (pcOffset), true)
				&& emitDataRegisterSpills ()
				&& emitter.EmitMovImmediate (0, block->cycles + 12U);
			if (hasSkipDecrementBranch)
			{
				emitted = emitted && emitter.PatchBranch (skipDecrementBranch,
					expiredLabel);
			}
			emitted = emitted && emitter.PatchBranch (expiredBranch, expiredLabel)
				&& emitter.PatchBranch (nonExpiredExitBranch, emitter.WordsWritten ());
			if (!emitted) return false;
			pc = nextPC;
			++instructionCount;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			break;
		}
		if ((opcode & 0xF000U) == 0x5000U
		    && ((opcode >> 6) & 3U) == 3U
		    && ((opcode >> 3) & 7U) == 0U) // Scc Dn
		{
			unsigned condition = (opcode >> 8) & 15U;
			unsigned reg = opcode & 7U;
			static const ArmCondition BranchCondition[16] = {
				ArmCondition::AL, ArmCondition::AL,
				ArmCondition::HI, ArmCondition::LS,
				ArmCondition::CS, ArmCondition::CC,
				ArmCondition::NE, ArmCondition::EQ,
				ArmCondition::VC, ArmCondition::VS,
				ArmCondition::PL, ArmCondition::MI,
				ArmCondition::GE, ArmCondition::LT,
				ArmCondition::GT, ArmCondition::LE
			};
			bool emitted = true;
			if (condition >= 2U)
			{
				// 68k C is borrow; ARM's C condition is no-borrow.
				emitted = emitter.EmitHalfwordLoadStoreImmediate (true, 1, 0,
					static_cast<uint8_t> (statusOffset), true)
					&& emitter.EmitAndImmediate (2, 1,
						FlagNegative | FlagZero)
					&& emitter.EmitLogicalShiftLeftImmediate (2, 2, 28U, false)
					&& emitter.EmitAndImmediate (3, 1, FlagOverflow)
					&& emitter.EmitLogicalShiftLeftImmediate (3, 3, 27U, false)
					&& emitter.EmitAndImmediate (12, 1, FlagCarry)
					&& emitter.EmitEorImmediate (12, 12, FlagCarry)
					&& emitter.EmitLogicalShiftLeftImmediate (12, 12, 29U, false)
					&& emitter.EmitDataProcessingRegister (12U, 2, 2, 3, false)
					&& emitter.EmitDataProcessingRegister (12U, 2, 2, 12, false)
					&& emitter.EmitMoveToCPSRFlags (2);
			}
			// T is always true, F is always false. Other conditions use ARM's
			// conditional execution after loading the guest CCR into APSR.
			emitted = emitted && emitter.EmitMovImmediate (2, 0)
				&& (condition == 0U
					? emitter.EmitMovImmediate (2, 0xFFU)
					: condition == 1U
						? true
						: emitter.EmitMovImmediate (2, 0xFFU,
							BranchCondition[condition]))
				&& emitContextLoadStore (true, 1, 0,
					static_cast<uint16_t> (dataOffset + reg * sizeof (uint32_t)), true)
				&& emitter.EmitBitClearImmediate (1, 1, 0xFFU)
				&& emitter.EmitDataProcessingRegister (12U, 1, 1, 2, false)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (dataOffset + reg * sizeof (uint32_t)), true)
				&& emitter.EmitLoadImmediate (1, (pc + 2U) & AddressMask)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (pcOffset), true)
				&& emitDataRegisterSpills ()
				&& emitter.EmitMovImmediate (0, block->cycles + 4U);
			if (condition == 0U)
				emitted = emitted && emitter.EmitAddImmediate (0, 0, 2U);
			else if (condition >= 2U)
				emitted = emitted && emitter.EmitAddImmediate (0, 0, 2U,
					BranchCondition[condition]);
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			++instructionCount;
			dynamicCycles = true;
			pcWrittenByBranch = true;
			break;
		}
		if ((opcode & 0xF1F8U) == 0xC140U
		    || (opcode & 0xF1F8U) == 0xC148U
		    || (opcode & 0xF1F8U) == 0xC188U) // EXG Dn,Dn / An,An / Dn,An
		{
			unsigned form = opcode & 0x00F8U;
			// EXG Dn,An encodes Dn in bits 11..9 and An in bits 2..0.
			// The Dn,Dn and An,An forms are symmetric, but the mixed form
			// must not reverse those fields.
			unsigned first = form == 0x88U
				? (opcode >> 9) & 7U : opcode & 7U;
			unsigned second = form == 0x88U
				? opcode & 7U : (opcode >> 9) & 7U;
			unsigned firstOffset = form == 0x48U
				? addressOffset : dataOffset;
			unsigned secondOffset = form == 0x88U
				? addressOffset : firstOffset;
			bool emitted = emitContextLoadStore (true, 1, 0,
				static_cast<uint16_t> (firstOffset + first * sizeof (uint32_t)), true)
				&& emitContextLoadStore (true, 2, 0,
					static_cast<uint16_t> (secondOffset + second * sizeof (uint32_t)), true)
				&& emitContextLoadStore (false, 2, 0,
					static_cast<uint16_t> (firstOffset + first * sizeof (uint32_t)), true)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (secondOffset + second * sizeof (uint32_t)), true);
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += 6U;
			++instructionCount;
			continue;
		}
		if ((opcode & 0xF000U) == 0x5000U
		    && ((opcode >> 6) & 3U) == 2U
		    && (((opcode >> 3) & 7U) == 0U
			|| ((opcode >> 3) & 7U) == 1U))
		{
			unsigned reg = opcode & 7U;
			bool addressDestination = ((opcode >> 3) & 7U) == 1U;
			unsigned quick = (opcode >> 9) & 7U;
			if (quick == 0U) quick = 8U;
			bool subtract = (opcode & 0x0100U) != 0;
			ArmCondition carryCondition = subtract ? ArmCondition::CC : ArmCondition::CS;
			unsigned registerOffset = addressDestination ? addressOffset : dataOffset;
			bool emitted = emitContextLoadStore (true, 1, 0,
				static_cast<uint16_t> (registerOffset + reg * sizeof (uint32_t)), true)
				&& (subtract ? emitter.EmitSubImmediate (1, 1, quick, ArmCondition::AL, true)
					: emitter.EmitAddImmediate (1, 1, quick, ArmCondition::AL, true))
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (registerOffset + reg * sizeof (uint32_t)), true);
			if (emitted && !addressDestination)
			{
				emitted = emitter.EmitHalfwordLoadStoreImmediate (true, 2, 0,
					static_cast<uint8_t> (statusOffset), true)
				&& emitter.EmitBitClearImmediate (2, 2,
					ConditionMask | FlagExtend)
				&& emitter.EmitOrImmediate (2, 2, FlagNegative, ArmCondition::MI)
				&& emitter.EmitOrImmediate (2, 2, FlagZero, ArmCondition::EQ)
				&& emitter.EmitOrImmediate (2, 2, FlagOverflow, ArmCondition::VS)
				&& emitter.EmitOrImmediate (2, 2, FlagCarry | FlagExtend, carryCondition)
				&& emitter.EmitHalfwordLoadStoreImmediate (false, 2, 0,
					static_cast<uint8_t> (statusOffset), true);
			}
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += addressDestination ? 8U : 4U;
			++instructionCount;
			continue;
		}
		if ((opcode & 0xF000U) == 0x2000U
		    && ((opcode >> 6) & 7U) == 1U
		    && ((opcode >> 3) & 7U) <= 1U) // MOVEA.L Dm/Am,An
		{
			unsigned destination = (opcode >> 9) & 7U;
			unsigned source = opcode & 7U;
			unsigned sourceMode = (opcode >> 3) & 7U;
			unsigned sourceOffset = sourceMode == 0U ? dataOffset : addressOffset;
			bool emitted = emitContextLoadStore (true, 1, 0,
				static_cast<uint16_t> (sourceOffset + source * sizeof (uint32_t)), true)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (addressOffset + destination * sizeof (uint32_t)), true);
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += 4U;
			++instructionCount;
			continue;
		}
		if ((opcode & 0xF000U) == 0x2000U
		    && ((opcode >> 6) & 7U) == 0U
		    && ((opcode >> 3) & 7U) <= 1U) // MOVE.L Dm/Am,Dn
		{
			unsigned destination = (opcode >> 9) & 7U;
			unsigned source = opcode & 7U;
			unsigned sourceMode = (opcode >> 3) & 7U;
			unsigned sourceOffset = sourceMode == 0U ? dataOffset : addressOffset;
			bool emitted = emitContextLoadStore (true, 1, 0,
				static_cast<uint16_t> (sourceOffset + source * sizeof (uint32_t)), true)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (dataOffset + destination * sizeof (uint32_t)), true)
				&& emitter.EmitHalfwordLoadStoreImmediate (true, 2, 0,
					static_cast<uint8_t> (statusOffset), true)
				&& emitter.EmitBitClearImmediate (2, 2, ConditionMask)
				&& emitter.EmitCompareImmediate (1, 0)
				&& emitter.EmitOrImmediate (2, 2, FlagNegative, ArmCondition::MI)
				&& emitter.EmitOrImmediate (2, 2, FlagZero, ArmCondition::EQ)
				&& emitter.EmitHalfwordLoadStoreImmediate (false, 2, 0,
					static_cast<uint8_t> (statusOffset), true);
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += 4U;
			++instructionCount;
			continue;
		}
		if ((opcode & 0xFF38U) == 0x4A00U
		    && ((opcode >> 3) & 7U) == 0U) // TST.B/W/L Dn
		{
			unsigned reg = opcode & 7U;
			unsigned size = (opcode >> 6) & 3U;
			uint32_t mask = size == 0U ? 0xFFU
				: size == 1U ? 0xFFFFU : 0xFFFFFFFFU;
			// Size 3 is reserved on the 68000 family. Keep it out of the
			// translator rather than accidentally treating it as a long test.
			if (size == 3U) break;
			bool emitted = emitContextLoadStore (true, 1, 0,
				static_cast<uint16_t> (dataOffset + reg * sizeof (uint32_t)), true)
				&& (mask == 0xFFFFFFFFU
					? emitter.EmitCompareImmediate (1, 0)
					: (emitter.EmitLoadImmediate (2, mask)
						&& emitter.EmitDataProcessingRegister (0U, 1U, 1U, 2U, false)
						&& emitter.EmitLogicalShiftLeftImmediate (1, 1,
							size == 0U ? 24U : 16U, true)))
				&& emitter.EmitHalfwordLoadStoreImmediate (true, 2, 0,
					static_cast<uint8_t> (statusOffset), true)
				&& emitter.EmitBitClearImmediate (2, 2, ConditionMask)
				&& emitter.EmitOrImmediate (2, 2, FlagNegative, ArmCondition::MI)
				&& emitter.EmitOrImmediate (2, 2, FlagZero, ArmCondition::EQ)
				&& emitter.EmitHalfwordLoadStoreImmediate (false, 2, 0,
					static_cast<uint8_t> (statusOffset), true);
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += 4U;
			++instructionCount;
			continue;
		}
		if ((opcode & 0xF000U) == 0x6000U)
		{
			unsigned condition = (opcode >> 8) & 15U;
			if (condition == 0U || condition == 1U
			    || (condition >= 2U && condition <= 15U))
			{
				unsigned displacementByte = opcode & 0xFFU;
				int32_t displacement = static_cast<int8_t> (displacementByte);
				uint32_t targetBase = (pc + 2U) & AddressMask;
				uint32_t nextPC = targetBase;
				if (displacementByte == 0U)
				{
					displacement = static_cast<int16_t> (
						m_Bus.Read16 (targetBase));
					nextPC = (targetBase + 2U) & AddressMask;
				}
				else if (displacementByte == 0xFFU)
				{
					displacement = static_cast<int32_t> (
						m_Bus.Read32 (targetBase));
					nextPC = (targetBase + 4U) & AddressMask;
				}
				uint32_t branchTarget = (targetBase + displacement) & AddressMask;
				bool emitted;
				if (condition == 0U) // BRA
				{
					emitted = emitter.EmitLoadImmediate (1, branchTarget)
						&& emitContextLoadStore (false, 1, 0,
							static_cast<uint16_t> (pcOffset), true);
					block->cycles += 10U;
				}
				else if (condition == 1U) // BSR pushes runtime stack, then exits
				{
					uint32_t helper = static_cast<uint32_t> (
						reinterpret_cast<uintptr_t> (
							&M68KCPU::JitBranchToSubroutine));
					emitted = emitter.EmitLoadImmediate (0,
						static_cast<uint32_t> (reinterpret_cast<uintptr_t> (this)))
						&& emitter.EmitLoadImmediate (1, nextPC)
						&& emitter.EmitLoadImmediate (2, branchTarget)
						&& emitter.EmitLoadImmediate (12, helper)
						&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
						&& emitter.EmitBranchLinkExchange (12)
						&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14));
					block->cycles += 18U;
					pc = nextPC;
					pcWrittenByBranch = true;
				}
				else
				{
					// Evaluate the 68k condition directly from its CCR bits. Most
					// branches need only one or two flags; do not remap all four
					// through ARM's CPSR (where C also has the opposite polarity).
					ArmCondition take = (condition & 1U)
						? ArmCondition::NE : ArmCondition::EQ;
					emitted = emitter.EmitHalfwordLoadStoreImmediate (true, 1, 0,
						static_cast<uint8_t> (statusOffset), true);
					if (condition <= 11U)
					{
						static const uint16_t TestMask[12] = {
							0U, 0U, FlagCarry | FlagZero, FlagCarry | FlagZero,
							FlagCarry, FlagCarry, FlagZero, FlagZero,
							FlagOverflow, FlagOverflow,
							FlagNegative, FlagNegative
						};
					emitted = emitted && emitter.EmitTestImmediate (1,
						TestMask[condition]);
					}
					else
					{
						// Align N with V, then test N xor V for GE/LT.
						emitted = emitted
							&& emitter.EmitAndImmediate (2, 1, FlagNegative)
							&& emitter.EmitLogicalShiftRightImmediate (2, 2, 2U)
							&& emitter.EmitAndImmediate (3, 1, FlagOverflow)
							&& emitter.EmitDataProcessingRegister (1U, 2, 2, 3, true);
						if (condition >= 14U)
						{
							// GT/LE additionally include Z in the same zero test.
							emitted = emitted
								&& emitter.EmitAndImmediate (3, 1, FlagZero)
								&& emitter.EmitDataProcessingRegister (12U,
									2, 2, 3, true);
						}
					}
					emitted = emitted && emitter.EmitLoadImmediate (1, nextPC)
						&& emitContextLoadStore (false, 1, 0,
							static_cast<uint16_t> (pcOffset), true)
						&& emitter.EmitLoadImmediate (1, branchTarget, take)
						&& emitter.EmitLoadStoreImmediate (false, 1, 0,
							static_cast<uint16_t> (pcOffset), true, take)
						&& emitDataRegisterSpills ()
						&& emitter.EmitMovImmediate (0,
							block->cycles + 8U)
						&& emitter.EmitAddImmediate (0, 0, 2U,
							take, false);
					block->cycles += 8U;
					dynamicCycles = true;
				}
				if (!emitted) return false;
				if (condition == 1U)
				{
					++instructionCount;
					break;
				}
				pc = nextPC;
				++instructionCount;
				pcWrittenByBranch = true;
				break; // branches terminate a translated block
			}
		}
		unsigned group = opcode >> 12;
		unsigned opmode = (opcode >> 6) & 7U;
		unsigned eaMode = (opcode >> 3) & 7U;
		unsigned eaReg = opcode & 7U;
		unsigned dataReg = (opcode >> 9) & 7U;
		if (group == 11U && opmode == 7U && eaMode == 0U)
		{
			// CMPA.L Dm,An is a common register-only compare in system code.
			bool emitted = emitContextLoadStore (true, 1, 0,
				static_cast<uint16_t> (addressOffset
					+ dataReg * sizeof (uint32_t)), true)
				&& emitContextLoadStore (true, 2, 0,
					static_cast<uint16_t> (dataOffset
						+ eaReg * sizeof (uint32_t)), true)
				&& emitter.EmitDataProcessingRegister (2U, 1U, 1U, 2U, true)
				&& emitter.EmitHalfwordLoadStoreImmediate (true, 3, 0,
					static_cast<uint8_t> (statusOffset), true)
				&& emitter.EmitBitClearImmediate (3, 3, ConditionMask)
				&& emitter.EmitMoveFromCPSR (2)
				&& emitter.EmitOrImmediate (3, 3, FlagNegative, ArmCondition::MI)
				&& emitter.EmitOrImmediate (3, 3, FlagZero, ArmCondition::EQ)
				&& emitter.EmitOrImmediate (3, 3, FlagOverflow, ArmCondition::VS)
				// 68k C is borrow; ARM C after SUB means no borrow.
				&& emitter.EmitOrImmediate (3, 3, FlagCarry, ArmCondition::CC)
				&& emitter.EmitHalfwordLoadStoreImmediate (false, 3, 0,
					static_cast<uint8_t> (statusOffset), true);
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += 4U;
			++instructionCount;
			continue;
		}
		if ((opcode & 0xFFC0U) == 0x4C00U && eaMode == 0U)
		{
			uint16_t extension = m_Bus.Read16 ((pc + 2U) & AddressMask);
			if ((extension & 0x83F8U) != 0U) break;
			unsigned lowReg = (extension >> 12) & 7U;
			bool isSigned = (extension & 0x0800U) != 0U;
			bool result64 = (extension & 0x0400U) != 0U;
			unsigned highReg = extension & 7U;
			// The architecture leaves a 64-bit result with identical high/low
			// registers undefined; let the interpreter retain that behavior.
			if (result64 && highReg == lowReg) break;
			bool emitted = emitContextLoadStore (true, 1, 0,
				static_cast<uint16_t> (dataOffset
					+ lowReg * sizeof (uint32_t)), true)
				&& emitContextLoadStore (true, 2, 0,
					static_cast<uint16_t> (dataOffset
						+ eaReg * sizeof (uint32_t)), true)
				&& emitter.EmitLongMultiply (3, 12, 1, 2,
					isSigned, result64)
				&& emitContextLoadStore (false, 3, 0,
					static_cast<uint16_t> (dataOffset
						+ lowReg * sizeof (uint32_t)), true);
			if (emitted && result64)
			{
				emitted = emitContextLoadStore (false, 12, 0,
					static_cast<uint16_t> (dataOffset
						+ highReg * sizeof (uint32_t)), true);
			}
			if (!emitted) return false;
			if (!result64)
			{
				// For a 32-bit result, N/Z come from the low word and V records
				// whether the discarded high word exceeds the signed/unsigned
				// result range. C is always cleared; X is preserved.
				emitted = emitter.EmitCompareImmediate (3, 0)
					&& emitter.EmitMoveFromCPSR (2)
					&& emitter.EmitHalfwordLoadStoreImmediate (true, 1, 0,
						static_cast<uint8_t> (statusOffset), true)
					&& emitter.EmitBitClearImmediate (1, 1, ConditionMask)
					&& emitter.EmitOrImmediate (1, 1, FlagNegative, ArmCondition::MI)
					&& emitter.EmitOrImmediate (1, 1, FlagZero, ArmCondition::EQ);
				if (emitted && isSigned)
				{
					emitted = emitter.EmitArithmeticShiftRightImmediate (2, 3, 31U)
						&& emitter.EmitDataProcessingRegister (10U, 0, 12, 2, true);
				}
			else if (emitted)
			{
				emitted = emitter.EmitCompareImmediate (12, 0);
			}
			if (emitted)
			{
				emitted = emitter.EmitOrImmediate (1, 1, FlagOverflow,
					ArmCondition::NE)
					&& emitter.EmitHalfwordLoadStoreImmediate (false, 1, 0,
						static_cast<uint8_t> (statusOffset), true);
			}
			}
			else
			{
				// ARM's long-multiply S form supplies N/Z for the 64-bit product.
				emitted = emitter.EmitHalfwordLoadStoreImmediate (true, 1, 0,
					static_cast<uint8_t> (statusOffset), true)
					&& emitter.EmitBitClearImmediate (1, 1, ConditionMask)
					&& emitter.EmitMoveFromCPSR (2)
					&& emitter.EmitOrImmediate (1, 1, FlagNegative, ArmCondition::MI)
					&& emitter.EmitOrImmediate (1, 1, FlagZero, ArmCondition::EQ)
					&& emitter.EmitHalfwordLoadStoreImmediate (false, 1, 0,
						static_cast<uint8_t> (statusOffset), true);
			}
			if (!emitted) return false;
			pc = (pc + 4U) & AddressMask;
			block->cycles += 40U;
			++instructionCount;
			continue;
		}
		if (group == 12U && (opmode == 3U || opmode == 7U)
		    && eaMode == 0U) // MULU.W/MULS.W Dm,Dn
		{
			bool isSigned = opmode == 7U;
			bool emitted = emitContextLoadStore (true, 1, 0,
				static_cast<uint16_t> (dataOffset
					+ dataReg * sizeof (uint32_t)), true)
				&& emitContextLoadStore (true, 2, 0,
					static_cast<uint16_t> (dataOffset
						+ eaReg * sizeof (uint32_t)), true)
				&& emitter.EmitLogicalShiftLeftImmediate (1, 1, 16U, false)
				&& (isSigned
					? emitter.EmitArithmeticShiftRightImmediate (1, 1, 16U)
					: emitter.EmitLogicalShiftRightImmediate (1, 1, 16U))
				&& emitter.EmitLogicalShiftLeftImmediate (2, 2, 16U, false)
				&& (isSigned
					? emitter.EmitArithmeticShiftRightImmediate (2, 2, 16U)
					: emitter.EmitLogicalShiftRightImmediate (2, 2, 16U))
				&& emitter.EmitMultiply (3, 1, 2, true)
				&& emitContextLoadStore (false, 3, 0,
					static_cast<uint16_t> (dataOffset
						+ dataReg * sizeof (uint32_t)), true)
				&& emitter.EmitHalfwordLoadStoreImmediate (true, 1, 0,
					static_cast<uint8_t> (statusOffset), true)
				&& emitter.EmitBitClearImmediate (1, 1, ConditionMask)
				&& emitter.EmitMoveFromCPSR (2)
				&& emitter.EmitOrImmediate (1, 1, FlagNegative, ArmCondition::MI)
				&& emitter.EmitOrImmediate (1, 1, FlagZero, ArmCondition::EQ)
				&& emitter.EmitHalfwordLoadStoreImmediate (false, 1, 0,
					static_cast<uint8_t> (statusOffset), true);
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += 70U;
			++instructionCount;
			continue;
		}
		if ((group == 9U || group == 13U) && opmode == 7U && eaMode <= 1U)
		{
			// ADDA.L/SUBA.L Dm/Am,An. Address arithmetic preserves all CCR bits.
			unsigned sourceOffset = eaMode == 0U ? dataOffset : addressOffset;
			bool emitted = emitContextLoadStore (true, 1, 0,
				static_cast<uint16_t> (addressOffset + dataReg * sizeof (uint32_t)), true)
				&& emitContextLoadStore (true, 2, 0,
					static_cast<uint16_t> (sourceOffset + eaReg * sizeof (uint32_t)), true)
				&& emitter.EmitDataProcessingRegister (group == 13U ? 4U : 2U,
					1U, 1U, 2U, false)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (addressOffset + dataReg * sizeof (uint32_t)), true);
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += 8U;
			++instructionCount;
			continue;
		}
		if (group == 0U && ((opcode >> 6) & 3U) == 2U && eaMode == 0U)
		{
			// Immediate long arithmetic/logic to Dn. The extension fetch is a
			// compile-time read; version guards invalidate this block if ROM/RAM
			// containing either opcode or immediate data changes.
			unsigned operation = (opcode >> 8) & 15U;
			bool compare = operation == 12U;
			bool arithmetic = operation == 4U || operation == 6U || compare;
			bool validImmediate = operation == 0U || operation == 2U
				|| operation == 4U || operation == 6U || operation == 10U || compare;
			if (validImmediate)
			{
				unsigned reg = opcode & 7U;
				uint32_t immediate = m_Bus.Read32 ((pc + 2U) & AddressMask);
				unsigned armOpcode = operation == 0U ? 12U
					: operation == 2U ? 0U
					: operation == 4U || compare ? 2U
					: operation == 6U ? 4U : 1U;
				bool emitted = emitContextLoadStore (true, 1, 0,
					static_cast<uint16_t> (dataOffset + reg * sizeof (uint32_t)), true)
					&& emitter.EmitLoadImmediate (2, immediate)
					&& emitter.EmitDataProcessingRegister (armOpcode,
						compare ? 0U : 1U, 1U, 2U, true);
				if (!emitted) return false;
				if (!compare && !emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (dataOffset + reg * sizeof (uint32_t)), true))
				{
					return false;
				}
			if (!emitter.EmitHalfwordLoadStoreImmediate (true, 3, 0,
					static_cast<uint8_t> (statusOffset), true)
				|| !emitter.EmitBitClearImmediate (3, 3,
					ConditionMask | (arithmetic && !compare ? FlagExtend : 0U))
				|| !emitter.EmitMoveFromCPSR (2)
				|| !emitter.EmitOrImmediate (3, 3, FlagNegative, ArmCondition::MI)
				|| !emitter.EmitOrImmediate (3, 3, FlagZero, ArmCondition::EQ))
				{
					return false;
				}
				if (arithmetic
				    && (!emitter.EmitOrImmediate (3, 3, FlagOverflow, ArmCondition::VS)
					|| !emitter.EmitOrImmediate (3, 3, compare ? FlagCarry
						: FlagCarry | FlagExtend,
						(operation == 4U || compare)
							? ArmCondition::CC : ArmCondition::CS)))
				{
					return false;
				}
				if (!emitter.EmitHalfwordLoadStoreImmediate (false, 3, 0,
					static_cast<uint8_t> (statusOffset), true))
				{
					return false;
				}
				pc = (pc + 6U) & AddressMask;
				block->cycles += compare ? 14U : 16U;
				++instructionCount;
				continue;
			}
		}
		if (group == 2U && eaMode == 7U && eaReg == 4U
		    && ((opcode >> 6) & 7U) <= 1U)
		{
			// MOVE.L #imm,Dn/An. MOVEA leaves the condition codes untouched.
			unsigned destinationMode = (opcode >> 6) & 7U;
			unsigned destinationReg = (opcode >> 9) & 7U;
			uint32_t immediate = m_Bus.Read32 ((pc + 2U) & AddressMask);
			unsigned destinationOffset = destinationMode == 0U
				? dataOffset : addressOffset;
			bool emitted = emitter.EmitLoadImmediate (1, immediate)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (destinationOffset
						+ destinationReg * sizeof (uint32_t)), true);
			if (emitted && destinationMode == 0U)
			{
				emitted = emitter.EmitHalfwordLoadStoreImmediate (true, 2, 0,
					static_cast<uint8_t> (statusOffset), true)
					&& emitter.EmitBitClearImmediate (2, 2, ConditionMask)
					&& emitter.EmitCompareImmediate (1, 0)
					&& emitter.EmitOrImmediate (2, 2, FlagNegative, ArmCondition::MI)
					&& emitter.EmitOrImmediate (2, 2, FlagZero, ArmCondition::EQ)
					&& emitter.EmitHalfwordLoadStoreImmediate (false, 2, 0,
						static_cast<uint8_t> (statusOffset), true);
			}
			if (!emitted) return false;
			pc = (pc + 6U) & AddressMask;
			block->cycles += 12U;
			++instructionCount;
			continue;
		}
		if ((opcode & 0xFFF8U) == 0x4280U) // CLR.L Dn
		{
			unsigned reg = opcode & 7U;
			bool emitted = emitter.EmitMovImmediate (1, 0)
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (dataOffset + reg * sizeof (uint32_t)), true)
				&& emitter.EmitHalfwordLoadStoreImmediate (true, 2, 0,
					static_cast<uint8_t> (statusOffset), true)
				&& emitter.EmitBitClearImmediate (2, 2, ConditionMask)
				&& emitter.EmitOrImmediate (2, 2, FlagZero)
				&& emitter.EmitHalfwordLoadStoreImmediate (false, 2, 0,
					static_cast<uint8_t> (statusOffset), true);
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += 6U;
			++instructionCount;
			continue;
		}
		unsigned unaryOperation = opcode >> 8;
		unsigned unaryMode = (opcode >> 3) & 7U;
		unsigned unarySizeCode = (opcode >> 6) & 3U;
		if (instructionCount == 0U
		    && unarySizeCode < 3U
			&& (unaryOperation == 0x40U || unaryOperation == 0x42U
				|| unaryOperation == 0x44U
			|| unaryOperation == 0x46U || unaryOperation == 0x4AU)
		    && IsDataAlterableEA (unaryMode, opcode & 7U)
		    && (opcode & 0xFFF8U) != 0x4280U)
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitUnaryDataRegister));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U
		    && (((opcode & 0xFFF8U) == 0x4880U
			|| (opcode & 0xFFF8U) == 0x48C0U
			|| (opcode & 0xFFF8U) == 0x49C0U)))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitExtendDataRegister));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U
		    && ((opcode & 0xFFF8U) == 0x4E50U
			|| (opcode & 0xFFF8U) == 0x4E58U))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitLinkUnlink));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && opcode == 0x4E72U)
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitStop));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if (instructionCount == 0U && (opcode & 0xFFC0U) == 0x4840U
		    && (((opcode >> 3) & 7U) >= 2U)
		    && (((opcode >> 3) & 7U) != 3U)
		    && (((opcode >> 3) & 7U) != 4U)
		    && ((((opcode >> 3) & 7U) != 7U)
			|| ((opcode & 7U) <= 3U)))
		{
			uint32_t helper = static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (&M68KCPU::JitPushEffectiveAddress));
			bool emitted = emitter.EmitLoadImmediate (0, static_cast<uint32_t> (
				reinterpret_cast<uintptr_t> (this)))
				&& emitter.EmitLoadImmediate (12, helper)
				&& emitter.EmitPushRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitBranchLinkExchange (12)
				&& emitter.EmitMoveRegister (1, 0)
				&& emitter.EmitPopRegisters ((1U << 0) | (1U << 14))
				&& emitter.EmitMoveRegister (0, 1);
			if (!emitted) return false;
			block->cycles = 0U;
			helperInstruction = true;
			pcWrittenByBranch = true;
			dynamicCycles = true;
			instructionCount = 1U;
			break;
		}
		if ((opcode & 0xFFF8U) == 0x4480U) // NEG.L Dn (shadowed by unary helper)
		{
			unsigned reg = opcode & 7U;
			bool emitted = emitContextLoadStore (true, 1, 0,
				static_cast<uint16_t> (dataOffset + reg * sizeof (uint32_t)), true)
				&& emitter.EmitMovImmediate (2, 0)
				&& emitter.EmitDataProcessingRegister (3, 1, 1, 2, true) // RSB.S 0 - Dn
				&& emitContextLoadStore (false, 1, 0,
					static_cast<uint16_t> (dataOffset + reg * sizeof (uint32_t)), true)
				&& emitter.EmitHalfwordLoadStoreImmediate (true, 3, 0,
					static_cast<uint8_t> (statusOffset), true)
				&& emitter.EmitBitClearImmediate (3, 3, ConditionMask | FlagExtend)
				&& emitter.EmitMoveFromCPSR (2)
				&& emitter.EmitOrImmediate (3, 3, FlagNegative, ArmCondition::MI)
				&& emitter.EmitOrImmediate (3, 3, FlagZero, ArmCondition::EQ)
				&& emitter.EmitOrImmediate (3, 3, FlagOverflow, ArmCondition::VS)
				&& emitter.EmitOrImmediate (3, 3, FlagCarry | FlagExtend, ArmCondition::CC)
				&& emitter.EmitHalfwordLoadStoreImmediate (false, 3, 0,
					static_cast<uint8_t> (statusOffset), true);
			if (!emitted) return false;
			pc = (pc + 2U) & AddressMask;
			block->cycles += 6U;
			++instructionCount;
			continue;
		}
		// Translate the common register-only long arithmetic/logic forms. They
		// are frequent in Kickstart's memory and ROM scans and need no bus-side
		// effective-address callbacks, so a block can execute them directly.
		unsigned sourceReg = eaReg;
		unsigned destinationReg = dataReg;
		unsigned armOpcode = 0;
		bool arithmetic = false, compare = false, valid = false;
		if (eaMode == 0U && opmode == 2U
		    && (group == 8U || group == 9U || group == 11U
			|| group == 12U || group == 13U))
		{
			valid = true;
			if (group == 8U) armOpcode = 12U;       // OR.L Dm,Dn
			else if (group == 9U) { armOpcode = 2U; arithmetic = true; } // SUB.L
			else if (group == 11U) { armOpcode = 10U; compare = true; } // CMP.L
			else if (group == 12U) armOpcode = 0U;  // AND.L
			else { armOpcode = 4U; arithmetic = true; } // ADD.L
		}
		else if (eaMode == 0U && group == 11U && opmode == 6U)
		{
			// EOR.L Dn,Dm has the Dn field as its source and low bits as dest.
			sourceReg = dataReg;
			destinationReg = eaReg;
			armOpcode = 1U;
			valid = true;
		}
		if (valid)
		{
			bool emitted = emitContextLoadStore (true, 1, 0,
				static_cast<uint16_t> (dataOffset + destinationReg * sizeof (uint32_t)), true)
				&& emitContextLoadStore (true, 2, 0,
					static_cast<uint16_t> (dataOffset + sourceReg * sizeof (uint32_t)), true)
				&& emitter.EmitDataProcessingRegister (armOpcode,
					compare ? 0U : 1U, 1U, 2U, true);
			if (!emitted) return false;
			if (!compare && !emitContextLoadStore (false, 1, 0,
				static_cast<uint16_t> (dataOffset + destinationReg * sizeof (uint32_t)), true))
			{
				return false;
			}
			unsigned clearFlags = ConditionMask | (arithmetic ? FlagExtend : 0U);
			if (!emitter.EmitHalfwordLoadStoreImmediate (true, 3, 0,
				static_cast<uint8_t> (statusOffset), true)
				|| !emitter.EmitBitClearImmediate (3, 3, clearFlags)
				|| !emitter.EmitMoveFromCPSR (2)
				|| !emitter.EmitOrImmediate (3, 3, FlagNegative, ArmCondition::MI)
				|| !emitter.EmitOrImmediate (3, 3, FlagZero, ArmCondition::EQ))
			{
				return false;
			}
			if (arithmetic || compare)
			{
				ArmCondition carry = (group == 9U || group == 11U)
					? ArmCondition::CC : ArmCondition::CS;
				if (!emitter.EmitOrImmediate (3, 3, FlagOverflow, ArmCondition::VS)
				    || !emitter.EmitOrImmediate (3, 3,
					arithmetic ? FlagCarry | FlagExtend : FlagCarry, carry))
				{
					return false;
				}
			}
			if (!emitter.EmitHalfwordLoadStoreImmediate (false, 3, 0,
				static_cast<uint8_t> (statusOffset), true))
			{
				return false;
			}
			pc = (pc + 2U) & AddressMask;
			block->cycles += compare ? 6U : 8U;
			++instructionCount;
			continue;
		}
		break;
	}
	if (instructionCount == 0U)
	{
		block->codeVersion = m_Bus.CodeVersion (block->startPC);
		block->endCodeVersion = m_Bus.CodeVersion (block->endPC);
		block->mapVersion = m_Bus.MapVersion ();
		return false;
	}
	if ((!pcWrittenByBranch
	     && (!emitter.EmitLoadImmediate (1, pc)
		 || !emitContextLoadStore (false, 1, 0,
			static_cast<uint16_t> (pcOffset), true)))
	    || (!dynamicCycles
		&& (!emitDataRegisterSpills ()
		    || !emitter.EmitLoadImmediate (0, block->cycles)))
		|| (dataRegisterMask != 0U
		&& !emitter.EmitPopRegisters (
			static_cast<uint16_t> (dataRegisterMask) << 4))
	    || !emitter.EmitBranchExchange (14U)) // return through LR to RunJitBlock
	{
		return false;
	}
	unsigned bodyWords = static_cast<unsigned> (emitter.WordsWritten ());
	unsigned prologueWords = 0U;
	if (dataRegisterMask != 0U)
	{
		prologueWords = 1U;
		for (unsigned guestReg = 0; guestReg < 8U; ++guestReg)
			if (dataRegisterPreloadMask & (1U << guestReg)) ++prologueWords;
		if (bodyWords + prologueWords > JitCodeWords) return false;
		memmove (block->code + prologueWords, block->code,
			bodyWords * sizeof (uint32_t));
		Armv6JitEmitter prologue (block->code, prologueWords);
		uint16_t hostRegisterMask = static_cast<uint16_t> (dataRegisterMask) << 4;
		if (!prologue.EmitPushRegisters (hostRegisterMask)) return false;
		for (unsigned guestReg = 0; guestReg < 8U; ++guestReg)
		{
			if ((dataRegisterPreloadMask & (1U << guestReg)) == 0U) continue;
			if (!prologue.EmitLoadStoreImmediate (true, 4U + guestReg, 0,
				static_cast<uint16_t> (dataOffset
					+ guestReg * sizeof (uint32_t)), true)) return false;
		}
		if (prologue.WordsWritten () != prologueWords) return false;
	}
	block->words = bodyWords + prologueWords;
	block->instructions = instructionCount;
	block->helperInstruction = helperInstruction;
	block->endPC = (pc - 1U) & AddressMask;
	// Helper translations leave the compiler's cursor at the opcode because
	// the C helper advances the live guest PC at runtime. Still validate the
	// next page too: helper instructions can contain extension words across a
	// code-page boundary. The conservative 32-byte window covers 68060 encodings.
	block->validationEndPC = block->helperInstruction
		? (block->startPC + 31U) & AddressMask : block->endPC;
	block->codeVersion = m_Bus.CodeVersion (block->startPC);
	block->endCodeVersion = m_Bus.CodeVersion (block->validationEndPC);
	block->mapVersion = m_Bus.MapVersion ();
	block->valid = true;
	Armv6JitPublish (block->code, block->words * sizeof (uint32_t));
	return true;
}

unsigned M68KCPU::RunJitBlock (JitBlock *block)
{
#if defined(__arm__) && !defined(__aarch64__)
	// Private callers pass only a successfully compiled, validated direct block.
	typedef unsigned (*JitFunction) (M68KCPU *);
	JitFunction function = reinterpret_cast<JitFunction> (block->code);
	m_ActiveJitStartPC = block->startPC;
	m_ActiveJitEndPC = block->endPC;
	m_ActiveJitCodeAddress = static_cast<uint32_t> (
		reinterpret_cast<uintptr_t> (block->code));
	m_ActiveJitInstructionCount = block->instructions;
	AccountJitBlockExecution (*block);
	m_ActiveJitBlock = true;
	unsigned cycles = function (this);
	uint32_t fallthroughPC = (block->endPC + 1U) & AddressMask;
	bool selfLoop = !block->helperInstruction && m_PC == block->startPC;
	// Fault traces are diagnostic only; writing them on the hot path costs
	// noticeable time on ARM1176. Keep exact execution counters and active-block
	// fault metadata, but sample ordinary direct-block transitions at 1/256.
	bool traceSample;
#if AMIGA_JIT_FULL_TRACE
	traceSample = true;
#else
	traceSample = (m_JitTraceSampleCounter++ & 0xFFU) == 0U;
#endif
	m_LastStepWasJitSelfLoop = selfLoop;
	if (traceSample && !block->helperInstruction
	    && m_PC != fallthroughPC && !selfLoop)
		RecordJitTransition (block->startPC, fallthroughPC, m_PC,
			block->terminalOpcode);
	else if (traceSample && block->helperInstruction
		 && IsJitControlFlowOpcode (block->terminalOpcode))
		RecordJitTransition (block->startPC, 0xFFFFFFFFU, m_PC,
			block->terminalOpcode);
	m_ActiveJitBlock = false;
	// Keep trace semantics consistent with interpreter entries: opcode is the
	// actual guest word at the block entry, not the number of operations in it.
	// Branch-to-self loops retain their existing 1-in-256 sample rate.
	if (selfLoop)
		traceSample = (++m_JitSelfLoopTraceCounter & 0xFFU) == 0U;
	if (traceSample)
		RecordTrace (block->startPC, m_PC, block->startOpcode, 1U);
	return cycles;
#else
	(void) block;
	return 0;
#endif
}

unsigned M68KCPU::TryRunJitBlock ()
{
#if defined(__arm__) && !defined(__aarch64__) && !defined(AMIGA_DISABLE_JIT)
	// The fixed executable code arena is validated once in the constructor.
	// Do not repeat linker-bound checks for every direct block entry.
	if (!m_JitCodeArenaExecutable) return 0U;
	// Keep Kickstart ROM on the interpreter until ROM translation has been
	// validated independently. System ROM currently dominates early execution,
	// and the direct-block trial regressed badly on the live Zero.
	if (m_PC >= 0x00F80000U) return 0U;
	// Kickstart is mirrored at address zero until the overlay is removed. These
	// low addresses look like RAM numerically, so explicitly keep the live ROM
	// mapping on the architectural interpreter as well as the high ROM range.
	// Slow RAM remains on the interpreter until instruction parity is proven.
	if (m_Bus.KickstartOverlay () && m_PC < 0x00080000U) return 0U;
	if (m_PC >= 0x00C00000U && m_PC < 0x00C80000U) return 0U;
	// Hash aligned PCs into two-way sets. This bounds lookup to two tagged
	// candidates and avoids a 32-slot scan plus LRU array shift on every block.
	// Full PC and bus-version checks still protect self-modifying code and map
	// changes; second ways limit conflict churn in nearby hot code.
	unsigned set = ((m_PC >> 1) ^ (m_PC >> 9) ^ (m_PC >> 17))
		& (JitBlockSetCount - 1U);
	unsigned firstSlot = set * 2U;
	unsigned compileSlot = JitBlockCount;
	uint32_t mapVersion = m_Bus.MapVersion ();
	for (unsigned way = 0; way < 2U; ++way)
	{
		unsigned slot = firstSlot + way;
		JitBlock &block = m_JitBlocks[slot];
		if (block.checked && block.startPC == m_PC)
		{
			if (block.mapVersion == mapVersion
			    && block.codeVersion == m_Bus.CodeVersion (block.startPC)
			    && block.endCodeVersion == m_Bus.CodeVersion (
				block.validationEndPC))
			{
				m_JitSetVictim[set] = static_cast<uint8_t> (way ^ 1U);
				// Keep helper trampolines on the interpreter. This trial exercises
				// only blocks whose guest instructions are emitted directly as ARM.
				return block.valid && !block.helperInstruction
					? RunJitBlock (&block) : 0U;
			}
			compileSlot = slot;
			break;
		}
		if (!block.checked && compileSlot == JitBlockCount)
			compileSlot = slot;
	}
	if (compileSlot == JitBlockCount)
		compileSlot = firstSlot + m_JitSetVictim[set];
	unsigned way = compileSlot - firstSlot;
	m_JitSetVictim[set] = static_cast<uint8_t> (way ^ 1U);
	JitBlock &block = m_JitBlocks[compileSlot];
	bool compiled = CompileJitBlock (&block);
	if (compiled && !block.helperInstruction) return RunJitBlock (&block);
#endif
	return 0;
}

unsigned M68KCPU::Step ()
{
	bool previousJitSelfLoop = m_LastStepWasJitSelfLoop;
	m_LastStepWasJitSelfLoop = false;
	const uint64_t traceSampleMask =
		(1ULL << AMIGA_TRACE_SAMPLE_SHIFT) - 1U;
	bool traceSample = (m_InstructionCount & traceSampleMask) == 0U;
	unsigned interruptMask = (m_SR >> 8) & 7U;
	// ECS/Agnus in this machine can only assert levels 0 through 6. Level 7
	// bypasses the SR mask on a 68k, so at mask 7 no chipset interrupt can be
	// accepted; avoid the bus virtual call on this common supervisor path.
	unsigned interruptLevel = interruptMask == 7U
		? 0U : m_Bus.InterruptLevel ();
	bool interruptPending = interruptLevel != 0U
		&& (interruptLevel == 7U || interruptLevel > interruptMask);
	// Keep exact one-time transfer snapshots even though the rolling trace is
	// sampled. These rare edge checks are cheap; per-instruction register copies
	// are not.
	if (m_LastInstructionPCValid)
	{
		uint32_t previousPC = m_LastInstructionPC;
		if (!m_FirstLowPCTransferCaptured && previousPC >= 0x00F00000U
		    && m_PC < 0x00001000U
		    && (m_LastFetchedOpcode & 0xFFC0U) != 0x4E80U
		    && (m_LastFetchedOpcode & 0xFFC0U) != 0x4EC0U
		    && m_LastFetchedOpcode != 0x4E73U
		    && m_LastFetchedOpcode != 0x4E75U)
		{
			m_FirstLowPCTransfer = {};
			m_FirstLowPCTransfer.pc = previousPC;
			m_FirstLowPCTransfer.nextPC = m_PC;
			m_FirstLowPCTransfer.opcode = m_LastFetchedOpcode;
			m_FirstLowPCTransfer.a0 = m_A[0];
			m_FirstLowPCTransfer.a1 = m_A[1];
			m_FirstLowPCTransfer.a7 = m_A[7];
			m_FirstLowPCTransfer.d0 = m_D[0];
			m_FirstLowPCTransfer.d1 = m_D[1];
			m_FirstLowPCTransfer.d2 = m_D[2];
			m_FirstLowPCTransfer.d5 = m_D[5];
			m_FirstLowPCTransfer.sr = m_SR;
			memcpy (m_FirstLowPCD, m_D, sizeof m_D);
			memcpy (m_FirstLowPCA, m_A, sizeof m_A);
			m_FirstLowPCTransferCaptured = true;
		}
		if (!m_FirstHighFastEntryCaptured
		    && previousPC >= 0x00F80000U
		    && m_PC >= 0x00200000U && m_PC < 0x00A00000U)
		{
			m_FirstHighFastEntry = {};
			m_FirstHighFastEntry.pc = previousPC;
			m_FirstHighFastEntry.nextPC = m_PC;
			m_FirstHighFastEntry.opcode = m_LastFetchedOpcode;
			m_FirstHighFastEntry.a0 = m_A[0];
			m_FirstHighFastEntry.a1 = m_A[1];
			m_FirstHighFastEntry.a7 = m_A[7];
			m_FirstHighFastEntry.d0 = m_D[0];
			m_FirstHighFastEntry.d1 = m_D[1];
			m_FirstHighFastEntry.d2 = m_D[2];
			m_FirstHighFastEntry.d5 = m_D[5];
			m_FirstHighFastEntry.sr = m_SR;
			m_FirstHighFastTarget = m_PC;
			for (unsigned i = 0; i < 8U; ++i)
				m_FirstHighFastWords[i] = m_Bus.Read16 (
					(m_PC + 2U * i) & AddressMask);
			for (unsigned i = 0; i < 4U; ++i)
				m_FirstHighFastPriorWords[i] = m_Bus.Read16 (
					(m_PC - 8U + 2U * i) & AddressMask);
			m_FirstHighFastStackAddress = m_LastFetchedOpcode == 0x4E75U
				? (m_A[7] - 4U) & AddressMask : m_A[7] & AddressMask;
			for (unsigned i = 0; i < 4U; ++i)
				m_FirstHighFastStackWords[i] = m_Bus.Read16 (
					(m_FirstHighFastStackAddress + 2U * i) & AddressMask);
			m_FirstHighFastEntryCaptured = true;
		}
	}
	// Preserve full transition snapshots when an interrupt can break a hot
	// self-loop, but avoid copying every register on each ordinary loop pass.
	if (m_TraceCount != 0U && traceSample
	    && (!previousJitSelfLoop || interruptPending))
	{
		TraceEntry &previous =
			m_Trace[(m_TraceNext + TraceCapacity - 1U) % TraceCapacity];
		uint32_t previousA7 = previous.a7;
		previous.nextPC = m_PC;
		previous.a0 = m_A[0];
		previous.a1 = m_A[1];
		previous.a7 = m_A[7];
		previous.d0 = m_D[0];
		previous.d1 = m_D[1];
		previous.d2 = m_D[2];
		previous.d5 = m_D[5];
		previous.sr = m_SR;
		uint32_t distance = m_PC > previous.pc
			? m_PC - previous.pc : previous.pc - m_PC;
		// Include stack-only changes as well as large PC transfers. Calls and
		// exception returns can corrupt a later return address without a large
		// PC delta, so preserving the A7 chronology is essential here.
		if (distance > 64U || previousA7 != m_A[7])
		{
			m_ControlFlowTrace[m_ControlFlowNext] = previous;
			m_ControlFlowNext = (m_ControlFlowNext + 1U)
				% ControlFlowCapacity;
			if (m_ControlFlowCount < ControlFlowCapacity)
				++m_ControlFlowCount;
		}
		// Capture the first transfer from Kickstart ROM into Fast RAM and preserve
		// the target words. This distinguishes valid loaded code from an invalid
		// return into unallocated, zero-filled RAM.
	}
	if (interruptPending)
	{
		unsigned cycles = RaiseException (24U + interruptLevel, m_PC);
		m_SR = static_cast<uint16_t> ((m_SR & ~0x0700U)
			| ((interruptLevel & 7U) << 8));
		return cycles;
	}
	if (m_Stopped)
	{
		return 4;
	}
	m_Bus.SetInstructionPC (m_PC);
	if (m_PC == 0x00000400U)
		++m_BootBlockEntryCount;
	unsigned jitCycles = TryRunJitBlock ();
	if (jitCycles != 0U)
	{
		m_LastInstructionPCValid = false;
		return jitCycles;
	}

	uint32_t instructionPC = m_PC;
	uint16_t opcode = Fetch16 ();
	m_LastInstructionPC = instructionPC;
	m_LastInstructionPCValid = true;
	++m_InstructionCount;
	m_LastFetchedOpcode = opcode;
	if (traceSample) RecordTrace (instructionPC, 0U, opcode, 0U);
	if ((opcode & 0xFF00U) == 0x0000U
	    || (opcode & 0xFF00U) == 0x0200U
	    || (opcode & 0xFF00U) == 0x0A00U)
	{
		unsigned target = opcode & 0x00FFU;
		bool toCCR = target == 0x3CU;
		bool toSR = target == 0x7CU;
		if (toCCR || toSR)
		{
			if (toSR && !(m_SR & 0x2000U))
				return RaiseException (8U, instructionPC);
			uint16_t immediate = Fetch16 ();
			uint16_t mask = toCCR ? 0x00FFU : 0xFFFFU;
			uint16_t value = toCCR ? static_cast<uint16_t> (m_SR & 0x00FFU) : m_SR;
			if ((opcode & 0xFF00U) == 0x0000U)
				value = static_cast<uint16_t> (value | immediate);
			else if ((opcode & 0xFF00U) == 0x0200U)
				value = static_cast<uint16_t> (value & immediate);
			else
				value = static_cast<uint16_t> (value ^ immediate);
			if (toCCR)
				m_SR = static_cast<uint16_t> ((m_SR & 0xFF00U) | (value & mask));
			else
				SetStatusRegister (value);
			return 20U;
		}
	}
	// MOVE16 is an MC68040/68060 line transfer. Keep it in the interpreter
	// so JIT blocks can safely exit to the architectural fallback.
	if ((opcode & 0xFFE0U) == 0xF600U
	    || (opcode & 0xFFF8U) == 0xF620U)
	{
		// These F-line encodings are reserved on the 68020/68030. Do not
		// execute the 68040/060 MOVE16 extension on the current 030 target.
		// If a later CPU model is added, its MOVE16 support must be explicit.
		switch (m_Model)
		{
		case Model::M68000:
		case Model::M68020:
		case Model::M68030:
			return RaiseException (4U, instructionPC);
		}

		uint32_t sourceAddress = 0;
		uint32_t destinationAddress = 0;
		bool incrementSource = false;
		bool incrementDestination = false;
		unsigned sourceRegister = 0;
		unsigned destinationRegister = 0;
		bool postincrementFormat = (opcode & 0xFFF8U) == 0xF620U;
		if (postincrementFormat)
		{
			unsigned extension = Fetch16 ();
			if (extension & 0x0FFFU) return RaiseException (4U, instructionPC);
			sourceRegister = opcode & 7U;
			destinationRegister = (extension >> 12) & 7U;
			sourceAddress = m_A[sourceRegister] & AddressMask;
			destinationAddress = m_A[destinationRegister] & AddressMask;
			incrementSource = true;
			incrementDestination = true;
		}
		else
		{
			unsigned mode = (opcode >> 3) & 3U;
			unsigned addressRegister = opcode & 7U;
			uint32_t absoluteAddress = Fetch32 () & AddressMask;
			switch (mode)
			{
			case 0U: // MOVE16 (An)+,(xxx).L
				sourceRegister = addressRegister;
				sourceAddress = m_A[addressRegister] & AddressMask;
				destinationAddress = absoluteAddress;
				incrementSource = true;
				break;
			case 1U: // MOVE16 (xxx).L,(An)+
				sourceAddress = absoluteAddress;
				destinationRegister = addressRegister;
				destinationAddress = m_A[addressRegister] & AddressMask;
				incrementDestination = true;
				break;
			case 2U: // MOVE16 (An),(xxx).L
				sourceAddress = m_A[addressRegister] & AddressMask;
				destinationAddress = absoluteAddress;
				break;
			default: // MOVE16 (xxx).L,(An)
				sourceAddress = absoluteAddress;
				destinationAddress = m_A[addressRegister] & AddressMask;
				break;
			}
		}

		uint32_t line[4];
		sourceAddress &= ~15U;
		destinationAddress &= ~15U;
		for (unsigned word = 0; word < 4U; ++word)
			line[word] = m_Bus.Read32 ((sourceAddress + word * 4U) & AddressMask);
		for (unsigned word = 0; word < 4U; ++word)
			m_Bus.Write32 ((destinationAddress + word * 4U) & AddressMask, line[word]);
		if (incrementSource) m_A[sourceRegister] = (m_A[sourceRegister] + 16U) & AddressMask;
		if (incrementDestination
		    && (!incrementSource || destinationRegister != sourceRegister))
			m_A[destinationRegister] = (m_A[destinationRegister] + 16U) & AddressMask;
		return 20U;
	}
	// 68020+ bit-field instructions (also implemented by the 68060). Bit
	// numbering follows the architecture: bit 0 is the most-significant bit
	// of a register or memory byte. Memory fields may cross byte boundaries.
	if ((opcode & 0xF8C0U) == 0xE8C0U)
	{
		const unsigned operation = (opcode >> 8) & 7U;
		const unsigned mode = (opcode >> 3) & 7U;
		const unsigned eaRegister = opcode & 7U;
		const bool modifies = operation == 2U || operation == 4U
			|| operation == 6U || operation == 7U;
		const bool validEA = mode == 0U || mode == 2U || mode == 5U
			|| mode == 6U || (mode == 7U
				&& (modifies ? eaRegister <= 1U : eaRegister <= 3U));
		if (!validEA) return RaiseException (4U, instructionPC);

		const uint16_t extension = Fetch16 ();
		const bool dynamicOffset = (extension & 0x0800U) != 0;
		const bool dynamicWidth = (extension & 0x0020U) != 0;
		if ((extension & 0x8000U) != 0
		    || (dynamicOffset && (extension & 0x0600U) != 0)
		    || (dynamicWidth && (extension & 0x0018U) != 0))
			return RaiseException (4U, instructionPC);

		const unsigned registerField = (extension >> 12) & 7U;
		const int64_t offset = dynamicOffset
			? static_cast<int32_t> (m_D[(extension >> 6) & 7U])
			: static_cast<int64_t> ((extension >> 6) & 31U);
		const unsigned widthField = dynamicWidth
			? (m_D[extension & 7U] & 31U) : (extension & 31U);
		const unsigned fieldWidth = widthField == 0U ? 32U : widthField;
		const uint32_t fieldMask = fieldWidth == 32U
			? 0xFFFFFFFFU : (1U << fieldWidth) - 1U;
		unsigned extraCycles = 0;
		uint32_t baseAddress = 0;
		if (mode != 0U)
			baseAddress = EffectiveAddress (mode, eaRegister, 1U,
				&extraCycles);

		uint32_t fieldValue = 0;
		uint8_t fieldBytes[5] = {};
		unsigned firstBit = 0;
		unsigned byteCount = 0;
		int64_t firstByteOffset = 0;
		if (mode == 0U)
		{
			const unsigned start = static_cast<uint32_t> (offset) & 31U;
			for (unsigned bit = 0; bit < fieldWidth; ++bit)
				fieldValue = (fieldValue << 1)
					| ((m_D[eaRegister] >> (31U - ((start + bit) & 31U))) & 1U);
		}
		else
		{
			firstByteOffset = offset / 8;
			int64_t remainder = offset % 8;
			if (remainder < 0)
			{
				--firstByteOffset;
				remainder += 8;
			}
			firstBit = static_cast<unsigned> (remainder);
			byteCount = (firstBit + fieldWidth + 7U) / 8U;
			for (unsigned byte = 0; byte < byteCount; ++byte)
				fieldBytes[byte] = m_Bus.Read8 (baseAddress
					+ static_cast<uint32_t> (firstByteOffset)
					+ byte);
			for (unsigned bit = 0; bit < fieldWidth; ++bit)
			{
				unsigned position = firstBit + bit;
				fieldValue = (fieldValue << 1)
					| ((fieldBytes[position / 8U]
						>> (7U - (position & 7U))) & 1U);
			}
		}

		const uint32_t insertedValue = operation == 7U
			? m_D[registerField] & fieldMask : fieldValue;
		const uint32_t flagValue = operation == 7U
			? insertedValue : fieldValue;
		m_SR = static_cast<uint16_t> ((m_SR & ~ConditionMask)
			| ((flagValue & (1U << (fieldWidth - 1U))) ? FlagNegative : 0U)
			| (flagValue == 0U ? FlagZero : 0U));

		if (operation == 1U || operation == 3U)
		{
			uint32_t result = fieldValue;
			if (operation == 3U && fieldWidth < 32U
			    && (result & (1U << (fieldWidth - 1U))))
				result |= ~fieldMask;
			m_D[registerField] = result;
		}
		else if (operation == 5U)
		{
			unsigned firstOne = 0;
			while (firstOne < fieldWidth
			       && (fieldValue & (1U << (fieldWidth - 1U - firstOne))) == 0U)
				++firstOne;
			m_D[registerField] = static_cast<uint32_t> (
				offset + firstOne);
		}
		else if (modifies)
		{
			uint32_t replacement = operation == 2U ? fieldValue ^ fieldMask
				: operation == 4U ? 0U
				: operation == 6U ? fieldMask : insertedValue;
			if (mode == 0U)
			{
				const unsigned start = static_cast<uint32_t> (offset) & 31U;
				for (unsigned bit = 0; bit < fieldWidth; ++bit)
				{
					const unsigned targetBit = 31U - ((start + bit) & 31U);
					const uint32_t mask = 1U << targetBit;
					if (replacement & (1U << (fieldWidth - 1U - bit)))
						m_D[eaRegister] |= mask;
					else
						m_D[eaRegister] &= ~mask;
				}
			}
			else
			{
				for (unsigned bit = 0; bit < fieldWidth; ++bit)
				{
					const unsigned position = firstBit + bit;
					const uint8_t mask = static_cast<uint8_t> (
						1U << (7U - (position & 7U)));
					uint8_t &byte = fieldBytes[position / 8U];
					if (replacement & (1U << (fieldWidth - 1U - bit)))
						byte |= mask;
					else
						byte &= static_cast<uint8_t> (~mask);
				}
				for (unsigned byte = 0; byte < byteCount; ++byte)
					m_Bus.Write8 (baseAddress
						+ static_cast<uint32_t> (firstByteOffset) + byte,
						fieldBytes[byte]);
			}
		}
		return 8U + extraCycles + (mode == 0U ? 0U : 4U + byteCount * 2U);
	}
	if ((opcode & 0xFFC0U) == 0x40C0U) // MOVE SR,<ea>
	{
		if (!(m_SR & 0x2000U)) return RaiseException (8U, instructionPC);
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (!IsDataAlterableEA (mode, reg)) return RaiseException (4U, instructionPC);
		WriteEA (mode, reg, 2U, m_SR);
		return mode == 0U ? 6U : 8U;
	}
	if ((opcode & 0xFFC0U) == 0x44C0U) // MOVE <ea>,CCR
	{
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (!IsDataSourceEA (mode, reg) || mode == 1U)
			return RaiseException (4U, instructionPC);
		m_SR = static_cast<uint16_t> ((m_SR & 0xFF00U) | (ReadEA (mode, reg, 2U) & 0x00FFU));
		return mode == 0U ? 12U : 16U;
	}
	if ((opcode & 0xFFC0U) == 0x46C0U) // MOVE <ea>,SR
	{
		if (!(m_SR & 0x2000U)) return RaiseException (8U, instructionPC);
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (!IsDataSourceEA (mode, reg) || mode == 1U)
			return RaiseException (4U, instructionPC);
		SetStatusRegister (static_cast<uint16_t> (ReadEA (mode, reg, 2U)));
		return mode == 0U ? 12U : 16U;
	}
	if ((opcode & 0xFFF0U) == 0x4E60U) // MOVE An,USP / MOVE USP,An
	{
		if (!(m_SR & 0x2000U)) return RaiseException (8U, instructionPC);
		unsigned reg = opcode & 7U;
		if (opcode & 8U) m_A[reg] = m_USP & AddressMask;
		else m_USP = m_A[reg] & AddressMask;
		return 4U;
	}
	if ((opcode & 0xFFC0U) == 0x4AC0U) // TAS <ea>
	{
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (!IsDataAlterableEA (mode, reg)) return RaiseException (4U, instructionPC);
		uint32_t value = ReadEA (mode, reg, 1U);
		SetSizedLogicFlags (value, 1U);
		WriteEAAfterRead (mode, reg, 1U, value | 0x80U);
		return mode == 0U ? 4U : 10U;
	}
	if ((opcode & 0xF138U) == 0x0108U) // MOVEP, spaced-byte peripheral transfer
	{
		unsigned dataReg = (opcode >> 9) & 7U;
		unsigned addressReg = opcode & 7U;
		unsigned operation = (opcode >> 6) & 3U;
		uint32_t address = static_cast<uint32_t> (m_A[addressReg]
			+ static_cast<int16_t> (Fetch16 ())) & AddressMask;
		unsigned bytes = (operation & 1U) ? 4U : 2U;
		if (operation < 2U)
		{
			uint32_t value = 0;
			for (unsigned i = 0; i < bytes; ++i)
				value = (value << 8) | m_Bus.Read8 (
					(address + i * 2U) & AddressMask);
			uint32_t mask = bytes == 2U ? 0xFFFFU : 0xFFFFFFFFU;
			m_D[dataReg] = (m_D[dataReg] & ~mask) | value;
		}
		else
		{
			uint32_t value = m_D[dataReg];
			for (unsigned i = 0; i < bytes; ++i)
			{
				unsigned shift = (bytes - i - 1U) * 8U;
				m_Bus.Write8 ((address + i * 2U) & AddressMask,
					static_cast<uint8_t> (value >> shift));
			}
		}
		return bytes == 2U ? 16U : 24U;
	}
	if ((opcode & 0xFFC0U) == 0x4800U) // NBCD <ea>
	{
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (!IsDataAlterableEA (mode, reg)) return RaiseException (4U, instructionPC);
		uint8_t destination = static_cast<uint8_t> (ReadEA (mode, reg, 1U));
		bool carry = false, overflow = false;
		uint8_t result = DecimalSubtract (0U, destination,
			(m_SR & FlagExtend) != 0, carry, overflow);
		WriteEAAfterRead (mode, reg, 1U, result);
		bool oldZero = (m_SR & FlagZero) != 0;
		m_SR &= static_cast<uint16_t> (~(FlagNegative | FlagZero
			| FlagOverflow | FlagCarry | FlagExtend));
		if (result & 0x80U) m_SR |= FlagNegative;
		if (result == 0U && oldZero) m_SR |= FlagZero;
		if (overflow) m_SR |= FlagOverflow;
		if (carry) m_SR |= FlagCarry | FlagExtend;
		return mode == 0U ? 6U : 8U;
	}
	if ((opcode & 0xF1F0U) == 0xC100U // ABCD Dn,Dn or -(An),-(An)
	    || (opcode & 0xF1F0U) == 0x8100U) // SBCD Dn,Dn or -(An),-(An)
	{
		unsigned sourceReg = opcode & 7U;
		unsigned destinationReg = (opcode >> 9) & 7U;
		bool memory = (opcode & 8U) != 0;
		uint8_t source, destination;
		if (memory)
		{
			uint32_t sourceStep = sourceReg == 7U ? 2U : 1U;
			uint32_t destinationStep = destinationReg == 7U ? 2U : 1U;
			m_A[sourceReg] = (m_A[sourceReg] - sourceStep) & AddressMask;
			source = m_Bus.Read8 (m_A[sourceReg]);
			m_A[destinationReg] = (m_A[destinationReg] - destinationStep) & AddressMask;
			destination = m_Bus.Read8 (m_A[destinationReg]);
		}
		else
		{
			source = static_cast<uint8_t> (m_D[sourceReg]);
			destination = static_cast<uint8_t> (m_D[destinationReg]);
		}
		bool subtract = (opcode & 0xF000U) == 0x8000U;
		bool carry = false, overflow = false;
		uint8_t result = subtract
			? DecimalSubtract (destination, source, (m_SR & FlagExtend) != 0,
					  carry, overflow)
			: DecimalAdd (destination, source, (m_SR & FlagExtend) != 0,
				      carry, overflow);
		if (memory)
			m_Bus.Write8 (m_A[destinationReg], result);
		else
			m_D[destinationReg] = (m_D[destinationReg] & 0xFFFFFF00U) | result;
		bool oldZero = (m_SR & FlagZero) != 0;
		m_SR &= static_cast<uint16_t> (~(FlagNegative | FlagZero
			| FlagOverflow | FlagCarry | FlagExtend));
		if (result & 0x80U) m_SR |= FlagNegative;
		if (result == 0U && oldZero) m_SR |= FlagZero;
		if (overflow) m_SR |= FlagOverflow;
		if (carry) m_SR |= FlagCarry | FlagExtend;
		return memory ? 18U : 6U;
	}
	if ((opcode & 0xFFF8U) == 0x4840U) // SWAP Dn
	{
		unsigned reg = opcode & 7U;
		m_D[reg] = (m_D[reg] << 16) | (m_D[reg] >> 16);
		SetLogicFlags (m_D[reg]);
		return 4U;
	}
	if ((opcode & 0xFFC0U) == 0x4840U) // PEA <control EA>
	{
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (mode < 2U || mode == 3U || mode == 4U
		    || (mode == 7U && reg > 3U))
			return RaiseException (4U, instructionPC);
		unsigned extraCycles;
		uint32_t address = EffectiveAddress (mode, reg, 4U, &extraCycles);
		m_A[7] = (m_A[7] - 4U) & AddressMask;
		m_Bus.Write32 (m_A[7], address);
		return 12U + extraCycles;
	}
	if ((opcode & 0xFFF8U) == 0x4880U // EXT.W Dn
	    || (opcode & 0xFFF8U) == 0x48C0U // EXT.L Dn
	    || (opcode & 0xFFF8U) == 0x49C0U) // EXTB.L Dn, 68020+
	{
		unsigned reg = opcode & 7U;
		if ((opcode & 0xFFF8U) == 0x4880U)
		{
			m_D[reg] = (m_D[reg] & 0xFFFF0000U)
				| static_cast<uint16_t> (static_cast<int16_t> (
					static_cast<int8_t> (m_D[reg])));
			SetSizedLogicFlags (m_D[reg], 2U);
			return 4U;
		}
		m_D[reg] = (opcode & 0xFFF8U) == 0x49C0U
			? static_cast<uint32_t> (static_cast<int32_t> (
				static_cast<int8_t> (m_D[reg])))
			: SignExtend (m_D[reg], 2U);
		SetLogicFlags (m_D[reg]);
		return 4U;
	}
	if ((opcode & 0xFFF8U) == 0x4808U) // LINK.L An,#disp32, 68020+
	{
		unsigned reg = opcode & 7U;
		int32_t displacement = static_cast<int32_t> (Fetch32 ());
		uint32_t oldRegister = m_A[reg];
		m_A[7] = (m_A[7] - 4U) & AddressMask;
		m_Bus.Write32 (m_A[7], oldRegister);
		m_A[reg] = m_A[7];
		m_A[7] = static_cast<uint32_t> (m_A[7] + displacement) & AddressMask;
		return 20U;
	}
	if (opcode == 0x4E7AU || opcode == 0x4E7BU) // MOVEC, 68010+
	{
		// MOVEC's control-register map depends on the processor generation.
		// In particular, TC/ITT/DTT are not MC68030 MOVEC registers (the 030
		// accesses its MMU registers with PMMU instructions), and PCR is 060-only.
		// Treating these as writable dummy registers makes CPU detection and
		// software configuration silently observe hardware the target does not
		// have.
		if (m_Model == Model::M68000) return RaiseException (4U, instructionPC);
		if (!(m_SR & 0x2000U)) return RaiseException (8, instructionPC);
		uint16_t extension = Fetch16 ();
		unsigned general = (extension >> 12) & 15U;
		unsigned control = extension & 0x0FFFU;
		bool addressRegister = (general & 8U) != 0;
		unsigned reg = general & 7U;
		uint32_t *generalValue = addressRegister ? &m_A[reg] : &m_D[reg];
		uint32_t controlValue = 0;
		uint32_t *controlTarget = 0;
		switch (control)
		{
		case 0x000: controlTarget = &m_SFC; break;
		case 0x001: controlTarget = &m_DFC; break;
		case 0x800: controlTarget = &m_USP; break;
		case 0x801: controlTarget = &m_VBR; break;
		case 0x002:
		case 0x802:
		case 0x803:
		case 0x804:
			if (m_Model == Model::M68000) break;
			if (control == 0x002) controlTarget = &m_CACR;
			else if (control == 0x802) controlTarget = &m_CAAR;
			else if (control == 0x803) controlTarget = &m_MSP;
			else controlTarget = &m_ISP;
			break;
		default: return RaiseException (4, instructionPC);
		}
		if (controlTarget == 0) return RaiseException (4U, instructionPC);
		if (opcode == 0x4E7AU)
		{
			controlValue = *controlTarget;
			*generalValue = controlValue;
		}
		else
		{
			controlValue = *generalValue;
			if (control == 0x000U || control == 0x001U)
				controlValue &= 7U;
			else if (control == 0x801U)
				controlValue &= AddressMask & ~3U;
			*controlTarget = controlValue;
		}
		return 12U;
	}
	if ((opcode & 0xFFC0U) == 0xF300U) // FSAVE
	{
		// This A1200 profile is a 68030 without an attached 68881/68882.
		// Do not synthesize the 68060 four-byte idle frame here: a missing
		// coprocessor takes the Line-F exception so Kickstart can use its
		// normal software-emulation path.
		if (m_Model == Model::M68030)
			return RaiseException (11U, instructionPC);
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (mode < 2U || (mode == 7U && reg > 1U))
			return RaiseException (4, instructionPC);
		unsigned extraCycles;
		uint32_t address = EffectiveAddress (mode, reg, 4U, &extraCycles);
		(void) extraCycles;
		// An idle 68060 FPU save frame is four bytes and has 0x18 in byte 1.
		// Kickstart inspects that marker to choose the 68060 FPU path.
		m_Bus.Write32 (address, 0x00180000U);
		return 12U;
	}
	if ((opcode & 0xFFC0U) == 0xF340U) // FRESTORE
	{
		if (m_Model == Model::M68030)
			return RaiseException (11U, instructionPC);
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (mode < 2U || (mode == 7U && reg > 1U))
			return RaiseException (4, instructionPC);
		unsigned extraCycles;
		(void) EffectiveAddress (mode, reg, 4U, &extraCycles);
		return 12U;
	}
	if ((opcode & 0xFFC0U) == 0xF200U) // FMOVE.L Dn/EA,FPCR and reverse
	{
		if (m_Model == Model::M68030)
			return RaiseException (11U, instructionPC);
		uint16_t extension = Fetch16 ();
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (!IsDataSourceEA (mode, reg) || (mode == 1U))
			return RaiseException (4, instructionPC);
		if (extension == 0x9000U) // EA to FPCR
		{
			m_FPCR = ReadEA (mode, reg, 4U);
			return 16U;
		}
		if (extension == 0xB000U) // FPCR to EA
		{
			WriteEA (mode, reg, 4U, m_FPCR);
			return 16U;
		}
		return RaiseException (11, instructionPC);
	}
	if ((opcode & 0xFB80U) == 0x4880U) // MOVEM, 68000 register-list transfer
	{
		uint16_t registerMask = Fetch16 ();
		bool longSize = (opcode & 0x0040U) != 0;
		bool memoryToRegisters = (opcode & 0x0400U) != 0;
		unsigned size = longSize ? 4U : 2U;
		unsigned mode = (opcode >> 3) & 7U, eaReg = opcode & 7U;
		bool predecrement = !memoryToRegisters && mode == 4U;
		bool postincrement = memoryToRegisters && mode == 3U;
		bool validEA = mode == 2U || mode == 5U || mode == 6U
			|| (mode == 3U && memoryToRegisters)
			|| (mode == 4U && !memoryToRegisters)
			|| (mode == 7U && (memoryToRegisters ? eaReg <= 3U : eaReg <= 1U));
		if (!validEA) return RaiseException (4, instructionPC);

		uint32_t address;
		unsigned extraCycles = 0;
		uint32_t baseBefore = m_A[eaReg];
		if (predecrement || postincrement)
			address = baseBefore & AddressMask;
		else
			address = EffectiveAddress (mode, eaReg, size, &extraCycles);
		(void) extraCycles;
		unsigned transferred = 0;
		if (memoryToRegisters)
		{
			for (unsigned bit = 0; bit < 16U; ++bit)
			{
				if (!(registerMask & (1U << bit))) continue;
				uint32_t value = size == 4U ? m_Bus.Read32 (address)
					: SignExtend (m_Bus.Read16 (address), 2U);
				if (bit < 8U) m_D[bit] = value;
				else m_A[bit - 8U] = value;
				address = (address + size) & AddressMask;
				++transferred;
			}
			if (postincrement) m_A[eaReg] = address;
		}
		else if (predecrement)
		{
			for (unsigned bit = 0; bit < 16U; ++bit)
			{
				if (!(registerMask & (1U << bit))) continue;
				unsigned regIndex = 15U - bit;
				address = (address - size) & AddressMask;
				uint32_t value = regIndex < 8U ? m_D[regIndex]
					: m_A[regIndex - 8U];
				if (regIndex == eaReg + 8U) value = baseBefore;
				if (size == 4U) m_Bus.Write32 (address, value);
				else m_Bus.Write16 (address, static_cast<uint16_t> (value));
				++transferred;
			}
			m_A[eaReg] = address;
		}
		else
		{
			for (unsigned bit = 0; bit < 16U; ++bit)
			{
				if (!(registerMask & (1U << bit))) continue;
				uint32_t value = bit < 8U ? m_D[bit] : m_A[bit - 8U];
				if (size == 4U) m_Bus.Write32 (address, value);
				else m_Bus.Write16 (address, static_cast<uint16_t> (value));
				address = (address + size) & AddressMask;
				++transferred;
			}
		}
		return 8U + transferred * 4U;
	}
	if (opcode == 0x4E71U) // NOP
	{
		return 4;
	}
	if ((opcode & 0xFFF8U) == 0x4E50U) // LINK An,#disp16
	{
		unsigned reg = opcode & 7U;
		int16_t displacement = static_cast<int16_t> (Fetch16 ());
		uint32_t oldRegister = m_A[reg];
		m_A[7] = (m_A[7] - 4U) & AddressMask;
		m_Bus.Write32 (m_A[7], oldRegister);
		m_A[reg] = m_A[7];
		m_A[7] = static_cast<uint32_t> (m_A[7] + displacement) & AddressMask;
		return 16U;
	}
	if ((opcode & 0xFFF8U) == 0x4E58U) // UNLK An
	{
		unsigned reg = opcode & 7U;
		m_A[7] = m_A[reg] & AddressMask;
		m_A[reg] = m_Bus.Read32 (m_A[7]) & AddressMask;
		m_A[7] = (m_A[7] + 4U) & AddressMask;
		return 12U;
	}
	if (opcode == 0x4E75U) // RTS
	{
		m_PC = m_Bus.Read32 (m_A[7]) & 0xFFFFFFFFU;
		m_A[7] = (m_A[7] + 4U) & 0xFFFFFFFFU;
		return 16;
	}
	if (opcode == 0x4E73U) // RTE
	{
		if (!(m_SR & 0x2000U)) return RaiseException (8U, instructionPC);
		uint16_t restoredStatus = m_Bus.Read16 (m_A[7]);
		uint32_t restoredPC = m_Bus.Read32 ((m_A[7] + 2U) & AddressMask);
		if (m_Model == Model::M68000)
		{
			// Exec's Supervisor trampoline in this Kickstart ROM synthesizes a
			// 68010-style frame before RTE. Normal 68000 frames stay six bytes;
			// this exact ROM return PC plus format/vector word identifies the
			// eight-byte compatibility frame.
			bool kickstartSupervisorFrame = restoredPC == 0x00F80C0CU
				&& m_Bus.Read16 ((m_A[7] + 6U) & AddressMask) == 0x0020U;
			m_A[7] = (m_A[7] + (kickstartSupervisorFrame ? 8U : 6U))
				& AddressMask;
			SetStatusRegister (restoredStatus);
			m_PC = restoredPC & AddressMask;
			return 20U;
		}
		unsigned frameFormat = m_Bus.Read16 ((m_A[7] + 6U) & AddressMask) >> 12;
		unsigned frameBytes;
		switch (frameFormat)
		{
		case 0U: // Normal four-word frame.
		case 1U: frameBytes = 8U; break; // Throwaway frame.
		case 2U: frameBytes = 12U; break; // Six-word address frame.
		case 3U: frameBytes = 12U; break; // Floating-point post-instruction.
		case 4U: frameBytes = 16U; break; // Eight-word access-error frame.
		case 7U: frameBytes = 60U; break; // 68020/030 access-error frame.
		default: return RaiseException (14U, instructionPC);
		}
		m_A[7] = (m_A[7] + frameBytes) & AddressMask;
		SetStatusRegister (restoredStatus);
		m_PC = restoredPC & AddressMask;
		return 20U + (frameBytes > 8U ? (frameBytes - 8U) / 2U : 0U);
	}
	if ((opcode & 0xFFF0U) == 0x4E40U) // TRAP #vector
		return RaiseException (32U + (opcode & 15U), m_PC);
	if (opcode == 0x4E76U) // TRAPV
		return (m_SR & FlagOverflow) ? RaiseException (7U, m_PC) : 4U;
	if (opcode == 0x4E74U) // RTD #disp16 (68010+)
	{
		int16_t displacement = static_cast<int16_t> (Fetch16 ());
		m_PC = m_Bus.Read32 (m_A[7]) & AddressMask;
		m_A[7] = static_cast<uint32_t> (m_A[7] + 4U + displacement) & AddressMask;
		return 20U;
	}
	if (opcode == 0x4E77U) // RTR (restore CCR and return)
	{
		uint16_t ccr = m_Bus.Read16 (m_A[7]);
		m_PC = m_Bus.Read32 ((m_A[7] + 2U) & AddressMask) & AddressMask;
		m_SR = (m_SR & 0xFF00U) | (ccr & 0x00FFU);
		m_A[7] = (m_A[7] + 6U) & AddressMask;
		return 20U;
	}
	if ((opcode & 0xF100U) == 0x7000U) // MOVEQ #imm,Dn
	{
		unsigned reg = (opcode >> 9) & 7U;
		m_D[reg] = static_cast<uint32_t> (static_cast<int32_t> (
			static_cast<int8_t> (opcode & 0xFFU)));
		SetLogicFlags (m_D[reg]);
		return 4;
	}
	if ((opcode & 0xF000U) == 0x6000U) // BRA/BSR/Bcc, including 68020+ long form
	{
		uint32_t branchBase = m_PC;
		unsigned byteDisplacement = opcode & 0xFFU;
		int32_t displacement = static_cast<int8_t> (byteDisplacement);
		bool extendedDisplacement = false;
		if (byteDisplacement == 0U)
		{
			displacement = static_cast<int16_t> (Fetch16 ());
			extendedDisplacement = true;
		}
		else if (byteDisplacement == 0xFFU) // 68020+ long branch displacement
		{
			displacement = static_cast<int32_t> (Fetch32 ());
			extendedDisplacement = true;
		}
		unsigned condition = (opcode >> 8) & 15U;
		bool take = condition == 0 || condition == 1 || ConditionTrue (condition);
		if (take)
		{
			if (condition == 1)
			{
				m_A[7] = (m_A[7] - 4U) & 0xFFFFFFFFU;
				m_Bus.Write32 (m_A[7], m_PC);
			}
			uint32_t base = extendedDisplacement ? branchBase : m_PC;
			m_PC = static_cast<uint32_t> (base + displacement) & 0xFFFFFFFFU;
			return condition == 1 ? 18 : 10;
		}
		return 8;
	}
	if ((opcode & 0xF1C0U) == 0x4100U) // CHK.W / CHK.L <ea>,Dn
	{
		unsigned size = (opcode & 0x0080U) ? 2U : 4U;
		unsigned mode = (opcode >> 3) & 7U;
		unsigned eaReg = opcode & 7U;
		unsigned dataReg = (opcode >> 9) & 7U;
		// CHK.L is available from the 68020. CHK only accepts data EAs;
		// address-register direct and the reserved mode-7 encodings are illegal.
		if ((size == 4U && m_Model == Model::M68000)
		    || mode == 1U || (mode == 7U && eaReg > 4U))
			return RaiseException (4U, instructionPC);
		uint32_t upper = ReadEA (mode, eaReg, size);
		int32_t checked = size == 2U
			? static_cast<int16_t> (m_D[dataReg])
			: static_cast<int32_t> (m_D[dataReg]);
		int32_t bound = size == 2U
			? static_cast<int16_t> (upper)
			: static_cast<int32_t> (upper);
		if (checked < 0)
		{
			m_SR |= FlagNegative;
			return RaiseException (6U, m_PC) + 6U;
		}
		if (checked > bound)
		{
			m_SR &= static_cast<uint16_t> (~FlagNegative);
			return RaiseException (6U, m_PC) + 6U;
		}
		return 10U;
	}
	if (opcode == 0x4EF9U || opcode == 0x4EB9U) // JMP/JSR absolute long
	{
		uint32_t target = Fetch32 () & 0xFFFFFFFFU;
		if (opcode == 0x4EB9U)
		{
			m_A[7] = (m_A[7] - 4U) & 0xFFFFFFFFU;
			m_Bus.Write32 (m_A[7], m_PC);
		}
		m_PC = target;
		return opcode == 0x4EB9U ? 20 : 12;
	}
	if ((opcode & 0xFFC0U) == 0x4E80U || (opcode & 0xFFC0U) == 0x4EC0U)
	{
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (mode < 2U || mode == 3U || mode == 4U
		    || (mode == 7U && reg > 3U))
			return RaiseException (4, instructionPC);
		unsigned extraCycles;
		uint32_t target = EffectiveAddress (mode, reg, 4U, &extraCycles);
		if ((opcode & 0xFFC0U) == 0x4E80U)
		{
			RecordOSLibraryCall (instructionPC, opcode);
			m_A[7] = (m_A[7] - 4U) & AddressMask;
			m_Bus.Write32 (m_A[7], m_PC);
		}
		m_PC = target;
		return (opcode & 0xFFC0U) == 0x4E80U ? 16U + extraCycles : 8U + extraCycles;
	}
	if ((opcode & 0xF1C0U) == 0x41C0U) // LEA
	{
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (mode < 2U || mode == 3U || mode == 4U
		    || (mode == 7U && reg > 3U))
			return RaiseException (4, instructionPC);
		unsigned extraCycles;
		m_A[(opcode >> 9) & 7U] = EffectiveAddress (mode, reg, 4U, &extraCycles);
		return 4U + extraCycles;
	}
	if ((opcode & 0xF000U) == 0x1000U
	    || (opcode & 0xF000U) == 0x2000U
	    || (opcode & 0xF000U) == 0x3000U) // MOVE/MOVEA
	{
		unsigned size = (opcode & 0xF000U) == 0x1000U ? 1U
			: (opcode & 0xF000U) == 0x3000U ? 2U : 4U;
		unsigned sourceMode = (opcode >> 3) & 7U;
		unsigned sourceReg = opcode & 7U;
		unsigned destinationMode = (opcode >> 6) & 7U;
		unsigned destinationReg = (opcode >> 9) & 7U;
		if (!IsDataSourceEA (sourceMode, sourceReg)
		    || (sourceMode == 1U && size == 1U)
		    || (destinationMode == 1U && size == 1U)
		    || (destinationMode != 1U && !IsDataAlterableEA (destinationMode, destinationReg)))
			return RaiseException (4, instructionPC);
		uint32_t value = ReadEA (sourceMode, sourceReg, size);
		if (destinationMode == 1U)
		{
			m_A[destinationReg] = size == 2U ? SignExtend (value, 2U) : value;
		}
		else
		{
			WriteEA (destinationMode, destinationReg, size, value);
			SetSizedLogicFlags (value, size);
		}
		return size == 4U ? 12U : 8U;
	}
	if ((opcode & 0xF000U) == 0x5000U) // ADDQ/SUBQ
	{
		if ((opcode & 0x00F8U) == 0x00C8U) // DBcc Dn,disp16
		{
			uint32_t branchBase = m_PC;
			int16_t displacement = static_cast<int16_t> (Fetch16 ());
			unsigned condition = (opcode >> 8) & 15U;
			if (!ConditionTrue (condition))
			{
				unsigned reg = opcode & 7U;
				uint16_t count = static_cast<uint16_t> (m_D[reg] - 1U);
				m_D[reg] = (m_D[reg] & 0xFFFF0000U) | count;
				if (count != 0xFFFFU)
				{
					m_PC = static_cast<uint32_t> (branchBase + displacement) & AddressMask;
					return 10U;
				}
			}
			return 12U;
		}
		if ((opcode & 0x00C0U) == 0x00C0U) // Scc <ea>
		{
			unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
			if (!IsDataAlterableEA (mode, reg))
				return RaiseException (4U, instructionPC);
			WriteEA (mode, reg, 1U,
				ConditionTrue ((opcode >> 8) & 15U) ? 0xFFU : 0U);
			return mode == 0U ? 4U : 8U;
		}
		unsigned sizeCode = (opcode >> 6) & 3U;
		if (sizeCode == 3U) return RaiseException (4, instructionPC);
		unsigned size = sizeCode == 0U ? 1U : sizeCode == 1U ? 2U : 4U;
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		unsigned quick = (opcode >> 9) & 7U;
		if (quick == 0U) quick = 8U;
		bool subtract = (opcode & 0x0100U) != 0;
		if (mode == 1U)
		{
			if (size == 1U) return RaiseException (4, instructionPC);
			uint32_t value = subtract ? m_A[reg] - quick : m_A[reg] + quick;
			m_A[reg] = value & AddressMask;
			return 8;
		}
		if (!IsDataAlterableEA (mode, reg)) return RaiseException (4, instructionPC);
		uint32_t destination = ReadEA (mode, reg, size);
		uint32_t result = subtract ? destination - quick : destination + quick;
		if (subtract) SetSubFlags (quick, destination, result, size, false);
		else SetAddFlags (quick, destination, result, size, false);
		WriteEAAfterRead (mode, reg, size, result);
		return mode == 0U ? 4U : 8U;
	}
	if ((opcode & 0xFF00U) == 0x4000U) // NEGX <ea>
	{
		unsigned sizeCode = (opcode >> 6) & 3U;
		if (sizeCode == 3U) return RaiseException (4U, instructionPC);
		unsigned size = sizeCode == 0U ? 1U : sizeCode == 1U ? 2U : 4U;
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (!IsDataAlterableEA (mode, reg))
			return RaiseException (4U, instructionPC);
		uint32_t value = ReadEA (mode, reg, size) & SizeMask (size);
		bool extend = (m_SR & FlagExtend) != 0U;
		bool oldZero = (m_SR & FlagZero) != 0U;
		uint64_t subtrahend = static_cast<uint64_t> (value)
			+ (extend ? 1U : 0U);
		uint32_t result = static_cast<uint32_t> (0U - subtrahend)
			& SizeMask (size);
		m_SR &= static_cast<uint16_t> (~(ConditionMask | FlagExtend));
		if (result & SignBit (size)) m_SR |= FlagNegative;
		if (result == 0U && oldZero) m_SR |= FlagZero;
		if (value == SignBit (size) && !extend) m_SR |= FlagOverflow;
		if (subtrahend != 0U) m_SR |= FlagCarry | FlagExtend;
		WriteEAAfterRead (mode, reg, size, result);
		return mode == 0U ? (size == 4U ? 6U : 4U)
			: (size == 4U ? 12U : 8U);
	}
	if ((opcode & 0xFF00U) == 0x4200U || (opcode & 0xFF00U) == 0x4400U
	    || (opcode & 0xFF00U) == 0x4600U || (opcode & 0xFF00U) == 0x4A00U)
	{
		unsigned sizeCode = (opcode >> 6) & 3U;
		if (sizeCode == 3U) return RaiseException (4, instructionPC);
		unsigned size = sizeCode == 0U ? 1U : sizeCode == 1U ? 2U : 4U;
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (!IsDataAlterableEA (mode, reg)) return RaiseException (4, instructionPC);
		bool test = (opcode & 0xFF00U) == 0x4A00U;
		bool clear = (opcode & 0xFF00U) == 0x4200U;
		bool negate = (opcode & 0xFF00U) == 0x4400U;
		uint32_t value = test || negate ? ReadEA (mode, reg, size) : 0;
		if (test)
		{
			SetSizedLogicFlags (value, size);
		}
		else if (clear)
		{
			WriteEA (mode, reg, size, 0);
			SetSizedLogicFlags (0, size);
		}
		else if (negate)
		{
			uint32_t result = 0U - value;
			SetSubFlags (value, 0, result, size, false);
			WriteEAAfterRead (mode, reg, size, result);
		}
		else
		{
			value = ReadEA (mode, reg, size);
			value = ~value;
			WriteEAAfterRead (mode, reg, size, value);
			SetSizedLogicFlags (value, size);
		}
		return mode == 0U ? 4U : 8U;
	}
	if ((opcode & 0xF000U) == 0x0000U) // ORI/ANDI/SUBI/ADDI/EORI/CMPI
	{
		unsigned operation = (opcode >> 8) & 15U;
		unsigned sizeCode = (opcode >> 6) & 3U;
		if (sizeCode != 3U && (operation == 0U || operation == 2U
		    || operation == 4U || operation == 6U || operation == 10U
		    || operation == 12U))
		{
			unsigned size = sizeCode == 0U ? 1U : sizeCode == 1U ? 2U : 4U;
			uint32_t source = size == 4U ? Fetch32 () : Fetch16 () & SizeMask (size);
			unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
			bool compare = operation == 12U;
			if (compare ? !IsDataAddressingEA (mode, reg)
				    : !IsDataAlterableEA (mode, reg))
				return RaiseException (4, instructionPC);
			uint32_t destination = ReadEA (mode, reg, size);
			uint32_t result = destination;
			if (operation == 0U) result = destination | source;
			else if (operation == 2U) result = destination & source;
			else if (operation == 4U || compare) result = destination - source;
			else if (operation == 6U) result = destination + source;
			else if (operation == 10U) result = destination ^ source;
			if (operation == 4U || compare)
			{
				uint16_t oldExtend = m_SR & FlagExtend;
				SetSubFlags (source, destination, result, size, false);
				if (compare) m_SR = (m_SR & ~FlagExtend) | oldExtend;
			}
			else if (operation == 6U) SetAddFlags (source, destination, result, size, false);
			else SetSizedLogicFlags (result, size);
			if (!compare) WriteEAAfterRead (mode, reg, size, result);
			return mode == 0U ? 8U : 16U;
		}
	}
	if ((opcode & 0xF000U) == 0x8000U) // OR, DIVU, DIVS
	{
		unsigned opmode = (opcode >> 6) & 7U;
		unsigned dataReg = (opcode >> 9) & 7U;
		unsigned mode = (opcode >> 3) & 7U, eaReg = opcode & 7U;
		if (opmode == 3U || opmode == 7U) // DIVU.W / DIVS.W <ea>,Dn
		{
			if (!IsDataSourceEA (mode, eaReg) || mode == 1U)
				return RaiseException (4, instructionPC);
			uint16_t divisorBits = static_cast<uint16_t> (ReadEA (mode, eaReg, 2U));
			if (divisorBits == 0U) return RaiseException (5, instructionPC);
			uint16_t oldExtend = m_SR & FlagExtend;
			m_SR &= static_cast<uint16_t> (~(ConditionMask | FlagExtend));
			m_SR |= oldExtend;
			if (opmode == 3U)
			{
				uint32_t dividend = m_D[dataReg];
				uint32_t quotient = dividend / divisorBits;
				if (quotient > 0xFFFFU)
				{
					m_SR |= FlagOverflow;
					return 140U;
				}
				uint32_t remainder = dividend % divisorBits;
				m_D[dataReg] = (remainder << 16) | quotient;
				if (quotient == 0U) m_SR |= FlagZero;
				if (quotient & 0x8000U) m_SR |= FlagNegative;
			}
			else
			{
				int64_t dividend = static_cast<int32_t> (m_D[dataReg]);
				int64_t divisor = static_cast<int16_t> (divisorBits);
				int64_t quotient = dividend / divisor;
				if (quotient < -32768 || quotient > 32767)
				{
					m_SR |= FlagOverflow;
					return 158U;
				}
				int64_t remainder = dividend % divisor;
				m_D[dataReg] = (static_cast<uint32_t> (static_cast<uint16_t> (remainder)) << 16)
					| static_cast<uint16_t> (quotient);
				if (quotient == 0) m_SR |= FlagZero;
				if (quotient < 0) m_SR |= FlagNegative;
			}
			return opmode == 3U ? 140U : 158U;
		}
		if (opmode <= 2U) // OR.<size> <ea>,Dn
		{
			unsigned size = opmode == 0U ? 1U : opmode == 1U ? 2U : 4U;
			if (!IsDataSourceEA (mode, eaReg) || mode == 1U)
				return RaiseException (4, instructionPC);
			uint32_t source = ReadEA (mode, eaReg, size);
			uint32_t mask = SizeMask (size);
			uint32_t result = (m_D[dataReg] | source) & mask;
			m_D[dataReg] = (m_D[dataReg] & ~mask) | result;
			SetSizedLogicFlags (result, size);
			return mode == 0U ? 4U : 8U;
		}
		if (opmode >= 4U && opmode <= 6U) // OR.<size> Dn,<ea>
		{
			unsigned size = opmode == 4U ? 1U : opmode == 5U ? 2U : 4U;
			if (!IsDataAlterableEA (mode, eaReg))
				return RaiseException (4, instructionPC);
			uint32_t result = (ReadEA (mode, eaReg, size)
				| (m_D[dataReg] & SizeMask (size))) & SizeMask (size);
			WriteEAAfterRead (mode, eaReg, size, result);
			SetSizedLogicFlags (result, size);
			return mode == 0U ? 4U : 8U;
		}
		return RaiseException (4, instructionPC);
	}
	if ((opcode & 0xFFC0U) == 0x4C00U) // MULU.L / MULS.L (68020+)
	{
		unsigned mode = (opcode >> 3) & 7U, eaReg = opcode & 7U;
		if (!IsDataSourceEA (mode, eaReg) || mode == 1U)
			return RaiseException (4, instructionPC);

		uint16_t extension = Fetch16 ();
		// The extension holds the low result register, signed/unsigned
		// selection, 32/64-bit result selection, and (for 64-bit results)
		// the high result register. Bits 15 and 9..3 are reserved.
		if ((extension & 0x83F8U) != 0U)
			return RaiseException (4, instructionPC);
		unsigned lowReg = (extension >> 12) & 7U;
		bool isSigned = (extension & 0x0800U) != 0U;
		bool result64 = (extension & 0x0400U) != 0U;
		unsigned highReg = extension & 7U;
		uint32_t source = ReadEA (mode, eaReg, 4U);
		uint64_t product;
		if (isSigned)
			product = static_cast<uint64_t> (
				static_cast<int64_t> (static_cast<int32_t> (m_D[lowReg]))
				* static_cast<int64_t> (static_cast<int32_t> (source)));
		else
			product = static_cast<uint64_t> (m_D[lowReg]) * source;

		uint32_t low = static_cast<uint32_t> (product);
		uint32_t high = static_cast<uint32_t> (product >> 32);
		uint16_t oldExtend = m_SR & FlagExtend;
		m_SR = (m_SR & static_cast<uint16_t> (~ConditionMask)) | oldExtend;
		if (result64)
		{
			m_D[lowReg] = low;
			m_D[highReg] = high;
			if (product == 0U) m_SR |= FlagZero;
			if (product & (1ULL << 63)) m_SR |= FlagNegative;
		}
		else
		{
			m_D[lowReg] = low;
			if (low == 0U) m_SR |= FlagZero;
			if (low & 0x80000000U) m_SR |= FlagNegative;
			bool overflow = isSigned
				? high != ((low & 0x80000000U) ? 0xFFFFFFFFU : 0U)
				: high != 0U;
			if (overflow) m_SR |= FlagOverflow;
		}
		return mode == 0U ? 40U : 72U;
	}
	if ((opcode & 0xFF80U) == 0x4C00U) // DIVU.L / DIVS.L (68020+)
	{
		unsigned mode = (opcode >> 3) & 7U, eaReg = opcode & 7U;
		if (!IsDataSourceEA (mode, eaReg) || mode == 1U)
			return RaiseException (4, instructionPC);

		uint16_t extension = Fetch16 ();
		// DIVU.L and DIVS.L share the same primary opcode. The extension
		// word's bit 11 selects signed division; opcode bit 6 is fixed as
		// part of the long-divide encoding (and is not the signed selector).
		bool isSigned = (extension & 0x0800U) != 0;
		// Bit 15 and bits 9..3 are reserved. Bit 11 distinguishes the
		// signed and unsigned extension formats; bit 10 selects a 32- or
		// 64-bit dividend. Dq and Dr occupy the high and low register fields.
		if ((extension & 0x8BF8U) != (isSigned ? 0x0800U : 0U))
			return RaiseException (4, instructionPC);
		unsigned quotientReg = (extension >> 12) & 7U;
		unsigned dividend64 = (extension >> 10) & 1U;
		unsigned remainderReg = extension & 7U;
		uint32_t divisorBits = ReadEA (mode, eaReg, 4U);
		if (divisorBits == 0U) return RaiseException (5, instructionPC);

		uint16_t oldExtend = m_SR & FlagExtend;
		m_SR = (m_SR & static_cast<uint16_t> (~ConditionMask)) | oldExtend;
		uint32_t quotientBits = 0;
		uint32_t remainderBits = 0;
		bool overflow = false;
		if (isSigned)
		{
			int64_t dividend;
			if (dividend64)
			{
				uint64_t pair = (static_cast<uint64_t> (m_D[remainderReg]) << 32)
					| m_D[quotientReg];
				dividend = static_cast<int64_t> (pair);
			}
			else
				dividend = static_cast<int32_t> (m_D[quotientReg]);
			int64_t divisor = static_cast<int32_t> (divisorBits);
			if (dividend == INT64_MIN && divisor == -1)
				overflow = true;
			else
			{
				int64_t quotient = dividend / divisor;
				if (quotient < INT32_MIN || quotient > INT32_MAX)
					overflow = true;
				else
				{
					quotientBits = static_cast<uint32_t> (quotient);
					remainderBits = static_cast<uint32_t> (dividend % divisor);
				}
			}
		}
		else
		{
			uint64_t dividend = dividend64
				? (static_cast<uint64_t> (m_D[remainderReg]) << 32) | m_D[quotientReg]
				: m_D[quotientReg];
			uint64_t quotient = dividend / divisorBits;
			if (quotient > UINT32_MAX)
				overflow = true;
			else
			{
				quotientBits = static_cast<uint32_t> (quotient);
				remainderBits = static_cast<uint32_t> (dividend % divisorBits);
			}
		}
		if (overflow)
		{
			m_SR |= FlagOverflow;
			return 120U;
		}
		m_D[quotientReg] = quotientBits;
		if (remainderReg != quotientReg) m_D[remainderReg] = remainderBits;
		if (quotientBits == 0U) m_SR |= FlagZero;
		if (quotientBits & 0x80000000U) m_SR |= FlagNegative;
		return 120U;
	}
	if ((opcode & 0xF000U) == 0x0000U
	    && (opcode & 0x0F00U) == 0x0800U) // Static BTST/BCHG/BCLR/BSET
	{
		unsigned bitNumber = Fetch16 ();
		unsigned operation = (opcode >> 6) & 3U;
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		unsigned size = mode == 0U ? 4U : 1U;
		if (!IsDataAlterableEA (mode, reg))
			return RaiseException (4, instructionPC);
		uint32_t value = ReadEA (mode, reg, size);
		unsigned bit = bitNumber % (size * 8U);
		uint32_t mask = 1U << bit;
		m_SR &= static_cast<uint16_t> (~FlagZero);
		if ((value & mask) == 0) m_SR |= FlagZero;
		if (operation != 0U)
		{
			if (operation == 1U) value ^= mask;
			else if (operation == 2U) value &= ~mask;
			else value |= mask;
			WriteEAAfterRead (mode, reg, size, value);
		}
		return mode == 0U ? 8U : 12U;
	}
	if ((opcode & 0xF100U) == 0x0100U) // Dynamic BTST/BCHG/BCLR/BSET
	{
		unsigned bitRegister = (opcode >> 9) & 7U;
		unsigned operation = (opcode >> 6) & 3U;
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (operation == 0U ? !IsDataSourceEA (mode, reg)
				   : !IsDataAlterableEA (mode, reg))
			return RaiseException (4U, instructionPC);
		unsigned size = mode == 0U ? 4U : 1U;
		uint32_t value = ReadEA (mode, reg, size);
		unsigned bit = m_D[bitRegister] % (size * 8U);
		uint32_t mask = 1U << bit;
		m_SR &= static_cast<uint16_t> (~FlagZero);
		if ((value & mask) == 0U) m_SR |= FlagZero;
		if (operation != 0U)
		{
			if (operation == 1U) value ^= mask;
			else if (operation == 2U) value &= ~mask;
			else value |= mask;
			WriteEAAfterRead (mode, reg, size, value);
		}
		return mode == 0U ? (operation == 0U ? 6U : 8U)
			: (operation == 0U ? 8U : 12U);
	}
	if (((opcode & 0xF130U) == 0xD100U || (opcode & 0xF130U) == 0x9100U)
	    && ((opcode >> 6) & 3U) != 3U)
	{
		// ADDX/SUBX support both register operands and -(An) pairs. Z is
		// cumulative across a multi-precision chain; X feeds the next limb.
		unsigned sizeCode = (opcode >> 6) & 3U;
		if (sizeCode == 3U) return RaiseException (4U, instructionPC);
		unsigned size = sizeCode == 0U ? 1U : sizeCode == 1U ? 2U : 4U;
		unsigned sourceReg = opcode & 7U;
		unsigned destinationReg = (opcode >> 9) & 7U;
		bool memory = (opcode & 8U) != 0;
		bool subtract = (opcode & 0xF000U) == 0x9000U;
		unsigned mode = memory ? 4U : 0U;
		uint32_t source = ReadEA (mode, sourceReg, size);
		uint32_t destination = ReadEA (mode, destinationReg, size);
		bool oldZero = (m_SR & FlagZero) != 0;
		uint32_t result = subtract ? destination - source
			- ((m_SR & FlagExtend) ? 1U : 0U)
			: destination + source + ((m_SR & FlagExtend) ? 1U : 0U);
		if (subtract) SetSubFlags (source, destination, result, size, true);
		else SetAddFlags (source, destination, result, size, true);
		if (oldZero && (result & SizeMask (size)) == 0U)
			m_SR |= FlagZero;
		else
			m_SR &= static_cast<uint16_t> (~FlagZero);
		WriteEAAfterRead (mode, destinationReg, size, result);
		return memory ? (size == 4U ? 30U : 18U) : (size == 4U ? 8U : 4U);
	}
	// ADD/SUB/CMP with an effective-address source and Dn destination.
	// Kickstart's cold-start path uses this form before it touches the custom
	// chips, so cover byte, word, and long sizes in the base 68000 core.
	if ((opcode & 0xF000U) == 0x9000U || (opcode & 0xF000U) == 0xB000U
	    || (opcode & 0xF000U) == 0xD000U)
	{
		unsigned operation = opcode >> 12;
		unsigned opmode = (opcode >> 6) & 7U;
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		unsigned dataReg = (opcode >> 9) & 7U;
		if (operation == 11U && mode == 1U
		    && opmode >= 4U && opmode <= 6U) // CMPM (Ay)+,(Ax)+
		{
			unsigned size = opmode == 4U ? 1U : opmode == 5U ? 2U : 4U;
			uint32_t sourceAddress = m_A[reg] & AddressMask;
			m_A[reg] = (m_A[reg] + (size == 1U && reg == 7U ? 2U : size))
				& AddressMask;
			uint32_t source = size == 1U ? m_Bus.Read8 (sourceAddress)
				: size == 2U ? m_Bus.Read16 (sourceAddress) : m_Bus.Read32 (sourceAddress);
			uint32_t destinationAddress = m_A[dataReg] & AddressMask;
			m_A[dataReg] = (m_A[dataReg] + (size == 1U && dataReg == 7U ? 2U : size))
				& AddressMask;
			uint32_t destination = size == 1U ? m_Bus.Read8 (destinationAddress)
				: size == 2U ? m_Bus.Read16 (destinationAddress) : m_Bus.Read32 (destinationAddress);
			uint16_t oldExtend = m_SR & FlagExtend;
			SetSubFlags (source, destination, destination - source, size, false);
			m_SR = (m_SR & ~FlagExtend) | oldExtend;
			return size == 4U ? 20U : 12U;
		}
		if (opmode >= 4U && opmode <= 6U)
		{
			unsigned size = opmode == 4U ? 1U : opmode == 5U ? 2U : 4U;
			unsigned sourceReg = dataReg;
			if (!IsDataAlterableEA (mode, reg))
				return RaiseException (4, instructionPC);
			uint32_t source = m_D[sourceReg] & SizeMask (size);
			uint32_t destination = ReadEA (mode, reg, size);
			uint32_t result;
			if (operation == 9U || operation == 13U)
			{
				result = operation == 9U ? destination - source : destination + source;
				if (operation == 9U) SetSubFlags (source, destination, result, size, true);
				else SetAddFlags (source, destination, result, size, true);
			}
			else if (operation == 11U)
			{
				result = destination ^ source;
				SetSizedLogicFlags (result, size);
			}
			else
			{
				return RaiseException (4, instructionPC);
			}
			WriteEAAfterRead (mode, reg, size, result);
			return mode == 0U ? 4U : 8U;
		}
		bool addressArithmetic = (operation == 9U || operation == 13U)
			&& (opmode == 3U || opmode == 7U);
		if (opmode <= 2U || addressArithmetic
		    || (operation == 11U && (opmode == 3U || opmode == 7U)))
		{
			bool addressCompare = operation == 11U && (opmode == 3U || opmode == 7U);
			unsigned size = (addressCompare || addressArithmetic) ? (opmode == 3U ? 2U : 4U)
				: opmode == 0U ? 1U : opmode == 1U ? 2U : 4U;
			unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
			unsigned destinationReg = (opcode >> 9) & 7U;
			// ADDA/SUBA and CMPA accept address-register direct as a source;
			// byte-sized address arithmetic does not exist. The shared data
			// source predicate intentionally excludes An for ordinary ADD/SUB.
			if ((!IsDataSourceEA (mode, reg)
			     && !(addressArithmetic && mode == 1U))
			    || (mode == 1U && size == 1U))
				return RaiseException (4, instructionPC);
			uint32_t source = ReadEA (mode, reg, size);
			if ((addressCompare || addressArithmetic) && size == 2U)
				source = SignExtend (source, 2U);
			if (addressArithmetic)
			{
				m_A[destinationReg] = (operation == 9U
					? m_A[destinationReg] - source
					: m_A[destinationReg] + source) & AddressMask;
				return mode == 0U ? 8U : 12U;
			}
			uint32_t destination = addressCompare ? m_A[destinationReg]
				: m_D[destinationReg] & SizeMask (size);
			uint32_t result = operation == 9U ? destination - source
				: operation == 13U ? destination + source : destination - source;
			uint16_t oldExtend = m_SR & FlagExtend;
			if (operation == 9U || operation == 11U)
				SetSubFlags (source, destination, result,
					addressCompare ? 4U : size, false);
			else
				SetAddFlags (source, destination, result, size, false);
			if (operation == 11U)
				m_SR = (m_SR & ~FlagExtend) | oldExtend;
			if (operation != 11U)
			{
				uint32_t mask = SizeMask (size);
				m_D[destinationReg] = (m_D[destinationReg] & ~mask) | (result & mask);
			}
			return mode == 0U ? 4U : 8U;
		}
	}
	if ((opcode & 0xF1F8U) == 0xC140U) // EXG Dn,Dn
	{
		unsigned rx = (opcode >> 9) & 7U, ry = opcode & 7U;
		uint32_t value = m_D[rx];
		m_D[rx] = m_D[ry];
		m_D[ry] = value;
		return 6U;
	}
	if ((opcode & 0xF1F8U) == 0xC148U) // EXG An,An
	{
		unsigned rx = (opcode >> 9) & 7U, ry = opcode & 7U;
		uint32_t value = m_A[rx];
		m_A[rx] = m_A[ry];
		m_A[ry] = value;
		return 6U;
	}
	if ((opcode & 0xF1F8U) == 0xC188U) // EXG Dn,An
	{
		unsigned dataReg = (opcode >> 9) & 7U, addressReg = opcode & 7U;
		uint32_t value = m_D[dataReg];
		m_D[dataReg] = m_A[addressReg];
		m_A[addressReg] = value;
		return 6U;
	}
	if ((opcode & 0xF000U) == 0xC000U) // AND, MULU, MULS
	{
		unsigned opmode = (opcode >> 6) & 7U;
		unsigned dataReg = (opcode >> 9) & 7U;
		unsigned mode = (opcode >> 3) & 7U, eaReg = opcode & 7U;
		if (opmode == 3U || opmode == 7U) // MULU.W/MULS.W <ea>,Dn
		{
			if (!IsDataSourceEA (mode, eaReg) || mode == 1U)
				return RaiseException (4, instructionPC);
			uint32_t source = ReadEA (mode, eaReg, 2U);
			uint32_t result;
			if (opmode == 3U)
				result = (m_D[dataReg] & 0xFFFFU) * (source & 0xFFFFU);
			else
				result = static_cast<uint32_t> (static_cast<int32_t> (
					static_cast<int16_t> (m_D[dataReg]))
					* static_cast<int32_t> (static_cast<int16_t> (source)));
			m_D[dataReg] = result;
			SetLogicFlags (result);
			return 70U;
		}
		if (opmode <= 2U) // AND.<size> <ea>,Dn
		{
			unsigned size = opmode == 0U ? 1U : opmode == 1U ? 2U : 4U;
			if (!IsDataSourceEA (mode, eaReg) || mode == 1U)
				return RaiseException (4, instructionPC);
			uint32_t source = ReadEA (mode, eaReg, size);
			uint32_t result = (m_D[dataReg] & source) & SizeMask (size);
			uint32_t mask = SizeMask (size);
			m_D[dataReg] = (m_D[dataReg] & ~mask) | result;
			SetSizedLogicFlags (result, size);
			return mode == 0U ? 4U : 8U;
		}
		if (opmode >= 4U && opmode <= 6U) // AND.<size> Dn,<ea>
		{
			unsigned size = opmode == 4U ? 1U : opmode == 5U ? 2U : 4U;
			if (!IsDataAlterableEA (mode, eaReg))
				return RaiseException (4, instructionPC);
			uint32_t source = m_D[dataReg] & SizeMask (size);
			uint32_t destination = ReadEA (mode, eaReg, size);
			uint32_t result = (destination & source) & SizeMask (size);
			WriteEAAfterRead (mode, eaReg, size, result);
			SetSizedLogicFlags (result, size);
			return mode == 0U ? 4U : 8U;
		}
		return RaiseException (4, instructionPC);
	}
	if ((opcode & 0xF000U) == 0xE000U && (opcode & 0x00C0U) != 0x00C0U)
	{
		unsigned sizeCode = (opcode >> 6) & 3U;
		if (sizeCode == 3U) return RaiseException (4, instructionPC);
		unsigned size = sizeCode == 0U ? 1U : sizeCode == 1U ? 2U : 4U;
		unsigned reg = opcode & 7U;
		unsigned count = (opcode & 0x0020U)
			? (m_D[(opcode >> 9) & 7U] & 63U) : ((opcode >> 9) & 7U);
		if (count == 0U && !(opcode & 0x0020U)) count = 8U;
		bool left = (opcode & 0x0100U) != 0;
		unsigned type = (opcode >> 3) & 3U;
		uint32_t mask = SizeMask (size), sign = SignBit (size);
		uint32_t value = m_D[reg] & mask;
		bool carry = false, overflow = false;
		bool extend = (m_SR & FlagExtend) != 0;
		for (unsigned i = 0; i < count; ++i)
		{
			bool oldSign = (value & sign) != 0;
			if (left)
			{
				carry = oldSign;
				value = (value << 1) & mask;
				if (type == 0U && oldSign != ((value & sign) != 0)) overflow = true;
				if (type == 2U) value |= extend ? 1U : 0U;
				else if (type == 3U) value |= carry ? 1U : 0U;
			}
			else
			{
				carry = (value & 1U) != 0;
				value >>= 1;
				if (type == 0U && oldSign) value |= sign;
				if (type == 2U && extend) value |= sign;
				else if (type == 3U && carry) value |= sign;
			}
			if (type != 3U) extend = carry;
		}
		m_D[reg] = (m_D[reg] & ~mask) | (value & mask);
		m_SR &= static_cast<uint16_t> (~(ConditionMask | FlagOverflow));
		if (value == 0U) m_SR |= FlagZero;
		if (value & sign) m_SR |= FlagNegative;
		if (overflow) m_SR |= FlagOverflow;
		if (carry) m_SR |= FlagCarry;
		if (type != 3U)
		{
			m_SR &= static_cast<uint16_t> (~FlagExtend);
			if (extend) m_SR |= FlagExtend;
		}
		return 6U + count * 2U;
	}
	if ((opcode & 0xF0C0U) == 0xE0C0U) // One-bit memory shift/rotate
	{
		unsigned operation = (opcode >> 9) & 7U;
		unsigned mode = (opcode >> 3) & 7U, reg = opcode & 7U;
		if (!IsDataAlterableEA (mode, reg))
			return RaiseException (4U, instructionPC);
		uint16_t original = static_cast<uint16_t> (ReadEA (mode, reg, 2U));
		uint16_t value = original;
		bool left = (operation & 1U) != 0;
		bool carry = false;
		bool overflow = false;
		if (left)
		{
			carry = (value & 0x8000U) != 0;
			value = static_cast<uint16_t> (value << 1);
			if (operation == 1U)
				overflow = ((original ^ value) & 0x8000U) != 0;
			if (operation == 5U)
				value |= (m_SR & FlagExtend) ? 1U : 0U;
			else if (operation == 7U && carry)
				value |= 1U;
		}
		else
		{
			carry = (value & 1U) != 0;
			value >>= 1;
			if (operation == 0U) value |= original & 0x8000U;
			else if (operation == 4U && (m_SR & FlagExtend)) value |= 0x8000U;
			else if (operation == 6U && carry) value |= 0x8000U;
		}
		WriteEAAfterRead (mode, reg, 2U, value);
		m_SR &= static_cast<uint16_t> (~(ConditionMask | FlagOverflow));
		if (value == 0U) m_SR |= FlagZero;
		if (value & 0x8000U) m_SR |= FlagNegative;
		if (overflow) m_SR |= FlagOverflow;
		if (carry) m_SR |= FlagCarry;
		if (operation < 6U)
		{
			m_SR &= static_cast<uint16_t> (~FlagExtend);
			if (carry) m_SR |= FlagExtend;
		}
		return 8U;
	}
	if (opcode == 0x4E72U) // STOP #imm, supervisor only
	{
		uint16_t nextSR = Fetch16 ();
		if (m_SR & 0x2000U)
		{
			SetStatusRegister (nextSR);
			m_Stopped = true;
			return 4;
		}
		return RaiseException (8, instructionPC);
	}
	if (opcode == 0x4E70U) // RESET external devices, supervisor only
	{
		if (!(m_SR & 0x2000U)) return RaiseException (8, instructionPC);
		++m_ExternalResetCount;
		m_Bus.ResetDevices ();
		return 132U;
	}
	// Unimplemented 68030 coprocessor/MMU opcodes take the line-F exception;
	// reporting an ordinary illegal-instruction exception hides that path.
	if (m_Model == Model::M68030 && (opcode & 0xF000U) == 0xF000U)
		return RaiseException (11U, instructionPC);
	// A-line opcodes are the 68000 Line-A emulator trap. Kickstart and
	// applications use vector 10 to emulate or report these instructions;
	// treating them as illegal instructions (vector 4) bypasses that handler.
	if ((opcode & 0xF000U) == 0xA000U)
		return RaiseException (10U, instructionPC);
	return RaiseException (4, instructionPC); // Illegal instruction
}

} // namespace amiga
