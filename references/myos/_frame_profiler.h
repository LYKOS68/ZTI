#pragma once
#include <stdint.h>
#include <windows.h>

#ifdef __cplusplus
extern "C" {
#endif

/* v327: private desktop frame-profiler.  This is implementation telemetry, not
   a WinAPI/SDK surface.  It measures the retained/legacy desktop frame pipeline
   so KMS/GBM/VMware bottlenecks can be separated from WM/GDI redraw cost. */
typedef struct _FRAME_PROFILER_AUDIT {
    uint64_t frames;
    uint64_t redraws;
    uint64_t idle_waits;
    uint64_t idle_timeouts;
    uint64_t dirty_signals;
    uint64_t visual_scans;
    uint64_t visual_deltas;
    uint64_t full_damage_frames;
    uint64_t damage_rects;
    uint64_t dirty_pixels;
    uint64_t debug_pixels;
    uint64_t app_dirty_pixels;
    uint64_t union_pixels;
    uint64_t dispatch_ns_total;
    uint64_t hash_ns_total;
    uint64_t draw_ns_total;
    uint64_t present_ns_total;
    uint64_t frame_ns_total;
    uint64_t idle_wait_ns_total;
    uint64_t dispatch_ns_avg;
    uint64_t hash_ns_avg;
    uint64_t draw_ns_avg;
    uint64_t present_ns_avg;
    uint64_t frame_ns_avg;
    uint64_t idle_wait_ns_avg;
    uint64_t frame_ns_max;
    uint64_t draw_ns_max;
    uint64_t present_ns_max;
    uint64_t last_frame_ns;
    uint64_t last_draw_ns;
    uint64_t last_present_ns;
    uint64_t last_hash_ns;
    uint64_t last_dispatch_ns;
    uint32_t last_damage_rects;
    uint32_t last_dirty_percent_x100;
    uint32_t last_debug_percent_x100;
    uint32_t last_app_dirty_percent_x100;
    uint32_t last_union_percent_x100;
    uint32_t idle_wait_ms;
    uint32_t visual_scan_ms;
} _FRAME_PROFILER_AUDIT;

typedef struct _FRAME_PROFILER {
    _FRAME_PROFILER_AUDIT audit;
    uint64_t last_log_ns;
    uint64_t last_log_frames;
    uint64_t last_log_redraws;
} _FRAME_PROFILER;

uint64_t _ProfileClockNs(void);
void _FrameProfilerReset(_FRAME_PROFILER* p);
void _FrameProfilerConfigure(_FRAME_PROFILER* p, uint32_t idleWaitMs, uint32_t visualScanMs);
void _FrameProfilerRecordDirtySignal(_FRAME_PROFILER* p);
void _FrameProfilerRecordIdleWait(_FRAME_PROFILER* p, uint64_t waitNs, int timedOut);
void _FrameProfilerRecordDispatch(_FRAME_PROFILER* p, uint64_t dispatchNs);
void _FrameProfilerRecordVisualScan(_FRAME_PROFILER* p, uint64_t hashNs, int visualDelta);
void _FrameProfilerRecordRedraw(_FRAME_PROFILER* p,
                                uint32_t damageRects,
                                uint64_t dirtyPixels,
                                uint64_t unionPixels,
                                int fullDamage,
                                uint64_t drawNs,
                                uint64_t presentNs,
                                uint64_t frameNs,
                                uint32_t screenPixels,
                                uint64_t debugPixels);
int _FrameProfilerSnapshot(const _FRAME_PROFILER* p, _FRAME_PROFILER_AUDIT* out);
void _FrameProfilerFormatHud(const _FRAME_PROFILER_AUDIT* a, char* out, size_t outSize);
void _FrameProfilerFormatLog(const _FRAME_PROFILER_AUDIT* a, char* out, size_t outSize);

#ifdef __cplusplus
}
#endif
