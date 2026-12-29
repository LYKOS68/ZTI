#include "_frame_profiler.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

uint64_t _ProfileClockNs(void)
{
    struct timespec ts;
#if defined(CLOCK_MONOTONIC)
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        ts.tv_sec = 0;
        ts.tv_nsec = 0;
    }
#else
    clock_gettime(CLOCK_REALTIME, &ts);
#endif
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint64_t frame_profiler_ewma(uint64_t oldValue, uint64_t sample)
{
    return oldValue ? ((oldValue * 7ull) + sample) / 8ull : sample;
}

void _FrameProfilerReset(_FRAME_PROFILER* p)
{
    if (!p) return;
    memset(p, 0, sizeof(*p));
}

void _FrameProfilerConfigure(_FRAME_PROFILER* p, uint32_t idleWaitMs, uint32_t visualScanMs)
{
    if (!p) return;
    p->audit.idle_wait_ms = idleWaitMs;
    p->audit.visual_scan_ms = visualScanMs;
}

void _FrameProfilerRecordDirtySignal(_FRAME_PROFILER* p)
{
    if (!p) return;
    p->audit.dirty_signals++;
}

void _FrameProfilerRecordIdleWait(_FRAME_PROFILER* p, uint64_t waitNs, int timedOut)
{
    if (!p) return;
    p->audit.idle_waits++;
    if (timedOut) p->audit.idle_timeouts++;
    p->audit.idle_wait_ns_total += waitNs;
    p->audit.idle_wait_ns_avg = frame_profiler_ewma(p->audit.idle_wait_ns_avg, waitNs);
}

void _FrameProfilerRecordDispatch(_FRAME_PROFILER* p, uint64_t dispatchNs)
{
    if (!p) return;
    p->audit.dispatch_ns_total += dispatchNs;
    p->audit.dispatch_ns_avg = frame_profiler_ewma(p->audit.dispatch_ns_avg, dispatchNs);
    p->audit.last_dispatch_ns = dispatchNs;
}

void _FrameProfilerRecordVisualScan(_FRAME_PROFILER* p, uint64_t hashNs, int visualDelta)
{
    if (!p) return;
    p->audit.visual_scans++;
    if (visualDelta) p->audit.visual_deltas++;
    p->audit.hash_ns_total += hashNs;
    p->audit.hash_ns_avg = frame_profiler_ewma(p->audit.hash_ns_avg, hashNs);
    p->audit.last_hash_ns = hashNs;
}

void _FrameProfilerRecordRedraw(_FRAME_PROFILER* p,
                                uint32_t damageRects,
                                uint64_t dirtyPixels,
                                uint64_t unionPixels,
                                int fullDamage,
                                uint64_t drawNs,
                                uint64_t presentNs,
                                uint64_t frameNs,
                                uint32_t screenPixels,
                                uint64_t debugPixels)
{
    if (!p) return;
    p->audit.frames++;
    p->audit.redraws++;
    if (fullDamage) p->audit.full_damage_frames++;
    if (debugPixels > dirtyPixels) debugPixels = dirtyPixels;
    uint64_t appDirtyPixels = dirtyPixels - debugPixels;
    p->audit.damage_rects += damageRects;
    p->audit.dirty_pixels += dirtyPixels;
    p->audit.debug_pixels += debugPixels;
    p->audit.app_dirty_pixels += appDirtyPixels;
    p->audit.union_pixels += unionPixels;
    p->audit.draw_ns_total += drawNs;
    p->audit.present_ns_total += presentNs;
    p->audit.frame_ns_total += frameNs;
    p->audit.draw_ns_avg = frame_profiler_ewma(p->audit.draw_ns_avg, drawNs);
    p->audit.present_ns_avg = frame_profiler_ewma(p->audit.present_ns_avg, presentNs);
    p->audit.frame_ns_avg = frame_profiler_ewma(p->audit.frame_ns_avg, frameNs);
    if (frameNs > p->audit.frame_ns_max) p->audit.frame_ns_max = frameNs;
    if (drawNs > p->audit.draw_ns_max) p->audit.draw_ns_max = drawNs;
    if (presentNs > p->audit.present_ns_max) p->audit.present_ns_max = presentNs;
    p->audit.last_frame_ns = frameNs;
    p->audit.last_draw_ns = drawNs;
    p->audit.last_present_ns = presentNs;
    p->audit.last_damage_rects = damageRects;
    if (screenPixels) {
        p->audit.last_dirty_percent_x100 = (uint32_t)((dirtyPixels * 10000ull) / screenPixels);
        p->audit.last_debug_percent_x100 = (uint32_t)((debugPixels * 10000ull) / screenPixels);
        p->audit.last_app_dirty_percent_x100 = (uint32_t)((appDirtyPixels * 10000ull) / screenPixels);
        p->audit.last_union_percent_x100 = (uint32_t)((unionPixels * 10000ull) / screenPixels);
    } else {
        p->audit.last_dirty_percent_x100 = 0;
        p->audit.last_debug_percent_x100 = 0;
        p->audit.last_app_dirty_percent_x100 = 0;
        p->audit.last_union_percent_x100 = 0;
    }
}

int _FrameProfilerSnapshot(const _FRAME_PROFILER* p, _FRAME_PROFILER_AUDIT* out)
{
    if (!p || !out) return 0;
    *out = p->audit;
    return 1;
}

static unsigned frame_profiler_ms_x100(uint64_t ns)
{
    return (unsigned)((ns + 5000ull) / 10000ull);
}

static void frame_profiler_fmt_ms(char* out, size_t outSize, uint64_t ns)
{
    if (!out || !outSize) return;
    unsigned x100 = frame_profiler_ms_x100(ns);
    snprintf(out, outSize, "%u.%02u", x100 / 100u, x100 % 100u);
}

void _FrameProfilerFormatHud(const _FRAME_PROFILER_AUDIT* a, char* out, size_t outSize)
{
    if (!out || !outSize) return;
    if (!a) { snprintf(out, outSize, "PROF unavailable"); return; }
    char frame[24], draw[24], present[24], hash[24], disp[24], idle[24];
    frame_profiler_fmt_ms(frame, sizeof(frame), a->frame_ns_avg);
    frame_profiler_fmt_ms(draw, sizeof(draw), a->draw_ns_avg);
    frame_profiler_fmt_ms(present, sizeof(present), a->present_ns_avg);
    frame_profiler_fmt_ms(hash, sizeof(hash), a->hash_ns_avg);
    frame_profiler_fmt_ms(disp, sizeof(disp), a->dispatch_ns_avg);
    frame_profiler_fmt_ms(idle, sizeof(idle), a->idle_wait_ns_avg);
    /* v690/v705: second truth for the HUD - paced FLIPS per second, measured as
       a delta over the overlay refresh window.  In continuous-compositor mode
       the operator-visible FPS must be the scanout cadence, not the cheap
       CPU redraw work duration (which can imply 120+ fps while the screen is
       intentionally pinned to 60Hz). */
    unsigned flip_x10 = 0u;
    {
        extern void _DrmKmsVsyncForensics5(unsigned long lpOut[5]);
        extern unsigned long _DrmKmsHeartbeats(void);
        static unsigned long prevFlips = 0; static long long prevNs = 0;
        unsigned long vs[5] = {0,0,0,0,0};
        struct timespec ts; long long now;
        _DrmKmsVsyncForensics5(vs);
        /* v701: the screen clock is not only pace/content flips.  In idle the
           metronome legitimately re-flips the current front FB as hb; the HUD
           must report the real scanout flip cadence, i.e. pace + heartbeat. */
        unsigned long flips = vs[2] + _DrmKmsHeartbeats();
        clock_gettime(CLOCK_MONOTONIC, &ts);
        now = (long long)ts.tv_sec * 1000000000ll + ts.tv_nsec;
        if (prevNs && now > prevNs && flips >= prevFlips) {
            unsigned long long d = (unsigned long long)(flips - prevFlips);
            flip_x10 = (unsigned)((d * 10000000000ull + (unsigned long long)(now - prevNs) / 2ull) / (unsigned long long)(now - prevNs));
        }
        prevFlips = flips; prevNs = now;
    }
    unsigned fps_x10 = a->frame_ns_avg ? (unsigned)((10000000000ull + a->frame_ns_avg / 2ull) / a->frame_ns_avg) : 0u;
    if (flip_x10)
        fps_x10 = flip_x10;
    snprintf(out, outSize,
             "PROF fps=%u.%u flip=%u.%u frame=%sms draw=%sms present=%sms hash=%sms disp=%sms idle=%sms rect=%u app=%u.%02u%% total=%u.%02u%% hud=%u.%02u%% union=%u.%02u%%",
             fps_x10 / 10u, fps_x10 % 10u, flip_x10 / 10u, flip_x10 % 10u, frame, draw, present, hash, disp, idle,
             a->last_damage_rects,
             a->last_app_dirty_percent_x100 / 100u, a->last_app_dirty_percent_x100 % 100u,
             a->last_dirty_percent_x100 / 100u, a->last_dirty_percent_x100 % 100u,
             a->last_debug_percent_x100 / 100u, a->last_debug_percent_x100 % 100u,
             a->last_union_percent_x100 / 100u, a->last_union_percent_x100 % 100u);
}

void _FrameProfilerFormatLog(const _FRAME_PROFILER_AUDIT* a, char* out, size_t outSize)
{
    if (!out || !outSize) return;
    if (!a) { snprintf(out, outSize, "PROF unavailable"); return; }
    char frame[24], draw[24], present[24], hash[24], disp[24], idle[24];
    frame_profiler_fmt_ms(frame, sizeof(frame), a->frame_ns_avg);
    frame_profiler_fmt_ms(draw, sizeof(draw), a->draw_ns_avg);
    frame_profiler_fmt_ms(present, sizeof(present), a->present_ns_avg);
    frame_profiler_fmt_ms(hash, sizeof(hash), a->hash_ns_avg);
    frame_profiler_fmt_ms(disp, sizeof(disp), a->dispatch_ns_avg);
    frame_profiler_fmt_ms(idle, sizeof(idle), a->idle_wait_ns_avg);
    unsigned fps_x10 = a->frame_ns_avg ? (unsigned)((10000000000ull + a->frame_ns_avg / 2ull) / a->frame_ns_avg) : 0u;
    snprintf(out, outSize,
             "fps=%u.%u frames=%llu redraw=%llu idle=%llu/%llu dirtySig=%llu scan=%llu delta=%llu frame_ms=%s draw_ms=%s present_ms=%s hash_ms=%s dispatch_ms=%s idle_ms=%s app_px=%llu dirty_px=%llu hud_px=%llu union_px=%llu rects=%llu full=%llu",
             fps_x10 / 10u, fps_x10 % 10u,
             (unsigned long long)a->frames, (unsigned long long)a->redraws,
             (unsigned long long)a->idle_waits, (unsigned long long)a->idle_timeouts,
             (unsigned long long)a->dirty_signals,
             (unsigned long long)a->visual_scans, (unsigned long long)a->visual_deltas,
             frame, draw, present, hash, disp, idle,
             (unsigned long long)a->app_dirty_pixels,
             (unsigned long long)a->dirty_pixels, (unsigned long long)a->debug_pixels,
             (unsigned long long)a->union_pixels,
             (unsigned long long)a->damage_rects, (unsigned long long)a->full_damage_frames);
}
