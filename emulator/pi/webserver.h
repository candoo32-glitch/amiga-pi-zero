#ifndef AMIGA_PI_WEBSERVER_H
#define AMIGA_PI_WEBSERVER_H

#include "amiga/machine.h"
#include <circle/net/httpdaemon.h>
#include <circle/net/netsubsystem.h>
#include <circle/sched/mutex.h>

void StartAmigaVideoStream (CNetSubSystem *net,
			   amiga::AmigaMachine *machine,
			   CMutex *machineMutex);

class CAmigaWebServer : public CHTTPDaemon
{
public:
	enum DiskRequest
	{
		DiskRequestNone = 0,
		DiskRequestEject = 1,
		DiskRequestReload = 2,
		DiskRequestBoot = 3
	};

	CAmigaWebServer (CNetSubSystem *net, amiga::AmigaMachine *machine,
			 CMutex *machineMutex,
			 bool kickstartReady, volatile boolean *rebootRequested,
			 volatile boolean *loaderUpdateRequested,
			 volatile bool *runningTrial,
			 volatile unsigned *trialFramesReady,
			 volatile unsigned *trialVisibleChecks,
			 volatile unsigned *trialVisiblePixels,
			 volatile unsigned *trialVisibleTiles,
			 volatile unsigned *diskRequest,
			 CSocket *socket = 0);
	CHTTPDaemon *CreateWorker (CNetSubSystem *net, CSocket *socket) override;
	// Called by the main loop once per emulated field while it holds the
	// machine mutex. Capturing here keeps web deinterlacing at field rate.
	void CaptureVideoFrame ();
	void SetPerfMetrics (unsigned windowUS, unsigned runUS, unsigned audioUS,
			    unsigned captureUS, unsigned hdmiUS,
			    unsigned hdmiRGBConvertUS, unsigned hdmiScaleUS,
			    unsigned hdmiSetAreaUS, unsigned hdmiVSyncUS,
			    unsigned hdmiFlipUS, unsigned yieldUS, unsigned otherUS);
	void SetHDMIAudioMetrics (unsigned ready, unsigned active,
				  unsigned queuedFrames, unsigned queueSizeFrames,
				  unsigned readFrames, unsigned writtenFrames,
				  unsigned peakAbs, unsigned writeFailures,
				  unsigned minQueuedFrames, unsigned underrunChunks,
				  unsigned underrunFrames, unsigned sourceRateHz,
				  unsigned resampleStepQ16);
	const uint32_t *GetARGBFrame () const;
	const uint8_t *GetIndexedFrame () const;
	const uint32_t *GetRowPalettes () const;
	unsigned GetPaletteEntries () const;
	bool GetVisibleFrameStats (unsigned *variedPixelCount,
				   unsigned *occupiedTileCount) const;
	unsigned GetActiveRasterTop () const;
	unsigned GetActiveRasterHeight () const;
	unsigned GetActiveRasterRowScale () const;
	bool GetActiveRasterInterlaced () const;
	void SetHDMIResolution (unsigned width, unsigned height);
	THTTPStatus GetContent (const char *path, const char *params,
				const char *formData, u8 *buffer,
				unsigned *length, const char **contentType) override;

private:
	amiga::AmigaMachine *m_Machine;
	CMutex *m_MachineMutex;
	bool m_KickstartReady;
	volatile boolean *m_RebootRequested;
	volatile boolean *m_LoaderUpdateRequested;
	volatile bool *m_RunningTrial;
	volatile unsigned *m_TrialFramesReady;
	volatile unsigned *m_TrialVisibleChecks;
	volatile unsigned *m_TrialVisiblePixels;
	volatile unsigned *m_TrialVisibleTiles;
	volatile unsigned *m_DiskRequest;
};

#endif
