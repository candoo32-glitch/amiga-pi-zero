#include "amiga/memory_bus.h"

#include <string.h>

namespace amiga
{
namespace
{
const size_t KiB = 1024U;
const size_t MiB = 1024U * KiB;

bool IsChipRamSize (size_t size)
{
	return size == 512U * KiB || size == MiB || size == 2U * MiB;
}

bool IsSlowRamSize (size_t size)
{
	return size == 0 || size == 512U * KiB || size == MiB;
}

bool IsFastRamSize (size_t size)
{
	return size <= 8U * MiB && (size % (512U * KiB)) == 0;
}
}

MemoryBus::MemoryBus ()
:
	m_ChipRam (0),
	m_SlowRam (0),
	m_FastRam (0),
	m_Kickstart (0),
	m_ChipRamSize (0),
	m_SlowRamSize (0),
	m_FastRamSize (0),
	m_HasKickstart (false),
	m_KickstartOverlay (false),
	m_Devices (0),
	m_MapVersion (0),
	m_WriteWatchAddress (AddressMask),
	m_WriteWatchLength (4U),
	m_WriteWatchCount (0),
	m_LastWriteWatchAddress (0),
	m_LastWriteWatchValue (0),
	m_CIAWriteCount (0),
	m_LastCIAWriteAddress (0),
	m_LastCIAWriteValue (0),
	m_CustomWriteCount (0),
	m_RAMWriteTraceCount (0),
	m_RAMWriteTraceFrozen (false),
	m_DiskDMAWrite (false),
	m_InstructionPC (0),
	m_InstructionD (0),
	m_InstructionA (0)
{
	memset (m_CodePageVersions, 0, sizeof m_CodePageVersions);
	memset (m_CustomWriteOffsets, 0, sizeof m_CustomWriteOffsets);
	memset (m_CustomWriteValues, 0, sizeof m_CustomWriteValues);
	memset (m_RAMWriteTrace, 0, sizeof m_RAMWriteTrace);
}

void MemoryBus::SetInstructionRegisters (const uint32_t *d,
					 const uint32_t *a)
{
	m_InstructionD = d;
	m_InstructionA = a;
}

bool MemoryBus::RAMWriteTraceAt (unsigned index,
				 RAMWriteTraceEntry *entry) const
{
	if (entry == 0 || index >= m_RAMWriteTraceCount) return false;
	unsigned start = m_RAMWriteTraceCount > RAMWriteTraceCapacity
		? m_RAMWriteTraceCount % RAMWriteTraceCapacity : 0U;
	unsigned slot = (start + index) % RAMWriteTraceCapacity;
	*entry = m_RAMWriteTrace[slot];
	return true;
}

void MemoryBus::TraceRAMWrite (uint32_t address, uint8_t value)
{
	address &= AddressMask;
	// Keep a small, fixed-size trace for the Exec hook and list node implicated
	// by the first Kickstart fault. This records only their exact memory windows.
	bool watched = (address >= 0x00060000U && address < 0x00060A00U)
		|| (address >= 0x00C00260U && address < 0x00C00264U)
		|| (address >= 0x00C03BC6U && address < 0x00C03C06U);
#ifdef AMIGA_HOST_MEMORY_TRACE
	watched = watched || (address >= 0x00C00000U && address < 0x00C00300U);
	watched = watched || (address >= 0x00C02570U && address < 0x00C02590U);
#endif
	if (!watched || m_RAMWriteTraceFrozen) return;
	unsigned slot = m_RAMWriteTraceCount % RAMWriteTraceCapacity;
	m_RAMWriteTrace[slot].address = address;
	m_RAMWriteTrace[slot].instructionPC = m_InstructionPC;
	m_RAMWriteTrace[slot].a1 = m_InstructionA ? m_InstructionA[1] : 0U;
	m_RAMWriteTrace[slot].a2 = m_InstructionA ? m_InstructionA[2] : 0U;
	m_RAMWriteTrace[slot].a3 = m_InstructionA ? m_InstructionA[3] : 0U;
	m_RAMWriteTrace[slot].a4 = m_InstructionA ? m_InstructionA[4] : 0U;
	m_RAMWriteTrace[slot].a6 = m_InstructionA ? m_InstructionA[6] : 0U;
	m_RAMWriteTrace[slot].a7 = m_InstructionA ? m_InstructionA[7] : 0U;
	m_RAMWriteTrace[slot].d0 = m_InstructionD ? m_InstructionD[0] : 0U;
	m_RAMWriteTrace[slot].d1 = m_InstructionD ? m_InstructionD[1] : 0U;
	m_RAMWriteTrace[slot].d2 = m_InstructionD ? m_InstructionD[2] : 0U;
	m_RAMWriteTrace[slot].d3 = m_InstructionD ? m_InstructionD[3] : 0U;
	m_RAMWriteTrace[slot].value = value;
	m_RAMWriteTrace[slot].diskDMAWrite = m_DiskDMAWrite ? 1U : 0U;
	++m_RAMWriteTraceCount;
}

bool MemoryBus::CustomWriteAt (uint64_t ordinal, uint16_t *offset,
			       uint16_t *value) const
{
	if (ordinal == 0U || ordinal > m_CustomWriteCount
	    || m_CustomWriteCount - ordinal >= 8U
	    || offset == 0 || value == 0)
		return false;
	unsigned slot = static_cast<unsigned> ((ordinal - 1U) % 8U);
	*offset = m_CustomWriteOffsets[slot];
	*value = m_CustomWriteValues[slot];
	return true;
}

MemoryBus::~MemoryBus ()
{
	delete [] m_ChipRam;
	delete [] m_SlowRam;
	delete [] m_FastRam;
	delete [] m_Kickstart;
}

bool MemoryBus::Initialize (const MemoryConfig &config)
{
	++m_MapVersion;
	memset (m_CodePageVersions, 0, sizeof m_CodePageVersions);
	if (!IsChipRamSize (config.chipRamBytes)
	    || !IsSlowRamSize (config.slowRamBytes)
	    || !IsFastRamSize (config.fastRamBytes))
	{
		return false;
	}

	uint8_t *chip = new uint8_t[config.chipRamBytes];
	uint8_t *slow = config.slowRamBytes
		? new uint8_t[config.slowRamBytes] : 0;
	uint8_t *fast = config.fastRamBytes
		? new uint8_t[config.fastRamBytes] : 0;
	uint8_t *rom = new uint8_t[KickstartBytes];
	if (!chip || (config.slowRamBytes && !slow)
	    || (config.fastRamBytes && !fast) || !rom)
	{
		delete [] chip;
		delete [] slow;
		delete [] fast;
		delete [] rom;
		return false;
	}

	memset (chip, 0, config.chipRamBytes);
	if (slow) memset (slow, 0, config.slowRamBytes);
	if (fast) memset (fast, 0, config.fastRamBytes);
	memset (rom, 0xFF, KickstartBytes);

	delete [] m_ChipRam;
	delete [] m_SlowRam;
	delete [] m_FastRam;
	delete [] m_Kickstart;
	m_ChipRam = chip;
	m_SlowRam = slow;
	m_FastRam = fast;
	m_Kickstart = rom;
	m_ChipRamSize = config.chipRamBytes;
	m_SlowRamSize = config.slowRamBytes;
	m_FastRamSize = config.fastRamBytes;
	m_HasKickstart = false;
	m_KickstartOverlay = false;
	m_WriteWatchCount = 0;
	m_LastWriteWatchAddress = 0;
	m_LastWriteWatchValue = 0;
	m_CIAWriteCount = 0;
	m_LastCIAWriteAddress = 0;
	m_LastCIAWriteValue = 0;
	m_CustomWriteCount = 0;
	m_RAMWriteTraceCount = 0;
	m_DiskDMAWrite = false;
	m_RAMWriteTraceFrozen = false;
	m_InstructionPC = 0;
	memset (m_RAMWriteTrace, 0, sizeof m_RAMWriteTrace);
	memset (m_CustomWriteOffsets, 0, sizeof m_CustomWriteOffsets);
	memset (m_CustomWriteValues, 0, sizeof m_CustomWriteValues);
	return true;
}

void MemoryBus::SetDevices (MemoryDevices *devices)
{
	m_Devices = devices;
}

void MemoryBus::ResetDevices ()
{
	if (m_Devices)
	{
		m_Devices->ResetDevices ();
	}
	SetKickstartOverlay (m_HasKickstart);
}

bool MemoryBus::LoadKickstart (const void *rom, size_t length)
{
	++m_MapVersion;
	if (!m_Kickstart || !rom || (length != 256U * KiB && length != KickstartBytes))
	{
		return false;
	}

	const uint8_t *source = static_cast<const uint8_t *> (rom);
	if (length == KickstartBytes)
	{
		memcpy (m_Kickstart, source, KickstartBytes);
	}
	else
	{
		memcpy (m_Kickstart, source, length);
		memcpy (m_Kickstart + length, source, length);
	}
	m_HasKickstart = true;
	// Amiga reset vectors are fetched from the Kickstart ROM overlay at $000000.
	m_KickstartOverlay = true;
	return true;
}

bool MemoryBus::DecodeCIA (uint32_t address, CIA *cia, uint8_t *reg) const
{
	address &= AddressMask;
	if (address >= CIAABase && address <= CIAABase + 15U * 0x100U
	    && ((address - CIAABase) & 0xFFU) == 0)
	{
		*cia = CIA::A;
		*reg = static_cast<uint8_t> ((address - CIAABase) >> 8);
		return true;
	}
	if (address >= CIABBase && address <= CIABBase + 15U * 0x100U
	    && ((address - CIABBase) & 0xFFU) == 0)
	{
		*cia = CIA::B;
		*reg = static_cast<uint8_t> ((address - CIABBase) >> 8);
		return true;
	}
	return false;
}

uint8_t *MemoryBus::FindRAM (uint32_t address, size_t *offset, size_t *size) const
{
	if (address < 2U * MiB && m_ChipRam)
	{
		*offset = address % m_ChipRamSize;
		*size = m_ChipRamSize;
		return m_ChipRam;
	}
	if (address >= 2U * MiB && address < 2U * MiB + m_FastRamSize && m_FastRam)
	{
		*offset = address - 2U * MiB;
		*size = m_FastRamSize;
		return m_FastRam;
	}
	if (address >= 0x00C00000U
	    && address < 0x00C00000U + m_SlowRamSize && m_SlowRam)
	{
		*offset = address - 0x00C00000U;
		*size = m_SlowRamSize;
		return m_SlowRam;
	}
	return 0;
}

void MemoryBus::InvalidateCodePage (uint32_t address)
{
	address &= AddressMask;
	// The current translator only caches code in the 24-bit Amiga device map.
	// Out-of-map addresses are open bus and therefore cannot invalidate a page.
	if (address >= (CodePageCount << CodePageShift)) return;
	if (address < 2U * MiB && m_ChipRamSize != 0)
	{
		// Chip RAM mirrors through the first 2 MiB. A write through any alias
		// must invalidate translated code fetched through every matching alias.
		size_t physicalOffset = address % m_ChipRamSize;
		for (size_t alias = physicalOffset; alias < 2U * MiB;
		     alias += m_ChipRamSize)
		{
			++m_CodePageVersions[alias >> CodePageShift];
		}
		return;
	}
	++m_CodePageVersions[address >> CodePageShift];
}

uint8_t MemoryBus::Read8 (uint32_t address) const
{
	address &= AddressMask;
	if (address >= CustomBase && address < CustomEnd)
	{
		uint16_t value = m_Devices ? m_Devices->ReadCustom (
			static_cast<uint16_t> (address - CustomBase) & 0x01FEU) : 0xFFFFU;
		return address & 1U ? static_cast<uint8_t> (value)
			: static_cast<uint8_t> (value >> 8);
	}

	if (m_KickstartOverlay && address < KickstartBytes && m_Kickstart)
	{
		return m_Kickstart[address];
	}

	CIA cia;
	uint8_t reg;
	if (m_Devices && DecodeCIA (address, &cia, &reg))
	{
		return m_Devices->ReadCIA (cia, reg);
	}

	if (address >= KickstartBase
	    && address < KickstartBase + KickstartBytes && m_Kickstart)
	{
		return m_Kickstart[address - KickstartBase];
	}

	size_t offset, size;
	uint8_t *ram = FindRAM (address, &offset, &size);
	return ram ? ram[offset] : 0xFFU;
}

uint16_t MemoryBus::Read16 (uint32_t address) const
{
	address &= AddressMask;
	if (address >= CustomBase && address < CustomEnd)
	{
		return m_Devices ? m_Devices->ReadCustom (
			static_cast<uint16_t> (address - CustomBase) & 0x01FEU) : 0xFFFFU;
	}
	// Instruction fetches and ordinary data reads are overwhelmingly in
	// Kickstart or contiguous RAM. Read these big-endian words directly instead
	// of routing both bytes through the full address decoder.
	if (m_KickstartOverlay && address < KickstartBytes && m_Kickstart
	    && address + 1U < KickstartBytes)
		return static_cast<uint16_t> (
			(static_cast<uint16_t> (m_Kickstart[address]) << 8)
			| m_Kickstart[address + 1U]);
	if (address >= KickstartBase
	    && address + 1U < KickstartBase + KickstartBytes && m_Kickstart)
	{
		unsigned offset = address - KickstartBase;
		return static_cast<uint16_t> (
			(static_cast<uint16_t> (m_Kickstart[offset]) << 8)
			| m_Kickstart[offset + 1U]);
	}
	size_t offset, size;
	uint8_t *ram = FindRAM (address, &offset, &size);
	if (ram && size >= 2U && offset <= size - 2U)
		return static_cast<uint16_t> (
			(static_cast<uint16_t> (ram[offset]) << 8) | ram[offset + 1U]);
	return static_cast<uint16_t> ((static_cast<uint16_t> (Read8 (address)) << 8)
		| Read8 ((address + 1U) & AddressMask));
}

uint32_t MemoryBus::Read32 (uint32_t address) const
{
	address &= AddressMask;
	if (!(address >= CustomBase && address < CustomEnd))
	{
		if (m_KickstartOverlay && address < KickstartBytes && m_Kickstart
		    && address + 3U < KickstartBytes)
		{
			const uint8_t *p = m_Kickstart + address;
			return (static_cast<uint32_t> (p[0]) << 24)
				| (static_cast<uint32_t> (p[1]) << 16)
				| (static_cast<uint32_t> (p[2]) << 8) | p[3];
		}
		if (address >= KickstartBase
		    && address + 3U < KickstartBase + KickstartBytes && m_Kickstart)
		{
			const uint8_t *p = m_Kickstart + (address - KickstartBase);
			return (static_cast<uint32_t> (p[0]) << 24)
				| (static_cast<uint32_t> (p[1]) << 16)
				| (static_cast<uint32_t> (p[2]) << 8) | p[3];
		}
		size_t offset, size;
		uint8_t *ram = FindRAM (address, &offset, &size);
		if (ram && size >= 4U && offset <= size - 4U)
			return (static_cast<uint32_t> (ram[offset]) << 24)
				| (static_cast<uint32_t> (ram[offset + 1U]) << 16)
				| (static_cast<uint32_t> (ram[offset + 2U]) << 8)
				| ram[offset + 3U];
	}
	return (static_cast<uint32_t> (Read16 (address)) << 16)
		| Read16 ((address + 2U) & AddressMask);
}

void MemoryBus::Write8 (uint32_t address, uint8_t value)
{
	address &= AddressMask;
	if (address >= CustomBase && address < CustomEnd)
	{
		// ECS BLTCON0L is the low byte of BLTCON0 at $DFF05A. Kickstart
		// writes it through the low byte lane at $DFF05B while drawing
		// each bitmap plane, so preserve that byte write for the chipset.
		uint16_t offset = static_cast<uint16_t> (
			address - CustomBase) & 0x01FFU;
		if (offset == 0x05BU && m_Devices)
		{
			uint16_t registerOffset = 0x05AU;
			++m_CustomWriteCount;
			unsigned slot = static_cast<unsigned> (
				(m_CustomWriteCount - 1U) % 8U);
			m_CustomWriteOffsets[slot] = registerOffset;
			m_CustomWriteValues[slot] = value;
			m_Devices->WriteCustom (registerOffset, value);
		}
		return;
	}

	CIA cia;
	uint8_t reg;
	if (m_Devices && DecodeCIA (address, &cia, &reg))
	{
		++m_CIAWriteCount;
		m_LastCIAWriteAddress = address;
		m_LastCIAWriteValue = value;
		m_Devices->WriteCIA (cia, reg, value);
		if (cia == CIA::A && (reg == 0 || reg == 2))
		{
			// OVL is CIA-A port A bit 0. It only takes effect when DDRA
			// configures that pin as an output.
			// ReadCIA returns the effective PA pin level: output latch bits
			// where DDRA is set, and the pulled-up external pin level otherwise.
			// On Amiga hardware, PA0 (OVL) high selects the Kickstart overlay;
			// Kickstart clears PA0 and sets DDRA bit 0 to expose chip RAM at $0.
			uint8_t portA = m_Devices->ReadCIA (CIA::A, 0);
			bool overlay = m_HasKickstart && (portA & 1U) != 0;
			if (overlay != m_KickstartOverlay)
			{
				m_KickstartOverlay = overlay;
				++m_MapVersion;
			}
		}
		return;
	}

	if (address >= KickstartBase)
	{
		return; // Kickstart is read-only.
	}

	size_t offset, size;
	uint8_t *ram = FindRAM (address, &offset, &size);
	if (ram)
	{
		TraceRAMWrite (address, value);
		ram[offset] = value;
		uint32_t delta = (address - m_WriteWatchAddress) & AddressMask;
		if (delta < m_WriteWatchLength)
		{
			++m_WriteWatchCount;
			m_LastWriteWatchAddress = address;
			m_LastWriteWatchValue = value;
		}
		InvalidateCodePage (address);
	}
}

void MemoryBus::Write16 (uint32_t address, uint16_t value)
{
	address &= AddressMask;
	if (address >= CustomBase && address < CustomEnd)
	{
		if (m_Devices)
		{
			uint16_t offset = static_cast<uint16_t> (
				address - CustomBase) & 0x01FEU;
			++m_CustomWriteCount;
			unsigned slot = static_cast<unsigned> (
				(m_CustomWriteCount - 1U) % 8U);
			m_CustomWriteOffsets[slot] = offset;
			m_CustomWriteValues[slot] = value;
			m_Devices->WriteCustom (offset, value);
		}
		return;
	}
	Write8 (address, static_cast<uint8_t> (value >> 8));
	Write8 ((address + 1U) & AddressMask, static_cast<uint8_t> (value));
}

void MemoryBus::Write32 (uint32_t address, uint32_t value)
{
	Write16 (address, static_cast<uint16_t> (value >> 16));
	Write16 ((address + 2U) & AddressMask, static_cast<uint16_t> (value));
}

} // namespace amiga
