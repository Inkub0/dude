/*
===========================================================================

DUDE per-frame trace (r_frameTrace, docs/benchmark.md "Frame trace"): what each frame of a timeDemo spent its
time on, one CSV row per frame, so a 1%-low spike can be pinned to the pass, the wait or the event that caused it.

Engine-internal (renderer + framework + the Vulkan backend): never part of the game ABI.

The renderer opens a frame record at its EndFrame and closes it at the next one, so a row covers EndFrame to
EndFrame (the wall time the timeDemo measures). Inside it:
  - CPU timers (frameTraceSlot_t): the frontend's steps, the RT scene update, and every place the CPU WAITS on the
    GPU (frame fence, per-slot fence, queue drains, synchronous uploads, swapchain acquire / present)
  - events with their count and time: pipelines compiled, images loaded, render targets / buffers created,
    BLAS builds, emissive table rebuilds / appends, lights / entities created
  - the camera's turn (degrees) and move (units) since the previous frame, the view's light / entity counts
  - the GPU frame time and EVERY r_vkGpuTime >= 2 scope of that frame, matched by frame number when the timestamps
    come back (FRAMES_IN_FLIGHT later)

GPL-3.0-or-later (DUDE), see COPYING.txt.
===========================================================================
*/
#ifndef __FRAMETRACE_H__
#define __FRAMETRACE_H__

// CPU buckets: each is a ms sum and a count per frame
enum frameTraceSlot_t {
	// frontend (R_RenderView, every view incl. subviews)
	FTS_FE_FINDVIS,			// FindViewLightsAndEntities
	FTS_FE_LIGHTS,			// R_AddLightSurfaces
	FTS_FE_MODELS,			// R_AddModelSurfaces
	FTS_FE_RTANIM,			// R_RtStageAnimCasters
	FTS_FE_RTWORLD,			// R_RtWorldUpdate (incl. the slot-fence wait below and the emissive update)
	FTS_FE_RTEMISSIVE,		// R_RtEmissiveUpdate (part of FTS_FE_RTWORLD)
	FTS_FE_SORT,			// R_SortDrawSurfs
	FTS_FE_SUBVIEWS,		// R_PortalSkyRender + R_GenerateSubViews (their nested views' steps also land in the rows above)
	FTS_BE_SCENELIGHTS,		// RB_RHI_GatherSceneLights: the RT scene-light buffer (count = lights in it)
	// CPU waiting on the GPU
	FTS_WAIT_FENCE,			// BeginFrame / EndFrame frame-slot fence (the usual GPU-bound wait)
	FTS_WAIT_SLOT,			// UpdateTlas / UpdateDynamicGeometry wait for their slot's fence (RT tiers' usual GPU-bound wait)
	FTS_WAIT_DRAIN,			// every-fence drains and vkQueueWaitIdle / vkDeviceWaitIdle: the GPU runs DRY after these
	FTS_WAIT_SYNC,			// synchronous uploads / builds on the upload command buffer waiting for their fence
	FTS_WAIT_ACQUIRE,		// vkAcquireNextImageKHR
	FTS_WAIT_PRESENT,		// vkQueuePresentKHR
	// events (count + time spent)
	FTS_EV_PIPELINE,		// graphics / compute pipelines compiled
	FTS_EV_IMAGE,			// images loaded (idImage::ActuallyLoadImage)
	FTS_EV_PRELOAD,			// r_parallelImageLoadLive: the frame's first-sight images decoded on workers + uploaded (count = images)
	FTS_EV_TARGET,			// render targets / images allocated (vmaCreateImage)
	FTS_EV_BUFFER,			// buffers allocated (vmaCreateBuffer)
	FTS_EV_BLAS,			// BLAS builds (CreateBlasFromBuffers), synchronous
	FTS_EV_EMREBUILD,		// emissive table full rebuilds
	FTS_EV_EMAPPEND,		// emissive table entity appends
	FTS_EV_LIGHTADD,		// render lights created (count only)
	FTS_EV_ENTADD,			// render entities created (count only)
	FTS_NUM
};

extern bool g_frameTraceOn;		// recording (cheap gate for the timers)

void	R_FrameTraceAdd( frameTraceSlot_t slot, double ms, int count = 1 );
void	R_FrameTraceBegin( void );									// a timeDemo starts timing (no-op unless r_frameTrace)
void	R_FrameTraceEnd( const char *csvPath );						// writes the CSV (fs_savepath) and stops; NULL = discard
void	R_FrameTraceFrontEndDone( void );							// idRenderSystemLocal::EndFrame, before the counters clear
void	R_FrameTraceEndFrame( void );								// idRenderSystemLocal::EndFrame, after the backend ran
// the Vulkan backend's GPU timestamps for frame `frame` (tr.frameCount when it was recorded): the frame time and its
// named scopes in recording order with their nesting depth; a column is the scope's PATH ("world/restir.di.gather"),
// the same path twice in a frame is summed
void	R_FrameTraceGpu( int frame, double frameMs, const char * const *names, const unsigned char *depth, const double *ms, int count );
int		R_FrameTraceFrameId( void );									// the frame being recorded (tr.frameCount)

// times a block into a slot when the trace records
class frameTraceScope_t {
public:
	explicit frameTraceScope_t( frameTraceSlot_t s );
	~frameTraceScope_t();
private:
	frameTraceSlot_t	slot;
	double				start;
};

#endif
