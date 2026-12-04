#ifndef AMIGA_PI_KERNEL_H
#define AMIGA_PI_KERNEL_H

#include "amiga/machine.h"

#include <circle/actled.h>
#include <circle/bcmwatchdog.h>
#include <circle/devicenameservice.h>
#include <circle/exceptionhandler.h>
#include <circle/interrupt.h>
#include <circle/koptions.h>
#include <circle/logger.h>
#include <circle/net/netsubsystem.h>
#include <circle/sched/mutex.h>
#include <circle/sched/scheduler.h>
#include <circle/screen.h>
#include <circle/serial.h>
#include <circle/sound/hdmisoundbasedevice.h>
#include <circle/timer.h>
#include <circle/usb/gadget/usbcdcgadget.h>
#include <fatfs/ff.h>
#include <SDCard/emmc.h>
#include <wlan/bcm4343.h>
#include <wlan/hostap/wpa_supplicant/wpasupplicant.h>

class CAmigaWebServer;

class CAmigaExceptionHandler : public CExceptionHandler
{
public:
	void Throw (unsigned exception, TAbortFrame *frame) override;
	void Throw (unsigned exception) override;
};

class CKernel
{
public:
	CKernel ();
	boolean Initialize ();
	int Run ();

private:
	bool LoadKickstart ();
	bool LoadADF (bool preferNetworkSource = false);

	CActLED m_ActLED;
	CBcmWatchdog m_Watchdog;
	CKernelOptions m_Options;
	CDeviceNameService m_DeviceNameService;
	CScreenDevice m_Screen;
	CSerialDevice m_Serial;
	CAmigaExceptionHandler m_ExceptionHandler;
	CInterruptSystem m_Interrupt;
	CTimer m_Timer;
	CLogger m_Logger;
	CEMMCDevice m_EMMC;
	CUSBCDCGadget m_USB;
	CUSBSerialDevice *m_USBSerial;
	bool m_USBReady;
	bool m_DisplayReady;
	CHDMISoundBaseDevice *m_HDMISound;
	bool m_HDMISoundReady;
	CAmigaWebServer *m_WebServer;
	CScheduler m_Scheduler;
	FATFS m_FileSystem;
	volatile boolean m_RebootRequested;
	volatile boolean m_LoaderUpdateRequested;
	volatile unsigned m_DiskRequest;
	uint64_t m_LastWatchdogTick;
	CMutex m_MachineMutex;
	CBcm4343Device m_WLAN;
	CNetSubSystem m_Net;
	CWPASupplicant m_WPASupplicant;
	amiga::AmigaMachine m_Machine;
	u8 *m_DiskImage;
	bool m_KickstartReady;
	bool m_TrialBoot;
	volatile unsigned m_TrialFramesReady;
	volatile unsigned m_TrialVisibleChecks;
	volatile unsigned m_TrialVisiblePixels;
	volatile unsigned m_TrialVisibleTiles;
};

#endif
