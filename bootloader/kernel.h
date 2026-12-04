#ifndef AMIGA_ZERO_KERNEL_H
#define AMIGA_ZERO_KERNEL_H

#include <circle/actled.h>
#include <circle/koptions.h>
#include <circle/devicenameservice.h>
#include <circle/screen.h>
#include <circle/exceptionhandler.h>
#include <circle/interrupt.h>
#include <circle/timer.h>
#include <circle/bcmwatchdog.h>
#include <circle/logger.h>
#include <circle/usb/gadget/usbcdcgadget.h>
#include <circle/sched/scheduler.h>
#include <fatfs/ff.h>
#include <wlan/bcm4343.h>
#include <wlan/hostap/wpa_supplicant/wpasupplicant.h>
#include <circle/net/netsubsystem.h>
#include <SDCard/emmc.h>

enum TShutdownMode { ShutdownHalt, ShutdownReboot };

class CKernel
{
public:
	CKernel (void);
	boolean Initialize (void);
	TShutdownMode Run (void);

private:
	CActLED m_ActLED;
	CKernelOptions m_Options;
	CDeviceNameService m_DeviceNameService;
	CScreenDevice m_Screen;
	CExceptionHandler m_ExceptionHandler;
	CInterruptSystem m_Interrupt;
	CTimer m_Timer;
	CBcmWatchdog m_Watchdog;
	CLogger m_Logger;
	CEMMCDevice m_EMMC;
	CUSBCDCGadget m_USB;
	CScheduler m_Scheduler;
	FATFS m_FileSystem;
	CBcm4343Device m_WLAN;
	CNetSubSystem m_Net;
	CWPASupplicant m_WPASupplicant;
	boolean m_BootReady;
	boolean m_USBReady;
	boolean m_DisplayReady;
	volatile boolean m_LoaderTrial;
};

#endif
