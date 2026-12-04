#include "kernel.h"
#include "webserver.h"
#include "amiga_slot_confirm.h"
#include "slot_update.h"

#include <circle/startup.h>
#include <circle/bcmpropertytags.h>
#include <circle/net/dnsclient.h>
#include <circle/net/httpclient.h>
#include <circle/net/in.h>
#include <circle/net/mdnspublisher.h>
#include <circle/net/mdnsdaemon.h>
#include <circle/net/socket.h>
#include <circle/sched/scheduler.h>
#include <circle/sound/soundbasedevice.h>
#include <circle/synchronize.h>
#include <circle/string.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
extern boolean InitializeZero2VideoPipeline ();
extern bool AcquireZero2ScaledFrame (const uint16_t **pixels,
					     uint32_t *sequence);
extern void ReleaseZero2ScaledFrame ();
#endif

#ifndef AMIGA_HDMI_AUDIO
#define AMIGA_HDMI_AUDIO 1
#endif

// Experimental path: render the scaled picture directly into the framebuffer
// back page. Keep the measured DMA path as the default until live A/B confirms
// that uncached framebuffer stores are faster on the target Pi.
#ifndef AMIGA_HDMI_DIRECT_FB
#define AMIGA_HDMI_DIRECT_FB 0
#endif

namespace
{
static const char From[] = "amiga";

static CUSBSerialDevice *FindUSBSerial ()
{
	return static_cast<CUSBSerialDevice *> (
		CDeviceNameService::Get ()->GetDevice ("utty", 1, FALSE));
}
static const char FirmwarePath[] = "SD:/firmware/";
static const char WPAConfigPath[] = "SD:/wpa_supplicant.conf";
static const char StartupStatusPath[] = "SD:/STARTUP.TXT";
static const char ADFStatusPath[] = "SD:/ADFLOAD.TXT";
static const unsigned DiskImageBytes = amiga::ADFImage::DDImageBytes;
static const uint64_t TrialNetworkTimeoutUS = 60000000U;
static const char AppTrialOption[] = "amiga_app_trial";
static const char AppTrialMarkerPath[] = "SD:/APPTRIAL.DAT";
static const char AppSlotOption[] = "amiga_app_slot";
static amiga::M68KCPU *CrashCPU = 0;
static const unsigned DisplayWidth = 320U;
static const unsigned DisplayHeight = 512U;
// Display Amiga low-resolution pixels at their normal 4:3 monitor aspect.
static const unsigned DisplayAspectWidth = 4U;
static const unsigned DisplayAspectHeight = 3U;
// Keep the guest surface small, but request a native 1080p HDMI mode. The
// scanout path letterboxes/pillarboxes the Amiga image to preserve its aspect.
static const unsigned HDMIFramebufferWidth = 1920U;
static const unsigned HDMIFramebufferHeight = 1080U;
static uint32_t DisplayPixels[DisplayWidth * DisplayHeight];
static unsigned DisplayActiveTop = 0U;
static unsigned DisplayActiveHeight = DisplayHeight;
#if AMIGA_HDMI_AUDIO
static amiga::StereoPCMFrame HDMIOutputFrames[1024U];
#endif
// Build a complete scanout frame before submitting it to Circle's framebuffer.
// SetArea uses a synchronous DMA transfer on this platform; submitting one
// full 2D copy avoids starting and waiting for 1080 separate row transfers.
union THDMIOutputFrame
{
	uint32_t argb[HDMIFramebufferWidth * HDMIFramebufferHeight];
	uint16_t rgb565[HDMIFramebufferWidth * HDMIFramebufferHeight];
};
static THDMIOutputFrame HDMIOutputFrame;
static unsigned HDMIColumnMap[4096U];
static unsigned HDMIHorizontalRepeats[DisplayWidth];
static unsigned HDMIColumnMapWidth = 0;
static uint16_t HDMIOutputPixels565[DisplayWidth * DisplayHeight];
static uint16_t HDMIScaledRow565[HDMIFramebufferWidth];
static uint32_t HDMIScaledRowARGB[HDMIFramebufferWidth];
static unsigned HDMIBackBufferIndex = 1U;
static bool HDMIFrameBuffersInitialized;
static const char DefaultDiskSource[] =
	"amiga-assets.local:8082/disk/Workbench/bootdisks/amiga-os-310-workbench.adf";

static int ParseAppSlot (const char *value)
{
	// Circle tokenizes kernel options on spaces but leaves the terminating
	// cmdline.txt CR/LF attached to the final value.
	if (value == 0 || (value[1] != '\0' && value[1] != '\r'
	    && value[1] != '\n')) return -1;
	if (value[0] == 'A' || value[0] == 'a') return 0;
	if (value[0] == 'B' || value[0] == 'b') return 1;
	return -1;
}

static bool IsEnabledOption (const char *value)
{
	return value != 0 && value[0] == '1'
		&& (value[1] == '\0' || value[1] == '\r' || value[1] == '\n');
}

static bool HasVisibleFrame (CAmigaWebServer *webServer,
			     unsigned *variedPixelCount,
			     unsigned *occupiedTileCountOut)
{
	// Judge the exact ARGB image consumed by both HDMI and the browser. The
	// legacy renderer uses the final palette for every line, unlike the indexed
	// AGA path, which preserves each scanline's palette changes.
	return webServer != 0
		&& webServer->GetVisibleFrameStats (variedPixelCount,
						   occupiedTileCountOut);
}

static uint16_t ReadBE16 (const u8 *p)
{
	return static_cast<uint16_t> ((static_cast<uint16_t> (p[0]) << 8) | p[1]);
}

// The Amiga renderer returns 0xAARRGGBB, while Circle's default HDMI
// framebuffer is RGB565. Passing the low 16 bits directly swaps/truncates
// channels and produces the green/purple artifacts seen on the Pi display.
static u16 ToRGB565 (u32 argb)
{
	u32 red = (argb >> 16) & 0xFFU;
	u32 green = (argb >> 8) & 0xFFU;
	u32 blue = argb & 0xFFU;
	return static_cast<u16> (((red >> 3) << 11)
		| ((green >> 2) << 5)
		| (blue >> 3));
}

struct THDMIStageTimings
{
	uint32_t rgbConvertUS;
	uint32_t scaleUS;
	uint32_t setAreaUS;
	uint32_t vsyncUS;
	uint32_t flipUS;
};

static void RenderHDMIFrame (CScreenDevice *screen, const uint32_t *argb,
			     const uint16_t *rgb565,
			     unsigned activeTop, unsigned activeHeight,
			     THDMIStageTimings *timings)
{
	if (!screen || !argb) return;
	CBcmFrameBuffer *framebuffer = screen->GetFrameBuffer ();
	if (!framebuffer) return;
	unsigned screenWidth = framebuffer->GetWidth ();
	unsigned screenHeight = framebuffer->GetHeight ();
	unsigned depth = framebuffer->GetDepth ();
	bool doubleBuffered = framebuffer->GetVirtHeight () >= screenHeight * 2U;
	if (screenWidth == 0U || screenHeight == 0U
	    || screenWidth > HDMIFramebufferWidth
	    || screenHeight > HDMIFramebufferHeight
	    || (depth != 16U && depth != 32U)) return;
	if (!HDMIFrameBuffersInitialized)
	{
		// Initialize the front and back scanout pages once. Later frames only
		// replace the active picture rectangle, so the 4:3 side bars stay black
		// without being scaled or copied on every frame.
		unsigned virtualHeight = framebuffer->GetVirtHeight ();
		doubleBuffered = virtualHeight >= screenHeight * 2U;
		if (depth == 16U)
		{
			memset (HDMIOutputFrame.rgb565, 0,
				screenWidth * screenHeight * sizeof (u16));
		}
		else
		{
			for (unsigned i = 0; i < screenWidth * screenHeight; ++i)
				HDMIOutputFrame.argb[i] = 0xFF000000U;
		}
		CDisplay::TArea blackArea = {0U, screenWidth - 1U,
			0U, screenHeight - 1U};
		const void *blackFrame = depth == 16U
			? static_cast<const void *> (HDMIOutputFrame.rgb565)
			: static_cast<const void *> (HDMIOutputFrame.argb);
		uint64_t blackStart = CTimer::GetClockTicks64 ();
		framebuffer->SetArea (blackArea, blackFrame);
		if (doubleBuffered)
		{
			blackArea.y1 = screenHeight;
			blackArea.y2 = screenHeight * 2U - 1U;
			framebuffer->SetArea (blackArea, blackFrame);
		}
		framebuffer->WaitForVerticalSync ();
		framebuffer->SetVirtualOffset (0U, 0U);
		if (timings != 0)
			timings->setAreaUS += static_cast<uint32_t> (
				CTimer::GetClockTicks64 () - blackStart);
		HDMIBackBufferIndex = doubleBuffered ? 1U : 0U;
		HDMIFrameBuffersInitialized = true;
	}
	if (activeTop >= DisplayHeight || activeHeight == 0U
	    || activeHeight > DisplayHeight - activeTop)
	{
		activeTop = 0U;
		activeHeight = DisplayHeight;
	}

	// Fit the whole Amiga frame on HDMI without changing its aspect ratio.
	unsigned outputWidth, outputHeight;
	if (static_cast<uint64_t> (screenWidth) * DisplayAspectHeight
	    <= static_cast<uint64_t> (screenHeight) * DisplayAspectWidth)
	{
		outputWidth = screenWidth;
		outputHeight = static_cast<unsigned> (
			static_cast<uint64_t> (DisplayAspectHeight) * outputWidth
			/ DisplayAspectWidth);
	}
	else
	{
		outputHeight = screenHeight;
		outputWidth = static_cast<unsigned> (
			static_cast<uint64_t> (DisplayAspectWidth) * outputHeight
			/ DisplayAspectHeight);
	}
	if (outputWidth == 0U || outputHeight == 0U) return;
	const uint16_t *sourcePixels565 = rgb565;
	if (depth == 16U)
	{
		if (sourcePixels565 == 0)
		{
			uint64_t stageStart = CTimer::GetClockTicks64 ();
			// The fallback renderer supplies ARGB. Web capture supplies an
			// exact RGB565 companion frame, avoiding a second full pixel pass.
			for (unsigned i = 0; i < DisplayWidth * DisplayHeight; ++i)
				HDMIOutputPixels565[i] = ToRGB565 (argb[i]);
			sourcePixels565 = HDMIOutputPixels565;
			if (timings != 0)
				timings->rgbConvertUS += static_cast<uint32_t> (
					CTimer::GetClockTicks64 () - stageStart);
		}
	}
	unsigned left = (screenWidth - outputWidth) / 2U;
	unsigned top = (screenHeight - outputHeight) / 2U;
	unsigned backOffset = doubleBuffered
		? HDMIBackBufferIndex * screenHeight : 0U;
	bool directScanout = AMIGA_HDMI_DIRECT_FB && doubleBuffered;
	uintptr framebufferBase = static_cast<uintptr> (framebuffer->GetBuffer ());
	unsigned framebufferPitch = framebuffer->GetPitch ();
	uint64_t scaleStart = CTimer::GetClockTicks64 ();
	if (HDMIColumnMapWidth != outputWidth)
	{
		memset (HDMIHorizontalRepeats, 0,
			sizeof HDMIHorizontalRepeats);
		for (unsigned x = 0; x < outputWidth; ++x)
		{
			unsigned sourceX = x * DisplayWidth / outputWidth;
			HDMIColumnMap[x] = sourceX;
			++HDMIHorizontalRepeats[sourceX];
		}
		HDMIColumnMapWidth = outputWidth;
	}

	if (depth == 16U)
	{
		unsigned previousSourceY = 0xFFFFFFFFU;
		u16 *previousOutputRow = 0;
		unsigned sourceY = activeTop;
		unsigned sourceYRemainder = 0U;
		unsigned outputRow = 0U;
		for (unsigned y = 0; y < screenHeight; ++y)
		{
			if (y < top || y - top >= outputHeight)
			{
				continue;
			}
		u16 *row = directScanout
			? reinterpret_cast<u16 *> (framebufferBase
				+ (backOffset + top + outputRow) * framebufferPitch
				+ left * sizeof (u16))
			: HDMIOutputFrame.rgb565 + outputRow * outputWidth;
			// Incremental nearest-neighbor mapping is exactly
			// floor(row * activeHeight / outputHeight), without a
			// software integer divide for every 1080p output scanline.
			if (outputRow != 0U)
			{
				sourceYRemainder += activeHeight;
				while (sourceYRemainder >= outputHeight)
				{
					sourceYRemainder -= outputHeight;
					++sourceY;
				}
			}
			++outputRow;
			if (sourceY != previousSourceY)
			{
				const uint16_t *source = sourcePixels565
					+ sourceY * DisplayWidth;
				u16 *scaledRow = directScanout ? row : HDMIScaledRow565;
				unsigned outputX = 0U;
				for (unsigned sourceX = 0; sourceX < DisplayWidth;
				     ++sourceX)
				{
					unsigned repeats = HDMIHorizontalRepeats[sourceX];
					if (repeats == 0U) continue;
					uint16_t pixel = source[sourceX];
					while (repeats >= 4U)
					{
						scaledRow[outputX] = pixel;
						scaledRow[outputX + 1U] = pixel;
						scaledRow[outputX + 2U] = pixel;
						scaledRow[outputX + 3U] = pixel;
						outputX += 4U;
						repeats -= 4U;
					}
					while (repeats != 0U)
					{
						scaledRow[outputX++] = pixel;
						--repeats;
					}
				}
				previousSourceY = sourceY;
			}
			else if (directScanout && previousOutputRow != 0)
			{
				memcpy (row, previousOutputRow,
					outputWidth * sizeof (*row));
			}
			if (!directScanout)
				memcpy (row, HDMIScaledRow565,
					outputWidth * sizeof (*row));
			previousOutputRow = row;
		}
	}
	else
	{
		unsigned previousSourceY = 0xFFFFFFFFU;
		uint32_t *previousOutputRow = 0;
		unsigned sourceY = activeTop;
		unsigned sourceYRemainder = 0U;
		unsigned outputRow = 0U;
		for (unsigned y = 0; y < screenHeight; ++y)
		{
			if (y < top || y - top >= outputHeight)
			{
				continue;
			}
			uint32_t *row = directScanout
				? reinterpret_cast<uint32_t *> (framebufferBase
					+ (backOffset + top + outputRow) * framebufferPitch
					+ left * sizeof (uint32_t))
				: HDMIOutputFrame.argb + outputRow * outputWidth;
			if (outputRow != 0U)
			{
				sourceYRemainder += activeHeight;
				while (sourceYRemainder >= outputHeight)
				{
					sourceYRemainder -= outputHeight;
					++sourceY;
				}
			}
			++outputRow;
			if (sourceY != previousSourceY)
			{
				const uint32_t *source = argb + sourceY * DisplayWidth;
				uint32_t *scaledRow = directScanout ? row : HDMIScaledRowARGB;
				for (unsigned x = 0; x < outputWidth; ++x)
					scaledRow[x] = source[HDMIColumnMap[x]];
				previousSourceY = sourceY;
			}
			else if (directScanout && previousOutputRow != 0)
			{
				memcpy (row, previousOutputRow,
					outputWidth * sizeof (*row));
			}
			if (!directScanout)
				memcpy (row, HDMIScaledRowARGB,
					outputWidth * sizeof (*row));
			previousOutputRow = row;
		}
	}

	if (timings != 0)
		timings->scaleUS += static_cast<uint32_t> (
			CTimer::GetClockTicks64 () - scaleStart);
	if (directScanout)
	{
		// Framebuffer memory is uncached by Circle's BCM allocator, but order
		// the completed CPU writes before telling VideoCore to scan out the page.
		DataSyncBarrier ();
	}
	else
	{
		CDisplay::TArea area = {left, left + outputWidth - 1U,
			backOffset + top, backOffset + top + outputHeight - 1U};
		const void *frame = depth == 16U
			? static_cast<const void *> (HDMIOutputFrame.rgb565)
			: static_cast<const void *> (HDMIOutputFrame.argb);
		uint64_t setAreaStart = CTimer::GetClockTicks64 ();
		framebuffer->SetArea (area, frame);
		if (timings != 0)
			timings->setAreaUS += static_cast<uint32_t> (
				CTimer::GetClockTicks64 () - setAreaStart);
	}
	if (doubleBuffered)
	{
		unsigned backOffset = HDMIBackBufferIndex * screenHeight;
		uint64_t vsyncStart = CTimer::GetClockTicks64 ();
		framebuffer->WaitForVerticalSync ();
		if (timings != 0)
			timings->vsyncUS += static_cast<uint32_t> (
				CTimer::GetClockTicks64 () - vsyncStart);
		uint64_t flipStart = CTimer::GetClockTicks64 ();
		if (framebuffer->SetVirtualOffset (0U, backOffset))
			HDMIBackBufferIndex ^= 1U;
		if (timings != 0)
			timings->flipUS += static_cast<uint32_t> (
				CTimer::GetClockTicks64 () - flipStart);
	}
}

#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
// Core-0-only present step for a complete 1440x1080 RGB565 surface produced by
// the pure core-1 scaler. Circle calls and all framebuffer/DMA ownership stay
// on core 0. Only use this fast path for the fixed 1080p, RGB565 mode.
static bool PresentZero2ScaledFrame (CScreenDevice *screen,
				     const uint16_t *pixels,
				     THDMIStageTimings *timings)
{
	if (!screen || !pixels) return false;
	CBcmFrameBuffer *framebuffer = screen->GetFrameBuffer ();
	if (!framebuffer || framebuffer->GetDepth () != 16U
	    || framebuffer->GetWidth () != HDMIFramebufferWidth
	    || framebuffer->GetHeight () != HDMIFramebufferHeight
	    || !HDMIFrameBuffersInitialized)
		return false;

	bool doubleBuffered = framebuffer->GetVirtHeight ()
		>= HDMIFramebufferHeight * 2U;
	unsigned backOffset = doubleBuffered
		? HDMIBackBufferIndex * HDMIFramebufferHeight : 0U;
	CDisplay::TArea area = {240U, 1679U, backOffset, backOffset + 1079U};
	uint64_t setAreaStart = CTimer::GetClockTicks64 ();
	framebuffer->SetArea (area, pixels);
	if (timings != 0)
		timings->setAreaUS += static_cast<uint32_t> (
			CTimer::GetClockTicks64 () - setAreaStart);
	if (doubleBuffered)
	{
		uint64_t vsyncStart = CTimer::GetClockTicks64 ();
		framebuffer->WaitForVerticalSync ();
		if (timings != 0)
			timings->vsyncUS += static_cast<uint32_t> (
				CTimer::GetClockTicks64 () - vsyncStart);
		uint64_t flipStart = CTimer::GetClockTicks64 ();
		if (framebuffer->SetVirtualOffset (0U, backOffset))
			HDMIBackBufferIndex ^= 1U;
		if (timings != 0)
			timings->flipUS += static_cast<uint32_t> (
				CTimer::GetClockTicks64 () - flipStart);
	}
	return true;
}
#endif

static bool DecodeDNSName (const u8 *packet, unsigned length, unsigned *cursor,
			   char *name, unsigned capacity)
{
	unsigned position = *cursor;
	unsigned output = 0;
	unsigned steps = 0;
	bool jumped = false;
	while (++steps <= length)
	{
		if (position >= length) return false;
		u8 label = packet[position++];
		if ((label & 0xC0U) == 0xC0U)
		{
			if (position >= length) return false;
			unsigned pointer = ((label & 0x3FU) << 8) | packet[position++];
			if (pointer >= length) return false;
			if (!jumped) *cursor = position;
			jumped = true;
			position = pointer;
			continue;
		}
		if (label & 0xC0U) return false;
		if (label == 0)
		{
			if (!jumped) *cursor = position;
			name[output] = '\0';
			return true;
		}
		if (label > 63U || position + label > length
		    || output + label + (output ? 1U : 0U) >= capacity)
			return false;
		if (output) name[output++] = '.';
		while (label--)
		{
			char ch = static_cast<char> (packet[position++]);
			if (ch >= 'A' && ch <= 'Z') ch = static_cast<char> (ch + ('a' - 'A'));
			name[output++] = ch;
		}
	}
	return false;
}

static bool ResolveMDNS (CNetSubSystem *net, const char *hostname,
			 CIPAddress *address)
{
	if (!net || !hostname || !address) return false;
	static const char suffix[] = ".local";
	size_t hostLength = strlen (hostname);
	if (hostLength <= sizeof suffix - 1U
	    || strcasecmp (hostname + hostLength - (sizeof suffix - 1U), suffix) != 0)
		return false;
	u8 query[512];
	memset (query, 0, sizeof query);
	query[5] = 1; // QDCOUNT
	unsigned size = 12;
	const char *label = hostname;
	while (*label)
	{
		const char *end = strchr (label, '.');
		unsigned labelLength = end ? static_cast<unsigned> (end - label)
			: static_cast<unsigned> (strlen (label));
		if (labelLength == 0U || labelLength > 63U
		    || size + labelLength + 1U >= sizeof query)
			return false;
		query[size++] = static_cast<u8> (labelLength);
		memcpy (query + size, label, labelLength);
		for (unsigned i = 0; i < labelLength; ++i)
			if (query[size + i] >= 'A' && query[size + i] <= 'Z')
				query[size + i] = static_cast<u8> (query[size + i] + ('a' - 'A'));
		size += labelLength;
		if (!end) break;
		label = end + 1;
	}
	query[size++] = 0;
	query[size++] = 0; query[size++] = 1; // A
	query[size++] = 0; query[size++] = 1; // IN
	static const u8 groupBytes[] = {224, 0, 0, 251};
	CIPAddress group (groupBytes);
	CSocket socket (net, IPPROTO_UDP);
	if (socket.Bind (5353) < 0 || socket.SetOptionAddMembership (group) < 0)
		return false;
	CScheduler::Get ()->MsSleep (50);
	if (socket.SendTo (query, size, MSG_DONTWAIT, group, 5353) != static_cast<int> (size))
		return false;
	for (unsigned attempt = 0; attempt < 30U; ++attempt)
	{
		u8 response[512];
		CIPAddress responder;
		u16 responderPort = 0;
		int received = socket.ReceiveFrom (response, sizeof response, MSG_DONTWAIT,
			&responder, &responderPort);
		if (received >= 12 && responderPort == 5353 && !responder.IsNull ()
		    && (ReadBE16 (response + 2) & 0x8000U) != 0
		    && ReadBE16 (response + 6) != 0)
		{
			unsigned cursor = 12;
			unsigned questions = ReadBE16 (response + 4);
			unsigned answers = ReadBE16 (response + 6);
			unsigned authorities = ReadBE16 (response + 8);
			unsigned additional = ReadBE16 (response + 10);
			bool valid = true;
			for (unsigned i = 0; i < questions && valid; ++i)
			{
				char ignored[256];
				valid = DecodeDNSName (response, received, &cursor, ignored, sizeof ignored)
					&& cursor + 4U <= static_cast<unsigned> (received);
				cursor += valid ? 4U : 0U;
			}
			unsigned records = answers + authorities + additional;
			for (unsigned i = 0; i < records && valid; ++i)
			{
				char owner[256];
				valid = DecodeDNSName (response, received, &cursor, owner, sizeof owner)
					&& cursor + 10U <= static_cast<unsigned> (received);
				if (!valid) break;
				uint16_t type = ReadBE16 (response + cursor);
				uint16_t klass = ReadBE16 (response + cursor + 2U) & 0x7FFFU;
				uint16_t dataLength = ReadBE16 (response + cursor + 8U);
				cursor += 10U;
				if (cursor + dataLength > static_cast<unsigned> (received))
				{
					valid = false;
					break;
				}
				if (type == 1U && klass == 1U && dataLength == 4U
				    && strcasecmp (owner, hostname) == 0)
				{
					address->Set (response + cursor);
					return true;
				}
				cursor += dataLength;
			}
		}
		CScheduler::Get ()->MsSleep (50);
	}
	return false;
}

static bool ResolveROMServer (CNetSubSystem *net, const char *hostname,
			      CIPAddress *address)
{
	// mDNS is not guaranteed to be available during early Pi boot. Accept a
	// literal IPv4 address directly so disk and ROM recovery URLs do not depend
	// on multicast DNS or the DHCP resolver.
	if (hostname == 0 || address == 0) return false;
	u8 ipv4[4] = {};
	const char *cursor = hostname;
	bool numericAddress = true;
	for (unsigned octet = 0; octet < 4U; ++octet)
	{
		if (*cursor < '0' || *cursor > '9')
		{
			numericAddress = false;
			break;
		}
		unsigned value = 0;
		unsigned digits = 0;
		while (*cursor >= '0' && *cursor <= '9')
		{
			value = value * 10U + static_cast<unsigned> (*cursor - '0');
			if (value > 255U || ++digits > 3U)
			{
				numericAddress = false;
				break;
			}
			++cursor;
		}
		if (!numericAddress) break;
		ipv4[octet] = static_cast<u8> (value);
		if (octet < 3U)
		{
			if (*cursor++ != '.')
			{
				numericAddress = false;
				break;
			}
		}
		else if (*cursor != '\0')
			numericAddress = false;
	}
	if (numericAddress)
	{
		address->Set (ipv4);
		return true;
	}
	if (ResolveMDNS (net, hostname, address)) return true;
	CDNSClient dns (net);
	return dns.Resolve (hostname, address);
}

static void WriteADFStatus (const char *status)
{
	FIL file;
	if (status == 0 || f_open (&file, ADFStatusPath,
				   FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
		return;
	UINT written = 0;
	if (f_write (&file, status, strlen (status), &written) == FR_OK)
		f_sync (&file);
	f_close (&file);
}

static void SetFetchDiagnostic (char *diagnostic, unsigned capacity,
				const char *message)
{
	if (!diagnostic || capacity == 0U) return;
	strncpy (diagnostic, message, capacity - 1U);
	diagnostic[capacity - 1U] = '\0';
}

static bool FetchNetworkFile (CNetSubSystem *net, const char *endpoint,
			      u8 *destination, unsigned capacity, unsigned *received,
			      char *diagnostic = 0, unsigned diagnosticCapacity = 0)
{
	SetFetchDiagnostic (diagnostic, diagnosticCapacity, "");
	if (!net || !endpoint || !destination || !received)
	{
		SetFetchDiagnostic (diagnostic, diagnosticCapacity,
				    "invalid fetch arguments");
		return false;
	}
	char host[256];
	size_t endpointLength = strlen (endpoint);
	if (endpointLength == 0U || endpointLength >= sizeof host)
	{
		SetFetchDiagnostic (diagnostic, diagnosticCapacity,
				    "invalid URL length");
		return false;
	}
	memcpy (host, endpoint, endpointLength + 1U);
	char *path = strchr (host, '/');
	if (!path || path == host || path[1] == '\0')
	{
		SetFetchDiagnostic (diagnostic, diagnosticCapacity, "invalid URL path");
		return false;
	}
	*path++ = '\0';
	u16 port = HTTP_PORT;
	char *portText = strchr (host, ':');
	if (portText)
	{
		*portText++ = '\0';
		char *end = 0;
		unsigned long parsed = strtoul (portText, &end, 10);
		if (!end || *end != '\0' || parsed == 0U || parsed > 65535U)
		{
			SetFetchDiagnostic (diagnostic, diagnosticCapacity, "invalid URL port");
			return false;
		}
		port = static_cast<u16> (parsed);
	}
	if (*host == '\0' || strlen (path) > 254U)
	{
		SetFetchDiagnostic (diagnostic, diagnosticCapacity,
				    "invalid URL host/path");
		return false;
	}
	char requestPath[256];
	requestPath[0] = '/';
	strcpy (requestPath + 1, path);
	CIPAddress serverIP;
	if (!ResolveROMServer (net, host, &serverIP))
	{
		SetFetchDiagnostic (diagnostic, diagnosticCapacity,
				    "host resolution failed");
		return false;
	}
	CHTTPClient client (net, serverIP, port, host);
	*received = capacity;
	THTTPStatus httpStatus = client.Get (requestPath, destination, received);
	if (diagnostic && diagnosticCapacity)
	{
		CString result;
		result.Format ("HTTP status %u, %u bytes",
			       static_cast<unsigned> (httpStatus), *received);
		SetFetchDiagnostic (diagnostic, diagnosticCapacity, (const char *) result);
	}
	return httpStatus == HTTPOK;
}

static void WriteStartupStatus (const char *status)
{
	FIL file;
	if (status == 0 || f_open (&file, StartupStatusPath,
				   FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
		return;
	UINT written = 0;
	if (f_write (&file, status, strlen (status), &written) == FR_OK)
		f_sync (&file);
	f_close (&file);
}

static void WriteCrashStatus (const char *status)
{
	if (status == 0) return;
	const char *paths[] = {"SD:/CRASH.TXT", "SD:/BOOT-FAIL.TXT"};
	unsigned length = strlen (status);
	for (unsigned i = 0; i < sizeof paths / sizeof paths[0]; ++i)
	{
		FIL file;
		if (f_open (&file, paths[i], FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
			continue;
		UINT written = 0;
		if (f_write (&file, status, length, &written) == FR_OK
		    && written == length)
			f_sync (&file);
		f_close (&file);
	}
}

static bool RequestPiTryboot (void)
{
	CBcmPropertyTags tags;
	TPropertyTagSimple setFlags;
	memset (&setFlags, 0, sizeof setFlags);
	setFlags.nValue = 1;
	if (!tags.GetTag (0x00038064, &setFlags, sizeof setFlags,
			   sizeof setFlags.nValue)) return false;
	TPropertyTagSimple readFlags;
	memset (&readFlags, 0, sizeof readFlags);
	if (!tags.GetTag (0x00030064, &readFlags, sizeof readFlags,
			   sizeof readFlags.nValue)
	    || (readFlags.nValue & 1U) == 0) return false;
	struct TNotifyRebootTag
	{
		TPropertyTag Tag;
		u32 EndTag;
	} PACKED;
	TNotifyRebootTag notify;
	memset (&notify, 0, sizeof notify);
	notify.Tag.nTagId = 0x00030048;
	return tags.GetTags (&notify, sizeof notify);
}
}

void CAmigaExceptionHandler::Throw (unsigned exception, TAbortFrame *frame)
{
	u32 fsr = 0;
	u32 far = 0;
	if (exception == EXCEPTION_PREFETCH_ABORT)
	{
		asm volatile ("mrc p15, 0, %0, c5, c0, 1" : "=r" (fsr));
		asm volatile ("mrc p15, 0, %0, c6, c0, 2" : "=r" (far));
	}
	else if (exception == EXCEPTION_DATA_ABORT)
	{
		asm volatile ("mrc p15, 0, %0, c5, c0, 0" : "=r" (fsr));
		asm volatile ("mrc p15, 0, %0, c6, c0, 0" : "=r" (far));
	}
	CString report;
	report.Format ("ARM exception %u PC=%8.8X FAR=%8.8X FSR=%8.8X LR=%8.8X\r\n",
		exception, frame ? frame->pc : 0U, far, fsr, frame ? frame->lr : 0U);
	// Best-effort, lock-free snapshot: an abort can happen while the machine
	// lock is held, so do not acquire it from the exception path.
	if (CrashCPU != 0)
	{
		if (CrashCPU->ActiveJitBlock ())
		{
			CString line;
			line.Format ("JIT active guest=%8.8X-%8.8X arm=%8.8X instructions=%u\r\n",
				CrashCPU->ActiveJitStartPC (), CrashCPU->ActiveJitEndPC (),
				CrashCPU->ActiveJitCodeAddress (),
				CrashCPU->ActiveJitInstructionCount ());
			report += line;
		}
		unsigned count = CrashCPU->TraceCount ();
		unsigned first = count > 8U ? count - 8U : 0U;
		for (unsigned i = first; i < count; ++i)
		{
			const amiga::M68KCPU::TraceEntry &entry = CrashCPU->TraceAt (i);
			CString line;
			line.Format ("68K[%u] pc=%8.8X next=%8.8X op=%4.4X kind=%u sr=%4.4X d0=%8.8X d1=%8.8X a0=%8.8X a1=%8.8X\r\n",
				i, entry.pc, entry.nextPC, entry.opcode, entry.kind,
				entry.sr, entry.d0, entry.d1, entry.a0, entry.a1);
			report += line;
		}
	}
	WriteCrashStatus ((const char *) report);
	CExceptionHandler::Throw (exception, frame);
}

void CAmigaExceptionHandler::Throw (unsigned exception)
{
	CString report;
	report.Format ("ARM exception %u without abort frame\r\n", exception);
	WriteCrashStatus ((const char *) report);
	CExceptionHandler::Throw (exception);
}

CKernel::CKernel ()
:
	m_Screen (HDMIFramebufferWidth, HDMIFramebufferHeight,
		  DEFAULT_FONT, CCharGenerator::FontFlagsNone, 0U, TRUE),
	m_Timer (&m_Interrupt),
	m_Logger (m_Options.GetLogLevel (), &m_Timer),
	m_EMMC (&m_Interrupt, &m_Timer, &m_ActLED),
	m_USB (&m_Interrupt, 0x1209, 0x0003),
	m_USBSerial (0),
	m_USBReady (false),
	m_DisplayReady (false),
	m_HDMISound (0),
	m_HDMISoundReady (false),
	m_WebServer (0),
	m_RebootRequested (FALSE),
	m_LoaderUpdateRequested (FALSE),
	m_DiskRequest (CAmigaWebServer::DiskRequestNone),
	m_LastWatchdogTick (0),
	m_WLAN (FirmwarePath),
	m_Net (0, 0, 0, 0, "amiga500", NetDeviceTypeWLAN),
	m_WPASupplicant (WPAConfigPath),
	m_DiskImage (0),
	m_KickstartReady (false),
	m_TrialBoot (false),
	m_TrialFramesReady (0),
	m_TrialVisibleChecks (0),
	m_TrialVisiblePixels (0),
	m_TrialVisibleTiles (0)
{
	m_ActLED.Blink (5);
}

bool CKernel::LoadKickstart ()
{
	static const unsigned MaxRomBytes = 512U * 1024U;
	WriteStartupStatus ("Loading local Kickstart ROM\r\n");
	u8 *rom = new u8[MaxRomBytes];
	if (rom == 0)
		return false;
	unsigned fileSize = 0;
	FIL file;
	if (f_open (&file, "SD:/KICK.ROM", FA_READ) == FR_OK)
	{
		FSIZE_t localSize = f_size (&file);
		if (localSize == 256U * 1024U || localSize == MaxRomBytes)
		{
			UINT bytesRead = 0;
			FRESULT readResult = f_read (&file, rom,
				static_cast<UINT> (localSize), &bytesRead);
			if (readResult == FR_OK && bytesRead == localSize)
				fileSize = static_cast<unsigned> (localSize);
		}
		f_close (&file);
	}

	// Optional network source format: hostname[:port]/absolute/path\n
	// Example: amiga-assets.local:8081/roms/kick31.rom
	// Keep this as plain HTTP on the trusted LAN; ROMs are size-checked below.
	if (fileSize == 0 && f_open (&file, "SD:/KICKSTART.URL", FA_READ) == FR_OK)
	{
		WriteStartupStatus ("Local Kickstart missing; reading network ROM source\r\n");
		char endpoint[256];
		UINT count = 0;
		FRESULT readResult = f_read (&file, endpoint, sizeof endpoint - 1, &count);
		f_close (&file);
		if (readResult == FR_OK && count > 0)
		{
			endpoint[count] = '\0';
			while (count > 0 && (endpoint[count - 1] == '\r'
				|| endpoint[count - 1] == '\n' || endpoint[count - 1] == ' '
				|| endpoint[count - 1] == '\t'))
				endpoint[--count] = '\0';
			char *path = strchr (endpoint, '/');
			if (path && path != endpoint)
			{
				*path++ = '\0';
				u16 port = HTTP_PORT;
				char *portText = strchr (endpoint, ':');
				if (portText)
				{
					*portText++ = '\0';
					char *end = 0;
					unsigned long parsed = strtoul (portText, &end, 10);
					if (end && *end == '\0' && parsed > 0 && parsed <= 65535)
						port = static_cast<u16> (parsed);
					else
						path = 0;
				}
				if (path && *endpoint && *path)
				{
					WriteStartupStatus ("Resolving network Kickstart host\r\n");
					char requestPath[256];
					requestPath[0] = '/';
					strncpy (requestPath + 1, path, sizeof requestPath - 2);
					requestPath[sizeof requestPath - 1] = '\0';
					CIPAddress serverIP;
					if (ResolveROMServer (&m_Net, endpoint, &serverIP))
					{
						WriteStartupStatus ("Fetching network Kickstart ROM\r\n");
						CHTTPClient client (&m_Net, serverIP, port, endpoint);
						unsigned received = MaxRomBytes;
						THTTPStatus status = client.Get (requestPath, rom, &received);
						if (status == HTTPOK
							&& (received == 256U * 1024U || received == MaxRomBytes))
						{
							fileSize = received;
							m_Logger.Write (From, LogNotice,
								"Loaded %u-byte Kickstart from network", received);
						}
						else
							m_Logger.Write (From, LogWarning,
								"Network Kickstart fetch failed (HTTP %u, %u bytes)",
								(unsigned) status, received);
					}
				}
			}
		}
	}
	if (fileSize == 0)
	{
		delete [] rom;
		WriteStartupStatus ("Kickstart unavailable: no valid local ROM or network ROM\r\n");
		m_Logger.Write (From, LogWarning,
			"Kickstart unavailable; use SD:/KICK.ROM or SD:/KICKSTART.URL");
		return false;
	}
	WriteStartupStatus ("Initializing A1200 AGA / 68030 profile with Kickstart ROM\r\n");
	// A1200 motherboard RAM: 2 MiB Chip RAM plus the selected 8 MiB
	// accelerator Fast RAM. The $C00000 slow-RAM window is an A500 trapdoor
	// expansion and is not part of this A1200 profile.
	amiga::MemoryConfig memory = {2U * 1024U * 1024U, 0U,
				      8U * 1024U * 1024U};
	m_MachineMutex.Acquire ();
	bool ready = m_Machine.Initialize (memory, rom, static_cast<size_t> (fileSize),
					   amiga::VideoStandard::NTSC);
	if (ready)
	{
		// Bring up the user's A1200 target. AGA mode is opt-in because the
		// chipset also backs ECS; the web stream now carries 256-color palettes
		// and HAM8 codes. CPU execution uses the 68030 integer model; MMU/FPU
		// emulation remains a separate, incomplete part of this core.
		m_Machine.Chipset ().SetAGAEnabled (true);
		m_Machine.CPU ().SetModel (amiga::M68KCPU::Model::M68030);
		// Initialize() resets the CPU while the default model is 68000. Reset
		// once more after model selection so the CPU's stack banks and reset
		// state are established as a 68030 from the first guest instruction.
		m_Machine.CPU ().Reset ();
		CrashCPU = &m_Machine.CPU ();
	}
	m_MachineMutex.Release ();
	delete [] rom;
	if (ready)
	{
		m_Logger.Write (From, LogNotice,
			"Kickstart loaded; A1200 AGA profile and partial 68030 core initialized");
		// Keep startup independent of network disk latency. Start the machine
		// and publish the control page first; the configured ADF can be loaded
		// explicitly from the browser after the emulator is running.
		WriteStartupStatus ("A1200 AGA / partial 68030 initialized; starting without automatic floppy fetch\r\n");
	}
	else
		WriteStartupStatus ("A1200 AGA machine initialization failed\r\n");
	return ready;
}

bool CKernel::LoadADF (bool preferNetworkSource)
{
	WriteADFStatus ("Starting floppy load\r\n");
	if (m_DiskImage == 0)
		m_DiskImage = new u8[DiskImageBytes];
	if (m_DiskImage == 0)
	{
		WriteADFStatus ("ADF buffer allocation failed\r\n");
		return false;
	}

	bool loaded = false;
	FIL disk;
	if (!preferNetworkSource
	    && f_open (&disk, "SD:/DISK.adf", FA_READ) == FR_OK)
	{
		UINT bytesRead = 0;
		FRESULT readResult = f_read (&disk, m_DiskImage, DiskImageBytes, &bytesRead);
		f_close (&disk);
		loaded = readResult == FR_OK && bytesRead == DiskImageBytes;
		if (!loaded)
			m_Logger.Write (From, LogWarning,
				"SD:/DISK.adf is not a complete standard DD ADF; trying network source");
	}
	if (!loaded)
	{
		char endpoint[256];
		strncpy (endpoint, DefaultDiskSource, sizeof endpoint - 1U);
		endpoint[sizeof endpoint - 1U] = '\0';
		if (f_open (&disk, "SD:/DISK.URL", FA_READ) == FR_OK)
		{
			UINT count = 0;
			if (f_read (&disk, endpoint, sizeof endpoint - 1U, &count) == FR_OK
			    && count > 0U)
			{
				endpoint[count] = '\0';
				while (count > 0U && (endpoint[count - 1U] == '\r'
					|| endpoint[count - 1U] == '\n' || endpoint[count - 1U] == ' '
					|| endpoint[count - 1U] == '\t'))
					endpoint[--count] = '\0';
			}
			f_close (&disk);
		}
		unsigned received = DiskImageBytes;
		char diagnostic[128];
		for (unsigned attempt = 0; attempt < 4U; ++attempt)
		{
			received = DiskImageBytes;
			loaded = FetchNetworkFile (&m_Net, endpoint, m_DiskImage,
				DiskImageBytes, &received, diagnostic, sizeof diagnostic)
				&& received == DiskImageBytes;
			// Circle reports TCP connect timeouts as HTTP 408. Retry those and
			// transient mDNS failures; do not retry permanent HTTP responses.
			bool retryable = strcmp (diagnostic, "host resolution failed") == 0
				|| strncmp (diagnostic, "HTTP status 408", 15U) == 0;
			if (loaded || !retryable || attempt == 3U)
				break;
			WriteADFStatus ("Temporary network error; retrying configured ADF\r\n");
			m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
			m_Scheduler.MsSleep (1000);
		}
		WriteADFStatus (diagnostic);
		if (loaded)
			m_Logger.Write (From, LogNotice, "Fetched %u-byte ADF from %s",
				received, endpoint);
		else
			m_Logger.Write (From, LogWarning, "ADF load failed from %s", endpoint);
	}
	bool mounted = false;
	if (loaded)
	{
		m_MachineMutex.Acquire ();
		mounted = m_Machine.MountADF (m_DiskImage, DiskImageBytes);
		m_MachineMutex.Release ();
	}
	if (!loaded || !mounted)
	{
		if (loaded && !mounted)
			WriteADFStatus ("ADF downloaded but mount rejected image size/content\r\n");
		m_Logger.Write (From, LogWarning, "No standard DD ADF mounted");
		return false;
	}
	WriteADFStatus ("ADF fetched and mounted successfully\r\n");
	m_Logger.Write (From, LogNotice, "Mounted standard DD ADF");
	return true;
}

boolean CKernel::Initialize ()
{
	// The bootloader arms the BCM watchdog before chain-booting trial images.
	// Renew it immediately so slow startup cannot trigger a spurious rollback.
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	m_Serial.Initialize (115200);  // Logging to UART is optional in headless use.
	if (!m_Interrupt.Initialize ())
	{
		WriteStartupStatus ("failed: interrupt initialization\r\n");
		return FALSE;
	}
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	// Give each application trial a distinct CDC identity from the recovery
	// loader (1209:000B). Host enumeration then proves the app kernel reached
	// USB startup even when Wi-Fi, HDMI, or SD-backed status is unavailable.
	m_USBReady = m_USB.Initialize ();
	if (m_USBReady)
	{
		m_USB.UpdatePlugAndPlay ();
		m_USBSerial = FindUSBSerial ();
	}
	m_DisplayReady = m_Screen.Initialize ();
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	CDevice *logTarget = m_USBSerial
		? static_cast<CDevice *> (m_USBSerial)
		: (m_DisplayReady ? static_cast<CDevice *> (&m_Screen) : 0);
	if (!m_Logger.Initialize (logTarget))
	{
		WriteStartupStatus ("failed: logger initialization\r\n");
		return FALSE;
	}
	if (!m_USBReady)
		m_Logger.Write (From, LogWarning, "USB diagnostic CDC unavailable");
	else if (!m_USBSerial)
		m_Logger.Write (From, LogNotice,
			"USB CDC initialized; connect host for realtime diagnostics");
	if (!m_Timer.Initialize () || !m_EMMC.Initialize ())
	{
		WriteStartupStatus ("failed: timer or eMMC initialization\r\n");
		return FALSE;
	}
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	if (!m_DisplayReady)
	{
		m_Logger.Write (From, LogWarning,
			"No HDMI framebuffer; continuing with browser video only");
	}
	if (f_mount (&m_FileSystem, "SD:", 1) != FR_OK)
	{
		m_Logger.Write (From, LogError, "Cannot mount SD card");
		return FALSE;
	}
	AmigaBootState bootState;
	int bootStateIndex = -1;
	const char *trialOption = m_Options.GetAppOptionString (AppTrialOption);
	const char *slotOption = m_Options.GetAppOptionString (AppSlotOption);
	int runningSlot = ParseAppSlot (slotOption);
	bool trialRequested = IsEnabledOption (trialOption);
	// Chain-booting from the recovery loader preserves the loader's original
	// command line. APPTRIAL.DAT is the durable handoff for that path; the
	// command-line flags remain useful for direct Pi-firmware tryboot boots.
	bool trialMarker = AmigaIsTrialBoot ();
	bool stateLoaded = amiga_update::LoadState (&bootState, &bootStateIndex);
	bool pendingTrial = stateLoaded && bootState.TrialSlot != AmigaNoSlot
		&& bootState.TrialAttempted != 0U;
	m_TrialBoot = pendingTrial && (trialMarker
		|| (trialRequested
		    && runningSlot == static_cast<int> (bootState.TrialSlot)));
	if (pendingTrial && !m_TrialBoot
	    && !( !trialRequested
		  && runningSlot == static_cast<int> (bootState.ConfirmedSlot)))
	{
		// If the boot arguments cannot prove which slot is running, never let
		// this image confirm or clear the other slot's pending update.
		WriteStartupStatus ("Cannot identify running app slot; returning to recovery\r\n");
		if (amiga_update::SelectRecoveryLoaderBoot ())
			m_Watchdog.Restart ();
		m_Watchdog.Stop ();
		return FALSE;
	}
	if (pendingTrial && !m_TrialBoot)
	{
		// The slot identity proves that tryboot fell back to the confirmed app.
		bootState.TrialSlot = AmigaNoSlot;
		bootState.TrialAttempted = 0;
		if (!amiga_update::SaveState (&bootState))
			WriteStartupStatus ("failed: could not clear app trial record\r\n");
		f_unlink (AppTrialMarkerPath);
		f_unlink ("SD:/BOOT.OK");
		f_unlink ("SD:/app-trial.txt");
		f_unlink ("SD:/tryboot.txt");
	}
	else if (!pendingTrial
		 && (runningSlot < 0
		     || runningSlot != static_cast<int> (bootState.ConfirmedSlot)
		     || trialRequested))
	{
		if (runningSlot >= 0
		    && runningSlot != static_cast<int> (bootState.ConfirmedSlot))
		{
			WriteStartupStatus ("Running app slot disagrees with confirmed state; returning to recovery\r\n");
			if (amiga_update::SelectRecoveryLoaderBoot ())
				m_Watchdog.Restart ();
			m_Watchdog.Stop ();
			return FALSE;
		}
		// Migrate older confirmed configs to an explicit slot identity so a
		// later fallback can distinguish them from the candidate.
		if (!amiga_update::WriteAppBootConfig (bootState.ConfirmedSlot, false))
			m_Logger.Write (From, LogWarning,
				"Could not write confirmed app slot identity to boot config");
	}
	if (m_TrialBoot)
		f_unlink (AppTrialMarkerPath);
	char reportedSlot = m_TrialBoot ? 'A' + bootState.TrialSlot
		: 'A' + bootState.ConfirmedSlot;
	const char *bootRole = m_TrialBoot ? "candidate" : "confirmed";
	CString bootStatus;
	bootStatus.Format ("SD mounted; app slot %c (%s); starting Wi-Fi\r\n",
		reportedSlot, bootRole);
	WriteStartupStatus ((const char *) bootStatus);
	m_Logger.Write (From, LogNotice, "Booted app slot %c (%s)",
		reportedSlot, bootRole);
	if (!m_WLAN.Initialize ())
	{
		WriteStartupStatus ("failed: WLAN driver initialization\r\n");
		m_Logger.Write (From, LogError, "WLAN initialization failed");
		if (!m_TrialBoot) amiga_update::SelectRecoveryLoaderBoot ();
		return FALSE;
	}
	if (m_TrialBoot) m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	if (!m_Net.Initialize (FALSE))
	{
		WriteStartupStatus ("failed: network stack initialization\r\n");
		m_Logger.Write (From, LogError, "Network stack initialization failed");
		if (!m_TrialBoot) amiga_update::SelectRecoveryLoaderBoot ();
		return FALSE;
	}
	if (m_TrialBoot) m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	if (!m_WPASupplicant.Initialize ())
	{
		WriteStartupStatus ("failed: WPA supplicant initialization\r\n");
		m_Logger.Write (From, LogError, "WPA supplicant initialization failed");
		if (!m_TrialBoot) amiga_update::SelectRecoveryLoaderBoot ();
		return FALSE;
	}
	if (m_TrialBoot) m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	WriteStartupStatus ("Wi-Fi initialization complete\r\n");
#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
	if (!InitializeZero2VideoPipeline ())
	{
		WriteStartupStatus ("failed: Zero 2 video worker startup\r\n");
		m_Logger.Write (From, LogError, "Zero 2 video encoder worker failed to start");
		return FALSE;
	}
	m_Logger.Write (From, LogNotice,
		"Zero 2 core-1 video encoder ready; network I/O remains on core 0");
#endif
	return TRUE;
}

int CKernel::Run ()
{
	if (m_USBReady)
	{
		m_USB.UpdatePlugAndPlay ();
		WriteStartupStatus ("USB application diagnostic CDC initialized\r\n");
	}
	uint64_t networkWaitStart = CTimer::GetClockTicks64 ();
	m_LastWatchdogTick = networkWaitStart;
	while (!m_Net.IsRunning ())
	{
		uint64_t now = CTimer::GetClockTicks64 ();
		if (now - networkWaitStart >= TrialNetworkTimeoutUS)
		{
			if (!m_TrialBoot && !amiga_update::SelectRecoveryLoaderBoot ())
			{
				WriteStartupStatus ("Wi-Fi unavailable; recovery config could not be written\r\n");
				// Keep a confirmed app alive if SD recovery metadata is damaged;
				// network may still recover without forcing a reboot loop.
				networkWaitStart = now;
			}
			else
			{
				WriteStartupStatus (m_TrialBoot
					? "Trial Wi-Fi failed; waiting for watchdog rollback\r\n"
					: "Wi-Fi failed; rebooting into recovery loader\r\n");
				// For a trial, default config is still the known-good loader/app.
				// For a confirmed app, config.txt now selects the recovery loader.
				// Stop refreshing the watchdog in either case to leave this app.
				for (;;) m_Scheduler.MsSleep (1000);
			}
		}
		if (now - m_LastWatchdogTick >= 5000000U)
		{
			m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
			m_LastWatchdogTick = now;
		}
		m_Scheduler.MsSleep (100);
	}
	m_WebServer = new CAmigaWebServer (&m_Net, &m_Machine, &m_MachineMutex,
			     m_KickstartReady,
			     &m_RebootRequested, &m_LoaderUpdateRequested,
			     &m_TrialBoot,
			     &m_TrialFramesReady, &m_TrialVisibleChecks,
			     &m_TrialVisiblePixels, &m_TrialVisibleTiles,
			     &m_DiskRequest);
	StartAmigaVideoStream (&m_Net, &m_Machine, &m_MachineMutex);
#if AMIGA_HDMI_AUDIO
	m_HDMISound = new CHDMISoundBaseDevice (&m_Interrupt, 44100U, 3840U);
	if (m_HDMISound
	    && m_HDMISound->AllocateQueue (100U))
	{
		m_HDMISound->SetWriteFormat (SoundFormatSigned16, 2U);
		m_HDMISoundReady = m_HDMISound->Start ();
	}
	if (!m_HDMISoundReady)
		m_Logger.Write (From, LogWarning,
			"HDMI audio unavailable; continuing with browser sound only");
	else
		m_Logger.Write (From, LogNotice, "HDMI stereo audio started at 44.1 kHz");
#endif
	WriteStartupStatus ("Network online; web server starting\r\n");
	// Bring up remote recovery before allocating emulator RAM or loading ROM.
	// A core or ROM problem must not prevent the browser updater from starting.
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	m_KickstartReady = LoadKickstart ();
	// Mount the configured boot disk before the first emulated instruction.
	// Starting Kickstart diskless and inserting Workbench later can leave the
	// ROM in its diskless startup path instead of selecting the ADF boot node.
	// A trial image must reach its health gate without depending on a blocking
	// network disk fetch. The recovery watchdog is intentionally armed before
	// chainboot; a slow/offline ADF server can otherwise reset a sound emulator
	// while the synchronous HTTP client is waiting. Once the AGA/Kickstart
	// screen and web controls are stable, the disk picker can load the ADF.
	bool startupADFLoaded = false;
	if (m_KickstartReady && !m_TrialBoot)
		startupADFLoaded = LoadADF ();
	else if (m_KickstartReady)
		WriteStartupStatus ("Trial: A1200 AGA/Kickstart online; deferred network ADF until health check\r\n");
	WriteStartupStatus (m_KickstartReady
		? (startupADFLoaded
			? "Network, Kickstart, and configured ADF online\r\n"
			: "Network and Kickstart online; ADF unavailable\r\n")
		: "Network online; Kickstart unavailable\r\n");
	// The application watchdog becomes a normal runtime watchdog only after
	// trial confirmation or when a confirmed image reaches its live services.
	m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
	m_LastWatchdogTick = CTimer::GetClockTicks64 ();
	CmDNSPublisher publisher (&m_Net);
	static const char *serviceInfo[] = {"path=/", "amiga-video=bmp", 0};
	if (publisher.PublishService ("Amiga A1200 AGA 030", "_http._tcp", 80, serviceInfo))
	{
		CString name = CmDNSDaemon::Get ()->GetHostname ();
		m_Logger.Write (From, LogNotice, "Browser interface: http://%s.local/",
				(const char *) name);
	}
	else
	{
		CString ip;
		m_Net.GetConfig ()->GetIPAddress ()->Format (&ip);
		m_Logger.Write (From, LogWarning, "Browser interface at http://%s:8080/",
				(const char *) ip);
	}

	uint64_t lastFrame = 0;
	uint64_t lastVideoTrace = 0;
	uint64_t trialRuntimeStart = CTimer::GetClockTicks64 ();
	m_MachineMutex.Acquire ();
	uint64_t trialFrameStart = m_Machine.IsInitialized ()
		? m_Machine.Chipset ().FrameCount () : 0;
	m_MachineMutex.Release ();
	uint64_t lastTrialVideoCheck = 0;
	uint64_t perfWindowStart = CTimer::GetClockTicks64 ();
	uint64_t perfRunUS = 0;
	uint64_t perfAudioUS = 0;
	uint64_t perfCaptureUS = 0;
	uint64_t perfHDMIUS = 0;
	uint64_t perfHDMIRGBConvertUS = 0;
	uint64_t perfHDMIScaleUS = 0;
	uint64_t perfHDMISetAreaUS = 0;
	uint64_t perfHDMIVSyncUS = 0;
	uint64_t perfHDMIFlipUS = 0;
	uint64_t perfYieldUS = 0;
	uint64_t perfOtherUS = 0;
	unsigned visibleFrameChecks = 0;
	bool appBootGuardCleared = false;
	for (;;)
	{
		uint64_t perfIterationStart = CTimer::GetClockTicks64 ();
		uint64_t loopRunUS = 0;
		uint64_t loopAudioUS = 0;
		uint64_t loopCaptureUS = 0;
		uint64_t loopHDMIUS = 0;
		THDMIStageTimings loopHDMIStages = {0, 0, 0, 0, 0};
#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
		bool presentZero2Scaled = false;
#endif
		if (m_USBReady)
		{
			m_USB.UpdatePlugAndPlay ();
			CUSBSerialDevice *serial = FindUSBSerial ();
			if (serial != m_USBSerial)
			{
				m_USBSerial = serial;
				m_Logger.SetNewTarget (m_USBSerial
					? static_cast<CDevice *> (m_USBSerial)
					: (m_DisplayReady
						? static_cast<CDevice *> (&m_Screen) : 0));
				if (m_USBSerial)
					m_Logger.Write (From, LogNotice,
						"USB CDC diagnostic console connected");
			}
		}
		unsigned diskRequest = m_DiskRequest;
		if (diskRequest != CAmigaWebServer::DiskRequestNone)
		{
			m_DiskRequest = CAmigaWebServer::DiskRequestNone;
			m_MachineMutex.Acquire ();
			if (diskRequest == CAmigaWebServer::DiskRequestEject)
			{
				m_Machine.EjectADF ();
				m_MachineMutex.Release ();
				WriteStartupStatus ("Floppy ejected from browser control\r\n");
				m_Logger.Write (From, LogNotice, "ADF ejected");
			}
			else if (diskRequest == CAmigaWebServer::DiskRequestReload)
			{
				m_Machine.EjectADF ();
				m_MachineMutex.Release ();
				bool loaded = m_KickstartReady && LoadADF ();
				WriteStartupStatus (loaded ? "Configured ADF reloaded\r\n"
					: "ADF reload failed; drive remains ejected\r\n");
			}
			else if (diskRequest == CAmigaWebServer::DiskRequestBoot)
			{
				m_Machine.EjectADF ();
				m_MachineMutex.Release ();
				bool loaded = m_KickstartReady && LoadADF (true);
				if (loaded)
				{
					m_MachineMutex.Acquire ();
					m_Machine.Reset ();
					m_MachineMutex.Release ();
					WriteStartupStatus (
						"Selected network ADF loaded; emulated Amiga reset to boot it\r\n");
				}
				else
				{
					WriteStartupStatus (
						"Selected ADF failed to load; drive remains ejected\r\n");
				}
			}
			else
				m_MachineMutex.Release ();
		}
		uint64_t now = CTimer::GetClockTicks64 ();
		if (now - lastVideoTrace >= 1000000U)
		{
			lastVideoTrace = now;
			m_MachineMutex.Acquire ();
			if (m_Machine.IsInitialized ())
			{
				amiga::ECSChipset &chipset = m_Machine.Chipset ();
				uint32_t copper1 = (static_cast<uint32_t> (
					chipset.ReadCustom (0x080U)) << 16)
					| chipset.ReadCustom (0x082U);
				uint32_t copper2 = (static_cast<uint32_t> (
					chipset.ReadCustom (0x084U)) << 16)
					| chipset.ReadCustom (0x086U);
				uint32_t bitplane1 = (static_cast<uint32_t> (
					chipset.ReadCustom (0x0E0U)) << 16)
					| chipset.ReadCustom (0x0E2U);
				uint32_t bitplane2 = (static_cast<uint32_t> (
					chipset.ReadCustom (0x0E4U)) << 16)
					| chipset.ReadCustom (0x0E6U);
				m_Logger.Write (From, LogNotice,
					"video-trace NTSC frame=%llu beam=%u:%u COP1=%06X COP2=%06X CPCUR=%06X CW=%u:%04X/%04X BPL1=%06X BPL2=%06X BPLCON0=%04X DIW=%04X:%04X DMA=%04X",
					static_cast<unsigned long long> (chipset.FrameCount ()),
					chipset.CurrentLine (), chipset.CurrentHPos (),
					copper1, copper2, chipset.CopperExecutionPointer (),
					chipset.CopperWaiting () ? 1U : 0U,
					chipset.CopperWaitPosition (), chipset.CopperWaitMask (),
					bitplane1, bitplane2,
					chipset.ReadCustom (0x100U),
					chipset.ReadCustom (0x08EU),
					chipset.ReadCustom (0x090U),
					chipset.ReadCustom (0x002U));
			}
			m_MachineMutex.Release ();
		}
		// Do not confirm a firmware trial merely because Wi-Fi and HTTP started.
		// Exercise the emulator for a full minute first; a CPU/JIT fault or
		// watchdog reset during this window leaves the previous slot selected.
		m_MachineMutex.Acquire ();
		bool enoughFrames = m_Machine.IsInitialized ()
			&& m_Machine.Chipset ().FrameCount () >= trialFrameStart + 120U;
		m_MachineMutex.Release ();
		m_TrialFramesReady = enoughFrames ? 1U : 0U;
		if (enoughFrames
		    && (lastTrialVideoCheck == 0U || now - lastTrialVideoCheck >= 1000000U))
		{
			lastTrialVideoCheck = now;
			m_MachineMutex.Acquire ();
			unsigned variedPixels = 0, occupiedTiles = 0;
			bool visible = HasVisibleFrame (m_WebServer, &variedPixels,
				&occupiedTiles);
			m_MachineMutex.Release ();
			m_TrialVisiblePixels = variedPixels;
			m_TrialVisibleTiles = occupiedTiles;
			if (visible)
				++visibleFrameChecks;
			// A chipset frame can be transiently blank during interlace changes,
			// a Copper mode switch, or a disk boot transition. Count independent
			// strong visible samples over the guarded run instead of requiring
			// three consecutive seconds with an identical scanout state.
			m_TrialVisibleChecks = visibleFrameChecks;
		}
		bool trialVideoHealthy = enoughFrames && visibleFrameChecks >= 3U;
		if (!appBootGuardCleared && trialVideoHealthy
		    && now - trialRuntimeStart >= 60000000U)
		{
			if (m_TrialBoot && AmigaConfirmTrialBoot ()
			    && amiga_update::PromoteAppTrial ())
			{
				m_TrialBoot = false;
				appBootGuardCleared = amiga_update::ClearAppBootAttempt ();
				m_Logger.Write (From, LogNotice,
					"Emulator ran for 60 seconds; app slot promoted");
			}
			else if (m_TrialBoot)
			{
				m_Logger.Write (From, LogError,
					"Trial failed stable-runtime confirmation; waiting for rollback");
				for (;;) m_Scheduler.MsSleep (1000);
			}
			else
			{
				appBootGuardCleared = amiga_update::ClearAppBootAttempt ();
				if (!appBootGuardCleared)
					m_Logger.Write (From, LogError,
						"Healthy confirmed app could not clear boot guard");
			}
		}
		else if (m_TrialBoot && now - trialRuntimeStart >= 300000000U)
		{
			// A service-only boot is not enough: persist why the video health gate
			// failed. Allow several minutes because Kickstart may spend over two
			// minutes booting Workbench from the network-backed floppy image.
			WriteCrashStatus (enoughFrames
				? "Trial health timeout: framebuffer remained blank or uniform for 300 seconds\r\n"
				: "Trial health timeout: emulator did not advance 120 display frames in 300 seconds\r\n");
			m_Logger.Write (From, LogError,
				enoughFrames
					? "Trial display remained blank or uniform; waiting for slot rollback"
					: "Trial produced no display frames; waiting for slot rollback");
			for (;;) m_Scheduler.MsSleep (1000);
		}
		else if (!m_TrialBoot && !appBootGuardCleared
			 && now - trialRuntimeStart >= 600000000U)
		{
			WriteCrashStatus (enoughFrames
				? "Confirmed app health timeout: framebuffer remained blank or uniform for 600 seconds\r\n"
				: "Confirmed app health timeout: emulator did not advance 120 display frames in 600 seconds\r\n");
			m_Logger.Write (From, LogError,
				"Confirmed app failed startup health gate; returning to recovery");
			if (amiga_update::SelectRecoveryLoaderBoot ())
				m_Watchdog.Restart ();
			for (;;) m_Scheduler.MsSleep (1000);
		}
		if (now - m_LastWatchdogTick >= 5000000U)
		{
			m_Watchdog.Start (CBcmWatchdog::MaxTimeoutSeconds);
			m_LastWatchdogTick = now;
		}
		if (m_RebootRequested || m_LoaderUpdateRequested)
		{
			// Let the HTTP worker finish returning the reboot response first.
			m_Scheduler.MsSleep (2000);
			bool tryboot = m_LoaderUpdateRequested;
			if (m_RebootRequested)
			{
				if (m_TrialBoot)
				{
					// A trial must never re-arm tryboot for itself. Write the normal
					// boot config back to the recovery loader; on reset it will see
					// TrialAttempted without confirmation and return to recovery.
					if (!amiga_update::SelectRecoveryLoaderBoot ())
					{
						WriteStartupStatus (
							"Trial rollback could not select recovery loader\r\n");
						m_Logger.Write (From, LogError,
							"Trial restart could not select recovery loader");
						m_RebootRequested = FALSE;
						continue;
					}
					tryboot = false;
				}
				else
				{
					AmigaBootState state;
					int stateIndex = -1;
					tryboot = amiga_update::LoadState (&state, &stateIndex)
						&& state.TrialSlot != AmigaNoSlot
						&& state.TrialAttempted != 0U;
				}
			}
			if (tryboot && !RequestPiTryboot ())
				{
					WriteStartupStatus ("Trial prepared, but Pi tryboot flag failed\r\n");
					m_Logger.Write (From, LogError, "Cannot set Pi tryboot flag");
					m_LoaderUpdateRequested = FALSE;
					m_RebootRequested = FALSE;
					continue;
			}
			// Force a hardware reset. Circle's normal EXIT_REBOOT path chainboots
			// the current in-memory image when entered from the recovery loader.
			m_Watchdog.Restart ();
		}
		if (m_Machine.IsInitialized ())
		{
			m_MachineMutex.Acquire ();
			uint64_t runStart = CTimer::GetClockTicks64 ();
			m_Machine.RunForCycles (12000);
			uint64_t afterRun = CTimer::GetClockTicks64 ();
			loopRunUS = afterRun - runStart;
			perfRunUS += loopRunUS;
#if AMIGA_HDMI_AUDIO
			if (m_HDMISoundReady && m_HDMISound->IsActive ())
			{
				uint64_t audioStart = CTimer::GetClockTicks64 ();
				unsigned queued = m_HDMISound->GetQueueFramesAvail ();
				unsigned queueSize = m_HDMISound->GetQueueSizeFrames ();
				unsigned freeFrames = queueSize > queued ? queueSize - queued : 0U;
				// Circle's fast-path Write() requires free bytes to be strictly
				// greater than the requested byte count. Leave one frame spare;
				// otherwise requesting the entire free queue silently writes zero.
				unsigned capacity = freeFrames > 1U ? freeFrames - 1U : 0U;
				if (capacity > sizeof HDMIOutputFrames / sizeof HDMIOutputFrames[0])
					capacity = sizeof HDMIOutputFrames / sizeof HDMIOutputFrames[0];
				unsigned count = capacity
					? m_Machine.ReadAudioFrames (HDMIOutputFrames, capacity) : 0U;
				if (count)
				{
					int written = m_HDMISound->Write (HDMIOutputFrames,
						count * sizeof HDMIOutputFrames[0]);
					if (written != static_cast<int> (
						count * sizeof HDMIOutputFrames[0]))
						m_Logger.Write (From, LogWarning,
							"HDMI audio queue accepted only %d of %u bytes",
							written, count * sizeof HDMIOutputFrames[0]);
				}
				loopAudioUS = CTimer::GetClockTicks64 () - audioStart;
				perfAudioUS += loopAudioUS;
			}
#endif
			uint64_t frame = m_Machine.Chipset ().FrameCount ();
			// Capture and present every emulated NTSC frame. FrameCount advances
			// once per 262-line NTSC frame, so the shared HDMI/browser image can
			// follow the 59.94 Hz raster instead of imposing a 30 fps cap.
			if (frame != lastFrame)
			{
				if (m_WebServer)
				{
					uint64_t captureStart = CTimer::GetClockTicks64 ();
					m_WebServer->CaptureVideoFrame ();
					loopCaptureUS = CTimer::GetClockTicks64 () - captureStart;
					perfCaptureUS += loopCaptureUS;
				}
				if (m_DisplayReady)
				{
#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
					CBcmFrameBuffer *framebuffer = m_Screen.GetFrameBuffer ();
					bool zero2Mode = framebuffer
						&& framebuffer->GetDepth () == 16U
						&& framebuffer->GetWidth () == HDMIFramebufferWidth
						&& framebuffer->GetHeight () == HDMIFramebufferHeight;
					if (m_WebServer && zero2Mode)
					{
						// One initial core-0 render initializes both scanout pages and
						// their pillarbox bars. Later frames use worker-scaled buffers.
						if (!HDMIFrameBuffersInitialized)
						{
							uint64_t hdmiStart = CTimer::GetClockTicks64 ();
						RenderHDMIFrame (&m_Screen,
							m_WebServer->GetARGBFrame (),
							m_WebServer->GetRGB565Frame (),
							m_WebServer->GetActiveRasterTop (),
							m_WebServer->GetActiveRasterHeight (),
							&loopHDMIStages);
						m_Screen.Update (0);
						loopHDMIUS = CTimer::GetClockTicks64 () - hdmiStart;
						perfHDMIUS += loopHDMIUS;
						perfHDMIRGBConvertUS += loopHDMIStages.rgbConvertUS;
						perfHDMIScaleUS += loopHDMIStages.scaleUS;
						perfHDMISetAreaUS += loopHDMIStages.setAreaUS;
						perfHDMIVSyncUS += loopHDMIStages.vsyncUS;
						perfHDMIFlipUS += loopHDMIStages.flipUS;
						loopHDMIStages = {0, 0, 0, 0, 0};
						loopHDMIUS = 0;
					}
					else
					{
						presentZero2Scaled = true;
					}
					}
					else
					{
						uint64_t hdmiStart = CTimer::GetClockTicks64 ();
						if (m_WebServer)
							RenderHDMIFrame (&m_Screen,
								m_WebServer->GetARGBFrame (),
								m_WebServer->GetRGB565Frame (),
								m_WebServer->GetActiveRasterTop (),
								m_WebServer->GetActiveRasterHeight (),
								&loopHDMIStages);
						else
						{
							m_Machine.Chipset ().RenderFrame (m_Machine.Bus (),
								DisplayPixels, DisplayWidth, DisplayHeight,
								&DisplayActiveTop, &DisplayActiveHeight);
							RenderHDMIFrame (&m_Screen, DisplayPixels, 0,
								DisplayActiveTop, DisplayActiveHeight,
								&loopHDMIStages);
						}
						m_Screen.Update (0);
						loopHDMIUS = CTimer::GetClockTicks64 () - hdmiStart;
						perfHDMIUS += loopHDMIUS;
						perfHDMIRGBConvertUS += loopHDMIStages.rgbConvertUS;
						perfHDMIScaleUS += loopHDMIStages.scaleUS;
						perfHDMISetAreaUS += loopHDMIStages.setAreaUS;
						perfHDMIVSyncUS += loopHDMIStages.vsyncUS;
						perfHDMIFlipUS += loopHDMIStages.flipUS;
					}
#else
					uint64_t hdmiStart = CTimer::GetClockTicks64 ();
					if (m_WebServer)
						RenderHDMIFrame (&m_Screen, m_WebServer->GetARGBFrame (),
							m_WebServer->GetRGB565Frame (),
							m_WebServer->GetActiveRasterTop (),
							m_WebServer->GetActiveRasterHeight (),
							&loopHDMIStages);
					else
					{
						m_Machine.Chipset ().RenderFrame (m_Machine.Bus (),
							DisplayPixels, DisplayWidth, DisplayHeight,
							&DisplayActiveTop, &DisplayActiveHeight);
						RenderHDMIFrame (&m_Screen, DisplayPixels, 0,
							DisplayActiveTop, DisplayActiveHeight,
							&loopHDMIStages);
					}
					m_Screen.Update (0);
					loopHDMIUS = CTimer::GetClockTicks64 () - hdmiStart;
					perfHDMIUS += loopHDMIUS;
					perfHDMIRGBConvertUS += loopHDMIStages.rgbConvertUS;
					perfHDMIScaleUS += loopHDMIStages.scaleUS;
					perfHDMISetAreaUS += loopHDMIStages.setAreaUS;
					perfHDMIVSyncUS += loopHDMIStages.vsyncUS;
					perfHDMIFlipUS += loopHDMIStages.flipUS;
#endif
				}
				lastFrame = frame;
			}
			m_MachineMutex.Release ();
		}
#ifdef AMIGA_ZERO2_MULTICORE_VIDEO
		// Do not wait for the worker: if a completed frame is available, use it;
		// otherwise keep the last HDMI image and continue guest execution.
		if (presentZero2Scaled && m_DisplayReady)
		{
			const uint16_t *scaledPixels = 0;
			uint32_t scaledSequence = 0;
			if (AcquireZero2ScaledFrame (&scaledPixels, &scaledSequence))
			{
				(void) scaledSequence;
				uint64_t hdmiStart = CTimer::GetClockTicks64 ();
				bool presented = PresentZero2ScaledFrame (&m_Screen,
					scaledPixels, &loopHDMIStages);
				if (presented) m_Screen.Update (0);
				ReleaseZero2ScaledFrame ();
				if (presented)
				{
					loopHDMIUS += CTimer::GetClockTicks64 () - hdmiStart;
					perfHDMIUS += loopHDMIUS;
					perfHDMIScaleUS += loopHDMIStages.scaleUS;
					perfHDMISetAreaUS += loopHDMIStages.setAreaUS;
					perfHDMIVSyncUS += loopHDMIStages.vsyncUS;
					perfHDMIFlipUS += loopHDMIStages.flipUS;
				}
			}
		}
#endif
		uint64_t yieldStart = CTimer::GetClockTicks64 ();
		m_Scheduler.Yield ();
		uint64_t afterYield = CTimer::GetClockTicks64 ();
		uint64_t loopYieldUS = afterYield - yieldStart;
		perfYieldUS += loopYieldUS;
		uint64_t loopAccountedUS = loopRunUS + loopAudioUS
			+ loopCaptureUS + loopHDMIUS + loopYieldUS;
		uint64_t loopElapsedUS = afterYield - perfIterationStart;
		if (loopElapsedUS > loopAccountedUS)
			perfOtherUS += loopElapsedUS - loopAccountedUS;
		if (afterYield - perfWindowStart >= 1000000U)
		{
			if (m_WebServer)
				m_WebServer->SetPerfMetrics (
					static_cast<unsigned> (afterYield - perfWindowStart),
					static_cast<unsigned> (perfRunUS),
					static_cast<unsigned> (perfAudioUS),
					static_cast<unsigned> (perfCaptureUS),
					static_cast<unsigned> (perfHDMIUS),
					static_cast<unsigned> (perfHDMIRGBConvertUS),
					static_cast<unsigned> (perfHDMIScaleUS),
					static_cast<unsigned> (perfHDMISetAreaUS),
					static_cast<unsigned> (perfHDMIVSyncUS),
					static_cast<unsigned> (perfHDMIFlipUS),
					static_cast<unsigned> (perfYieldUS),
					static_cast<unsigned> (perfOtherUS));
			perfWindowStart = afterYield;
			perfRunUS = perfAudioUS = perfCaptureUS = perfHDMIUS = 0;
			perfHDMIRGBConvertUS = perfHDMIScaleUS = perfHDMISetAreaUS = 0;
			perfHDMIVSyncUS = perfHDMIFlipUS = 0;
			perfYieldUS = perfOtherUS = 0;
		}
	}
	return EXIT_HALT;
}
