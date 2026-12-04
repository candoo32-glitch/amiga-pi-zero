#ifndef AMIGA_MEMORY_BUS_H
#define AMIGA_MEMORY_BUS_H

#include <stddef.h>
#include <stdint.h>

namespace amiga
{

enum class CIA : uint8_t
{
	A,
	B
};

// Device hooks keep the address decoder independent of the ECS device models.
// The CPU presents a 24-bit, big-endian 680x0 bus to this interface.
class MemoryDevices
{
public:
	virtual ~MemoryDevices () {}
	virtual uint16_t ReadCustom (uint16_t offset) = 0;
	virtual void WriteCustom (uint16_t offset, uint16_t value) = 0;
	virtual uint8_t ReadCIA (CIA cia, uint8_t reg) = 0;
	virtual void WriteCIA (CIA cia, uint8_t reg, uint8_t value) = 0;
	virtual unsigned InterruptLevel () const { return 0; }
	virtual void ResetDevices () = 0;
};

struct MemoryConfig
{
	size_t chipRamBytes; // 512 KiB, 1 MiB, or 2 MiB
	size_t slowRamBytes; // 0, 512 KiB, or 1 MiB at $C00000
	size_t fastRamBytes; // 0 through 8 MiB at $200000
};

class MemoryBus
{
public:
	struct RAMWriteTraceEntry
	{
		uint32_t address;
		uint32_t instructionPC;
		uint32_t a1;
		uint32_t a2;
		uint32_t a3;
		uint32_t a4;
		uint32_t a6;
		uint32_t a7;
		uint32_t d0;
		uint32_t d1;
		uint32_t d2;
		uint32_t d3;
		uint8_t value;
		uint8_t diskDMAWrite;
	};
	#ifdef AMIGA_HOST_MEMORY_TRACE
	static const unsigned RAMWriteTraceCapacity = 8192U;
#else
	static const unsigned RAMWriteTraceCapacity = 4096U;
#endif
	MemoryBus ();
	~MemoryBus ();

	MemoryBus (const MemoryBus &) = delete;
	MemoryBus &operator= (const MemoryBus &) = delete;

	bool Initialize (const MemoryConfig &config);
	void SetDevices (MemoryDevices *devices);
	void ResetDevices ();
	unsigned InterruptLevel () const
		{ return m_Devices != 0 ? m_Devices->InterruptLevel () : 0U; }
	bool LoadKickstart (const void *rom, size_t length);
	void SetKickstartOverlay (bool enabled)
	{
		if (m_KickstartOverlay != enabled)
		{
			m_KickstartOverlay = enabled;
			++m_MapVersion;
		}
	}

	uint8_t Read8 (uint32_t address) const;
	uint16_t Read16 (uint32_t address) const;
	uint32_t Read32 (uint32_t address) const;
	void Write8 (uint32_t address, uint8_t value);
	void Write16 (uint32_t address, uint16_t value);
	void Write32 (uint32_t address, uint32_t value);

	size_t ChipRamSize () const { return m_ChipRamSize; }
	uint8_t *ChipRamData () const { return m_ChipRam; }
	size_t SlowRamSize () const { return m_SlowRamSize; }
	size_t FastRamSize () const { return m_FastRamSize; }
	bool HasKickstart () const { return m_HasKickstart; }
	bool KickstartOverlay () const { return m_KickstartOverlay; }
	uint32_t MapVersion () const { return m_MapVersion; }
	uint32_t CodeVersion (uint32_t address) const
		{ return address < (CodePageCount << CodePageShift)
			? m_CodePageVersions[address >> CodePageShift] : 0U; }
	void SetWriteWatch (uint32_t address)
		{ SetWriteWatchRegion (address, 4U); }
	void SetWriteWatchRegion (uint32_t address, uint32_t length)
	{
		m_WriteWatchAddress = address & AddressMask;
		m_WriteWatchLength = length;
		m_WriteWatchCount = 0;
		m_LastWriteWatchAddress = 0;
		m_LastWriteWatchValue = 0;
	}
	uint64_t WriteWatchCount () const { return m_WriteWatchCount; }
	uint32_t LastWriteWatchAddress () const { return m_LastWriteWatchAddress; }
	uint8_t LastWriteWatchValue () const { return m_LastWriteWatchValue; }
	uint64_t CIAWriteCount () const { return m_CIAWriteCount; }
	uint32_t LastCIAWriteAddress () const { return m_LastCIAWriteAddress; }
	uint8_t LastCIAWriteValue () const { return m_LastCIAWriteValue; }
	uint64_t CustomWriteCount () const { return m_CustomWriteCount; }
	bool CustomWriteAt (uint64_t ordinal, uint16_t *offset,
			    uint16_t *value) const;
	unsigned RAMWriteTraceCount () const { return m_RAMWriteTraceCount; }
	bool RAMWriteTraceFrozen () const { return m_RAMWriteTraceFrozen; }
	void FreezeRAMWriteTrace () { m_RAMWriteTraceFrozen = true; }
	void SetInstructionPC (uint32_t pc) { m_InstructionPC = pc; }
	void SetInstructionRegisters (const uint32_t *d, const uint32_t *a);
	void SetDiskDMAWrite (bool active) { m_DiskDMAWrite = active; }
	bool RAMWriteTraceAt (unsigned index, RAMWriteTraceEntry *entry) const;

private:
	static const uint32_t AddressMask = 0xFFFFFFFFU;
	static const unsigned CodePageShift = 12U;
	static const unsigned CodePageCount = 1U << (24U - CodePageShift);
	static const uint32_t CustomBase = 0x00DFF000U;
	static const uint32_t CustomEnd = 0x00DFF200U;
	static const uint32_t CIAABase = 0x00BFE001U;
	static const uint32_t CIABBase = 0x00BFD000U;
	static const uint32_t KickstartBase = 0x00F80000U;
	static const size_t KickstartBytes = 512U * 1024U;

	bool DecodeCIA (uint32_t address, CIA *cia, uint8_t *reg) const;
	uint8_t *FindRAM (uint32_t address, size_t *offset, size_t *size) const;
	void InvalidateCodePage (uint32_t address);
	void TraceRAMWrite (uint32_t address, uint8_t value);

	uint8_t *m_ChipRam;
	uint8_t *m_SlowRam;
	uint8_t *m_FastRam;
	uint8_t *m_Kickstart;
	size_t m_ChipRamSize;
	size_t m_SlowRamSize;
	size_t m_FastRamSize;
	bool m_HasKickstart;
	bool m_KickstartOverlay;
	MemoryDevices *m_Devices;
	uint32_t m_MapVersion;
	uint32_t m_CodePageVersions[CodePageCount];
	uint32_t m_WriteWatchAddress;
	uint32_t m_WriteWatchLength;
	uint64_t m_WriteWatchCount;
	uint32_t m_LastWriteWatchAddress;
	uint8_t m_LastWriteWatchValue;
	uint64_t m_CIAWriteCount;
	uint32_t m_LastCIAWriteAddress;
	uint8_t m_LastCIAWriteValue;
	uint64_t m_CustomWriteCount;
	uint16_t m_CustomWriteOffsets[8];
	uint16_t m_CustomWriteValues[8];
	RAMWriteTraceEntry m_RAMWriteTrace[RAMWriteTraceCapacity];
	unsigned m_RAMWriteTraceCount;
	bool m_RAMWriteTraceFrozen;
	bool m_DiskDMAWrite;
	uint32_t m_InstructionPC;
	const uint32_t *m_InstructionD;
	const uint32_t *m_InstructionA;
};

} // namespace amiga

#endif
