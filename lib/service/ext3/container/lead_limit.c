/*
 * Lead limit against the decoder clocks, included by container_ffmpeg.c.
 *
 * The player pushes data as fast as the device takes it. The drivers of some
 * receivers take far more than the decoder plays soon (40 to 100 s seen on a
 * Vu+ Ultimo 4K with YouTube) and, after a video write blocked for long,
 * throw part of it away: the picture jumps ahead and the sound is gone until
 * it has caught up. Here a packet is held back while its timestamp is more
 * than the limit ahead of the clock of its own decoder (VIDEO_GET_PTS,
 * AUDIO_GET_PTS); the driver then never holds more than that.
 *
 * EP3_LEAD_LIMIT_MS=<ms> sets the limit, default 15000; 0, negative or not a
 * number: off. Most drivers take a few seconds only and never reach it.
 * Not in trick play, nor while seeking; a seek, a stop or a clock that stands
 * for LEAD_STUCK_MS (not counting a pause) lets the packet go. A pause does
 * not: the buffer would fill up to what the driver takes meanwhile. No clock
 * (sh4, a decoder that has not started or answers 0): nothing is held.
 *
 * The clock says how far the buffer reaches only once the decoder plays the
 * data of the current run: after a seek, and after a jump of the timestamps
 * of the stream, it still shows the old position (the decoder plays out what
 * it has, or waits for the clear the first new packet brings). Nothing is
 * held until the clock has reached the first timestamp of the run.
 */
#include <inttypes.h>
#include <stdlib.h>
#include <time.h>

#include "common.h"
#include "debug.h"
#include "misc.h"

#define LEAD_DEFAULT_MS 15000
/* audio only PCM: what the decoder holds is heard before a seek takes effect
 * (it is not cleared, see linuxdvb_mipsel.c), so it gets little */
#define LEAD_AUDIO_PCM_MS 500
#define LEAD_STUCK_MS   3000
#define LEAD_WAIT_MS    40
/* farther ahead: a jump of the stream or of the clock, not a full buffer */
#define LEAD_FAR_90K    (300LL * 90000LL)
/* a new run of a stream: its timestamp jumps this far forward or back */
#define LEAD_JUMP_90K   (5LL * 90000LL)
#define LEAD_BACK_90K   (1LL * 90000LL)
/* the log line of a hold comes again only after the lead fell this much
 * below the limit, or after a seek */
#define LEAD_RELOG_90K  (2LL * 90000LL)
#define LEAD_PTS_MASK   0x1FFFFFFFFLL   /* 33 bit */

static int32_t g_lead_ms = -1;   /* -1: environment not read yet */
/* For the status line, written by the play thread: ms held per stream in all
 * (0 video, 1 audio; they wrap), the stream of a running hold (0 none, 1
 * video, 2 audio as LINUXDVB_DIAG_*) and since when */
static volatile uint32_t g_lead_held_ms[2];
static volatile int32_t g_lead_hold_dev;
static volatile int64_t g_lead_hold_start_ms;
/* a hold of the stream was logged and the lead has not dropped since */
static int g_lead_logged[2];
static void *g_lead_stamp;
/* per stream: the last timestamp and the first one of the current run,
 * -1 none since the start or the last seek */
static int64_t g_lead_last[2] = { -1, -1 };
static int64_t g_lead_run[2] = { -1, -1 };

/* The output gives the clocks. Weak: the unit tests link the container
 * without an output. */
extern void LinuxDvbDiag(LinuxDvbDiag_t *diag) __attribute__((weak));
extern int LinuxDvbAudioOnlyPcm(void) __attribute__((weak));

static int64_t LeadNowMs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000LL + ts.tv_nsec / 1000000LL;
}

static int32_t LeadLimitMs(void)
{
    if (g_lead_ms < 0)
    {
        const char *env = getenv("EP3_LEAD_LIMIT_MS");
        int32_t ms = env && *env ? atoi(env) : LEAD_DEFAULT_MS;
        g_lead_ms = ms > 0 ? ms : 0;
    }
    return g_lead_ms;
}

/* For the status line: *dev the stream of a running hold (0 none,
 * LINUXDVB_DIAG_VIDEO/_AUDIO), *sinceMs how long it runs, total[0..1] the ms
 * held per stream in all */
void container_ffmpeg_get_lead_state(int *dev, int64_t *sinceMs, uint32_t total[2])
{
    *dev = __atomic_load_n(&g_lead_hold_dev, __ATOMIC_ACQUIRE);
    *sinceMs = *dev ? LeadNowMs() - g_lead_hold_start_ms : 0;
    total[0] = g_lead_held_ms[0];
    total[1] = g_lead_held_ms[1];
}

/* the clock of the decoder of the stream in 90 kHz, <= 0 none */
static int64_t LeadClock(int32_t audio)
{
    LinuxDvbDiag_t diag;

    if (!LinuxDvbDiag)
        return -1;
    LinuxDvbDiag(&diag);
    return audio ? diag.audioPts : diag.videoPts;
}

/* how far pts is ahead of clock, in 90 kHz, over the 33 bit wrap */
static int64_t LeadAhead(int64_t pts, int64_t clock)
{
    int64_t d = (pts - clock) & LEAD_PTS_MASK;

    return d > (LEAD_PTS_MASK >> 1) ? d - LEAD_PTS_MASK - 1 : d;
}

static int LeadMayWait(Context_t *ctx, void *stamp)
{
    PlaybackHandler_t *pb = ctx->playback;

    return pb->isPlaying && !pb->isSeeking && !pb->isForwarding &&
           !pb->BackWard && !pb->SlowMotion && !pb->abortRequested && 0 == PlaybackDieNow(0) &&
           __atomic_load_n(&pb->stamp, __ATOMIC_SEQ_CST) == stamp;
}

/* audio 0 video, 1 audio; pts in 90 kHz units (the DTS for video).
 * Returns when the packet may be written. */
static void LeadLimitWait(Context_t *ctx, int32_t audio, int64_t pts)
{
    int32_t limitMs = LeadLimitMs();
    int64_t limit, clock, lastClock, ahead, start, lastMove, now, last;
    void *stamp;
    const int shortLead = audio && LinuxDvbAudioOnlyPcm && LinuxDvbAudioOnlyPcm();

    if (shortLead && (!limitMs || limitMs > LEAD_AUDIO_PCM_MS))
        limitMs = LEAD_AUDIO_PCM_MS;
    if (!limitMs || !ctx || !ctx->playback || pts < 0 || pts == (int64_t)INVALID_PTS_VALUE)
        return;
    stamp = __atomic_load_n(&ctx->playback->stamp, __ATOMIC_SEQ_CST);
    if (stamp != g_lead_stamp)
    {
        /* a seek: new runs, a new hold is logged again */
        g_lead_stamp = stamp;
        g_lead_logged[0] = g_lead_logged[1] = 0;
        g_lead_last[0] = g_lead_last[1] = -1;
        g_lead_run[0] = g_lead_run[1] = -1;
    }
    last = g_lead_last[audio];
    g_lead_last[audio] = pts;
    if (last < 0 || LeadAhead(pts, last) > LEAD_JUMP_90K || LeadAhead(pts, last) < -LEAD_BACK_90K)
        g_lead_run[audio] = pts;
    if (!LeadMayWait(ctx, stamp))
        return;
    clock = LeadClock(audio);
    if (clock <= 0)
        return;
    /* the decoder does not play this run yet: its clock says nothing */
    /* audio only PCM: the clock and the PTS are shifted alike after a seek, so
     * the lead is right from the second packet of the run on */
    if ((!shortLead || pts == g_lead_run[audio]) && LeadAhead(g_lead_run[audio], clock) > 0)
        return;
    limit = (int64_t)limitMs * 90LL;
    ahead = LeadAhead(pts, clock);
    if (ahead <= limit)
    {
        if (ahead < limit - LEAD_RELOG_90K)
            g_lead_logged[audio] = 0;
        return;
    }
    if (ahead > limit + LEAD_FAR_90K)
        return;

    if (!g_lead_logged[audio])
    {
        g_lead_logged[audio] = 1;
        ffmpeg_err("lead limit: %s %"PRId64" ms ahead of its decoder (%"PRId64" ms), held to %d ms\n",
                   audio ? "audio" : "video", ahead / 90, clock / 90, limitMs);
    }
    start = lastMove = LeadNowMs();
    g_lead_hold_start_ms = start;
    __atomic_store_n(&g_lead_hold_dev, audio ? LINUXDVB_DIAG_AUDIO : LINUXDVB_DIAG_VIDEO, __ATOMIC_RELEASE);
    lastClock = clock;
    while (LeadMayWait(ctx, stamp))
    {
        /* taken before the state is looked at again: continue, seek and
         * stop wake it */
        uint32_t serial = PlaybackChangeSerial();

        PlaybackWaitChange(serial, LEAD_WAIT_MS);
        now = LeadNowMs();
        clock = LeadClock(audio);
        if (clock <= 0)
            break;
        if (ctx->playback->isPaused)
        {
            /* the clock stands in a pause, that is no stuck decoder */
            lastMove = now;
        }
        else if (clock != lastClock)
        {
            lastClock = clock;
            lastMove = now;
        }
        else if (now - lastMove >= LEAD_STUCK_MS)
        {
            ffmpeg_err("lead limit: the %s clock stands at %"PRId64" ms for %"PRId64" ms, packet written\n",
                       audio ? "audio" : "video", clock / 90, now - lastMove);
            break;
        }
        if (LeadAhead(pts, clock) <= limit)
            break;
    }
    __atomic_store_n(&g_lead_hold_dev, 0, __ATOMIC_RELEASE);
    g_lead_held_ms[audio] += (uint32_t)(LeadNowMs() - start);
}
