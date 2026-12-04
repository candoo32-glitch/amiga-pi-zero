#include "amiga/machine.h"
#include "amiga/bmp_encoder.h"
#include "amiga/indexed_video.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <vector>

int main (int argc, char **argv)
{
	if (argc < 2)
	{
		std::fprintf (stderr, "usage: %s KICK.ROM [instruction-limit] [boot.adf] [frame.bmp]\n", argv[0]);
		return 2;
	}
	std::ifstream input (argv[1], std::ios::binary);
	std::vector<unsigned char> rom ((std::istreambuf_iterator<char> (input)),
		std::istreambuf_iterator<char> ());
	if (!input.is_open () || (rom.size () != 256U * 1024U
		&& rom.size () != 512U * 1024U))
	{
		std::fprintf (stderr, "invalid Kickstart image: %zu bytes\n", rom.size ());
		return 2;
	}
	unsigned long long limit = argc > 2 ? std::strtoull (argv[2], 0, 10)
		: 20000000ULL;
	unsigned long long stepLimit = limit > (~0ULL / 4ULL)
		? ~0ULL : limit * 4ULL;
	amiga::AmigaMachine machine;
	// Match the live A1200 profile: 2 MiB Chip RAM and 8 MiB Fast RAM,
	// without the A500 trapdoor Slow RAM window.
	amiga::MemoryConfig memory = {2U * 1024U * 1024U,
		0U, 8U * 1024U * 1024U};
	if (!machine.Initialize (memory, rom.data (), rom.size (),
		amiga::VideoStandard::NTSC))
	{
		std::fprintf (stderr, "machine initialization failed\n");
		return 1;
	}
	machine.CPU ().SetModel (amiga::M68KCPU::Model::M68030);
	machine.CPU ().Reset ();
	// This is an A1200 replay, so exercise the same AGA register and scanout
	// paths as the Pi firmware instead of silently replaying as ECS.
	machine.Chipset ().SetAGAEnabled (true);
	std::vector<unsigned char> adf;
	if (argc > 3)
	{
		std::ifstream disk (argv[3], std::ios::binary);
		adf.assign (std::istreambuf_iterator<char> (disk),
			std::istreambuf_iterator<char> ());
		if (!disk.is_open () || !machine.MountADF (adf.data (), adf.size ()))
		{
			std::fprintf (stderr, "invalid ADF image: %s (%zu bytes)\n",
				argv[3], adf.size ());
			return 2;
		}
		std::printf ("mounted ADF %s (%zu bytes)\n", argv[3], adf.size ());
	}
	// Follow the bitmap allocation identified by the prior guest trace from
	// reset onward, so writes made before BPLxPT is programmed are counted too.
	machine.Bus ().SetWriteWatchRegion (0x0057F8U, 32000U);
	auto &cpu = machine.CPU ();
	unsigned exceptions = 0;
	unsigned probeTraceCount = 0;
	unsigned startupWaitTraceCount = 0;
	unsigned startupScanTraceCount = 0;
	bool startupHandlerEntryShown = false;
	bool stoppedStateShown = false;
	struct TTraceEntry { unsigned pc, opcode, nextPC, cycles; };
	TTraceEntry recent[24] = {};
	unsigned recentCount = 0, recentNext = 0;
	unsigned frameTraceCount = 0;
	unsigned floppyRomCallTraceCount = 0;
	unsigned successfulTrackReadsCompared = 0;
	unsigned postTrackReadTraceRemaining = 0;
	unsigned romTransitionTraceCount = 0;
	unsigned exceptionTraceCount = 0;
	uint64_t exceptionVectorCounts[64] = {};
	uint64_t vector4TraceCount = 0;
	unsigned memoryWatchTraceCount = 0;
	bool loadSegPending = false;
	uint32_t loadSegReturnPC = 0;
	uint32_t loadSegStack = 0;
	unsigned loadSegTraceCount = 0;
	uint32_t loadWbCodeStart = 0;
	uint64_t loadWbInstructions = 0;
	bool loadWbCallPending = false;
	uint32_t loadWbCallReturnPC = 0;
	uint32_t loadWbCallStack = 0;
	uint32_t priorCurrentTask = 0;
	unsigned taskSwitchTraceCount = 0;
	unsigned workbenchTaskInstructionTraceCount = 0;
	bool workbenchScreenCallPending = false;
	uint32_t workbenchScreenCallReturnPC = 0;
	uint32_t workbenchScreenCallStack = 0;
	uint32_t workbenchScreenAddress = 0;
	struct TGraphicsCallTrace
	{
		uint32_t returnPC;
		uint32_t stack;
		int16_t lvo;
	};
	std::vector<TGraphicsCallTrace> graphicsCallTrace;
	uint32_t pcBuckets[1U << 16] = {};
	uint16_t priorDiskLen = machine.Chipset ().ReadCustom (0x024U);
	uint16_t priorDiskPointerHigh = machine.Chipset ().ReadCustom (0x020U);
	uint16_t priorDiskPointerLow = machine.Chipset ().ReadCustom (0x022U);
	uint32_t lastDiskTracePointer = (static_cast<uint32_t> (priorDiskPointerHigh)
		<< 16) | priorDiskPointerLow;
	uint16_t priorDiskSync = machine.Chipset ().ReadCustom (0x07EU);
	uint16_t priorAdkCon = machine.Chipset ().ReadCustom (0x010U);
	uint8_t priorCiaB = machine.Chipset ().ReadCIA (amiga::CIA::B, 1U);
	uint8_t priorCiaA = machine.Chipset ().ReadCIA (amiga::CIA::A, 0U);
	uint8_t priorCiaADirection = machine.Chipset ().ReadCIA (amiga::CIA::A, 2U);
	uint8_t priorCiaACRA = machine.Chipset ().ReadCIA (amiga::CIA::A, 14U);
	uint8_t priorCiaACRB = machine.Chipset ().ReadCIA (amiga::CIA::A, 15U);
	uint8_t priorCiaBCRA = machine.Chipset ().ReadCIA (amiga::CIA::B, 14U);
	uint8_t priorCiaBCRB = machine.Chipset ().ReadCIA (amiga::CIA::B, 15U);
	uint64_t emulatedCpuCycles = 0;
	uint64_t priorCIAWriteCount = machine.Bus ().CIAWriteCount ();
	uint64_t priorCustomWriteCount = machine.Bus ().CustomWriteCount ();
	unsigned ciaWriteTraceCount = 0;
	unsigned displayRegisterWriteTraceCount = 0;
	unsigned blitterRegisterWriteTraceCount = 0;
	unsigned timerSetupInstructionCount = 0;
	uint64_t lowMemoryVectorInstructions = 0;
	uint64_t slowRamInstructions = 0;
	uint64_t bootBlockEntryInstructions = 0;
	const uint32_t slowTraceRanges[][2] = {
		{0x00C17A00U, 0x00C17D00U},
		{0x00C1AB00U, 0x00C1AD00U},
		{0x00C1EA00U, 0x00C1ED00U},
		{0x00C1FE00U, 0x00C20000U},
		{0x00C35900U, 0x00C35A00U}
	};
	unsigned slowTraceCounts[sizeof slowTraceRanges / sizeof slowTraceRanges[0]] = {};
	std::printf ("start pc=%06X sp=%08X sr=%04X\n", cpu.ProgramCounter (),
		cpu.AddressRegister (7), cpu.StatusRegister ());
	unsigned long long i = 0;
	for (; i < stepLimit && cpu.InstructionCount () < limit; ++i)
	{
		unsigned pc = cpu.ProgramCounter ();
		unsigned opcode = machine.Bus ().Read16 (pc);
		uint32_t sysBase = machine.Bus ().Read32 (4U);
		uint32_t currentTask = sysBase != 0U
			? machine.Bus ().Read32 (sysBase + 0x114U) : 0U;
		if (currentTask != priorCurrentTask && taskSwitchTraceCount < 512U)
		{
			++taskSwitchTraceCount;
			char taskName[32] = {};
			uint32_t taskNameAddress = currentTask != 0U
				? machine.Bus ().Read32 (currentTask + 10U) : 0U;
			for (unsigned n = 0; n + 1U < sizeof taskName; ++n)
			{
				char c = static_cast<char> (
					machine.Bus ().Read8 (taskNameAddress + n));
				taskName[n] = c;
				if (c == '\0') break;
			}
			std::printf ("exec-task step=%llu pc=%06X task=%06X state=%u name=%s\n",
				static_cast<unsigned long long> (i), pc, currentTask,
				currentTask != 0U ? machine.Bus ().Read8 (currentTask + 15U) : 0U,
				taskName);
		}
		priorCurrentTask = currentTask;
		unsigned workbenchTraceLimit = workbenchScreenAddress != 0U
			? 1000000U : 50000U;
		if (currentTask != 0U
		    && workbenchTaskInstructionTraceCount < workbenchTraceLimit)
		{
			uint32_t taskName = machine.Bus ().Read32 (currentTask + 10U);
			const char wb[] = "Workbench";
			bool isWorkbenchTask = true;
			for (unsigned n = 0; n < sizeof wb; ++n)
				if (machine.Bus ().Read8 (taskName + n)
				    != static_cast<unsigned char> (wb[n]))
				{
					isWorkbenchTask = false;
					break;
				}
			if (isWorkbenchTask)
			{
				++workbenchTaskInstructionTraceCount;
				if (opcode == 0x4EAEU)
				{
					int16_t lvo = static_cast<int16_t> (
						machine.Bus ().Read16 (pc + 2U));
					uint32_t libraryName = machine.Bus ().Read32 (
						cpu.AddressRegister (6) + 10U);
					char name[32] = {};
					for (unsigned n = 0; n + 1U < sizeof name; ++n)
					{
						name[n] = static_cast<char> (
							machine.Bus ().Read8 (libraryName + n));
						if (name[n] == '\0') break;
					}
					std::printf ("workbench-library-call step=%llu pc=%06X lvo=%d base=%06X name=%s d0=%08X d1=%08X d2=%08X d3=%08X d4=%08X d5=%08X a0=%08X a1=%08X a2=%08X\n",
						static_cast<unsigned long long> (i), pc,
						lvo,
						cpu.AddressRegister (6), name, cpu.DataRegister (0),
						cpu.DataRegister (1), cpu.DataRegister (2),
						cpu.DataRegister (3), cpu.DataRegister (4),
						cpu.DataRegister (5),
						cpu.AddressRegister (0),
						cpu.AddressRegister (1),
						cpu.AddressRegister (2));
					if (lvo == -36 && name[0] == 'g')
					{
						uint32_t rp = cpu.AddressRegister (1) & 0x00FFFFFFU;
						uint32_t layer = machine.Bus ().Read32 (rp);
						uint32_t bitmap = machine.Bus ().Read32 (rp + 4U);
						std::printf ("blttemplate-structures step=%llu rp=%06X layer=%06X bitmap=%06X\n",
							static_cast<unsigned long long> (i), rp, layer, bitmap);
						for (unsigned n = 0; n < 16U; ++n)
							std::printf ("blttemplate-struct-word step=%llu rp+%02X=%08X layer+%02X=%08X bitmap+%02X=%08X\n",
								static_cast<unsigned long long> (i), n * 4U,
								machine.Bus ().Read32 (rp + n * 4U), n * 4U,
								machine.Bus ().Read32 (layer + n * 4U), n * 4U,
								machine.Bus ().Read32 (bitmap + n * 4U));
					}
					if (lvo == -960)
					{
						graphicsCallTrace.push_back ({(pc + 4U) & 0x00FFFFFFU,
							cpu.AddressRegister (7), lvo});
						std::printf ("bitmap-attr-call step=%llu bitmap=%06X attribute=%08X sp=%06X\n",
							static_cast<unsigned long long> (i),
							cpu.AddressRegister (0) & 0x00FFFFFFU,
							cpu.DataRegister (1), cpu.AddressRegister (7));
					}
					if (lvo == -612)
					{
						uint32_t tags = cpu.AddressRegister (1) & 0x00FFFFFFU;
						for (unsigned n = 0; n < 32U; ++n)
						{
							uint32_t tag = machine.Bus ().Read32 (tags + n * 8U);
							uint32_t data = machine.Bus ().Read32 (tags + n * 8U + 4U);
							std::printf ("open-screen-tag index=%u address=%06X tag=%08X data=%08X\n",
								n, tags + n * 8U, tag, data);
							if (tag == 0U) break;
						}
					}
					if (lvo == -612)
					{
						workbenchScreenCallPending = true;
						workbenchScreenCallReturnPC = (pc + 4U) & 0x00FFFFFFU;
						workbenchScreenCallStack = cpu.AddressRegister (7);
					}
				}
				if (workbenchTaskInstructionTraceCount <= 10000U
				    || (workbenchTaskInstructionTraceCount % 1000U) == 0U
				    || opcode == 0x4EAEU)
					std::printf ("workbench-task-pc step=%llu pc=%06X op=%04X A6=%08X D0=%08X D1=%08X A0=%08X A1=%08X\n",
						static_cast<unsigned long long> (i), pc, opcode,
						cpu.AddressRegister (6), cpu.DataRegister (0),
						cpu.DataRegister (1), cpu.AddressRegister (0),
						cpu.AddressRegister (1));
			}
		}
		if (workbenchScreenCallPending && opcode == 0x4EAEU)
		{
			int16_t lvo = static_cast<int16_t> (
				machine.Bus ().Read16 (pc + 2U));
			if (lvo == -210 || lvo == -216 || lvo == -222 || lvo == -384
			    || lvo == -918)
				graphicsCallTrace.push_back ({(pc + 4U) & 0x00FFFFFFU,
					cpu.AddressRegister (7), lvo});
			std::printf ("open-screen-inner-call step=%llu pc=%06X lvo=%d base=%06X d0=%08X d1=%08X d2=%08X d3=%08X d4=%08X a0=%08X a1=%08X sp=%06X\n",
				static_cast<unsigned long long> (i), pc,
				lvo,
				cpu.AddressRegister (6), cpu.DataRegister (0),
				cpu.DataRegister (1), cpu.DataRegister (2),
				cpu.DataRegister (3), cpu.DataRegister (4),
				cpu.AddressRegister (0),
				cpu.AddressRegister (1), cpu.AddressRegister (7));
		}
		if (pc == 0x00FCF9B4U)
		{
			uint32_t sp = cpu.AddressRegister (7);
			std::printf ("open-screen-call step=%llu sp=%06X return=%06X arg0=%08X arg1=%08X a5=%08X d0=%08X d1=%08X\n",
				static_cast<unsigned long long> (i), sp,
				machine.Bus ().Read32 (sp),
				machine.Bus ().Read32 (sp + 4U),
				machine.Bus ().Read32 (sp + 8U),
				cpu.AddressRegister (5), cpu.DataRegister (0),
				cpu.DataRegister (1));
		}
		if (loadWbCodeStart != 0U && pc >= loadWbCodeStart
		    && pc < loadWbCodeStart + 0x428U)
			++loadWbInstructions;
		for (unsigned range = 0;
		     range < sizeof slowTraceRanges / sizeof slowTraceRanges[0]; ++range)
		{
			if (pc < slowTraceRanges[range][0] || pc >= slowTraceRanges[range][1]
			    || slowTraceCounts[range] >= 40U) continue;
			++slowTraceCounts[range];
			std::printf ("slow-exec range=%u pc=%06X op=%04X d0=%08X d1=%08X a0=%08X a1=%08X a6=%08X sp=%08X\n",
				range, pc, machine.Bus ().Read16 (pc), cpu.DataRegister (0),
				cpu.DataRegister (1), cpu.AddressRegister (0),
				cpu.AddressRegister (1), cpu.AddressRegister (6),
				cpu.AddressRegister (7));
		}
		// Exec's low-memory jump table lives in this range too. Count the
		// actual boot-block entry separately; vector stubs at $4xx/$6xx are
		// ordinary OS calls and must not be reported as boot-block execution.
		uint64_t instructionsBefore = cpu.InstructionCount ();
		bool loadWbLibraryCall = loadWbCodeStart != 0U
			&& pc >= loadWbCodeStart && pc < loadWbCodeStart + 0x428U
			&& opcode == 0x4EAEU;
		uint32_t loadWbLibraryBase = loadWbLibraryCall
			? cpu.AddressRegister (6) : 0U;
		char loadWbLibraryName[32] = {};
		if (loadWbLibraryCall)
		{
			uint32_t name = machine.Bus ().Read32 (loadWbLibraryBase + 10U);
			for (unsigned n = 0; n + 1U < sizeof loadWbLibraryName; ++n)
			{
				char c = static_cast<char> (machine.Bus ().Read8 (name + n));
				loadWbLibraryName[n] = c;
				if (c == '\0') break;
			}
			std::printf ("loadwb-library-call step=%llu pc=%06X lvo=%d base=%06X name=%s d0=%08X d1=%08X d2=%08X a0=%08X a1=%08X\n",
				static_cast<unsigned long long> (i), pc,
				static_cast<int16_t> (machine.Bus ().Read16 (pc + 2U)),
				loadWbLibraryBase, loadWbLibraryName, cpu.DataRegister (0),
				cpu.DataRegister (1), cpu.DataRegister (2),
				cpu.AddressRegister (0), cpu.AddressRegister (1));
			loadWbCallPending = true;
			loadWbCallReturnPC = (pc + 4U) & 0x00FFFFFFU;
			loadWbCallStack = cpu.AddressRegister (7);
		}
		bool loadSegCall = opcode == 0x4EAEU
			&& machine.Bus ().Read16 (pc + 2U) == 0xFF6AU;
		uint32_t loadSegA6 = loadSegCall ? cpu.AddressRegister (6) : 0U;
		uint32_t loadSegName = loadSegCall
			? machine.Bus ().Read32 (loadSegA6 + 10U) : 0U;
		bool dosLoadSegCall = false;
		if (loadSegCall && loadSegName != 0U)
		{
			const char dosName[] = "dos.library";
			unsigned char match = 1U;
			for (unsigned n = 0; n < sizeof dosName; ++n)
				if (machine.Bus ().Read8 (loadSegName + n)
				    != static_cast<unsigned char> (dosName[n]))
				{
					match = 0U;
					break;
				}
			dosLoadSegCall = match != 0U;
		}
		if (dosLoadSegCall && loadSegTraceCount < 32U)
		{
			++loadSegTraceCount;
			loadSegPending = true;
			loadSegReturnPC = (pc + 4U) & 0x00FFFFFFU;
			loadSegStack = cpu.AddressRegister (7);
			std::printf ("dos-loadseg-enter step=%llu pc=%06X A6=%06X D1=%08X SP=%06X return=%06X\n",
				static_cast<unsigned long long> (i), pc, loadSegA6,
				cpu.DataRegister (1), loadSegStack, loadSegReturnPC);
		}
		if (pc == 0x00F80BE0U || pc == 0x00F80BBEU)
		{
			uint32_t sysBase = machine.Bus ().Read32 (4U);
			std::printf ("supervisor-entry step=%llu pc=%06X sr=%04X a5=%08X a6=%08X a7=%08X sysbase=%08X lvo-30=%08X trap0=%08X stack=%08X:%08X\n",
				static_cast<unsigned long long> (i), pc, cpu.StatusRegister (),
				cpu.AddressRegister (5), cpu.AddressRegister (6),
				cpu.AddressRegister (7), sysBase,
			machine.Bus ().Read32 ((sysBase - 30U) & 0x00FFFFFFU),
				machine.Bus ().Read32 (0x80U),
				machine.Bus ().Read32 (cpu.AddressRegister (7)),
				machine.Bus ().Read32 (cpu.AddressRegister (7) + 4U));
		}
		// FC016A is Kickstart's four-drive identification routine. Capture the
		// sampled /RDY bitstream and the caller's result so we can compare the
		// modeled drive signature against the ROM's subsequent enumeration.
		if ((pc == 0x00FC01A6U || pc == 0x00FC0148U
		     || pc == 0x00FC0158U) && floppyRomCallTraceCount < 96U)
		{
			++floppyRomCallTraceCount;
			std::printf ("drive-id-sample step=%llu pc=%06X D0=%08X D1=%08X D2=%08X D3=%08X A2=%08X A3=%08X PRA=%02X PRB=%02X\n",
				static_cast<unsigned long long> (i), pc,
				cpu.DataRegister (0), cpu.DataRegister (1),
				cpu.DataRegister (2), cpu.DataRegister (3),
				cpu.AddressRegister (2), cpu.AddressRegister (3),
				machine.Chipset ().ReadCIA (amiga::CIA::A, 0U),
				machine.Chipset ().ReadCIA (amiga::CIA::B, 1U));
		}
		if ((pc == 0x00FC53A4U || pc == 0x00FC5430U)
		    && floppyRomCallTraceCount < 160U)
		{
			++floppyRomCallTraceCount;
			unsigned sp = cpu.AddressRegister (7);
			std::printf ("trackdisk-read-%s step=%llu D0=%08X D1=%08X D2=%08X D3=%08X A0=%08X A1=%08X A2=%08X A3=%08X A4=%08X FP=%08X SP=%08X stack=%08X:%08X\n",
				pc == 0x00FC53A4U ? "entry" : "return",
				static_cast<unsigned long long> (i),
				cpu.DataRegister (0), cpu.DataRegister (1),
				cpu.DataRegister (2), cpu.DataRegister (3),
				cpu.AddressRegister (0), cpu.AddressRegister (1),
				cpu.AddressRegister (2), cpu.AddressRegister (3),
				cpu.AddressRegister (4), cpu.AddressRegister (5), sp,
				machine.Bus ().Read32 (sp), machine.Bus ().Read32 (sp + 4U));
			if (pc == 0x00FC53A4U)
			{
				uint32_t request = cpu.DataRegister (0) & 0x00FFFFFFU;
				std::printf ("trackdisk-request-candidate @%06X:", request);
				for (unsigned offset = 0; offset < 64U; offset += 2U)
					std::printf (" %04X", machine.Bus ().Read16 (request + offset));
				std::printf ("\n");
			}
			else if (cpu.DataRegister (0) == 0U
			         && successfulTrackReadsCompared < 4U
			         && adf.size () == amiga::ADFImage::DDImageBytes)
			{
				if (postTrackReadTraceRemaining == 0U)
					postTrackReadTraceRemaining = 10000U;
				// Compare the just-completed raw DMA against the track selected
				// at completion. Comparing the final RAM snapshot is misleading:
				// later retries overwrite this buffer and can move the drive.
				const uint32_t start = 0x001E8AU;
				const uint32_t end = (static_cast<uint32_t> (
					machine.Chipset ().ReadCustom (0x020U)) << 16)
					| machine.Chipset ().ReadCustom (0x022U);
				const unsigned track = static_cast<unsigned> (
					machine.Chipset ().FloppyCylinder ()) * 2U
					+ machine.Chipset ().FloppySide ();
				amiga::ADFImage diskCheck;
				uint16_t expectedTrack[amiga::ADFImage::RawTrackWords];
				if (end > start && ((end - start) & 1U) == 0U
				    && (end - start) / 2U <= 12000U
				    && diskCheck.Mount (adf.data (), adf.size ())
				    && diskCheck.EncodeTrack (track, expectedTrack,
						amiga::ADFImage::RawTrackWords))
				{
					const unsigned transferred = (end - start) / 2U;
					unsigned bestOffset = 0, bestMatches = 0;
					for (unsigned offset = 0;
					     offset < amiga::ADFImage::RawTrackWords; ++offset)
					{
						unsigned matches = 0;
						for (unsigned word = 0; word < transferred; ++word)
							matches += machine.Bus ().Read16 (start + word * 2U)
								== expectedTrack[(offset + word)
									% amiga::ADFImage::RawTrackWords];
						if (matches > bestMatches)
						{
							bestMatches = matches;
							bestOffset = offset;
						}
					}
					std::printf ("disk-track-compare-success #%u track=%u cylinder=%u side=%u buffer=%06X words=%u best-circular-offset=%u exact-words=%u\n",
						++successfulTrackReadsCompared, track,
						machine.Chipset ().FloppyCylinder (),
						machine.Chipset ().FloppySide (), start, transferred,
						bestOffset, bestMatches);
				}
			}
		}
		if ((opcode & 0xFFF0U) == 0x4E40U)
			std::printf ("trap-instruction step=%llu pc=%06X opcode=%04X sr=%04X a5=%08X a7=%08X vector=%08X\n",
				static_cast<unsigned long long> (i), pc, opcode,
				cpu.StatusRegister (), cpu.AddressRegister (5),
				cpu.AddressRegister (7), machine.Bus ().Read32 (0x80U));
		if ((pc == 0x00FC523CU || pc == 0x00FC524CU)
		    && floppyRomCallTraceCount < 64U)
		{
			++floppyRomCallTraceCount;
			unsigned a3 = cpu.AddressRegister (3);
			unsigned sp = cpu.AddressRegister (7);
			std::printf ("floppy-rom-call step=%llu pc=%06X op=%04X D0=%08X D1=%08X A3=%06X A3+97=%02X A7=%06X return=%08X CIAA-PRA=%02X\n",
				static_cast<unsigned long long> (i), pc, opcode,
				cpu.DataRegister (0), cpu.DataRegister (1), a3,
				machine.Bus ().Read8 (a3 + 97U), sp,
				machine.Bus ().Read32 (sp),
				machine.Chipset ().ReadCIA (amiga::CIA::A, 0U));
		}
		if (pc >= 0x00000400U && pc < 0x00000800U
		    && lowMemoryVectorInstructions <= 240U)
			std::printf ("low-memory-vector step=%llu pc=%06X op=%04X d0=%08X d1=%08X a0=%08X a1=%08X a6=%08X sp=%06X\n",
				static_cast<unsigned long long> (i), pc, opcode,
				cpu.DataRegister (0), cpu.DataRegister (1),
				cpu.AddressRegister (0), cpu.AddressRegister (1),
				cpu.AddressRegister (6), cpu.AddressRegister (7));
		if (i > 2200000ULL && pc >= 0x00FBCB40U
		    && pc <= 0x00FBCBF0U
		    && timerSetupInstructionCount < 500U)
		{
			++timerSetupInstructionCount;
			std::printf ("timer-setup step=%llu pc=%06X op=%04X D0=%08X D1=%08X D2=%08X A0=%08X A1=%08X A2=%08X A6=%08X\n",
				static_cast<unsigned long long> (i), pc, opcode,
				cpu.DataRegister (0), cpu.DataRegister (1),
				cpu.DataRegister (2), cpu.AddressRegister (0),
				cpu.AddressRegister (1), cpu.AddressRegister (2),
				cpu.AddressRegister (6));
		}
		if ((pc == 0x00F8363EU || pc == 0x00F83644U
		     || pc == 0x00F8364CU || pc == 0x00F83650U
		     || pc == 0x00F83654U || pc == 0x00F83658U
		     || pc == 0x00F8365CU || pc == 0x00F83660U
		     || pc == 0x00F80440U || pc == 0x00F831EAU)
		    && probeTraceCount < 40U)
		{
			++probeTraceCount;
			std::printf ("ROM-probe step=%llu pc=%06X op=%04X D0=%08X D1=%08X sr=%04X SERDATR=%04X CIAA-PRA=%02X\n",
				 i, pc, opcode, cpu.DataRegister (0), cpu.DataRegister (1),
				 cpu.StatusRegister (), machine.Bus ().Read16 (0x00DFF018U),
				 machine.Chipset ().ReadCIA (amiga::CIA::A, 0));
		}
		if (pc == 0x00F80E5AU && i % 200000ULL == 0U
		    && startupWaitTraceCount < 100U)
		{
			++startupWaitTraceCount;
			std::printf ("startup-wait step=%llu D0=%08X D1=%08X D2=%08X D4=%08X A4=%08X memA4=%04X\n",
				i, cpu.DataRegister (0), cpu.DataRegister (1),
				cpu.DataRegister (2), cpu.DataRegister (4),
				cpu.AddressRegister (4),
				machine.Bus ().Read16 (cpu.AddressRegister (4)));
		}
		if (pc == 0x00F80E42U || pc == 0x00F80E64U
		    || pc == 0x00F80E76U
		    || (pc == 0x00F80E5AU && i % 200000ULL == 0U))
		{
			if (startupScanTraceCount < 100U)
			{
				++startupScanTraceCount;
				std::printf ("memory-scan step=%llu pc=%06X op=%04X D0=%08X D1=%08X D2=%08X D4=%08X A4=%08X word=%04X\n",
					i, pc, opcode, cpu.DataRegister (0), cpu.DataRegister (1),
					cpu.DataRegister (2), cpu.DataRegister (4),
					cpu.AddressRegister (4),
					machine.Bus ().Read16 (cpu.AddressRegister (4)));
			}
		}
		if ((pc == 0x00F80BE0U || opcode == 0x4E73U)
		    && (i < 100000U || i > 1500000U)
		    && frameTraceCount < 32U)
		{
			++frameTraceCount;
			unsigned sp = cpu.AddressRegister (7);
			std::printf ("frame-trace step=%llu pc=%06X op=%04X sr=%04X sp=%06X words=%04X %04X %04X %04X\n",
				 i, pc, opcode, cpu.StatusRegister (), sp,
				 machine.Bus ().Read16 (sp),
				 machine.Bus ().Read16 (sp + 2U),
				 machine.Bus ().Read16 (sp + 4U),
				 machine.Bus ().Read16 (sp + 6U));
		}
		if (pc >= 0x00F83600U && pc <= 0x00F83660U
		    && i % 100000ULL == 0U)
			std::printf ("probe-state step=%llu pc=%06X D0=%08X D1=%08X sr=%04X\n",
				 i, pc, cpu.DataRegister (0), cpu.DataRegister (1),
				 cpu.StatusRegister ());
		uint64_t exceptionCount = cpu.ExceptionCount ();
		uint64_t watchedWrites = machine.Bus ().WriteWatchCount ();
		unsigned priorFloppyCylinder = machine.Chipset ().FloppyCylinder ();
		unsigned cycles = static_cast<unsigned> (machine.RunForCycles (1U));
		emulatedCpuCycles += cycles;
		for (size_t call = graphicsCallTrace.size (); call > 0U; --call)
		{
			const TGraphicsCallTrace &pending = graphicsCallTrace[call - 1U];
			if (cpu.ProgramCounter () == pending.returnPC
			    && cpu.AddressRegister (7) == pending.stack)
			{
				std::printf ("graphics-library-return step=%llu lvo=%d d0=%08X d1=%08X d2=%08X d3=%08X d4=%08X a0=%08X a1=%08X\n",
					static_cast<unsigned long long> (i), pending.lvo,
					cpu.DataRegister (0), cpu.DataRegister (1),
					cpu.DataRegister (2), cpu.DataRegister (3),
					cpu.DataRegister (4),
					cpu.AddressRegister (0), cpu.AddressRegister (1));
				graphicsCallTrace.erase (graphicsCallTrace.begin ()
					+ static_cast<std::vector<TGraphicsCallTrace>::difference_type> (call - 1U));
			}
		}
		if (workbenchScreenCallPending
		    && cpu.ProgramCounter () == workbenchScreenCallReturnPC
		    && cpu.AddressRegister (7) == workbenchScreenCallStack)
		{
			workbenchScreenAddress = cpu.DataRegister (0) & 0x00FFFFFFU;
			std::printf ("workbench-open-screen-return step=%llu d0=%08X pc=%06X\n",
				static_cast<unsigned long long> (i), cpu.DataRegister (0),
				workbenchScreenCallReturnPC);
			if (workbenchScreenAddress != 0U)
			{
				const uint32_t rastPort = workbenchScreenAddress + 0x54U;
				const uint32_t rastPortBitmap = machine.Bus ().Read32 (rastPort + 4U)
					& 0x00FFFFFFU;
				const uint32_t embeddedBitmap = workbenchScreenAddress + 0xB8U;
				std::printf ("workbench-screen-layout screen=%06X width=%u height=%u rastport-bitmap=%06X embedded-bitmap=%06X\n",
					workbenchScreenAddress,
					machine.Bus ().Read16 (workbenchScreenAddress + 0x0CU),
					machine.Bus ().Read16 (workbenchScreenAddress + 0x0EU),
					rastPortBitmap, embeddedBitmap);
				const uint32_t bitmaps[] = {rastPortBitmap, embeddedBitmap};
				const char *labels[] = {"rastport", "screen"};
				for (unsigned bitmap = 0; bitmap < 2U; ++bitmap)
				{
					uint32_t address = bitmaps[bitmap];
					if (address == 0U) continue;
					unsigned depth = machine.Bus ().Read8 (address + 5U);
					if (depth > 8U) depth = 8U;
					std::printf ("workbench-bitmap source=%s address=%06X bytes-row=%u rows=%u flags=%02X depth=%u planes=",
						labels[bitmap], address,
						machine.Bus ().Read16 (address),
						machine.Bus ().Read16 (address + 2U),
						machine.Bus ().Read8 (address + 4U), depth);
					for (unsigned plane = 0; plane < depth; ++plane)
						std::printf ("%s%06X", plane == 0U ? "" : ",",
							machine.Bus ().Read32 (address + 8U + plane * 4U)
								& 0x00FFFFFFU);
					std::printf ("\n");
				}
				// The original 50,000-instruction capture ended during OpenScreen.
				// Start a fresh, bounded window so we can see whether Workbench
				// draws icons or blocks waiting after the screen is established.
				workbenchTaskInstructionTraceCount = 0U;
				std::printf ("workbench-post-screen-trace-begin screen=%06X limit=1000000 sample=1000\n",
					workbenchScreenAddress);
			}
			workbenchScreenCallPending = false;
		}
		if (loadWbCallPending && cpu.ProgramCounter () == loadWbCallReturnPC
		    && cpu.AddressRegister (7) == loadWbCallStack)
		{
			std::printf ("loadwb-library-return step=%llu pc=%06X d0=%08X d1=%08X a0=%08X a1=%08X\n",
				static_cast<unsigned long long> (i), loadWbCallReturnPC,
				cpu.DataRegister (0), cpu.DataRegister (1),
				cpu.AddressRegister (0), cpu.AddressRegister (1));
			loadWbCallPending = false;
		}
		if (loadSegPending && cpu.ProgramCounter () == loadSegReturnPC
		    && cpu.AddressRegister (7) == loadSegStack)
		{
			uint32_t segment = cpu.DataRegister (0) << 2;
			std::printf ("dos-loadseg-return step=%llu pc=%06X D0=%08X segment=%06X words=",
				static_cast<unsigned long long> (i), loadSegReturnPC,
				cpu.DataRegister (0), segment);
			for (unsigned n = 0; n < 12U; ++n)
				std::printf ("%04X%s", machine.Bus ().Read16 (segment + n * 2U),
					n == 11U ? "\n" : " ");
			const uint16_t signature[] = {0x4E55U, 0xFFC0U, 0x48E7U,
				0x3732U, 0x307CU, 0x0004U, 0x2450U, 0x204AU};
			bool isLoadWB = segment != 0U;
			for (unsigned n = 0; n < sizeof signature / sizeof signature[0]; ++n)
				isLoadWB = isLoadWB
					&& machine.Bus ().Read16 (segment + 4U + n * 2U)
						== signature[n];
			if (isLoadWB && loadWbCodeStart == 0U)
			{
				loadWbCodeStart = segment + 4U;
				std::printf ("loadwb-code-loaded address=%06X bytes=1064\n",
					loadWbCodeStart);
				std::ofstream loadWb (".build-tmp/loadwb-runtime-loaded.bin",
					std::ios::binary);
				if (loadWb.is_open ())
				{
					for (unsigned offset = 0; offset < 0x428U; ++offset)
						loadWb.put (static_cast<char> (
							machine.Bus ().Read8 (loadWbCodeStart + offset)));
				}
			}
			loadSegPending = false;
		}
		if (cpu.InstructionCount () != instructionsBefore)
		{
			++pcBuckets[(pc & 0x00FFFFFFU) >> 8];
			if (pc >= 0x00000400U && pc < 0x00000800U)
				++lowMemoryVectorInstructions;
			if (pc >= 0x00C00000U && pc < 0x00C80000U)
				++slowRamInstructions;
			if (pc == 0x00000400U)
				++bootBlockEntryInstructions;
		}
		uint64_t customWriteCount = machine.Bus ().CustomWriteCount ();
		for (uint64_t write = priorCustomWriteCount + 1U;
		     write <= customWriteCount; ++write)
		{
			uint16_t offset = 0, value = 0;
			if (!machine.Bus ().CustomWriteAt (write, &offset, &value)) continue;
			bool diskRegister = offset >= 0x020U && offset <= 0x024U;
			bool blitterRegister = offset >= 0x040U && offset <= 0x074U;
			if (blitterRegister && blitterRegisterWriteTraceCount < 100000U)
			{
				++blitterRegisterWriteTraceCount;
				std::printf ("blitter-register-write step=%llu pc=%06X op=%04X reg=%03X value=%04X BLTCON0=%04X BLTCON1=%04X BLTSIZE=%04X DMACONR=%04X\n",
					static_cast<unsigned long long> (i), pc, opcode, offset, value,
					machine.Chipset ().ReadCustom (0x040U),
					machine.Chipset ().ReadCustom (0x042U),
					machine.Chipset ().ReadCustom (0x058U),
					machine.Chipset ().ReadCustom (0x002U));
			}
			if (diskRegister)
				std::printf ("disk-register-write step=%llu pc=%06X op=%04X reg=%03X value=%04X DSKPTH=%04X DSKPTL=%04X DSKLEN=%04X CIAB=%02X\n",
					static_cast<unsigned long long> (i), pc, opcode, offset, value,
					machine.Chipset ().ReadCustom (0x020U),
					machine.Chipset ().ReadCustom (0x022U),
					machine.Chipset ().ReadCustom (0x024U),
					machine.Chipset ().ReadCIA (amiga::CIA::B, 1U));
			bool displayRegister = (offset >= 0x080U && offset <= 0x08AU)
				|| (offset >= 0x08EU && offset <= 0x096U)
				|| (offset >= 0x0E0U && offset <= 0x0F6U)
				|| (offset >= 0x100U && offset <= 0x10EU)
				|| offset == 0x1FCU; // AGA FMODE probe: ECS should ignore it.
			bool scanoutRegister = (offset >= 0x080U && offset <= 0x08AU)
				|| (offset >= 0x0E0U && offset <= 0x0F6U)
				|| offset == 0x100U;
			if (!displayRegister
			    || (displayRegisterWriteTraceCount >= 2048U
				&& !(i > 8000000ULL && scanoutRegister)))
				continue;
			++displayRegisterWriteTraceCount;
			std::printf ("display-register-write step=%llu pc=%06X op=%04X reg=%03X value=%04X BPL1=%04X:%04X BPL2=%04X:%04X BPLCON0=%04X DMACON=%04X\n",
				static_cast<unsigned long long> (i), pc, opcode, offset, value,
				machine.Chipset ().ReadCustom (0x0E0U),
				machine.Chipset ().ReadCustom (0x0E2U),
				machine.Chipset ().ReadCustom (0x0E4U),
				machine.Chipset ().ReadCustom (0x0E6U),
				machine.Chipset ().ReadCustom (0x100U),
				machine.Chipset ().ReadCustom (0x002U));
		}
		priorCustomWriteCount = customWriteCount;
		uint64_t ciaWriteCount = machine.Bus ().CIAWriteCount ();
		uint32_t ciaAddress = machine.Bus ().LastCIAWriteAddress ();
		if (ciaWriteCount != priorCIAWriteCount
		    && ciaAddress >= 0x00BFD000U
		    && ((ciaAddress - 0x00BFD000U) & 0xFFU) == 0U)
		{
			unsigned reg = (ciaAddress - 0x00BFD000U) >> 8;
			if (reg == 1U || reg == 3U)
				std::printf ("floppy-control step=%llu pc=%06X op=%04X reg=%u value=%02X PRB=%02X DDRB=%02X selected=%u motor=%u cylinder=%u->%u side=%u\n",
					static_cast<unsigned long long> (i), pc, opcode, reg,
					machine.Bus ().LastCIAWriteValue (),
					machine.Chipset ().ReadCIA (amiga::CIA::B, 1U),
					machine.Chipset ().ReadCIA (amiga::CIA::B, 3U),
					(machine.Chipset ().ReadCIA (amiga::CIA::B, 1U) & 0x08U) == 0U,
					(machine.Chipset ().ReadCIA (amiga::CIA::B, 1U) & 0x80U) == 0U,
					priorFloppyCylinder, machine.Chipset ().FloppyCylinder (),
					machine.Chipset ().FloppySide ());
		}
		bool timerRegisterWrite = false;
		const uint32_t ciaBases[2] = {0x00BFE001U, 0x00BFD000U};
		for (unsigned base = 0; base < 2U; ++base)
		{
			if (ciaAddress >= ciaBases[base])
			{
				uint32_t delta = ciaAddress - ciaBases[base];
				if ((delta & 0xFFU) == 0U)
				{
					unsigned reg = delta >> 8;
					timerRegisterWrite = (reg >= 4U && reg <= 7U)
						|| reg >= 13U;
				}
			}
		}
		if (ciaWriteCount != priorCIAWriteCount && timerRegisterWrite
		    && ciaWriteTraceCount < 4096U)
		{
			++ciaWriteTraceCount;
			std::printf ("cia-write n=%llu step=%llu pc=%06X op=%04X address=%08X value=%02X\n",
				static_cast<unsigned long long> (ciaWriteCount),
				static_cast<unsigned long long> (i), pc, opcode,
				machine.Bus ().LastCIAWriteAddress (),
				machine.Bus ().LastCIAWriteValue ());
		}
		priorCIAWriteCount = ciaWriteCount;
		if (i != 0U && i % 10000000ULL == 0U)
		{
			for (unsigned plane = 0; plane < 2U; ++plane)
			{
				uint32_t pointer =
					(static_cast<uint32_t> (machine.Chipset ().ReadCustom (
						0x0E0U + plane * 4U)) << 16)
					| machine.Chipset ().ReadCustom (0x0E2U + plane * 4U);
				unsigned nonzero = 0;
				for (unsigned word = 0; word < 256U; ++word)
					nonzero += machine.Bus ().Read16 (pointer + word * 2U) != 0U;
				std::printf ("bitplane-progress step=%llu plane=%u ptr=%06X nonzero-first256=%u\n",
					static_cast<unsigned long long> (i), plane + 1U,
					pointer, nonzero);
			}
		}
		uint16_t diskLen = machine.Chipset ().ReadCustom (0x024U);
		uint16_t diskPointerHigh = machine.Chipset ().ReadCustom (0x020U);
		uint16_t diskPointerLow = machine.Chipset ().ReadCustom (0x022U);
		uint16_t diskSync = machine.Chipset ().ReadCustom (0x07EU);
		uint16_t adkCon = machine.Chipset ().ReadCustom (0x010U);
		uint8_t ciaB = machine.Chipset ().ReadCIA (amiga::CIA::B, 1U);
		uint8_t ciaA = machine.Chipset ().ReadCIA (amiga::CIA::A, 0U);
		uint8_t ciaADirection = machine.Chipset ().ReadCIA (amiga::CIA::A, 2U);
		uint32_t diskPointer = (static_cast<uint32_t> (diskPointerHigh) << 16)
			| diskPointerLow;
		bool diskProgressSample = (diskPointer & 0x01FFU) == 0U
			&& diskPointer != lastDiskTracePointer;
		if (diskLen != priorDiskLen || diskPointerHigh != priorDiskPointerHigh
		    || diskSync != priorDiskSync
		    || adkCon != priorAdkCon || ciaB != priorCiaB
		    || ciaA != priorCiaA || ciaADirection != priorCiaADirection
		    || diskProgressSample)
		{
			std::printf ("disk-io step=%llu cpu-cycles=%llu pc=%06X op=%04X DSKLEN=%04X DSKPTR=%04X:%04X DSKSYNC=%04X ADKCON=%04X DSKBYTR=%04X CIAB-PRB=%02X CIAA-PRA=%02X CIAA-DDRA=%02X cylinder=%u side=%u\n",
				 i, static_cast<unsigned long long> (emulatedCpuCycles), pc,
				opcode, diskLen, diskPointerHigh, diskPointerLow,
				 diskSync, adkCon, machine.Chipset ().ReadCustom (0x01AU), ciaB,
				 ciaA, ciaADirection, machine.Chipset ().FloppyCylinder (),
				 machine.Chipset ().FloppySide ());
			priorDiskLen = diskLen;
			priorDiskPointerHigh = diskPointerHigh;
			priorDiskPointerLow = diskPointerLow;
			if (diskProgressSample) lastDiskTracePointer = diskPointer;
			priorDiskSync = diskSync;
			priorAdkCon = adkCon;
			priorCiaB = ciaB;
			priorCiaA = ciaA;
			priorCiaADirection = ciaADirection;
		}
		uint8_t ciaACRA = machine.Chipset ().ReadCIA (amiga::CIA::A, 14U);
		uint8_t ciaACRB = machine.Chipset ().ReadCIA (amiga::CIA::A, 15U);
		uint8_t ciaBCRA = machine.Chipset ().ReadCIA (amiga::CIA::B, 14U);
		uint8_t ciaBCRB = machine.Chipset ().ReadCIA (amiga::CIA::B, 15U);
		if (ciaACRA != priorCiaACRA || ciaACRB != priorCiaACRB
		    || ciaBCRA != priorCiaBCRA || ciaBCRB != priorCiaBCRB)
		{
			std::printf ("cia-timer step=%llu cpu-cycles=%llu pc=%06X op=%04X CRA=%02X CRB=%02X TA=%04X TB=%04X B-CRA=%02X B-CRB=%02X\n",
				static_cast<unsigned long long> (i),
				static_cast<unsigned long long> (emulatedCpuCycles), pc,
				opcode, ciaACRA, ciaACRB,
				static_cast<unsigned> (machine.Chipset ().ReadCIA (amiga::CIA::A, 4U)
					| (static_cast<unsigned> (machine.Chipset ().ReadCIA (amiga::CIA::A, 5U)) << 8)),
				static_cast<unsigned> (machine.Chipset ().ReadCIA (amiga::CIA::A, 6U)
					| (static_cast<unsigned> (machine.Chipset ().ReadCIA (amiga::CIA::A, 7U)) << 8)),
				ciaBCRA, ciaBCRB);
			priorCiaACRA = ciaACRA;
			priorCiaACRB = ciaACRB;
			priorCiaBCRA = ciaBCRA;
			priorCiaBCRB = ciaBCRB;
		}
		unsigned nextPC = cpu.ProgramCounter ();
		if (postTrackReadTraceRemaining != 0U
		    && cpu.InstructionCount () != instructionsBefore)
		{
			std::printf ("post-track-read step=%llu %06X:%04X -> %06X SR=%04X",
				static_cast<unsigned long long> (i), pc, opcode, nextPC,
				cpu.StatusRegister ());
			for (unsigned reg = 0; reg < 4U; ++reg)
				std::printf (" D%u=%08X", reg, cpu.DataRegister (reg));
			for (unsigned reg = 0; reg < 4U; ++reg)
				std::printf (" A%u=%08X", reg, cpu.AddressRegister (reg));
			std::printf ("\n");
			--postTrackReadTraceRemaining;
		}
		if (!startupHandlerEntryShown && nextPC >= 0x00F83600U
		    && nextPC < 0x00F83700U)
		{
			startupHandlerEntryShown = true;
			std::printf ("F836-entry step=%llu from=%06X op=%04X to=%06X sr=%04X a7=%06X\n",
				i, pc, opcode, nextPC, cpu.StatusRegister (),
				cpu.AddressRegister (7));
			for (unsigned n = 0; n < recentCount; ++n)
			{
				const TTraceEntry &entry = recent[(recentNext + n) % 24U];
				std::printf ("  prior %06X:%04X -> %06X cyc=%u\n",
					entry.pc, entry.opcode, entry.nextPC, entry.cycles);
			}
		}
		// The bitmap is mostly zero after Workbench opens its screen. Preserve
		// the first nonzero writes as well as the initial clearing writes so a
		// sparse/blank desktop can be attributed to the guest drawing path.
		if (machine.Bus ().WriteWatchCount () != watchedWrites
		    && machine.Bus ().LastWriteWatchValue () != 0U
		    && memoryWatchTraceCount < 4096U)
		{
			++memoryWatchTraceCount;
			std::printf ("memory-watch step=%llu pc=%06X op=%04X A7=%06X address=%06X value=%08X writes=%llu\n",
				i, pc, opcode, cpu.AddressRegister (7),
				machine.Bus ().LastWriteWatchAddress (),
				machine.Bus ().LastWriteWatchValue (),
				static_cast<unsigned long long> (machine.Bus ().WriteWatchCount ()));
		}
		if (pc >= 0x00F80000U && nextPC < 0x00F80000U
		    && romTransitionTraceCount < 32U)
		{
			++romTransitionTraceCount;
			std::printf ("ROM-to-low-memory transition step=%llu from=%06X op=%04X to=%06X\n",
				i, pc, opcode, nextPC);
			std::printf (" A6=%08X A7=%08X target=%04X %04X %04X %04X popped-return=%08X\n",
				cpu.AddressRegister (6), cpu.AddressRegister (7),
				machine.Bus ().Read16 (nextPC),
				machine.Bus ().Read16 (nextPC + 2U),
				machine.Bus ().Read16 (nextPC + 4U),
				machine.Bus ().Read16 (nextPC + 6U),
				machine.Bus ().Read32 (cpu.AddressRegister (7) - 4U));
			for (unsigned n = 0; n < recentCount; ++n)
			{
				const TTraceEntry &entry = recent[(recentNext + n) % 24U];
				std::printf ("  prior %06X:%04X -> %06X cyc=%u\n",
					entry.pc, entry.opcode, entry.nextPC, entry.cycles);
			}
		}
		if (nextPC >= 0x00200000U && nextPC < 0x00A00000U
		    && !(pc >= 0x00200000U && pc < 0x00A00000U))
		{
			std::printf ("fast-RAM entry step=%llu from=%06X op=%04X to=%06X\n",
				i, pc, opcode, nextPC);
			std::printf (" code-at-2000F8=%08X\n",
				machine.Bus ().Read32 (0x002000F8U));
		}
		bool exceptionEntry = cpu.ExceptionCount () != exceptionCount;
		if (exceptionEntry)
		{
			unsigned vector = cpu.LastExceptionVector ();
			if (vector < sizeof exceptionVectorCounts / sizeof exceptionVectorCounts[0])
				++exceptionVectorCounts[vector];
			if (vector == 4U && vector4TraceCount < 32U)
			{
				++vector4TraceCount;
				std::printf ("vector4-detail step=%llu pc=%06X op=%04X fetched=%04X site=%08X sr=%04X handler=%06X\n",
					static_cast<unsigned long long> (i), pc, opcode,
					cpu.LastFetchedOpcode (), cpu.LastExceptionSite (),
					cpu.StatusRegister (), nextPC);
			}
		}
		if (exceptionEntry && exceptionTraceCount < 128U)
		{
			++exceptionTraceCount;
			++exceptions;
			std::printf ("exception vector=%u step=%llu pc=%06X op=%04X fetched=%04X handler=%06X cycles=%u site=%08X reset-word=%04X vector8=%06X\n",
				cpu.LastExceptionVector (), i, pc, opcode,
				cpu.LastFetchedOpcode (), nextPC, cycles,
				cpu.LastExceptionSite (), machine.Bus ().Read16 (0),
				machine.Bus ().Read32 (0x20U));
			for (unsigned reg = 0; reg < 8U; ++reg)
				std::printf (" D%u=%08X", reg, cpu.DataRegister (reg));
			std::printf ("\n");
			for (unsigned reg = 0; reg < 8U; ++reg)
				std::printf (" A%u=%08X", reg, cpu.AddressRegister (reg));
			std::printf ("\n");
			for (unsigned n = 0; n < recentCount; ++n)
			{
				const TTraceEntry &entry = recent[(recentNext + n) % 24U];
				std::printf ("  prior %06X:%04X -> %06X cyc=%u\n",
					entry.pc, entry.opcode, entry.nextPC, entry.cycles);
			}
		}
		if (i < 240U || exceptionEntry || i % 1000000ULL == 0U)
		{
			std::printf ("%8llu %06X:%04X -> %06X cyc=%u sr=%04X d0=%08X a7=%08X\n",
				i, pc, opcode, nextPC, cycles, cpu.StatusRegister (),
				cpu.DataRegister (0), cpu.AddressRegister (7));
		}
		if (cpu.Stopped () && !stoppedStateShown)
		{
			stoppedStateShown = true;
			std::printf ("CPU stopped at %06X after %llu guest instructions (%llu scheduler steps)\n",
				nextPC,
				static_cast<unsigned long long> (cpu.InstructionCount ()), i + 1U);
			std::printf (" stopped-state sr=%04X irq-level=%u DMACON=%04X INTENA=%04X INTREQ=%04X VHPOSR=%04X\n",
				cpu.StatusRegister (), machine.Bus ().InterruptLevel (),
				machine.Chipset ().ReadCustom (0x002U),
				machine.Chipset ().ReadCustom (0x01CU),
				machine.Chipset ().ReadCustom (0x01EU),
				machine.Chipset ().ReadCustom (0x006U));
			std::printf (" display-state BPLCON0=%04X DIWSTRT=%04X DIWSTOP=%04X BPL1PT=%04X:%04X COLOR00=%04X\n",
				machine.Chipset ().ReadCustom (0x100U),
				machine.Chipset ().ReadCustom (0x08EU),
				machine.Chipset ().ReadCustom (0x090U),
				machine.Chipset ().ReadCustom (0x0E0U),
				machine.Chipset ().ReadCustom (0x0E2U),
				machine.Chipset ().ReadCustom (0x180U));
			for (unsigned n = 0; n < recentCount; ++n)
			{
				const TTraceEntry &entry = recent[(recentNext + n) % 24U];
				std::printf ("  stop-prior %06X:%04X -> %06X cyc=%u\n",
					entry.pc, entry.opcode, entry.nextPC, entry.cycles);
			}
		}
		recent[recentNext] = {pc, opcode, nextPC, cycles};
		recentNext = (recentNext + 1U) % 24U;
		if (recentCount < 24U) ++recentCount;
	}
	std::printf ("end pc=%06X guest-instructions=%llu scheduler-steps=%llu scheduler-step-limit=%llu stopped=%u exceptions=%u\n",
		cpu.ProgramCounter (),
		static_cast<unsigned long long> (cpu.InstructionCount ()), i, stepLimit,
		cpu.Stopped () ? 1U : 0U, exceptions);
	for (unsigned vector = 0; vector < sizeof exceptionVectorCounts / sizeof exceptionVectorCounts[0]; ++vector)
		if (exceptionVectorCounts[vector])
			std::printf ("exception-vector-count vector=%u count=%llu\n", vector,
				static_cast<unsigned long long> (exceptionVectorCounts[vector]));
	std::printf ("low-memory-vector instructions (000400-0007FF)=%llu; boot-block entry at 000400=%llu\n",
		static_cast<unsigned long long> (lowMemoryVectorInstructions),
		static_cast<unsigned long long> (bootBlockEntryInstructions));
	std::printf ("slow-RAM instructions (C00000-C7FFFF)=%llu\n",
		static_cast<unsigned long long> (slowRamInstructions));
	std::printf ("mapping reset-word=%04X reset-pc=%06X vector8=%06X\n",
		machine.Bus ().Read16 (0), machine.Bus ().Read32 (4),
		machine.Bus ().Read32 (0x20U));
	std::printf ("bootblock-ram @000400:");
	for (unsigned offset = 0; offset < 32U; offset += 2U)
		std::printf (" %04X", machine.Bus ().Read16 (0x400U + offset));
	std::printf ("\n");
	std::printf ("writes-to-bitplane-buffer=%llu last=%06X:%02X\n",
		static_cast<unsigned long long> (machine.Bus ().WriteWatchCount ()),
		machine.Bus ().LastWriteWatchAddress (),
		machine.Bus ().LastWriteWatchValue ());
	std::printf ("disk-controller CIAB-PRB=%02X DDRB=%02X DMACON=%04X DSKLEN=%04X DSKPTH=%04X DSKPTL=%04X DSKBYTR=%04X\n",
		machine.Chipset ().ReadCIA (amiga::CIA::B, 1U),
		machine.Chipset ().ReadCIA (amiga::CIA::B, 3U),
		machine.Chipset ().ReadCustom (0x002U),
		machine.Chipset ().ReadCustom (0x024U),
		machine.Chipset ().ReadCustom (0x020U),
		machine.Chipset ().ReadCustom (0x022U),
		machine.Chipset ().ReadCustom (0x01AU));
	std::printf ("video-state frames=%llu beam=%u:%u BPLCON0=%04X DIWSTRT=%04X DIWSTOP=%04X BPL1PT=%04X:%04X COLOR00=%04X\n",
		static_cast<unsigned long long> (machine.Chipset ().FrameCount ()),
		machine.Chipset ().CurrentLine (), machine.Chipset ().CurrentHPos (),
		machine.Chipset ().ReadCustom (0x100U),
		machine.Chipset ().ReadCustom (0x08EU),
		machine.Chipset ().ReadCustom (0x090U),
		machine.Chipset ().ReadCustom (0x0E0U),
		machine.Chipset ().ReadCustom (0x0E2U),
		machine.Chipset ().ReadCustom (0x180U));
	std::printf ("video-palette");
	for (unsigned color = 0; color < 32U; ++color)
		std::printf (" %u:%03X", color,
			machine.Chipset ().ReadCustom (static_cast<uint16_t> (
				0x180U + color * 2U)) & 0x0FFFU);
	std::printf ("\n");
	uint32_t copper1 = (static_cast<uint32_t> (
		machine.Chipset ().ReadCustom (0x080U)) << 16)
		| machine.Chipset ().ReadCustom (0x082U);
	uint32_t copper2 = (static_cast<uint32_t> (
		machine.Chipset ().ReadCustom (0x084U)) << 16)
		| machine.Chipset ().ReadCustom (0x086U);
	std::printf ("copper-state COP1LC=%06X COP2LC=%06X COPJMP=%06X DMACON=%04X\n",
		copper1, copper2,
		(static_cast<uint32_t> (machine.Chipset ().ReadCustom (0x088U)) << 16)
			| machine.Chipset ().ReadCustom (0x08AU),
		machine.Chipset ().ReadCustom (0x002U));
	std::printf ("copper-execution ptr=%06X active=%u waiting=%u wait=%04X mask=%04X\n",
		machine.Chipset ().CopperExecutionPointer (),
		machine.Chipset ().CopperDMAActive () ? 1U : 0U,
		machine.Chipset ().CopperWaiting () ? 1U : 0U,
		machine.Chipset ().CopperWaitPosition (),
		machine.Chipset ().CopperWaitMask ());
	if (copper1 != 0U)
	{
		for (unsigned instruction = 0; instruction < 256U; ++instruction)
		{
			uint16_t reg = machine.Bus ().Read16 (copper1 + instruction * 4U);
			uint16_t value = machine.Bus ().Read16 (copper1 + instruction * 4U + 2U);
			if (reg >= 0x0E0U && reg <= 0x0F6U)
				std::printf ("copper1-bitplane-insn[%u] %06X: %04X %04X\n",
					instruction, copper1 + instruction * 4U, reg, value);
		}
	}
	const uint16_t displayControl = machine.Chipset ().ReadCustom (0x100U);
	const bool displayHires = (displayControl & 0x8000U) != 0U;
	unsigned displayDDFStart = machine.Chipset ().ReadCustom (0x092U)
		& 0x00FCU;
	unsigned displayDDFStop = machine.Chipset ().ReadCustom (0x094U)
		& 0x00FCU;
	if (displayDDFStop < displayDDFStart) displayDDFStop += 0x0100U;
	unsigned displayDDFDistance = displayDDFStop - displayDDFStart;
	unsigned displayFetchWords = displayHires
		? 2U + displayDDFDistance / 4U
		: 1U + displayDDFDistance / 8U;
	unsigned visibleWords = (displayHires ? 640U : 320U) / 16U;
	if (displayFetchWords < visibleWords) displayFetchWords = visibleWords;
	if (displayFetchWords > 64U) displayFetchWords = 64U;
	const unsigned displayFetchBytes = displayFetchWords * 2U;
	for (unsigned plane = 0; plane < 2U; ++plane)
	{
		uint16_t high = machine.Chipset ().ReadCustom (0x0E0U + plane * 4U);
		uint16_t low = machine.Chipset ().ReadCustom (0x0E2U + plane * 4U);
		uint32_t pointer = (static_cast<uint32_t> (high) << 16) | low;
		unsigned nonzero = 0;
		std::printf ("bitplane-%u sample @%06X:", plane + 1U, pointer);
		for (unsigned word = 0; word < 16U; ++word)
		{
			uint16_t value = machine.Bus ().Read16 (pointer + word * 2U);
			nonzero += value != 0U;
			std::printf (" %04X", value);
		}
		for (unsigned word = 0; word < 256U; ++word)
			nonzero += machine.Bus ().Read16 (pointer + word * 2U) != 0U;
		std::printf (" nonzero-first256=%u\n", nonzero);
		int16_t modulo = static_cast<int16_t> (machine.Chipset ().ReadCustom (
			plane == 0U ? 0x108U : 0x10AU));
		int rendererStepSigned = static_cast<int> (displayFetchBytes) + modulo;
		// A zero net step is valid: a negative modulo can exactly cancel the
		// fetched bytes, causing the same source row to be fetched repeatedly.
		if (rendererStepSigned < 0)
		{
			std::printf ("bitplane-%u invalid renderer step=%d\n",
				plane + 1U, rendererStepSigned);
			continue;
		}
		unsigned rendererStep = static_cast<unsigned> (rendererStepSigned);
		unsigned populatedRows = 0;
		unsigned populatedWords = 0;
		for (unsigned y = 0; y < 200U; ++y)
		{
			unsigned rowWords = 0;
			for (unsigned word = 0; word < displayFetchWords; ++word)
				rowWords += machine.Bus ().Read16 (
					pointer + y * rendererStep + word * 2U) != 0U;
			populatedRows += rowWords != 0U;
			populatedWords += rowWords;
		}
		std::printf ("bitplane-%u renderer-fetch=%u-bytes modulo=%d step=%u populated-rows=%u/200 nonzero-words=%u/%u\n",
			plane + 1U, displayFetchBytes, modulo, rendererStep,
			populatedRows, populatedWords, 200U * displayFetchWords);
	}
		struct THotspot { uint32_t count; unsigned bucket; } hotspots[16] = {};
		for (unsigned bucket = 0; bucket < (1U << 16); ++bucket)
		{
			if (!pcBuckets[bucket]) continue;
			for (unsigned slot = 0; slot < 16U; ++slot)
			{
				if (pcBuckets[bucket] <= hotspots[slot].count) continue;
				for (unsigned move = 15U; move > slot; --move)
					hotspots[move] = hotspots[move - 1U];
				hotspots[slot] = {pcBuckets[bucket], bucket};
				break;
			}
		}
		for (unsigned i = 0; i < 16U && hotspots[i].count; ++i)
			std::printf ("pc-hotspot %06X-%06X instructions=%u\n",
				hotspots[i].bucket << 8, (hotspots[i].bucket << 8) | 0xFFU,
				hotspots[i].count);
		THotspot slowHotspots[16] = {};
		for (unsigned bucket = 0xC000U; bucket < 0xC800U; ++bucket)
		{
			if (!pcBuckets[bucket]) continue;
			for (unsigned slot = 0; slot < 16U; ++slot)
			{
				if (pcBuckets[bucket] <= slowHotspots[slot].count) continue;
				for (unsigned move = 15U; move > slot; --move)
					slowHotspots[move] = slowHotspots[move - 1U];
				slowHotspots[slot] = {pcBuckets[bucket], bucket};
				break;
			}
		}
		for (unsigned i = 0; i < 16U && slowHotspots[i].count; ++i)
			std::printf ("slow-RAM-hotspot %06X-%06X instructions=%u\n",
				slowHotspots[i].bucket << 8,
				(slowHotspots[i].bucket << 8) | 0xFFU,
				slowHotspots[i].count);
	if (argc > 4)
	{
		const unsigned width = argc > 5 ? static_cast<unsigned> (std::strtoul (argv[5], 0, 10)) : 640U;
		const unsigned height = argc > 6 ? static_cast<unsigned> (std::strtoul (argv[6], 0, 10)) : 512U;
		if (width == 0U || width > 1280U || height == 0U || height > 1024U)
			return 2;
		std::vector<uint32_t> pixels (width * height);
		std::vector<uint8_t> indices (width * height);
		std::vector<uint32_t> palette (amiga::AGAIndexedPaletteEntries);
		std::vector<uint32_t> rowPalettes (
			height * amiga::AGAIndexedPaletteEntries);
		size_t capacity = amiga::BMP24EncodedSize (width, height);
		std::vector<unsigned char> bmp (capacity);
		size_t written = 0;
		machine.Chipset ().RenderIndexedFrame (machine.Bus (), indices.data (),
			palette.data (), width, height, 0,
			amiga::AGAIndexedPaletteEntries, 0, 0, rowPalettes.data ());
		for (unsigned y = 0; y < height; ++y)
		{
			const uint32_t *rowPalette = rowPalettes.data ()
				+ y * amiga::AGAIndexedPaletteEntries;
			uint32_t heldColor = rowPalette[0];
			for (unsigned x = 0; x < width; ++x)
				pixels[y * width + x] = amiga::ResolveIndexedVideoPixel (
					indices[y * width + x], rowPalette,
					amiga::AGAIndexedPaletteEntries, &heldColor);
		}
		std::ofstream output (argv[4], std::ios::binary);
		if (!amiga::EncodeBMP24 (pixels.data (), width, height, bmp.data (),
			capacity, &written) || !output.is_open ())
			return 1;
		output.write (reinterpret_cast<const char *> (bmp.data ()), written);
		if (!output.good ()) return 1;
		std::printf ("frame written %s (%zu bytes)\n", argv[4], written);
	}
	if (argc > 7)
	{
		std::ofstream dump (argv[7], std::ios::binary);
		if (!dump.is_open ()) return 1;
		for (uint32_t address = 0; address < 2U * 1024U * 1024U; ++address)
			dump.put (static_cast<char> (machine.Bus ().Read8 (address)));
		std::printf ("chip RAM written %s (%u bytes)\n", argv[7],
			2U * 1024U * 1024U);
	}
	if (argc > 8)
	{
		std::ofstream dump (argv[8], std::ios::binary);
		if (!dump.is_open ()) return 1;
		const uint32_t fastStart = 2U * 1024U * 1024U;
		const uint32_t fastEnd = fastStart
			+ static_cast<uint32_t> (machine.Bus ().FastRamSize ());
		for (uint32_t address = fastStart; address < fastEnd; ++address)
			dump.put (static_cast<char> (machine.Bus ().Read8 (address)));
		std::printf ("Fast RAM written %s (%u bytes)\n", argv[8],
			fastEnd - fastStart);
	}
	if (argc > 9)
	{
		std::ofstream dump (argv[9], std::ios::binary);
		if (!dump.is_open ()) return 1;
		for (uint32_t offset = 0; offset < 512U * 1024U; ++offset)
			dump.put (static_cast<char> (
				machine.Bus ().Read8 (0x00C00000U + offset)));
		if (!dump.good ()) return 1;
		std::printf ("Slow RAM written %s (%u bytes)\n", argv[9],
			512U * 1024U);
	}
	std::printf ("loadwb-code-executed address=%06X instructions=%llu\n",
		loadWbCodeStart,
		static_cast<unsigned long long> (loadWbInstructions));
	return 0;
}
