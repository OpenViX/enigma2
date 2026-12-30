/*
 * LinuxDVB Output handling.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 59 Temple Place, Suite 330, Boston, MA 02111-1307 USA
 *
 */

/* ***************************** */
/* Includes                      */
/* ***************************** */

#include <stdio.h>
#include <inttypes.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <stdbool.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <linux/dvb/video.h>
#include <linux/dvb/audio.h>
#include <memory.h>
#include <asm/types.h>
#include <pthread.h>
#include <errno.h>
#include <poll.h>
#include <sys/time.h>
#include <time.h>

#include "bcm_ioctls.h"

#include "common.h"
#include "debug.h"
#include "output.h"
#include "writer.h"
#include "hisi_ao.h"
#include "bcm_ao.h"
#include "misc.h"
#include "pes.h"

/* ***************************** */
/* Macros/Constants              */
/* ***************************** */

#define cERR_LINUXDVB_NO_ERROR      0
#define cERR_LINUXDVB_ERROR        -1

/* picture in picture (--pip N): the video decoder is /dev/dvb/adapter0/videoN and the /proc/stb/vmpeg/0 nodes, which
 * are those of the main picture, are neither written nor read */
static char VIDEODEV[] = "/dev/dvb/adapter0/video0";
static int pipDecoder = 0;

void LinuxDvbPipSet(int32_t decoder)
{
    if (decoder < 1 || decoder > 9)
        return;
    pipDecoder = decoder;
    VIDEODEV[sizeof(VIDEODEV) - 2] = (char)('0' + decoder);
}
#ifdef HAVE_DREAMNEXTGEN
/* the audio decoder of the dreamaudiod service */
static const char AUDIODEV[] = "/dev/dvb/adapter0/dreamaudio0";
#else
static const char AUDIODEV[] = "/dev/dvb/adapter0/audio0";
#endif

static int videofd 	= -1;
static int audiofd 	= -1;

/*
 * What LinuxDvbStop() still has to do for a device: stop the decoder, which
 * runs (or is held) since the open or its last PLAY, and give the source back
 * to the demux, which the open set to memory. A playback stopped with "q" is
 * stopped by OUTPUT_STOP and then closed by OUTPUT_CLOSE, and the close called
 * LinuxDvbStop() again on the stopped decoders. Some Vu+ drivers are reported
 * to crash on that second stop; now every step happens once.
 * Every PLAY sets the running flag again, every STOP clears it.
 */
static bool videoRunning, audioRunning;
static bool videoOnMemory, audioOnMemory;

struct DVBApiVideoInfo_s
{
    int aspect_ratio;
    int progressive;
    int frame_rate;
    int width, height;
};
static struct DVBApiVideoInfo_s videoInfo = {-1,-1,-1,-1,-1};

#ifndef VIDEO_GET_FRAME_RATE
#define VIDEO_GET_FRAME_RATE _IOR('o', 56, unsigned int)
#endif

static const char VIDEO_PROGRESSIVE_FILE[] = "/proc/stb/vmpeg/0/progressive";

/*
 * Completing a video track FFmpeg has no picture size of, and the
 * progressive flag of every video track. videoInfo holds
 * what the video events delivered, videoInfoAsked what the driver answered
 * for the values no event came for.
 */
static struct DVBApiVideoInfo_s videoInfoAsked = {-1,-1,-1,-1,-1};
enum
{
    VIDEO_INFO_START,   /* no video data written yet */
    VIDEO_INFO_QUIET,   /* no event so far, the driver has not been asked */
    VIDEO_INFO_HOLD,    /* asked; the answer is kept back until no event follows */
    VIDEO_INFO_EVENTS,  /* events arrive; waiting for the last one */
    VIDEO_INFO_DONE     /* reported */
};
static int videoInfoPhase = VIDEO_INFO_START;
static bool videoInfoReported;
/* the current video track has no picture size, or no progressive flag yet */
static bool videoInfoWanted;
static bool videoInfoNoSize;
static int videoInfoRetries;
#define VIDEO_INFO_MAX_RETRIES 10
/* video data and the position requests both read the video events */
static pthread_mutex_t videoInfoMutex = PTHREAD_MUTEX_INITIALIZER;
static void LinuxDvbVideoInfoPoll(Context_t *context, unsigned long long pts);
/* with -b a thread of its own polls for the video events, see LinuxDvbEventThread() */
static void LinuxDvbEventThreadPause(bool paused);
static void LinuxDvbEventThreadStop(void);
static bool LinuxDvbEventThreadEnd(void);
/* a thread of the player may still be in a poll of the driver on it: the
 * device is not closed, the end of the process releases it */
static bool videoLeftOpen, audioLeftOpen;
/* -b: the buffering thread has been ended for this open, see LinuxDvbStop() */
static bool bufferingClosed;
/* the periods are measured with the decoder PTS (90 kHz) */
#define VIDEO_INFO_QUIET_PTS   9000
#define VIDEO_INFO_SETTLE_PTS 45000
#define VIDEO_INFO_MAX_STEP  900000
static unsigned long long videoInfoPts;
static unsigned long long videoInfoProgress;
static int videoInfoPtsSamples;

unsigned long long int sCURRENT_PTS = 0;
bool isBufferedOutput = false;
/* Set once video with a PTS other than 0 went to the decoder since the last
 * play, stop, flush or clear: from then on a VIDEO_GET_PTS of 0 is no position. */
static volatile int videoPtsWritten;
/* The video decoder spins in the kernel for every VIDEO_GET_PTS until it has decoded a picture (seconds, on the
 * gbquad4kpro), and the reader asks for it on every packet. Until a clock other than 0 was seen it is asked once a
 * second at most. Reset together with videoPtsWritten. */
static volatile int videoPtsSeen;
static volatile int64_t videoPtsAskedMs;

static int LinuxDvbVideoPtsDue(void)
{
    struct timespec ts;
    int64_t now;

    if (videoPtsSeen)
        return 1;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    now = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (now - videoPtsAskedMs < 1000)
        return 0;
    videoPtsAskedMs = now;
    return 1;
} 

/* One video clock for all who ask (the position for enigma2, the stall check, the audio position, the lead
 * limit): a VIDEO_GET_PTS takes about 10 ms of kernel time on the gbquad4kpro, and 20 of them a second were a
 * sixth of a CPU core. The decoder is asked every VIDEO_CLOCK_MS; in between, a clock that was seen to run at
 * normal speed is counted on, any other one is held. */
#define VIDEO_CLOCK_MS 500
static pthread_mutex_t videoClockMutex = PTHREAD_MUTEX_INITIALIZER;
/* raised by LinuxDvbVideoClockReset(): the sample kept is of another playback state */
static volatile uint32_t videoClockState = 1;

/* after play, pause, clear, ...: not under the mutex, which is held over a query of the driver */
static void LinuxDvbVideoClockReset(void)
{
    __sync_add_and_fetch(&videoClockState, 1);
}

/* as ioctl(VIDEO_GET_PTS): 0 and *pts, or -1 with errno */
static int LinuxDvbVideoClock(unsigned long long *pts)
{
    static unsigned long long clockPts;
    static int64_t clockAtMs;
    static uint32_t clockState;
    static int running;
    struct timespec ts;
    int64_t now;
    uint32_t state;

    pthread_mutex_lock(&videoClockMutex);
    state = __sync_add_and_fetch(&videoClockState, 0);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    now = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    if (state != clockState || now - clockAtMs >= VIDEO_CLOCK_MS)
    {
        unsigned long long value = 0;
        int64_t ms = now - clockAtMs;
        int64_t step;

        if (ioctl(videofd, VIDEO_GET_PTS, (void*)&value))
        {
            int error = errno;
            clockState = 0;
            pthread_mutex_unlock(&videoClockMutex);
            errno = error;
            return -1;
        }
        step = (int64_t)(value - clockPts);
        /* normal speed within 10 % */
        running = state == clockState && ms < 4 * VIDEO_CLOCK_MS && clockPts && step >= ms * 81 && step <= ms * 99;
        clockPts = value;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        now = clockAtMs = (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
        clockState = state;
    }
    *pts = running ? clockPts + (unsigned long long)(now - clockAtMs) * 90 : clockPts;
    pthread_mutex_unlock(&videoClockMutex);
    return 0;
}
/* The same for the audio decoder: data went to it since the last play, stop, flush or clear. A status query of a
 * decoder that was started and has no data yet (the first seconds of a file that begins with audio only, the
 * video of the interleave comes later) makes the driver print an error line per query to the kernel log; with the
 * clocks asked for at every packet and every position request that flood slowed the console and with it every driver
 * call, so the picture came 5 to 8 s late. The clocks are only asked from a decoder that has data. */
static volatile int audioDataWritten;

/* The position of a decoder that has run out of data. Vu+ decoders keep
 * counting VIDEO_GET_PTS / AUDIO_GET_PTS with their clock after the last
 * frame: a live stream whose playlist does not grow for 18 s reports a
 * position 12 s after the last frame, and when data comes again the decoder
 * goes back to the PTS of the frames it shows. So the position is kept
 * within the data written to the decoder: once the decoder reports more than
 * POS_BOUND_TOLERANCE after the highest PTS written, that PTS plus the
 * tolerance is reported, until the decoder shows data again and has come up
 * to that value. Only after the decoder was seen within the data: right
 * after a clear it can still report the PTS of an earlier playback, which
 * is left as it is. After a start (OUTPUT_PLAY) a decoder that has not yet
 * shown any of the data may still count on with the clock of the earlier
 * playback: an audio-only DTS file on VTi (Uno 4K SE, AV receiver) reported
 * 9.5 s two seconds after the start with 3.9 s of data written, and its
 * clock ran on for good. A value more than POS_BOUND_TOLERANCE after all
 * data written since the start is no position of it, so until the decoder
 * is seen within the data the lowest PTS written since the start is
 * reported instead. Right after the start VIDEO_GET_PTS still answers what
 * the previous playback left, also that of another process (13.3 s, 0.1 s
 * after the start of a file at 0), and that can lie anywhere: until data is
 * written since the start the position is 0, and a value further before the
 * data than POS_BOUND_CATCH_UP, or POS_BOUND_LIMIT and more after it, is
 * reported as the lowest PTS written as well, until the decoder is seen
 * within the data or for POS_BOUND_START_MS after the first write. A value
 * within the data that moves on in real time between two requests is a
 * decoder that plays (a late first keyframe) and is taken.
 * PTS are compared as 33 bit values.
 * A decoder restarted by OUTPUT_SWITCH (the video output after a long gap,
 * an audio track switch) reports stale or unrelated values until it shows
 * what is written after the restart: until then, at most for
 * POS_BOUND_RESTART_MS, the position stays at the last one reported.
 * Neither the standing position nor that wait outlast data that comes
 * again: when the data written has gone POS_BOUND_FLOWING beyond the
 * position reported, the position follows the data (a decoder that runs
 * just after the live edge, a decoder restarted again and again). */
#define POS_BOUND_MASK       0x1FFFFFFFFULL
#define POS_BOUND_TOLERANCE  27000ULL         /* 300 ms */
#define POS_BOUND_CATCH_UP   90000ULL         /* 1 s */
#define POS_BOUND_LIMIT      (600ULL * 90000) /* 10 min: further is no stall */
#define POS_BOUND_RESTART_MS 5000
#define POS_BOUND_FLOWING    360000ULL        /* 4 s */
#ifndef POS_BOUND_START_MS
#define POS_BOUND_START_MS   10000
#endif
typedef struct
{
    bool have_max;              /* max holds a PTS written since the last reset */
    bool inside;                /* the decoder was seen within the written data */
    bool latched;               /* latch is reported */
    bool restarting;            /* restarted, not seen within the new data yet */
    bool have_min;              /* min holds a PTS written since the restart */
    bool have_reported;
    bool started;               /* reset by OUTPUT_PLAY, not by a clear */
    bool have_first;
    unsigned long long max;     /* highest PTS written, 33 bit */
    unsigned long long latch;
    unsigned long long min;     /* lowest PTS written since the restart */
    unsigned long long first;   /* lowest PTS written since the reset */
    unsigned long long reported;
    struct timespec restart_time;
    struct timespec first_time; /* when the first PTS since the reset was written */
    bool have_raw;
    unsigned long long raw;     /* decoder value of the last request after a start */
    struct timespec raw_time;   /* when it was asked */
} PosBound_t;
static PosBound_t videoPosBound, audioPosBound;
/* written by the play thread, read by the position requests */
static pthread_mutex_t posBoundMutex = PTHREAD_MUTEX_INITIALIZER;

/* how far a is after b, modulo 2^33 */
static unsigned long long PosBoundAhead(unsigned long long a, unsigned long long b)
{
    return (a - b) & POS_BOUND_MASK;
}

/* a is b or after b */
static bool PosBoundNotBefore(unsigned long long a, unsigned long long b)
{
    return PosBoundAhead(a, b) < (1ULL << 32);
}

static void PosBoundWritten(PosBound_t *bound, unsigned long long pts)
{
    if (pts == INVALID_PTS_VALUE)
        return;
    pts &= POS_BOUND_MASK;
    pthread_mutex_lock(&posBoundMutex);
    /* B-frames and backward jumps leave the maximum as it is */
    if (!bound->have_max || (pts != bound->max && PosBoundNotBefore(pts, bound->max)))
    {
        bound->max = pts;
        bound->have_max = true;
    }
    if (!bound->have_first || !PosBoundNotBefore(pts, bound->first))
    {
        if (!bound->have_first)
            clock_gettime(CLOCK_MONOTONIC, &bound->first_time);
        bound->first = pts;
        bound->have_first = true;
    }
    if (bound->restarting && (!bound->have_min || !PosBoundNotBefore(pts, bound->min)))
    {
        bound->min = pts;
        bound->have_min = true;
    }
    pthread_mutex_unlock(&posBoundMutex);
}

static PosBound_t *PosBoundOf(const char *type, int i)
{
    if (i == 0 && (!type || !strcmp(type, "video")))
        return &videoPosBound;
    if (i == 1 && (!type || !strcmp(type, "audio")))
        return &audioPosBound;
    return NULL;
}

/* Audio only: some decoders (gbquad4kpro, PCM) do not report the PTS of the
 * data but count from 0 after a clear. The first PTS written is then added,
 * until the next reset. -1: not seen. Under posBoundMutex. */
static long long audioClockBase = -1;

/* Audio only PCM: a seek does not touch the decoder. After AUDIO_CLEAR_BUFFER
 * it takes all data without playing it, and a restart of it hung in the driver
 * (gbquad4kpro). The data of the new position is written as the continuation of
 * the old one (PTS minus audioShift), what the decoder still holds is played
 * out, and the decoder clock plus audioShift is the position. Under
 * posBoundMutex. */
static long long audioShift;
static bool audioJoin;          /* a seek: the next data continues the old */
static bool audioJoined;        /* there was a seek */
static long long audioEnd = -1; /* written PTS after the last data */
static long long audioLast = -1;

static void AudioJoinReset(void)
{
    pthread_mutex_lock(&posBoundMutex);
    audioShift = 0;
    audioJoin = audioJoined = false;
    audioEnd = audioLast = -1;
    pthread_mutex_unlock(&posBoundMutex);
}

static void PosBoundStart(const char *type);

/* the PTS to write for the source PTS of a PCM packet, audio only */
static unsigned long long AudioJoinWrite(unsigned long long pts)
{
    long long written, step, base;
    bool joined = false;

    if (pts == INVALID_PTS_VALUE)
        return pts;
    pthread_mutex_lock(&posBoundMutex);
    if (audioJoin && audioEnd >= 0)
    {
        audioShift = (long long)pts - audioEnd;
        audioLast = -1;
        audioJoin = false;
        joined = audioJoined = true;
    }
    written = ((long long)pts - audioShift) & (long long)POS_BOUND_MASK;
    step = audioLast >= 0 ? written - audioLast : 0;
    audioLast = written;
    audioEnd = written + (step > 0 && step < 90000 ? step : 0);
    base = audioClockBase;
    pthread_mutex_unlock(&posBoundMutex);
    if (joined)
    {
        unsigned long long played = 0;
        /* how long the new data waits behind what the decoder still holds */
        if (audiofd >= 0 && !ioctl(audiofd, AUDIO_GET_PTS, (void*)&played))
            linuxdvb_err("seek: first new data written, %lld ms of old audio queued before it\n",
                         (written - (long long)played - (base > 0 ? base : 0)) / 90);
        /* what the decoder still holds counts as before the new position */
        PosBoundStart("audio");
        pthread_mutex_lock(&posBoundMutex);
        audioClockBase = base;
        pthread_mutex_unlock(&posBoundMutex);
    }
    return (unsigned long long)written;
}

/* the source PTS of what the audio decoder plays */
static unsigned long long AudioJoinClock(unsigned long long pts)
{
    pthread_mutex_lock(&posBoundMutex);
    pts = (unsigned long long)((long long)pts + audioShift) & POS_BOUND_MASK;
    pthread_mutex_unlock(&posBoundMutex);
    return pts;
}

static unsigned long long AudioOnlyClock(const PosBound_t *bound, unsigned long long pts)
{
    pthread_mutex_lock(&posBoundMutex);
    /* counting (not 0), and more than 2 s before all that was written */
    if (audioClockBase < 0 && !audioJoined && pts != 0 && bound->have_first && pts + 2 * 90000 < bound->first)
        audioClockBase = bound->first;
    if (audioClockBase >= 0)
        pts = (pts + audioClockBase) & POS_BOUND_MASK;
    pthread_mutex_unlock(&posBoundMutex);
    return pts;
}

static void PosBoundReset(const char *type)
{
    int i;

    pthread_mutex_lock(&posBoundMutex);
    if (!strcmp("audio", type))
        audioClockBase = -1;
    for (i = 0; i < 2; i++)
    {
        PosBound_t *bound = PosBoundOf(type, i);
        if (bound)
            memset(bound, 0, sizeof(*bound));
    }
    pthread_mutex_unlock(&posBoundMutex);
}

/* A start: the reset, and a value after all the data written since is no
 * position of this playback until the decoder was seen within the data. */
static void PosBoundStart(const char *type)
{
    int i;

    PosBoundReset(type);
    pthread_mutex_lock(&posBoundMutex);
    for (i = 0; i < 2; i++)
    {
        PosBound_t *bound = PosBoundOf(type, i);
        if (bound)
            bound->started = true;
    }
    pthread_mutex_unlock(&posBoundMutex);
}

/* The decoder starts again with the data written from now on, which goes
 * on from the data before. */
static void PosBoundRestart(const char *type)
{
    int i;

    pthread_mutex_lock(&posBoundMutex);
    for (i = 0; i < 2; i++)
    {
        PosBound_t *bound = PosBoundOf(type, i);
        if (!bound)
            continue;
        if (!bound->have_reported || !bound->inside)
        {
            bool started = bound->started;
            memset(bound, 0, sizeof(*bound));
            bound->started = started;
            continue;
        }
        /* one more restart before the decoder is back does not extend the wait */
        if (!bound->restarting)
            clock_gettime(CLOCK_MONOTONIC, &bound->restart_time);
        bound->restarting = true;
        bound->have_min = false;
    }
    pthread_mutex_unlock(&posBoundMutex);
}

static unsigned long long PosBoundApply(PosBound_t *bound, unsigned long long pts)
{
    unsigned long long ahead, reported = pts;

    pthread_mutex_lock(&posBoundMutex);
    if (!bound->have_max)
    {
        /* nothing written since the start: the decoder answers with what
         * an earlier playback left */
        if (bound->started)
            reported = 0;
        goto out;
    }
    ahead = PosBoundAhead(pts, bound->max);
    if (bound->restarting)
    {
        struct timespec now;
        int64_t ms;

        clock_gettime(CLOCK_MONOTONIC, &now);
        ms = (int64_t)(now.tv_sec - bound->restart_time.tv_sec) * 1000 +
             (now.tv_nsec - bound->restart_time.tv_nsec) / 1000000;
        if (bound->have_min && PosBoundNotBefore(pts + POS_BOUND_TOLERANCE, bound->min) &&
            (ahead <= POS_BOUND_TOLERANCE || ahead >= (1ULL << 32)))
        {
            /* the decoder shows the data written since the restart */
            bound->restarting = false;
        }
        else if (ms < POS_BOUND_RESTART_MS &&
                 !PosBoundNotBefore(bound->max, bound->reported + POS_BOUND_FLOWING))
        {
            reported = bound->reported;
            goto out;
        }
        else
        {
            bound->restarting = false;
        }
    }
    if (!bound->inside && bound->have_first && pts != bound->first &&
        PosBoundAhead(bound->first, pts) <= POS_BOUND_CATCH_UP)
    {
        /* just before the first PTS written since the reset: the clock of
         * a decoder that shows nothing of the data yet, which goes past 0
         * when the data starts at 0 (2^33 - 600 was reported as 95443711
         * ms). The first PTS until the decoder is within the data. An older
         * clock further before the data is left as it is, except after a
         * start, see below. */
        reported = bound->first;
        goto out;
    }
    if (!bound->inside && bound->started && bound->have_first)
    {
        /* Since the start the decoder has shown nothing of the data. A
         * value further before the first PTS written, or further after it
         * than the time since that write (and a second) allows, is what an
         * earlier playback left: the first PTS written instead, for
         * POS_BOUND_START_MS after it.
         * A value within the written data that has moved on since the
         * last request, at most as far as the time between the two, is a
         * decoder that plays, also further in than the time since the
         * first write: a TS whose first keyframe comes 3 s after its first
         * PTS is written within a second, and the decoder shows that
         * keyframe at once and plays on from it. Reporting the first PTS
         * there for 10 s made the end of the file see no progress and end
         * the playback 1 s after the last write. */
        unsigned long long before = PosBoundAhead(bound->first, pts);
        unsigned long long after = PosBoundAhead(pts, bound->first);
        struct timespec now;
        int64_t ms;
        bool stale;

        clock_gettime(CLOCK_MONOTONIC, &now);
        ms = (int64_t)(now.tv_sec - bound->first_time.tv_sec) * 1000 +
             (now.tv_nsec - bound->first_time.tv_nsec) / 1000000;
        if (ms < 0)
            ms = 0;
        stale = ms < POS_BOUND_START_MS &&
                ((before > POS_BOUND_CATCH_UP && before < (1ULL << 32)) ||
                 (after < (1ULL << 32) && after > (unsigned long long)ms * 90 + POS_BOUND_CATCH_UP));
        if (stale && after < (1ULL << 32) &&
            after <= PosBoundAhead(bound->max, bound->first) + POS_BOUND_TOLERANCE &&
            bound->have_raw && pts != bound->raw && PosBoundNotBefore(pts, bound->raw))
        {
            int64_t step_ms = (int64_t)(now.tv_sec - bound->raw_time.tv_sec) * 1000 +
                              (now.tv_nsec - bound->raw_time.tv_nsec) / 1000000;
            if (step_ms < 0)
                step_ms = 0;
            if (PosBoundAhead(pts, bound->raw) <= (unsigned long long)step_ms * 90 + POS_BOUND_TOLERANCE)
                stale = false;
        }
        bound->raw = pts;
        bound->raw_time = now;
        bound->have_raw = true;
        if (stale)
        {
            reported = bound->first;
            goto out;
        }
    }
    if (ahead > POS_BOUND_TOLERANCE && ahead < POS_BOUND_LIMIT)
    {
        /* past the data */
        if (!bound->latched)
        {
            /* not seen within the data since the start: nothing of it shown */
            if (!bound->inside && bound->started && bound->have_first)
                reported = bound->first;
            if (!bound->inside)
                goto out;
            bound->latched = true;
            bound->latch = pts - ahead + POS_BOUND_TOLERANCE;
            if (pts <= POS_BOUND_MASK)
                bound->latch &= POS_BOUND_MASK;
        }
        else if (PosBoundNotBefore(bound->max + POS_BOUND_TOLERANCE, bound->latch + POS_BOUND_FLOWING))
        {
            /* data comes again, the decoder stays after it: follow the data */
            bound->latch = (bound->max + POS_BOUND_TOLERANCE) & POS_BOUND_MASK;
        }
        reported = bound->latch;
        goto out;
    }
    if (ahead <= POS_BOUND_TOLERANCE || ahead >= (1ULL << 32))
        bound->inside = true;
    if (bound->latched)
    {
        /* data again: no step back below what was reported */
        unsigned long long behind = PosBoundAhead(bound->latch, pts);
        if (behind && behind < POS_BOUND_CATCH_UP)
        {
            reported = bound->latch;
            goto out;
        }
        bound->latched = false;
    }
out:
    bound->reported = reported;
    bound->have_reported = true;
    pthread_mutex_unlock(&posBoundMutex);
    return reported;
}

/* Vu+ Ultimo 4K / Duo 4K SE: the first DD+ passthrough start through the
 * playpump stays silent, while an audio track switch made after it gives
 * sound. So on these two models the start is followed once by the restart
 * a track switch does, see LinuxDvbEac3RestartState().
 * 0 = none (always, on every other box), 1 = waiting for the first DD+
 * packet, 2 = packet written. */
/* OpenBh: the DD+ workaround of the OpenBh version that works on these two
 * models (OpenBh commits 4d2970e and 02397bd), not skyjet's version of it. */
#define EAC3_RESTART_DELAY_MS 100
static volatile int eac3Restart = 0;
static struct timespec eac3PlayTime;

/* The audio bypass mode currently configured in the driver, and whether the
 * DD+ passthrough start has already had its one un-sticking restart. Together
 * they let a later DD+ -> DD+ track switch (native Atmos <-> transcoded
 * TrueHD, both AUDIOTYPE_AC3_PLUS) keep the decoder running instead of
 * re-setting the bypass mode, which reconfigures the HDMI output and silences
 * the Vu+ Ultimo 4K / Duo 4K SE. The servicemp3 sink-bin fix avoids the same
 * fault by dropping the redundant E-AC3 caps event. */
static int currentAudioBypass = -1;
/* Vu+ Ultimo 4K / Duo 4K SE, DD+ passthrough of an input with a length: no
 * VIDEO_GET_EVENT, see LinuxDvbReadVideoEvent(). Set at every audio start. */
static volatile int eac3NoVideoEvents = 0;
extern int container_ffmpeg_has_length(Context_t *context);
static int eac3Settled = 0;

/* Left, stereo or right of dual mono audio (two languages on L and R), an
 * OutputAudioChannel_t: the one asked for, and the one the decoder was last
 * set to. Drivers may reset it when the decoder starts, so a selection other
 * than stereo is set again after every AUDIO_PLAY. */
static int audioChannel = OUTPUT_AUDIO_CHANNEL_STEREO;
static int audioChannelApplied = OUTPUT_AUDIO_CHANNEL_STEREO;

pthread_mutex_t LinuxDVBmutex;

/* ***************************** */
/* Prototypes                    */
/* ***************************** */
int32_t LinuxDvbBuffOpen(Context_t *context, char *type, int outfd, void *mtx);
int32_t LinuxDvbBuffClose(Context_t *context);
int32_t LinuxDvbBuffFlush(Context_t *context);
int32_t LinuxDvbBuffFlushAudio(Context_t *context);
int32_t LinuxDvbBuffResume(Context_t *context);

ssize_t BufferingWriteV(int fd, const struct iovec *iov, int ic);
int32_t LinuxDvbBuffSetSize(const uint32_t bufferSize);
uint32_t LinuxDvbBuffGetSize();

int LinuxDvbStop(Context_t  *context, char * type);

static int applied_avsync = -1;
static int timing_after_switch;

static void LinuxDvbTiming(const char *phase)
{
    unsigned long long pts;
    struct timeval now;
    int error;
    if (LINUXDVB_DEBUG_LEVEL < 10)
        return;
    gettimeofday(&now, NULL);
    if (videofd >= 0 && !ioctl(videofd, VIDEO_GET_PTS, &pts))
        linuxdvb_printf(10, "hardware timing: phase=%s video_pts90=%llu wall_us=%"PRId64
                       " applied_avsync=%d\n", phase, pts,
                       (int64_t)now.tv_sec * 1000000 + now.tv_usec, applied_avsync);
    else
    {
        error = videofd >= 0 ? errno : EBADF;
        linuxdvb_printf(10, "hardware timing: phase=%s video_pts90=unavailable errno=%d\n",
                       phase, error);
    }
    gettimeofday(&now, NULL);
    if (audiofd >= 0 && !ioctl(audiofd, AUDIO_GET_PTS, &pts))
        linuxdvb_printf(10, "hardware timing: phase=%s audio_pts90=%llu wall_us=%"PRId64
                       " applied_avsync=%d\n", phase, pts,
                       (int64_t)now.tv_sec * 1000000 + now.tv_usec, applied_avsync);
    else
    {
        error = audiofd >= 0 ? errno : EBADF;
        linuxdvb_printf(10, "hardware timing: phase=%s audio_pts90=unavailable errno=%d\n",
                       phase, error);
    }
}

/* "1" in the environment variable name, on a HiSilicon receiver only. The
 * HiSilicon switches are off by default: they come from receivers nobody here
 * could test on (OpenVu/exteplayer3, an Atto Pixel fork). */
static bool LinuxDvbHisiOptIn(const char *name)
{
    const char *env = getenv(name);
    return env && env[0] == '1' && env[1] == '\0' && STB_HISILICON == GetSTBType();
}

/* EP3_HISI_NO_CLEAR=1: no VIDEO/AUDIO_CLEAR_BUFFER when the devices are
 * opened and when the video starts (OpenVu/exteplayer3 e2919c1,
 * leandrotsampa/exteplayer3 08284a5); the clears of a seek, a switch or a
 * stop stay. */
static bool LinuxDvbSkipStartClear(void)
{
    /* The trace of servicemp3 (dvbvideosink) on the gbquad4kpro shows no clear between open and play: select source,
     * freeze, fallback_framerate, stream type, play, continue, then the data. The driver switches the display to the
     * rate of the stream (24p, HDR) only for that order; EP3_START_CLEAR=1 brings the clears back. */
    return getenv("EP3_START_CLEAR") == NULL || LinuxDvbHisiOptIn("EP3_HISI_NO_CLEAR");
}

/* The caller owns LinuxDVBmutex. */
static int LinuxDvbApplyAVSync(Context_t *context)
{
    int requested = context && context->playback ? context->playback->AVSync : 0;
    int dash = context && context->playback && context->playback->isDash;
    int enabled = dash ? requested : 0;
    /* EP3_HISI_AV_SYNC=1: the hardware A/V sync of the playback also for
     * streams that are not DASH (OpenVu/exteplayer3 e82045e) */
    if (!dash && LinuxDvbHisiOptIn("EP3_HISI_AV_SYNC"))
        enabled = requested;
#ifdef HAVE_DREAMNEXTGEN
    /* The Dreambox kernel audio backend also needs sync for non-DASH streams. */
    enabled = 1;
#else
    /* the trick play writes keyframes only, no audio the video could wait for */
    if (context && context->playback && (context->playback->isForwarding || context->playback->BackWard))
        enabled = 0;
#endif
    if (ioctl(audiofd, AUDIO_SET_AV_SYNC, enabled) == -1)
    {
        applied_avsync = -1;
        linuxdvb_err("AUDIO_SET_AV_SYNC: ERROR %d, %s\n", errno, strerror(errno));
        return cERR_LINUXDVB_ERROR;
    }
    applied_avsync = enabled;
    linuxdvb_printf(10, "hardware sync: dash=%d requested=%d applied=%d\n",
                   dash, requested, enabled);
    return 0;
}

/* The caller owns LinuxDVBmutex. AUDIO_CHANNEL_SELECT acts on decoded audio;
 * a passthrough bitstream (bypass to HDMI/S/PDIF) is not changed by it. */
static int LinuxDvbSetAudioChannel(int channel)
{
    audio_channel_select_t selection = AUDIO_STEREO;
    if (OUTPUT_AUDIO_CHANNEL_LEFT == channel)
        selection = AUDIO_MONO_LEFT;
    else if (OUTPUT_AUDIO_CHANNEL_RIGHT == channel)
        selection = AUDIO_MONO_RIGHT;
    if (audiofd < 0)
        return cERR_LINUXDVB_ERROR;
    if (ioctl(audiofd, AUDIO_CHANNEL_SELECT, selection) < 0)
    {
        linuxdvb_err("AUDIO_CHANNEL_SELECT %d: ERROR %d, %s\n", (int)selection, errno, strerror(errno));
        return cERR_LINUXDVB_ERROR;
    }
    audioChannelApplied = channel;
    linuxdvb_printf(10, "audio channel %d\n", channel);
    return cERR_LINUXDVB_NO_ERROR;
}

/* After AUDIO_PLAY: the selection again, as the decoder start may reset it. */
static void LinuxDvbRestoreAudioChannel(void)
{
    if (OUTPUT_AUDIO_CHANNEL_STEREO != audioChannel)
        LinuxDvbSetAudioChannel(audioChannel);
}

/* ***************************** */
/* MISC Functions                */
/* ***************************** */

#define getLinuxDVBMutex() pthread_mutex_lock(&LinuxDVBmutex)
#define releaseLinuxDVBMutex() pthread_mutex_unlock(&LinuxDVBmutex)

static bool LinuxDvbReadProcLine(const char *path, char *buf, size_t size)
{
    FILE *f = fopen(path, "r");
    bool ok = false;

    if (f)
    {
        ok = (NULL != fgets(buf, size, f));
        fclose(f);
        if (ok)
        {
            /* cut the line end; the index stays below size */
            size_t i = 0;
            while (i < size && buf[i] && buf[i] != '\r' && buf[i] != '\n')
                i++;
            if (i < size)
                buf[i] = '\0';
        }
    }
    return ok;
}

/* Read once, at the first audio start: one of the two models, and the box
 * is set to hand DD+ on as a bitstream. EP3_EAC3_RESTART=1 / EP3_EAC3_RESTART=0
 * in the environment forces it on / off, e.g. to try it on another model. */
static bool LinuxDvbEac3NeedsRestart(void)
{
    const char *env = getenv("EP3_EAC3_RESTART");
    char model[32] = "";
    char mode[32] = "";

    if (env && (env[0] == '0' || env[0] == '1') && env[1] == '\0')
        return env[0] == '1';
    if (STB_VUPLUS != GetSTBType())
        return false;
    if (!LinuxDvbReadProcLine("/proc/stb/info/vumodel", model, sizeof(model)) ||
        !LinuxDvbReadProcLine("/proc/stb/audio/ac3", mode, sizeof(mode)))
        return false;
    /* OpenBh: prefixes, as the OpenBh version that works on these boxes */
    return (!strncmp(model, "ultimo4k", 8) || !strncmp(model, "duo4kse", 7)) &&
           !strncmp(mode, "passthrough", 11);
}

static long LinuxDvbElapsedMs(const struct timespec *since)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (now.tv_sec - since->tv_sec) * 1000 + (now.tv_nsec - since->tv_nsec) / 1000000;
}

/* Polled by the command loop: 1 while the restart waits, 2 (once) when it
 * is due, 0 otherwise. (OpenBh) */
int LinuxDvbEac3RestartState(void)
{
    struct timespec now;
    long elapsed;

    if (2 != eac3Restart)
        return eac3Restart ? 1 : 0;

    clock_gettime(CLOCK_MONOTONIC, &now);
    elapsed = (now.tv_sec - eac3PlayTime.tv_sec) * 1000 + (now.tv_nsec - eac3PlayTime.tv_nsec) / 1000000;
    if (elapsed < EAC3_RESTART_DELAY_MS)
        return 1;

    return __sync_bool_compare_and_swap(&eac3Restart, 2, 0) ? 2 : 0;
}

/* Not under LinuxDVBmutex: the caller is the hi_ao output thread, and closing
 * waits for that thread. */
int LinuxDvbAudioHold(int hold)
{
    const int fd = audiofd;

    if (fd < 0)
        return -1;
    if (hold)
        return ioctl(fd, AUDIO_STOP, NULL);
    if (ioctl(fd, AUDIO_PLAY, 0) < 0)
        return -1;
    return ioctl(fd, AUDIO_CONTINUE, 0);
}

/* for hisi_ao.c and bcm_ao.c, which pace their audio by the picture; no mutex, the caller
 * is a thread that is joined while it is held */
int LinuxDvbVideoPts(unsigned long long *pts)
{
    int fd = videofd;
    return (fd != -1 && ioctl(fd, VIDEO_GET_PTS, pts) == 0) ? 0 : -1;
}

/* AUDIO_GET_PTS. A file without video that plays TrueHD through bcm_ao.c: the
 * position of that output, the DVB decoder gets no data */
static int LinuxDvbAudioClock(unsigned long long *pts)
{
    if (videofd == -1 && BcmAoRunning())
    {
        *pts = (unsigned long long)BcmAoPts();
        return 0;
    }
    return ioctl(audiofd, AUDIO_GET_PTS, (void*)pts);
}

static int LinuxDvbMapBypassMode(int bypass, bool primary)
{
    if (STB_DREAMBOX == GetSTBType()) {
        primary = !primary;
    }

    switch(bypass) {
        case AUDIOTYPE_RAW:
            bypass = primary ? 0x30 : 0xf;
            break;
        case AUDIOTYPE_AC3_PLUS:
            bypass = primary ? 0x22 : 7;
            break;
        case AUDIOTYPE_WMA:
            bypass = primary ? 0x20 : 0xd;
            break;
        case AUDIOTYPE_WMA_PRO:
            bypass = primary ? 0x21 : 0xe;
            break;
        default:
            break;
    }

    return bypass;
}

/*
 * Some drivers pass DTS-HD MA and DTS:X through in full only in their DTS-HD
 * mode (bypass mode 0x10); in plain DTS mode (2) they send the core alone.
 * The track does not say whether the stream carries the HD extension, so the
 * decoder is started in plain DTS mode as always and the first frame written
 * after that decides: with an extension the decoder is restarted in DTS-HD
 * mode before the frame goes out, see LinuxDvbDtsHdStart().
 *
 * Only where the driver's DTS-HD mode is known to cope with a receiver that
 * has no DTS-HD: the drivers with /proc/stb/audio/dtshd, and all Vu+ 4K
 * models, whose drivers oe-alliance-core patches so that a receiver with DTS
 * alone gets the DTS core.  Other drivers, those of the older Vu+ models
 * included, may give such a receiver no sound at all, so everything else stays
 * on plain DTS.
 * EP3_DTS_HD_MODE=1 / EP3_DTS_HD_MODE=0 in the environment forces it on / off.
 * Decided once, at the first DTS start or switch; it reads /proc files, so
 * LinuxDvbSwitch() asks before it takes the mutex.
 */
static int LinuxDvbDtsHdModeUsable(void)
{
    static int usable = -1;
    if (usable < 0)
    {
        const char *env = getenv("EP3_DTS_HD_MODE");
        char model[32] = "";

        if (env && (env[0] == '0' || env[0] == '1') && env[1] == '\0')
            usable = env[0] == '1';
        else if (STB_DREAMBOX == GetSTBType())
            usable = 0;
        else if (access("/proc/stb/audio/dtshd", F_OK) == 0)
            usable = 1;
        else
            usable = STB_VUPLUS == GetSTBType() &&
                     LinuxDvbReadProcLine("/proc/stb/info/vumodel", model, sizeof(model)) &&
                     strstr(model, "4k") != NULL;
    }
    return usable;
}

/*
 * Whether a framed DTS buffer carries a DTS-HD extension substream (DTS-HD
 * HRA, DTS-HD MA, DTS:X, DTS Express): it starts with one, or one follows a
 * 16 bit big endian core frame.
 *
 * This function and its comment are dvb_dts_has_hd_extension() of dtsframe.h
 * in the dvbaudiosink of gstreamer1.0-plugin-dvbmediasink as patched by
 * oe-alliance-core (0004-dvbaudiosink-dts-driver-fixes.patch), renamed and
 * reindented.  SPDX-License-Identifier: MIT (the licence of that file).
 */
static int LinuxDvbDtsHasHdExtension(const uint8_t *input, size_t size)
{
    static const uint8_t exss[4] = { 0x64, 0x58, 0x20, 0x25 };
    size_t frame_size;

    if (!input || size < 8)
        return 0;
    if (!memcmp(input, exss, 4))
        return 1;
    if (input[0] != 0x7f || input[1] != 0xfe || input[2] != 0x80 || input[3] != 0x01)
        return 0;
    frame_size = (((size_t)input[5] & 0x03) << 12 | (size_t)input[6] << 4 | input[7] >> 4) + 1;
    return size >= frame_size + 4 && !memcmp(input + frame_size, exss, 4);
}

/* Set where the audio decoder is started for a DTS track in plain DTS mode
 * (LinuxDvbPlay, LinuxDvbSwitch), cleared by the first frame after that. */
static int dts_hd_pending;

/*
 * Called with the first DTS frame after a start of the decoder.  A frame
 * with an HD extension restarts the decoder in DTS-HD mode; nothing has been
 * written to it yet.  Any other frame leaves the decoder as it is.
 *
 * A paused decoder is left alone and a later frame decides: restarting it
 * here could not be told apart from a continue command arriving at the same
 * time, and the decoder would stay paused or start too early.
 */
static void LinuxDvbDtsHdStart(Context_t *context, const uint8_t *data, size_t size)
{
    getLinuxDVBMutex();
    if (dts_hd_pending && audiofd != -1 &&
        context->playback->isPlaying && !context->playback->isPaused)
    {
        dts_hd_pending = 0;
        if (LinuxDvbDtsHasHdExtension(data, size))
        {
            linuxdvb_printf(10, "DTS with HD extension, set bypass 0x%02x\n", AUDIOTYPE_DTS_HD);
            currentAudioBypass = AUDIOTYPE_DTS_HD;
            if (ioctl(audiofd, AUDIO_STOP, NULL) == -1)
            {
                linuxdvb_err("AUDIO_STOP: ERROR %d, %s\n", errno, strerror(errno));
            }
            if (ioctl(audiofd, AUDIO_CLEAR_BUFFER, 0) == -1)
            {
                linuxdvb_err("AUDIO_CLEAR_BUFFER: ERROR %d, %s\n", errno, strerror(errno));
            }
            if (ioctl(audiofd, AUDIO_SET_BYPASS_MODE, AUDIOTYPE_DTS_HD) < 0)
            {
                linuxdvb_err("AUDIO_SET_BYPASS_MODE: ERROR %d, %s\n", errno, strerror(errno));
                /* back to the mode the decoder was started in */
                if (ioctl(audiofd, AUDIO_SET_BYPASS_MODE, AUDIOTYPE_DTS) < 0)
                {
                    linuxdvb_err("AUDIO_SET_BYPASS_MODE: ERROR %d, %s\n", errno, strerror(errno));
                }
            }
            if (context->playback->isDash)
                LinuxDvbApplyAVSync(context);
            audioRunning = true;
            if (ioctl(audiofd, AUDIO_PLAY, 0) == -1)
            {
                linuxdvb_err("AUDIO_PLAY: ERROR %d, %s\n", errno, strerror(errno));
            }
            if (ioctl(audiofd, AUDIO_CONTINUE, 0) == -1)
            {
                linuxdvb_err("AUDIO_CONTINUE: ERROR %d, %s\n", errno, strerror(errno));
            }
            LinuxDvbRestoreAudioChannel();
        }
    }
    releaseLinuxDVBMutex();
}

static int LinuxDvbMapStreamType(int streamtype, bool primary)
{
    if (STB_DREAMBOX == GetSTBType()) {
        primary = !primary;
    }

    switch(streamtype) {
        case STREAMTYPE_MPEG4_H265:
            streamtype = primary ? 7 : 22;
            break;
        case STREAMTYPE_VC1:
            streamtype = primary ? 3 : 16;
            break;
        case STREAMTYPE_VC1_SM:
            streamtype = primary ? 5 : 17;
            break;
        case STREAMTYPE_VB8:
            streamtype = primary ? 8 : 20;
            break;
        case STREAMTYPE_VB9:
            streamtype = primary ? 9 : 23;
            break;
        default:
            break;
    }

    return streamtype;
}

static int LinuxDvbOpenRetryOnBusy(const char *path, int flags)
{
    int waited = 0, fd;
    do
    {
        fd = open(path, flags);
        /* 8 s: the playback before this one may still be letting go of the decoder (a zap) */
        if (fd >= 0 || errno != EBUSY || waited >= 8000000)
            return fd;
        if (PlaybackDieNow(0))
        {
            errno = ECANCELED;
            return -1;
        }
        usleep(10000);
        waited += 10000;
    } while (1);
}

int LinuxDvbOpen(Context_t  *context __attribute__((unused)), char *type)
{
    uint8_t video = !strcmp("video", type);
    uint8_t audio = !strcmp("audio", type);

    linuxdvb_printf(10, "v%d a%d\n", video, audio);

    if (video && videofd < 0)
    {
        videofd = LinuxDvbOpenRetryOnBusy(VIDEODEV, O_RDWR | O_NONBLOCK);

        if (videofd < 0)
        {
            linuxdvb_err("failed to open %s - errno %d, %s\n", VIDEODEV, errno, strerror(errno));
            return cERR_LINUXDVB_ERROR;
        }

        if (!LinuxDvbSkipStartClear() && ioctl(videofd, VIDEO_CLEAR_BUFFER, 0) == -1)
        {
            linuxdvb_err("VIDEO_CLEAR_BUFFER: ERROR %d, %s\n", errno, strerror(errno));
        }

        if (ioctl( videofd, VIDEO_SELECT_SOURCE, (void*)VIDEO_SOURCE_MEMORY) == -1)
        {
            linuxdvb_err("VIDEO_SELECT_SOURCE: ERROR %d, %s\n", errno, strerror(errno));
        }

        if (ioctl(videofd, VIDEO_FREEZE, 0) == -1)
        {
            linuxdvb_err("VIDEO_FREEZE: ERROR %d, %s\n", errno, strerror(errno));
        }
        videoRunning = true;
        videoOnMemory = true;
        videoLeftOpen = false;

        if (isBufferedOutput)
        {
            bufferingClosed = false;
            LinuxDvbBuffOpen(context, type, videofd, &LinuxDVBmutex);
        }
    }
    if (audio && audiofd < 0)
    {
        audiofd = LinuxDvbOpenRetryOnBusy(AUDIODEV, O_RDWR | O_NONBLOCK);

        if (audiofd < 0)
        {
            linuxdvb_err("failed to open %s - errno %d, %s\n", AUDIODEV, errno, strerror(errno));
            return cERR_LINUXDVB_ERROR;
        }

        if (!LinuxDvbSkipStartClear() && ioctl(audiofd, AUDIO_CLEAR_BUFFER, 0) == -1)
        {
            linuxdvb_err("AUDIO_CLEAR_BUFFER: ERROR %d, %s\n", errno, strerror(errno));
        }

        if (ioctl( audiofd, AUDIO_SELECT_SOURCE, AUDIO_SOURCE_MEMORY) == -1)
        {
            linuxdvb_err("AUDIO_SELECT_SOURCE: ERROR %d, %s\n", errno, strerror(errno));
        }

#ifdef HAVE_DREAMNEXTGEN
        /* the kernel syncs the audio of the dreamaudio device to the video */
        if (ioctl(audiofd, AUDIO_SET_AV_SYNC, 1) == -1)
        {
            linuxdvb_err("AUDIO_SET_AV_SYNC: ERROR %d, %s\n", errno, strerror(errno));
        }
#endif

        if (ioctl(audiofd, AUDIO_PAUSE, 0) == -1)
        {
            linuxdvb_err("AUDIO_PAUSE: ERROR %d, %s\n", errno, strerror(errno));
        }
        audioRunning = true;
        audioOnMemory = true;
        audioLeftOpen = false;

        if (isBufferedOutput)
        {
            bufferingClosed = false;
            LinuxDvbBuffOpen(context, type, audiofd, &LinuxDVBmutex);
        }
    }

    return cERR_LINUXDVB_NO_ERROR;
}

static void LinuxDvbRestoreFallbackFramerate(void);

int LinuxDvbClose(Context_t  *context, char *type)
{
    uint8_t video = !strcmp("video", type);
    uint8_t audio = !strcmp("audio", type);

    linuxdvb_printf(10, "v%d a%d\n", video, audio);

    /* the process must not end holding the audio track of the SoC: what plays
     * next on the DVB audio device gets no bitstream passthrough then */
    if (audio)
    {
        HisiAoRelease();
        BcmAoRelease();
    }

    /* closing stand alone is not allowed, so prevent
     * user from closing and don't call stop. stop will
     * set default values for us (speed and so on).
     * After OUTPUT_STOP there is nothing left for it to do.
     */
    LinuxDvbStop(context, type);

    /* the event thread has been ended by the stop; the next open starts one */
    if (video)
        LinuxDvbEventThreadStop();

    /* with -b the stop has ended the buffering thread as well */
    getLinuxDVBMutex();

    if (video)
        LinuxDvbRestoreFallbackFramerate();
    if (video && videofd != -1)
    {
        if (videoLeftOpen)
            linuxdvb_err("video device left open: a thread may still be in a poll of the driver\n");
        else
            close(videofd);
        videofd = -1;
    }
    if (audio && audiofd != -1)
    {
        if (audioLeftOpen)
            linuxdvb_err("audio device left open: a thread may still be in a poll of the driver\n");
        else
            close(audiofd);
        audiofd = -1;
    }

    releaseLinuxDVBMutex();
    return cERR_LINUXDVB_NO_ERROR;
}

/* Broadcom drivers take the frame rate from this node when the stream itself
 * carries none (H.264 without VUI timing, MPEG-4 part 2, some VC-1) and report
 * it to the front end. Written before VIDEO_SET_STREAMTYPE with the frame rate
 * of the container, the nearest the driver accepts, as gstdvbvideosink and
 * libstbplayer do; a box without the node is left alone. */
/* dvbvideosink reads the node when it starts and writes the value back when it stops: a rate left in it by a
 * stream that has ended is what the driver uses for the next one that carries none */
static char savedFallbackFramerate[32];
static int  haveSavedFallbackFramerate = 0;

static void LinuxDvbRestoreFallbackFramerate(void)
{
    FILE *f;

    if (!haveSavedFallbackFramerate)
        return;
    haveSavedFallbackFramerate = 0;
    f = fopen("/proc/stb/vmpeg/0/fallback_framerate", "w");
    if (f)
    {
        fputs(savedFallbackFramerate, f);
        fclose(f);
        linuxdvb_printf(10, "fallback_framerate restored to %s\n", savedFallbackFramerate);
    }
}

static void LinuxDvbSetFallbackFramerate(Context_t *context)
{
    static const uint32_t rates[] = {23976, 24000, 25000, 29970, 30000, 50000, 59940, 60000};
    Track_t *track = NULL;
    uint32_t best = rates[0], i;
    FILE *f;

    if (getenv("EXT3_NO_FALLBACK_FRAMERATE") != NULL || pipDecoder)
        return;
    if (context->manager->video->Command(context, MANAGER_GET_TRACK, &track) < 0 ||
        track == NULL || track->frame_rate == 0)
    {
        return;
    }
    for (i = 1; i < sizeof(rates) / sizeof(rates[0]); i++)
    {
        uint32_t diff = track->frame_rate > rates[i] ? track->frame_rate - rates[i] : rates[i] - track->frame_rate;
        uint32_t bestDiff = track->frame_rate > best ? track->frame_rate - best : best - track->frame_rate;
        if (diff < bestDiff)
            best = rates[i];
    }
    if (!haveSavedFallbackFramerate)
    {
        f = fopen("/proc/stb/vmpeg/0/fallback_framerate", "r");
        if (f)
        {
            if (fgets(savedFallbackFramerate, sizeof(savedFallbackFramerate), f))
                haveSavedFallbackFramerate = 1;
            fclose(f);
        }
    }
    f = fopen("/proc/stb/vmpeg/0/fallback_framerate", "w");
    if (f == NULL)
    {
        linuxdvb_printf(20, "no fallback_framerate: %s\n", strerror(errno));
        return;
    }
    fprintf(f, "%u", best);
    fclose(f);
    linuxdvb_printf(10, "fallback_framerate %u for %u\n", best, track->frame_rate);
}

/* The display switch of the box (24p, the HDMI HDR signal) is made by dvb_init when the audio decoder reports a new codec,
 * with the rate and the colour values the video decoder has published by then. servicemp3 has the first picture before the
 * first sound, so that they are there; this player starts both decoders at once and the sound of an interleaved file comes
 * first: the switch was made with the old values, and the next one at the stop of the playback. The audio decoder is started
 * when the video decoder knows its picture (or after AUDIO_DEFER_MAX_MS). OFF unless EXT3_AUDIO_DEFER is set: with it
 * on, the first audio writes can fill the audio buffer of a decoder that does not play yet, the write then blocks in the
 * driver and the box locks up. */
#define AUDIO_DEFER_MAX_MS 2500
static volatile int audioStartDeferred = 0;
static int64_t      audioDeferredAtMs = 0;
static Context_t   *audioDeferContext = NULL;

static int64_t LinuxDvbMonotonicMs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static bool LinuxDvbVideoPictureKnown(void)
{
    bool known;
    pthread_mutex_lock(&videoInfoMutex);
    known = videoInfo.width > 0 && videoInfo.height > 0;
    pthread_mutex_unlock(&videoInfoMutex);
    return known;
}

/* The caller does not own LinuxDVBmutex. */
static void LinuxDvbAudioStartIfDeferred(void)
{
    if (!audioStartDeferred)
        return;
    /* a pause that comes before the picture: the audio decoder starts with the resume */
    if (audioDeferContext && audioDeferContext->playback && audioDeferContext->playback->isPaused)
    {
        audioDeferredAtMs = LinuxDvbMonotonicMs();
        return;
    }
    if (!LinuxDvbVideoPictureKnown() && LinuxDvbMonotonicMs() - audioDeferredAtMs < AUDIO_DEFER_MAX_MS)
        return;
    getLinuxDVBMutex();
    if (audioStartDeferred)
    {
        audioStartDeferred = 0;
        if (audiofd != -1 && audioRunning)
        {
            linuxdvb_printf(10, "audio decoder started %"PRId64" ms after the play, picture known: %d\n",
                            LinuxDvbMonotonicMs() - audioDeferredAtMs, LinuxDvbVideoPictureKnown());
            if (ioctl(audiofd, AUDIO_PLAY, 0) < 0)
                linuxdvb_err("AUDIO_PLAY: ERROR %d, %s\n", errno, strerror(errno));
            if (ioctl(audiofd, AUDIO_CONTINUE, 0) < 0)
                linuxdvb_err("AUDIO_CONTINUE: ERROR %d, %s\n", errno, strerror(errno));
            LinuxDvbRestoreAudioChannel();
        }
    }
    releaseLinuxDVBMutex();
}

/* The audio decoder announces its codec again once the video decoder has published its picture, which is the order of
 * servicemp3 (see above): the display switch of dvb_init follows that second announcement. A stop, the bypass mode and a
 * play of the decoder that already runs. Only from the thread that writes the data (no write is in the driver then), once
 * per playback, with a picture that comes within AUDIO_REANNOUNCE_MAX_MS. off by default (the dvb_init hang on pgrep was the real cause), EXT3_AUDIO_REANNOUNCE=1 turns it on. */
#define AUDIO_REANNOUNCE_MAX_MS 10000
#define AUDIO_REANNOUNCE_SETTLE_MS 300
static volatile int audioReannouncePending = 0;
static int64_t      audioReannounceAtMs = 0;
static int64_t      audioReannounceKnownMs = 0;

static void LinuxDvbAudioReannounceIfDue(void)
{
    Context_t *context = audioDeferContext;
    PlaybackHandler_t *pb;
    int64_t now;

    if (!audioReannouncePending || !context || !context->playback)
        return;
    pb = context->playback;
    now = LinuxDvbMonotonicMs();
    if (now - audioReannounceAtMs > AUDIO_REANNOUNCE_MAX_MS)
    {
        audioReannouncePending = 0;
        return;
    }
    if (!pb->isPlaying || pb->isPaused || pb->isSeeking || pb->isAudioSwitching || pb->isForwarding || pb->BackWard ||
        pb->SlowMotion || isBufferedOutput)
        return;
    if (!LinuxDvbVideoPictureKnown())
        return;
    /* the video callback of dvb_init has published its values by now */
    if (!audioReannounceKnownMs)
        audioReannounceKnownMs = now;
    if (now - audioReannounceKnownMs < AUDIO_REANNOUNCE_SETTLE_MS)
        return;
    getLinuxDVBMutex();
    if (audioReannouncePending)
    {
        audioReannouncePending = 0;
        if (audiofd != -1 && audioRunning && currentAudioBypass >= 0)
        {
            int ret;
            linuxdvb_printf(10, "audio decoder announces its codec again, %"PRId64" ms after the play\n", now - audioReannounceAtMs);
            if (ioctl(audiofd, AUDIO_STOP, 0) == -1)
                linuxdvb_err("AUDIO_STOP: ERROR %d, %s\n", errno, strerror(errno));
            ret = ioctl(audiofd, AUDIO_SET_BYPASS_MODE, LinuxDvbMapBypassMode(currentAudioBypass, true));
            if (ret < 0)
                ret = ioctl(audiofd, AUDIO_SET_BYPASS_MODE, LinuxDvbMapBypassMode(currentAudioBypass, false));
            if (ret < 0)
                linuxdvb_err("AUDIO_SET_BYPASS_MODE: ERROR %d, %s\n", errno, strerror(errno));
            if (ioctl(audiofd, AUDIO_PLAY, 0) == -1)
                linuxdvb_err("AUDIO_PLAY: ERROR %d, %s\n", errno, strerror(errno));
            if (ioctl(audiofd, AUDIO_CONTINUE, 0) == -1)
                linuxdvb_err("AUDIO_CONTINUE: ERROR %d, %s\n", errno, strerror(errno));
            LinuxDvbRestoreAudioChannel();
        }
    }
    releaseLinuxDVBMutex();
}

/* The video callback of dvb_init (it publishes /proc/stb/vmpeg/0/{xres,yres,framerate,eotf}, and the HDMI refresh rate and
 * HDR switch follows it) fires once when the decoder sees the stream. When the first data meets a paused or still empty
 * decoder (the resume dialog of the movie player, a seek to the resume point) that is before the first picture, the
 * callback finds no size and nothing more comes: the driver keeps the values of the previous channel and the switch
 * only happens when the decoder stops (that stop is the callback that works). So: when the picture has run for
 * VIDEO_KICK_RUN_MS and /proc/stb/vmpeg/0/xres is not the width of the video, the decoder is stopped and started again,
 * once or twice per playback. Only from the thread that writes the data. EXT3_VIDEO_KICK=0 turns it off. */
#define VIDEO_KICK_RUN_MS 2500
#define VIDEO_KICK_MAX 2
static volatile int videoKickLeft = 0;
static int64_t      videoKickRunSinceMs = 0;
static Context_t   *videoKickContext = NULL;

static int LinuxDvbPublishedWidth(void)
{
    char buf[32] = {0};
    FILE *f = pipDecoder ? NULL : fopen("/proc/stb/vmpeg/0/xres", "r");
    if (!f)
        return -1;
    if (!fgets(buf, sizeof(buf), f))
    {
        fclose(f);
        return -1;
    }
    fclose(f);
    return (int)strtoul(buf, NULL, 16);
}

static void LinuxDvbVideoKickIfDue(void)
{
    Context_t *context = videoKickContext;
    PlaybackHandler_t *pb;
    Track_t *track = NULL;
    int64_t now;
    int published;

    if (videoKickLeft <= 0 || !context || !context->playback)
        return;
    pb = context->playback;
    now = LinuxDvbMonotonicMs();
    if (!pb->isPlaying || pb->isPaused || pb->isSeeking || pb->isAudioSwitching || pb->isForwarding || pb->BackWard ||
        pb->SlowMotion || isBufferedOutput || videofd == -1 || !videoRunning)
    {
        videoKickRunSinceMs = 0;
        return;
    }
    if (!videoKickRunSinceMs)
        videoKickRunSinceMs = now;
    if (now - videoKickRunSinceMs < VIDEO_KICK_RUN_MS)
        return;
    if (context->manager->video->Command(context, MANAGER_GET_TRACK, &track) < 0 || !track || track->width <= 0)
    {
        videoKickLeft = 0;
        return;
    }
    published = LinuxDvbPublishedWidth();
    if (published < 0 || published == track->width)
    {
        /* published (or no such proc file): nothing to do */
        videoKickLeft = 0;
        return;
    }
    getLinuxDVBMutex();
    if (videoKickLeft > 0 && videofd != -1 && videoRunning)
    {
        videoKickLeft--;
        videoKickRunSinceMs = now;
        linuxdvb_printf(10, "driver width %d, video width %d: the decoder is started again (%d left)\n",
                        published, track->width, videoKickLeft);
        if (ioctl(videofd, VIDEO_STOP, 0) == -1)
            linuxdvb_err("VIDEO_STOP: ERROR %d, %s\n", errno, strerror(errno));
        if (ioctl(videofd, VIDEO_FREEZE, 0) == -1)
            linuxdvb_err("VIDEO_FREEZE: ERROR %d, %s\n", errno, strerror(errno));
        if (ioctl(videofd, VIDEO_PLAY, 0) == -1)
            linuxdvb_err("VIDEO_PLAY: ERROR %d, %s\n", errno, strerror(errno));
        if (ioctl(videofd, VIDEO_CONTINUE, 0) == -1)
            linuxdvb_err("VIDEO_CONTINUE: ERROR %d, %s\n", errno, strerror(errno));
    }
    releaseLinuxDVBMutex();
}

int LinuxDvbPlay(Context_t  *context, char *type) {
    int32_t ret = cERR_LINUXDVB_NO_ERROR;
    Writer_t *writer;

    uint8_t video = !strcmp("video", type);
    uint8_t audio = !strcmp("audio", type);

    linuxdvb_printf(10, "v%d a%d\n", video, audio);

    if (video && videofd != -1) {
        char *Encoding = NULL;
        context->manager->video->Command(context, MANAGER_GETENCODING, &Encoding);

        linuxdvb_printf(10, "V %s\n", Encoding);

        writer = getWriter(Encoding);
        if (writer == NULL)
        {
            linuxdvb_err("cannot found writer for encoding %s using default\n", Encoding);
            ret = cERR_LINUXDVB_ERROR;
        }
        else
        {
            linuxdvb_printf(20, "found writer %s for encoding %s\n", writer->caps->name, Encoding);
            if (writer->reset)
                writer->reset();
            LinuxDvbSetFallbackFramerate(context);
            ret = ioctl( videofd, VIDEO_SET_STREAMTYPE, LinuxDvbMapStreamType(writer->caps->dvbStreamType, true));
            if (ret < 0) ret = ioctl( videofd, VIDEO_SET_STREAMTYPE, LinuxDvbMapStreamType(writer->caps->dvbStreamType, false));
            if (ret < 0)
            {
                linuxdvb_err("VIDEO_SET_STREAMTYPE: ERROR %d, %s\n", errno, strerror(errno));
                ret = cERR_LINUXDVB_ERROR;
            }
        }
        free(Encoding);

        videoRunning = true;
        if (0 != ioctl(videofd, VIDEO_PLAY, 0))
        {
            linuxdvb_err("VIDEO_PLAY: ERROR %d, %s\n", errno, strerror(errno));
            ret = cERR_LINUXDVB_ERROR;
        }

        if (ioctl(videofd, VIDEO_CONTINUE, 0) == -1)
        {
            linuxdvb_err("VIDEO_CONTINUE: ERROR %d, %s\n", errno, strerror(errno));
        }

        if (!LinuxDvbSkipStartClear() && ioctl(videofd, VIDEO_CLEAR_BUFFER, 0) == -1)
        {
            linuxdvb_err("VIDEO_CLEAR_BUFFER: ERROR %d, %s\n", errno, strerror(errno));
        }
        {
            const char *kick = getenv("EXT3_VIDEO_KICK");
            videoKickContext = context;
            videoKickRunSinceMs = 0;
            videoKickLeft = (kick != NULL && !strcmp(kick, "0")) || context->playback->isDash ? 0 : VIDEO_KICK_MAX;
        }
    }
    if (audio && audiofd != -1) {
        char * Encoding = NULL;
        context->manager->audio->Command(context, MANAGER_GETENCODING, &Encoding);

        linuxdvb_printf(20, "0 A %s\n", Encoding);

        writer = getWriter(Encoding);
        if (writer && Encoding && 0 == strncmp(Encoding, "A_HIAO/", 7))
            HisiAoPrepare();
        const int bcmAo = writer && Encoding && 0 == strncmp(Encoding, "A_BCMAO/", 8);
        if (!bcmAo)
            BcmAoRelease();
        dts_hd_pending = writer && AUDIOTYPE_DTS == writer->caps->dvbStreamType && LinuxDvbDtsHdModeUsable();

        if (writer == NULL)
        {
            linuxdvb_err("cannot found writer for encoding %s using default\n", Encoding);
            ret = cERR_LINUXDVB_ERROR;
        }
        else
        {
            linuxdvb_printf(20, "found writer %s for encoding %s\n", writer->caps->name, Encoding);
            ret = ioctl( audiofd, AUDIO_SET_BYPASS_MODE, LinuxDvbMapBypassMode(writer->caps->dvbStreamType, true));
            if (ret < 0) ret = ioctl( audiofd, AUDIO_SET_BYPASS_MODE, LinuxDvbMapBypassMode(writer->caps->dvbStreamType, false));
            if (ret < 0)
            {
                linuxdvb_err("AUDIO_SET_BYPASS_MODE: ERROR %d, %s\n", errno, strerror(errno));
                ret = cERR_LINUXDVB_ERROR;
            }
            else
                currentAudioBypass = writer->caps->dvbStreamType;
        }

        if (context->playback->isDash)
        {
            if (ret < 0)
            {
                free(Encoding);
                return ret;
            }
            getLinuxDVBMutex();
            ret = LinuxDvbApplyAVSync(context);
            releaseLinuxDVBMutex();
            if (ret < 0)
            {
                free(Encoding);
                return ret;
            }
            timing_after_switch = 1;
        }
        /* After the bypass mode, as in LinuxDvbSwitch(): with that the driver of
         * the Vu+ 4K models connects its own decoder to HDMI again, and takes
         * the output from a TrueHD output that runs already */
        if (bcmAo)
            BcmAoPrepare();
        /* OpenBh: armed at every audio start, as the OpenBh version that
         * works on the Vu+ Ultimo 4K / Duo 4K SE did */
        eac3Restart = 0;
        eac3Settled = 0;
        /* a live input keeps the video events: the DD+ reconnect of the driver
         * at its first picture is what gives it its sound at once on a zap */
        eac3NoVideoEvents = LinuxDvbEac3NeedsRestart() && container_ffmpeg_has_length(context);
        linuxdvb_printf(10, "DD+ video events: %s\n", eac3NoVideoEvents ? "off (input with a length)" : "on");
        /* A live input gets no start restart either: the driver's DD+
         * reconnect at the first picture redoes the routing itself, as a zap
         * does. The restart routed DD+ again after it whenever the first
         * picture came before the restart (the first zap from live TV to a
         * 5002 service), and with no second picture to reconnect it the
         * audio stayed silent. */
        if (writer && AUDIOTYPE_AC3_PLUS == writer->caps->dvbStreamType && eac3NoVideoEvents)
        {
            linuxdvb_printf(10, "DD+ passthrough start, audio restart armed\n");
            clock_gettime(CLOCK_MONOTONIC, &eac3PlayTime);
            eac3Restart = 1;
        }
        else if (writer && AUDIOTYPE_AC3_PLUS == writer->caps->dvbStreamType && LinuxDvbEac3NeedsRestart())
        {
            /* live: settled as after the restart, so that a DD+ -> DD+ track
             * switch only flushes */
            linuxdvb_printf(10, "DD+ passthrough start of a live input, no audio restart\n");
            eac3Settled = 1;
        }
        audioRunning = true;
        {
            bool defer = false;
            if (getenv("EXT3_AUDIO_DEFER") != NULL && videofd != -1 && videoRunning && !context->playback->isDash &&
                !LinuxDvbVideoPictureKnown())
            {
                Track_t *videoTrack = NULL;
                defer = context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack) >= 0 && videoTrack != NULL;
            }
            if (defer)
            {
                audioDeferredAtMs = LinuxDvbMonotonicMs();
                audioDeferContext = context;
                audioStartDeferred = 1;
                linuxdvb_printf(10, "audio decoder start waits for the picture of the video decoder\n");
            }
            else
            {
                audioStartDeferred = 0;
                if (ioctl(audiofd, AUDIO_PLAY, 0) < 0)
                {
                    linuxdvb_err("AUDIO_PLAY: ERROR %d, %s\n", errno, strerror(errno));
                    ret = cERR_LINUXDVB_ERROR;
                }

                if (ioctl(audiofd, AUDIO_CONTINUE, 0) < 0)
                {
                    linuxdvb_err("AUDIO_CONTINUE: ERROR %d, %s\n", errno, strerror(errno));
                    ret = cERR_LINUXDVB_ERROR;
                }
                getLinuxDVBMutex();
                LinuxDvbRestoreAudioChannel();
                releaseLinuxDVBMutex();
            }
        }
        /* the picture is not known yet: the codec is announced again when it is */
        {
            const char *env = getenv("EXT3_AUDIO_REANNOUNCE");
            audioReannouncePending = 0;
            if ((env != NULL && !strcmp(env, "1")) && !audioStartDeferred && videofd != -1 && videoRunning &&
                !context->playback->isDash && !isBufferedOutput && !LinuxDvbVideoPictureKnown())
            {
                Track_t *videoTrack = NULL;
                if (context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack) >= 0 && videoTrack != NULL)
                {
                    audioDeferContext = context;
                    audioReannounceAtMs = LinuxDvbMonotonicMs();
                    audioReannounceKnownMs = 0;
                    audioReannouncePending = 1;
                }
            }
        }
        free(Encoding);
    }

    //return ret;
    return context->playback->isDash ? ret : 0;
}

/* The stop of the video decoder, for LinuxDvbStop() and the stop before the
 * exit (LinuxDvbFallbackStop()). The caller owns LinuxDVBmutex, videofd is
 * open. A decoder that is stopped already is left alone, see videoRunning. */
static int LinuxDvbStopVideoLocked(void)
{
    int ret = cERR_LINUXDVB_NO_ERROR;

    if (videoRunning)
    {
        videoRunning = false;
        if (ioctl(videofd, VIDEO_CLEAR_BUFFER, 0) == -1)
        {
            linuxdvb_err("VIDEO_CLEAR_BUFFER: ERROR %d, %s\n", errno, strerror(errno));
        }

        /* 1: the picture is blanked, as enigma2 stops its own decoder; without it the last frame stays on the screen
         * until the next playback shows its first one */
        if (ioctl(videofd, VIDEO_STOP, 1) == -1)
        {
            linuxdvb_err("VIDEO_STOP: ERROR %d, %s\n", errno, strerror(errno));
            ret = cERR_LINUXDVB_ERROR;
        }

        ioctl(videofd, VIDEO_SLOWMOTION, 0);
        ioctl(videofd, VIDEO_FAST_FORWARD, 0);
    }
    if (videoOnMemory)
    {
        videoOnMemory = false;
        ioctl(videofd, VIDEO_SELECT_SOURCE, VIDEO_SOURCE_DEMUX);
    }
    return ret;
}

/* The same for the audio decoder; the caller owns LinuxDVBmutex, audiofd is
 * open. */
static int LinuxDvbStopAudioLocked(void)
{
    int ret = cERR_LINUXDVB_NO_ERROR;

    /* not left or right for what plays next, DVB services included;
     * the selection itself stays for a start that follows */
    if (OUTPUT_AUDIO_CHANNEL_STEREO != audioChannelApplied)
        LinuxDvbSetAudioChannel(OUTPUT_AUDIO_CHANNEL_STEREO);

    if (audioRunning)
    {
        audioRunning = false;
        if (ioctl(audiofd, AUDIO_CLEAR_BUFFER, 0) == -1)
        {
            linuxdvb_err("AUDIO_CLEAR_BUFFER: ERROR %d, %s\n", errno, strerror(errno));
        }

        if (ioctl(audiofd, AUDIO_STOP, 0) == -1)
        {
            linuxdvb_err("AUDIO_STOP: ERROR %d, %s\n", errno, strerror(errno));
            ret = cERR_LINUXDVB_ERROR;
        }
    }
    if (audioOnMemory)
    {
        audioOnMemory = false;
        ioctl(audiofd, AUDIO_SELECT_SOURCE, AUDIO_SOURCE_DEMUX);
    }
    eac3Restart = 0;
    eac3Settled = 0;
    currentAudioBypass = -1;
    return ret;
}

int LinuxDvbStop(Context_t  *context, char * type)
{
    int ret = cERR_LINUXDVB_NO_ERROR;
    unsigned char video = !strcmp("video", type);
    unsigned char audio = !strcmp("audio", type);

    linuxdvb_printf(10, "v%d a%d\n", video, audio);

    audioStartDeferred = 0;
    audioReannouncePending = 0;
    videoKickLeft = 0;

    /* no poll of the event thread is in the driver when the decoder stops */
    if (video && !videoLeftOpen && !LinuxDvbEventThreadEnd())
        videoLeftOpen = true;

    /* -b: the buffering thread writes to both devices. It ends before the
     * first decoder is stopped, so that no write of it waits in the driver
     * then. One that has not ended within the wait of LinuxDvbBuffClose()
     * may still sleep in the driver: the devices are left open for the end
     * of the process, and it is not waited for a second time. */
    if (isBufferedOutput && !bufferingClosed && (video || audio))
    {
        bufferingClosed = true;
        if (LinuxDvbBuffClose(context) < 0)
        {
            linuxdvb_err("buffering thread still in a write to the driver: devices left open\n");
            videoLeftOpen = true;
            audioLeftOpen = true;
        }
    }

    getLinuxDVBMutex();

    if (video && videofd != -1 && LinuxDvbStopVideoLocked() < 0)
        ret = cERR_LINUXDVB_ERROR;
    if (audio && audiofd != -1 && LinuxDvbStopAudioLocked() < 0)
        ret = cERR_LINUXDVB_ERROR;

    releaseLinuxDVBMutex();

    /* a write that waits for room tries again now, and ends at a stop */
    if (!isBufferedOutput)
        WriterWakeUp();

    return ret;
}

int LinuxDvbPause(Context_t  *context __attribute__((unused)), char *type) {
    int32_t ret = cERR_LINUXDVB_NO_ERROR;
    uint8_t video = !strcmp("video", type);
    uint8_t audio = !strcmp("audio", type);

    linuxdvb_printf(10, "v%d a%d\n", video, audio);

    getLinuxDVBMutex();

    if (video && videofd != -1)
    {
        if (ioctl(videofd, VIDEO_FREEZE, NULL) == -1)
        {
            linuxdvb_err("VIDEO_FREEZE: ERROR %d, %s\n", errno, strerror(errno));
            ret = cERR_LINUXDVB_ERROR;
        }
    }

    if (audio)
        BcmAoPause(1);
    if (audio && audiofd != -1)
    {
        if (ioctl(audiofd, AUDIO_PAUSE, NULL) == -1)
        {
            linuxdvb_err("AUDIO_PAUSE: ERROR %d, %s\n", errno, strerror(errno));
            ret = cERR_LINUXDVB_ERROR;
        }
    }

    releaseLinuxDVBMutex();

    return ret;
}

int LinuxDvbContinue(Context_t  *context __attribute__((unused)), char * type) {
    int32_t ret = cERR_LINUXDVB_NO_ERROR;
    uint8_t video = !strcmp("video", type);
    uint8_t audio = !strcmp("audio", type);

    linuxdvb_printf(10, "v%d a%d\n", video, audio);

    if (video && videofd != -1)
    {
        if (ioctl(videofd, VIDEO_CONTINUE, NULL) == -1)
        {
            linuxdvb_err("VIDEO_CONTINUE: ERROR %d, %s\n", errno, strerror(errno));
            ret = cERR_LINUXDVB_ERROR;
        }
    }

    if (audio)
        BcmAoPause(0);
    if (audio && audiofd != -1)
    {
        if (ioctl(audiofd, AUDIO_CONTINUE, NULL) == -1)
        {
            linuxdvb_err("AUDIO_CONTINUE: ERROR %d, %s\n", errno, strerror(errno));
            ret = cERR_LINUXDVB_ERROR;
        }
    }

    if (isBufferedOutput)
        LinuxDvbBuffResume(context);
    else
        WriterWakeUp();

    linuxdvb_printf(10, "exiting\n");

    return ret;
}

int LinuxDvbAudioMute(Context_t  *context __attribute__((unused)), char *flag) {
    int ret = cERR_LINUXDVB_NO_ERROR;

    linuxdvb_printf(10, "\n");

    if (audiofd != -1) {
        if(*flag == '1')
        {
            audioRunning = false;
            if (ioctl(audiofd, AUDIO_STOP, NULL) == -1)
            {
                linuxdvb_err("AUDIO_STOP: ERROR %d, %s\n", errno, strerror(errno));
                ret = cERR_LINUXDVB_ERROR;
            }
        }
        else
        {
            audioRunning = true;
            if (ioctl(audiofd, AUDIO_PLAY, 0) == -1)
            {
                linuxdvb_err("AUDIO_PLAY: ERROR %d, %s\n", errno, strerror(errno));
                ret = cERR_LINUXDVB_ERROR;
            }
            else
            {
                getLinuxDVBMutex();
                LinuxDvbRestoreAudioChannel();
                releaseLinuxDVBMutex();
            }
        }
    }

    linuxdvb_printf(10, "exiting\n");

    return ret;
}

int LinuxDvbFlush(Context_t  *context __attribute__((unused)), char * type)
{
    return cERR_LINUXDVB_NO_ERROR;
}

int LinuxDvbSlowMotion(Context_t  *context, char * type) {
    int32_t ret = cERR_LINUXDVB_NO_ERROR;

    uint8_t video = !strcmp("video", type);
    uint8_t audio = !strcmp("audio", type);

    linuxdvb_printf(10, "v%d a%d\n", video, audio);

    if ( (video && videofd != -1) || (audio && audiofd != -1) ) {
        getLinuxDVBMutex();

        if (video && videofd != -1) {
            if (ioctl(videofd, VIDEO_SLOWMOTION, context->playback->SlowMotion) == -1)
            {
                linuxdvb_err("VIDEO_SLOWMOTION: ERROR %d, %s\n", errno, strerror(errno));
                ret = cERR_LINUXDVB_ERROR;
            }
        }

        releaseLinuxDVBMutex();
    }

    linuxdvb_printf(10, "exiting with value %d\n", ret);

    return ret;
}

int LinuxDvbAVSync(Context_t  *context, char *type __attribute__((unused))) {
    int32_t ret = cERR_LINUXDVB_NO_ERROR;
    /* konfetti: this one is dedicated to audiofd so we
     * are ignoring what is given by type! I think we should
     * remove this param. Therefore we should add a variable
     * setOn or something like that instead, this would remove
     * using a variable inside the structure.
     */
    if (audiofd != -1) {
        getLinuxDVBMutex();

        ret = LinuxDvbApplyAVSync(context);
        LinuxDvbTiming("startup");

        releaseLinuxDVBMutex();
    }

    return ret;
}

/* LinuxDvbClear() has ended the TrueHD output for a switch that comes next */
static int bcmReleased = 0;

/* Whether a clear of the audio buffer restarts the decoder too, for a codec
 * the receiver can pass on as a bitstream. EP3_CLEAR_RESTART=0 in the
 * environment keeps the clear alone. eac3Box: LinuxDvbEac3NeedsRestart(),
 * read before the mutex. */
static bool LinuxDvbClearRestartsDecoder(int streamType, bool eac3Box)
{
    const char *env = getenv("EP3_CLEAR_RESTART");

    if (env && !strcmp(env, "0"))
        return false;
    /* Vu+ Ultimo 4K / Duo 4K SE: setting the DD+ bypass mode again on a
     * running DD+ decoder reconfigures the HDMI output and leaves it silent
     * (OpenBh 02397bd). The DD+ start restart seeks by 0 s, so with a restart
     * here every DD+ start set the bypass mode twice and stayed silent. A DD+
     * decoder on these boxes is only ever flushed by a clear. */
    if (AUDIOTYPE_AC3_PLUS == streamType && eac3Box)
        return false;
    /* AAC (ADTS): after a seek a clear alone left the decoder at the PTS it
     * had decoded ahead before the seek, about 6 s past the target, and the
     * position stood there until a later seek (Vu+ Uno 4K SE: 5.1, 7.1,
     * 96 kHz and stereo 44.1 kHz; AAC decoded in software was right). */
    return AUDIOTYPE_AC3 == streamType || AUDIOTYPE_AC3_PLUS == streamType ||
           AUDIOTYPE_DTS == streamType || AUDIOTYPE_AAC_PLUS == streamType;
}

int LinuxDvbClear(Context_t  *context __attribute__((unused)), char *type)
{
    int32_t ret = cERR_LINUXDVB_NO_ERROR;
    uint8_t video = !strcmp("video", type);
    uint8_t audio = !strcmp("audio", type);
    bool eac3Box = false;

    linuxdvb_printf(10, "LinuxDvbClear v%d a%d\n", video, audio);

    if ( (video && videofd != -1) || (audio && audiofd != -1) )
    {
        /* reads /proc files: before the mutex is taken */
        if (audio && audiofd != -1)
        {
            (void)LinuxDvbDtsHdModeUsable();
            eac3Box = LinuxDvbEac3NeedsRestart();
        }
        getLinuxDVBMutex();

        if (video && videofd != -1)
        {
            if (ioctl(videofd, VIDEO_CLEAR_BUFFER, 0) == -1)
            {
                linuxdvb_err("VIDEO_CLEAR_BUFFER: ERROR %d, %s\n", errno, strerror(errno));
                ret = cERR_LINUXDVB_ERROR;
            }
        }
        else if (audio && audiofd != -1)
        {
            if (ioctl(audiofd, AUDIO_CLEAR_BUFFER, 0) == -1)
            {
                linuxdvb_err("AUDIO_CLEAR_BUFFER: ERROR %d, %s\n", errno, strerror(errno));
                ret = cERR_LINUXDVB_ERROR;
            }
            if (context->manager && context->manager->audio)
            {
                char *encoding = NULL;
                context->manager->audio->Command(context, MANAGER_GETENCODING, &encoding);
                Writer_t *writer = encoding ? getWriter(encoding) : NULL;
                if (!encoding)
                {
                    linuxdvb_err("failed to obtain audio encoding\n");
                    ret = cERR_LINUXDVB_ERROR;
                }
                /* hisi_ao.c, bcm_ao.c: drops what is queued from before the seek */
                if (writer && writer->reset && (0 == strncmp(encoding, "A_HIAO/", 7) ||
                                                0 == strncmp(encoding, "A_BCMAO/", 8)))
                    writer->reset();
                /* A switch away from TrueHD can seek first, with the new track
                 * selected already. The restart below would take the decoder from
                 * the output that still plays, and leave its buffer full */
                if (writer && encoding && 0 != strncmp(encoding, "A_BCMAO/", 8) && BcmAoRunning())
                {
                    BcmAoRelease();
                    bcmReleased = 1;
                }
                if (writer && writer->caps->dvbStreamType == AUDIOTYPE_RAW)
                {
                    /* PCM: the clear only, as dvbaudiosink does. A restart of
                     * the running decoder (AUDIO_PLAY, with or without
                     * AUDIO_STOP) hung in the driver on the gbquad4kpro */
                    if (writer->reset)
                        writer->reset();
                }
                /* Not for TrueHD (bcm_ao.c), which has the codec number of AC3:
                 * the DVB decoder has no data then. Its bypass mode takes HDMI
                 * from the TrueHD output, which opens it again 0.2 s later, and
                 * the next skip in that moment hung in the driver (Vu+ Duo 4K) */
                else if (writer && audioRunning && 0 != strncmp(encoding, "A_BCMAO/", 8) &&
                         LinuxDvbClearRestartsDecoder(writer->caps->dvbStreamType, eac3Box))
                {
                    /* AC-3, E-AC-3 and DTS can go to the HDMI output as a
                     * bitstream. After a backward seek, a clear alone leaves the
                     * Broadcom decoder in that mode out of step: "cpfa err" and
                     * "audio poll error" in the kernel log every 5 s, and some
                     * seconds later the picture jumps back by several seconds
                     * (Vu+ Uno 4K SE, YouTube 5.1). So the decoder is restarted
                     * the way an audio switch does it: stop, bypass mode, play. */
                    linuxdvb_printf(10, "clear: audio decoder restarted\n");
                    if (ioctl(audiofd, AUDIO_STOP, NULL) == -1)
                    {
                        linuxdvb_err("AUDIO_STOP: ERROR %d, %s\n", errno, strerror(errno));
                    }
                    dts_hd_pending = AUDIOTYPE_DTS == writer->caps->dvbStreamType && LinuxDvbDtsHdModeUsable();
                    if (ioctl(audiofd, AUDIO_SET_BYPASS_MODE, LinuxDvbMapBypassMode(writer->caps->dvbStreamType, true)) < 0 &&
                        ioctl(audiofd, AUDIO_SET_BYPASS_MODE, LinuxDvbMapBypassMode(writer->caps->dvbStreamType, false)) < 0)
                    {
                        linuxdvb_err("AUDIO_SET_BYPASS_MODE: ERROR %d, %s\n", errno, strerror(errno));
                    }
                    else
                        currentAudioBypass = writer->caps->dvbStreamType;
                    if (ioctl(audiofd, AUDIO_PLAY, NULL) == -1)
                    {
                        linuxdvb_err("AUDIO_PLAY: ERROR %d, %s\n", errno, strerror(errno));
                    }
                    LinuxDvbRestoreAudioChannel();
                }
                free(encoding);
            }
            if (ioctl(audiofd, AUDIO_CONTINUE, 0) < 0)
            {
                linuxdvb_err("AUDIO_CONTINUE: %s\n", strerror(errno));
            }
        }

        releaseLinuxDVBMutex();
    }

    /* the buffer is empty: a write that waits for room tries again now */
    if (!isBufferedOutput)
        WriterWakeUp();

    linuxdvb_printf(10, "exiting\n");

    return ret;
}

int LinuxDvbPts(Context_t  *context __attribute__((unused)), unsigned long long int* pts) {
    int32_t ret = cERR_LINUXDVB_ERROR;
    int zeroVideoPts = 0;
    /* not sCURRENT_PTS: the command, play and live sync threads ask at once */
    unsigned long long int current = 0;

    linuxdvb_printf(50, "\n");

    if (videofd > -1 && (!videoPtsWritten || !LinuxDvbVideoPtsDue()))
    {
        /* no video went to the decoder yet: it has no clock, and its status query only fills the kernel log */
        ret = cERR_LINUXDVB_NO_ERROR;
        LinuxDvbVideoInfoPoll(context, 0);
    }
    // GET_PTS is immutable call, so it can be done in parallel to other requests
    else if (videofd > -1 && !LinuxDvbVideoClock(&current))
    {
        ret = cERR_LINUXDVB_NO_ERROR;
        if (current != 0)
            videoPtsSeen = 1;
        /* front ends ask for the position all the time, also when no more data is written */
        LinuxDvbVideoInfoPoll(context, current);
        /* Some Broadcom drivers answer VIDEO_GET_PTS with 0 for the whole
         * memory-source session, or until the decoder runs again. After video
         * with a PTS was written, 0 is no position: the audio decoder's PTS is
         * taken when it has one. */
        zeroVideoPts = current == 0 && videoPtsWritten;
        /* a real video position is kept within the written video */
        if (!zeroVideoPts)
            current = PosBoundApply(&videoPosBound, current);
    }
    else if (videofd > -1)
    {
        linuxdvb_err("VIDEO_GET_PTS: ERROR %d, %s\n", errno, strerror(errno));
    }

    if (zeroVideoPts)
    {
        unsigned long long int audioPts = 0;
        if (audiofd > -1 && audioDataWritten && !ioctl(audiofd, AUDIO_GET_PTS, (void*)&audioPts) && audioPts != 0)
        {
            /* the audio position, kept within the written audio */
            current = PosBoundApply(&audioPosBound, audioPts);
        }
        else
        {
            linuxdvb_printf(50, "VIDEO_GET_PTS 0 after written video, no audio PTS\n");
        }
    }
    else if (ret != cERR_LINUXDVB_NO_ERROR)
    {
        if (audiofd > -1 && audioDataWritten && !LinuxDvbAudioClock(&current))
        {
            ret = cERR_LINUXDVB_NO_ERROR;
            /* the TrueHD output gives the PTS of the data itself */
            if (videofd < 0 && !BcmAoRunning())
                current = AudioJoinClock(AudioOnlyClock(&audioPosBound, current));
            current = PosBoundApply(&audioPosBound, current);
        }
        else if (audiofd > -1 && audioDataWritten)
        {
            linuxdvb_err("AUDIO_GET_PTS: ERROR %d, %s\n", errno, strerror(errno));
        }
    }

    if (ret != cERR_LINUXDVB_NO_ERROR)
    {
        current = 0;
    }

    *((unsigned long long int *)pts)=(unsigned long long int)current;
    LinuxDvbAudioStartIfDeferred();
    return ret;
}

int LinuxDvbGetFrameCount(Context_t  *context __attribute__((unused)), unsigned long long int* frameCount)
{
    return cERR_LINUXDVB_NO_ERROR;
}

/* the writer of the data the audio decoder got last */
static const Writer_t *lastAudioWriter = NULL;

int LinuxDvbAudioOnlyPcm(void)
{
    return videofd < 0 && lastAudioWriter && AUDIOTYPE_RAW == lastAudioWriter->caps->dvbStreamType;
}

/* 1: an audio track switch to this writer needs no restart of the decoder: the
 * same writer and bypass mode, and a codec whose frames describe themselves
 * (PCM and DTS take their setup from the restart). The caller owns
 * LinuxDVBmutex. */
int g_audioSwitchRestart; /* set by the container: a flush was not enough, see audio_switch_check() */

static int LinuxDvbSwitchByFlush(Context_t *context, const Writer_t *writer, bool eac3Box)
{
    int type = writer->caps->dvbStreamType;

    if (!audioRunning || type != currentAudioBypass)
        return 0;
    /* on the box: this file makes every switch restart the decoder, to compare */
    if (!eac3Box && (g_audioSwitchRestart || access("/tmp/ffplayer_full_audio_switch", F_OK) == 0))
        return 0;
    /* OpenBh: these boxes restart for DD+ only, see LinuxDvbSwitch() */
    if (eac3Box)
        return AUDIOTYPE_AC3_PLUS == type && eac3Settled;
    /* HiSilicon moves the sound between two outputs with the track; TrueHD
     * shares the AC3 mode */
    if (writer != lastAudioWriter || context->playback->isDash || STB_HISILICON == GetSTBType() ||
        !strcmp(writer->caps->name, "truehd"))
        return 0;
    return AUDIOTYPE_AC3 == type || AUDIOTYPE_AC3_PLUS == type ||
           AUDIOTYPE_MPEG == type || AUDIOTYPE_MP3 == type ||
           AUDIOTYPE_AAC == type || AUDIOTYPE_AAC_HE == type ||
           AUDIOTYPE_AAC_PLUS == type;
}

int LinuxDvbSwitch(Context_t  *context, char *type)
{
    uint8_t audio = !strcmp("audio", type);
    uint8_t video = !strcmp("video", type);
    Writer_t *writer;
    int ret = 0;
    bool eac3Box = false;

    linuxdvb_printf(10, "v%d a%d\n", video, audio);

    if ( (video && videofd != -1) || (audio && audiofd != -1) ) {
        if (audio && context->playback->isDash)
        {
            LinuxDvbTiming("before-switch");
            if (isBufferedOutput && LinuxDvbBuffFlushAudio(context) < 0)
            {
                linuxdvb_err("failed to flush buffered audio for DASH switch\n");
                return cERR_LINUXDVB_ERROR;
            }
        }
        /* reads /proc files: before the mutex is taken */
        if (audio && audiofd != -1)
            eac3Box = LinuxDvbEac3NeedsRestart();
        if (audio && audiofd != -1)
            (void)LinuxDvbDtsHdModeUsable();
        getLinuxDVBMutex();

        if (audio && audiofd != -1) {
            char * Encoding = NULL;
            if (context && context->manager && context->manager->audio) {
                context->manager->audio->Command(context, MANAGER_GETENCODING, &Encoding);

                linuxdvb_printf(10, "A %s\n", Encoding);

                writer = getWriter(Encoding);
                dts_hd_pending = writer && AUDIOTYPE_DTS == writer->caps->dvbStreamType && LinuxDvbDtsHdModeUsable();

                /* The new track has the codec the decoder is set to: the old
                 * data is flushed and the decoder keeps running. A stop, a new
                 * bypass mode and a play while the video runs reconfigure the
                 * driver and the HDMI output; a gbquad4kpro locked up after
                 * several of them, though the cause is not proven.
                 *
                 * OpenBh (02397bd), DD+ on the Vu+ Ultimo 4K / Duo 4K SE: the
                 * stop leaves them silent. The first switch after a DD+ start
                 * (eac3Settled == 0) still takes the full restart below, which
                 * is what un-sticks that first start. */
                /* from one TrueHD track to another: what is queued of the old one
                 * must not play on, the new one starts at the position */
                const int bcmAo = writer && Encoding && 0 == strncmp(Encoding, "A_BCMAO/", 8);
                const int bcmRunning = BcmAoRunning() || bcmReleased;
                bcmReleased = 0;
                if (bcmAo && !context->playback->isDash)
                    writer->reset();
                /* another codec: the DVB decoder gets the audio output back */
                if (!bcmAo)
                    BcmAoRelease();

                /* To TrueHD or away from it takes the restart: it has the codec
                 * number of AC3, and a packet of the new track that is written
                 * just before the switch makes it look like the last writer */
                if (writer && bcmAo == bcmRunning && LinuxDvbSwitchByFlush(context, writer, eac3Box))
                {
                    linuxdvb_err("audio switch: codec %d, flush only, decoder kept running\n", currentAudioBypass);
                    if (ioctl(audiofd, AUDIO_CLEAR_BUFFER, 0) == -1)
                        linuxdvb_err("AUDIO_CLEAR_BUFFER: ERROR %d, %s\n", errno, strerror(errno));
                    if (context->playback->isDash && writer->reset)
                        writer->reset();
                    eac3Restart = 0;
                    goto audio_switch_done;
                }

                linuxdvb_err("audio switch: codec %d to %d, decoder restart\n",
                             currentAudioBypass, writer ? writer->caps->dvbStreamType : -1);
                /* a switch is the restart the DD+ start was waiting for */
                eac3Restart = 0;

                /* a DASH switch that fails below leaves the decoder stopped */
                audioRunning = false;
                if (ioctl(audiofd, AUDIO_STOP ,NULL) == -1)
                {
                    linuxdvb_err("AUDIO_STOP: ERROR %d, %s\n", errno, strerror(errno));
                    if (context->playback->isDash)
                    {
                        ret = cERR_LINUXDVB_ERROR;
                        goto audio_switch_done;
                    }
                }

                if (ioctl(audiofd, AUDIO_CLEAR_BUFFER, 0) == -1)
                {
                    linuxdvb_err("AUDIO_CLEAR_BUFFER: ERROR %d, %s\n", errno, strerror(errno));
                    if (context->playback->isDash)
                    {
                        ret = cERR_LINUXDVB_ERROR;
                        goto audio_switch_done;
                    }
                }

                if (writer == NULL)
                {
                    linuxdvb_err("cannot found writer for encoding %s using default\n", Encoding);
                    if (context->playback->isDash)
                    {
                        ret = cERR_LINUXDVB_ERROR;
                        goto audio_switch_done;
                    }
                }
                else
                {
                    if (context->playback->isDash && writer->reset && writer->reset() < 0)
                    {
                        linuxdvb_err("failed to reset DASH audio writer\n");
                        ret = cERR_LINUXDVB_ERROR;
                        goto audio_switch_done;
                    }
                    linuxdvb_printf(10, "found writer %s for encoding %s\n", writer->caps->name, Encoding);
                    ret = ioctl( audiofd, AUDIO_SET_BYPASS_MODE, LinuxDvbMapBypassMode(writer->caps->dvbStreamType, true));
                    if (ret < 0) ret = ioctl( audiofd, AUDIO_SET_BYPASS_MODE, LinuxDvbMapBypassMode(writer->caps->dvbStreamType, false));
                    if (ret < 0)
                    {
                        linuxdvb_err("AUDIO_SET_BYPASS_MODE: ERROR %d, %s\n", errno, strerror(errno));
                        if (context->playback->isDash)
                            goto audio_switch_done;
                        /* only logged, the track is switched all the same */
                        ret = 0;
                    }
                    else
                    {
                        currentAudioBypass = writer->caps->dvbStreamType;
                        if (AUDIOTYPE_AC3_PLUS == writer->caps->dvbStreamType)
                            eac3Settled = 1;
                    }
                }

                if (context->playback->isDash)
                {
                    ret = LinuxDvbApplyAVSync(context);
                    if (ret < 0)
                    {
                        goto audio_switch_done;
                    }
                    timing_after_switch = 1;
                }
                /* before the DVB decoder is started, as in LinuxDvbPlay() */
                if (bcmAo)
                {
                    BcmAoPrepare();
                    BcmAoPause(context->playback->isPaused);
                }
                audioRunning = true;
                if (ioctl(audiofd, AUDIO_PLAY, 0) == -1)
                {
                    linuxdvb_err("AUDIO_PLAY: ERROR %d, %s\n", errno, strerror(errno));
                    if (context->playback->isDash)
                        ret = cERR_LINUXDVB_ERROR;
                }
                else
                {
                    /* the new codec can reset the left/right selection */
                    LinuxDvbRestoreAudioChannel();
                    /* AUDIO_PLAY starts the decoder: hold it again while the
                     * playback is paused, the continue command releases it */
                    if (context->playback->isPaused && ioctl(audiofd, AUDIO_PAUSE, NULL) == -1)
                    {
                        linuxdvb_err("AUDIO_PAUSE: ERROR %d, %s\n", errno, strerror(errno));
                    }
                }
audio_switch_done:
                free(Encoding);
            }
            else
                linuxdvb_printf(20, "no context for Audio\n");
        }

        if (video && videofd != -1) {
            char * Encoding = NULL;
            if (context && context->manager && context->manager->video) {
                context->manager->video->Command(context, MANAGER_GETENCODING, &Encoding);

                if (ioctl(videofd, VIDEO_STOP ,NULL) == -1)
                {
                    linuxdvb_err("VIDEO_STOP: ERROR %d, %s\n", errno, strerror(errno));
                }

                if (ioctl(videofd, VIDEO_CLEAR_BUFFER, 0) == -1)
                {
                    linuxdvb_err("VIDEO_CLEAR_BUFFER: ERROR %d, %s\n", errno, strerror(errno));
                }

                linuxdvb_printf(10, "V %s\n", Encoding);

                writer = getWriter(Encoding);

                if (writer == NULL)
                {
                    linuxdvb_err("cannot found writer for encoding %s using default\n", Encoding);
                }
                else
                {
                    linuxdvb_printf(10, "found writer %s for encoding %s\n", writer->caps->name, Encoding);
                    /* the restarted decoder needs the codec data again */
                    if (writer->reset)
                        writer->reset();
                    ret = ioctl( videofd, VIDEO_SET_STREAMTYPE, LinuxDvbMapStreamType(writer->caps->dvbStreamType, true));
                    if (ret < 0) ret = ioctl( videofd, VIDEO_SET_STREAMTYPE, LinuxDvbMapStreamType(writer->caps->dvbStreamType, false));
                    if (ret < 0)
                    {
                        linuxdvb_err("VIDEO_SET_STREAMTYPE: ERROR %d, %s\n", errno, strerror(errno));
                        /* only logged, the decoder is restarted all the same */
                        ret = 0;
                    }
                }

                videoRunning = true;
                if (ioctl(videofd, VIDEO_PLAY, 0) == -1)
                {
                    /* konfetti: fixme: think on this, I think we should
                     * return an error here and stop the playback mode
                     */
                    linuxdvb_err("VIDEO_PLAY:ERROR %d, %s\n", errno, strerror(errno));
                }
                free(Encoding);
            }
            else
                linuxdvb_printf(20, "no context for Video\n");
        }

        releaseLinuxDVBMutex();

    }

    linuxdvb_printf(10, "exiting\n");

    return ret;
}

/*
 * Tells whether the driver has a video event queued on fd (videofd, or the
 * copy of the event thread). Not under videoInfoMutex: the Vu+ (Broadcom)
 * driver sleeps in its poll for up to 200 ms while the decoder buffer is
 * full, also with a timeout of 0, and the position requests of the command
 * thread wait for that mutex.
 */
static bool LinuxDvbVideoEventPending(int fd)
{
    struct pollfd pfd[1];
    pfd[0].fd = fd;
    pfd[0].events = POLLPRI;
    pfd[0].revents = 0;
    return poll(pfd, 1, 0) > 0 && (pfd[0].revents & POLLPRI);
}

/*
 * Reads one video event the driver has queued (LinuxDvbVideoEventPending());
 * the caller holds videoInfoMutex. progressive is set for a progressive
 * event, values when the events have delivered all values ("v_e"). Returns
 * true when an event was read.
 */
static bool LinuxDvbReadVideoEvent(bool *progressive, bool *values)
{
    /* Vu+ Ultimo 4K / Duo 4K SE with DD+ passthrough (OpenBh): no
     * VIDEO_GET_EVENT for an input with a length (a file, a stream on demand).
     * The patched OpenBh driver ("DD+ reconnect") redoes the audio routing
     * when VIDEO_GET_EVENT reports the first picture after a DD+ routing: it
     * stops and starts the decoders again, for live channels. For a file the
     * first picture comes right after the DD+ start restart and its seek, and
     * the audio fed from memory stayed silent (TrueHD or DTS transcoded to
     * DD+, native DD+ for seconds). The picture values then come from the
     * answers of the driver, see LinuxDvbAskVideoInfo(), sent with v_c. A live
     * input (IPTV) reads them: there the reconnect gives the sound at once
     * on a zap, without it the DD+ took 5 to 7 s. */
    struct video_event evt;
    bool changed = false;

    if (AUDIOTYPE_AC3_PLUS == currentAudioBypass && eac3NoVideoEvents)
        return false;

    if (ioctl(videofd, VIDEO_GET_EVENT, &evt) == -1)
    {
        /* the other thread has read it since the poll */
        if (errno == EAGAIN || errno == EWOULDBLOCK)
            return false;
        linuxdvb_err("ioctl failed with errno %d\n", errno);
        linuxdvb_err("VIDEO_GET_EVENT: %s\n", strerror(errno));
        return false;
    }

    if (evt.type == VIDEO_EVENT_SIZE_CHANGED)
    {
        linuxdvb_printf(10, "VIDEO_EVENT_SIZE_CHANGED type: 0x%x\n", evt.type);
        linuxdvb_printf(10, "width  : %d\n", evt.u.size.w);
        linuxdvb_printf(10, "height : %d\n", evt.u.size.h);
        linuxdvb_printf(10, "aspect : %d\n", evt.u.size.aspect_ratio);
        videoInfo.width = evt.u.size.w;
        videoInfo.height = evt.u.size.h;
        videoInfo.aspect_ratio = evt.u.size.aspect_ratio;
        changed = true;
    }
    else if (evt.type == VIDEO_EVENT_FRAME_RATE_CHANGED)
    {
        linuxdvb_printf(10, "VIDEO_EVENT_FRAME_RATE_CHANGED type: 0x%x\n", evt.type);
        linuxdvb_printf(10, "framerate : %d\n", evt.u.frame_rate);
        videoInfo.frame_rate = evt.u.frame_rate;
        changed = true;
    }
    else if (evt.type == 16 /*VIDEO_EVENT_PROGRESSIVE_CHANGED*/)
    {
        linuxdvb_printf(10, "VIDEO_EVENT_PROGRESSIVE_CHANGED type: 0x%x\n", evt.type);
        linuxdvb_printf(10, "progressive : %d\n", evt.u.frame_rate);
        videoInfo.progressive = evt.u.frame_rate;
        *progressive = true;
        changed = true;
    }
    else
    {
        linuxdvb_err("unhandled DVBAPI Video Event %d\n", evt.type);
    }

    if (changed &&
        videoInfo.width != -1 &&
        videoInfo.height != -1 &&
        videoInfo.aspect_ratio != -1 &&
        videoInfo.frame_rate != -1 &&
        videoInfo.progressive != -1)
    {
        *values = true;
    }
    return true;
}

static void LinuxDvbSendVideoEvent(const struct DVBApiVideoInfo_s *info)
{
    E2iSendMsg("{\"v_e\":{\"w\":%d,\"h\":%d,\"a\":%d,\"f\":%d,\"p\":%d}}\n",
        info->width, info->height, info->aspect_ratio, info->frame_rate, info->progressive);
}

/*
 * Asks the driver for the values no video event has delivered, the way
 * Enigma2 does it. There is no ioctl for the progressive flag.
 */
static void LinuxDvbAskVideoInfo(void)
{
    static const struct DVBApiVideoInfo_s unknown = {-1,-1,-1,-1,-1};

    videoInfoAsked = unknown;
    if (videoInfo.width <= 0 || videoInfo.height <= 0)
    {
        video_size_t size;
        memset(&size, 0, sizeof(size));
        if (ioctl(videofd, VIDEO_GET_SIZE, &size) == -1)
        {
            linuxdvb_printf(10, "video info: VIDEO_GET_SIZE: %s\n", strerror(errno));
        }
        else if (size.w > 0 && size.h > 0)
        {
            videoInfoAsked.width = size.w;
            videoInfoAsked.height = size.h;
        }
        else
        {
            linuxdvb_printf(10, "video info: VIDEO_GET_SIZE: %dx%d\n", size.w, size.h);
        }
    }

    if (videoInfo.frame_rate <= 0)
    {
        unsigned int frame_rate = 0;
        if (ioctl(videofd, VIDEO_GET_FRAME_RATE, &frame_rate) == -1)
        {
            linuxdvb_printf(10, "video info: VIDEO_GET_FRAME_RATE: %s\n", strerror(errno));
        }
        else if (frame_rate > 0 && frame_rate <= INT32_MAX)
        {
            videoInfoAsked.frame_rate = frame_rate;
        }
    }

    if (videoInfo.progressive == -1)
    {
        FILE *file = pipDecoder ? NULL : fopen(VIDEO_PROGRESSIVE_FILE, "r");
        if (file)
        {
            unsigned int progressive = 0;
            if (fscanf(file, "%x", &progressive) == 1)
            {
                videoInfoAsked.progressive = progressive ? 1 : 0;
            }
            fclose(file);
        }
    }

    /* -1: known from an event, so not asked, or no answer */
    linuxdvb_printf(10, "video info asked from the decoder: %dx%d framerate %d progressive %d\n",
                    videoInfoAsked.width, videoInfoAsked.height, videoInfoAsked.frame_rate, videoInfoAsked.progressive);
}

/*
 * Called for every video frame of a track FFmpeg has no picture size of, or
 * whose progressive flag no event has brought yet, and for every position
 * request while it plays; the caller holds
 * videoInfoMutex. event tells that a video event has been read just now,
 * pts is the decoder PTS when the caller has read it. Returns true when the
 * track is to be reported with the values of the decoder.
 *
 * The driver sends VIDEO_EVENT_SIZE_CHANGED, VIDEO_EVENT_FRAME_RATE_CHANGED
 * and the progressive event only for a value that differs from the one of
 * the previous playback; a decoder that showed 1280x720 before reports
 * nothing for the next 1280x720 stream. What no event delivers has to be
 * asked from the driver, but right after the start it still answers with the
 * values of the previous playback, and the events of this stream follow a
 * moment after it has been asked. So:
 * - without an event the driver is asked after a short quiet period; that
 *   answer is never used;
 * - once no event has come for VIDEO_INFO_SETTLE_PTS, the values the events
 *   left open are asked again and the track is reported once, with the final
 *   values. Without a picture size the driver is asked again later. For a
 *   picture FFmpeg knows only the progressive flag is used, and the track is
 *   reported only when the driver has one.
 * The periods are measured with the decoder PTS; the first step of it, from
 * the value the previous playback left, does not count. A file is often
 * written to the end before that, so the position requests of the front end
 * go on with it.
 */
static bool LinuxDvbUpdateVideoInfo(bool event, const unsigned long long *knownPts)
{
    unsigned long long pts = 0, step = 0;

    if (videoInfoPhase == VIDEO_INFO_DONE)
    {
        return false;
    }

    if (knownPts)
    {
        pts = *knownPts;
    }
    else if (ioctl(videofd, VIDEO_GET_PTS, (void*)&pts) == -1)
    {
        linuxdvb_printf(10, "video info: VIDEO_GET_PTS: %s\n", strerror(errno));
        if (event)
        {
            videoInfoPhase = VIDEO_INFO_EVENTS;
        }
        else if (videoInfoPhase != VIDEO_INFO_EVENTS)
        {
            /* nothing tells when the decoder has left the previous playback */
            videoInfoPhase = VIDEO_INFO_DONE;
        }
        return false;
    }

    if (videoInfoPtsSamples == 0)
    {
        videoInfoPtsSamples = 1;
    }
    else if (pts != videoInfoPts)
    {
        if (videoInfoPtsSamples == 1)
        {
            /* the step from the PTS the previous playback has left */
            videoInfoPtsSamples = 2;
        }
        else if (pts > videoInfoPts && pts - videoInfoPts <= VIDEO_INFO_MAX_STEP)
        {
            step = pts - videoInfoPts;
        }
    }
    videoInfoPts = pts;

    if (event)
    {
        /* the period starts again with the last event */
        videoInfoPhase = VIDEO_INFO_EVENTS;
        videoInfoProgress = 0;
        return false;
    }
    videoInfoProgress += step;

    if (videoInfoPhase == VIDEO_INFO_START)
    {
        videoInfoPhase = VIDEO_INFO_QUIET;
    }

    if (videoInfoPhase == VIDEO_INFO_QUIET)
    {
        if (videoInfoProgress >= VIDEO_INFO_QUIET_PTS)
        {
            /* the answer can still be the previous playback; it makes the driver send its events */
            LinuxDvbAskVideoInfo();
            videoInfoPhase = VIDEO_INFO_HOLD;
            videoInfoProgress = 0;
        }
        return false;
    }

    if (videoInfoProgress < VIDEO_INFO_SETTLE_PTS)
    {
        return false;
    }

    LinuxDvbAskVideoInfo();
    videoInfoProgress = 0;
    if (!videoInfoNoSize)
    {
        /* FFmpeg knows the picture: only the progressive flag was missing */
        videoInfoPhase = VIDEO_INFO_DONE;
        if (videoInfo.progressive != -1 || videoInfoAsked.progressive == -1)
        {
            return false;
        }
        videoInfoReported = true;
        return true;
    }
    if ((videoInfo.width <= 0 || videoInfo.height <= 0) &&
        (videoInfoAsked.width <= 0 || videoInfoAsked.height <= 0))
    {
        if (++videoInfoRetries < VIDEO_INFO_MAX_RETRIES)
        {
            return false;
        }
        linuxdvb_printf(10, "video info: the decoder reports no picture size\n");
        videoInfoPhase = VIDEO_INFO_DONE;
        return false;
    }

    videoInfoPhase = VIDEO_INFO_DONE;
    videoInfoReported = true;
    return true;
}

/*
 * With -b the play thread only fills the write buffer, the buffering thread
 * writes to the decoder. The Vu+ (Broadcom) driver sleeps in its poll for
 * about 200 ms while the decoder buffer is full, also with a timeout of 0:
 * the poll for a video event with every frame held the play thread to about
 * five frames a second as long as the decoder was full, and the write buffer
 * ran empty instead of filling up. So with -b a thread of its own polls for
 * the video events while it plays: every VIDEO_EVENT_CHECK_MS, and at once
 * again after an event. It reads and reports them as Write() does, also
 * after the file has been read to the end. It polls a dup() of videofd and
 * closes that copy itself, after its last poll: the number of a closed
 * videofd may belong to another file by then. What follows the poll runs
 * under eventThreadMutex, and only while the thread is not stopped: videofd
 * and the context are valid there. The thread frees its state itself.
 * Before the video decoder is stopped, LinuxDvbEventThreadEnd() ends the
 * thread and waits up to VIDEO_EVENT_END_MS for it: the stop is asked for
 * before every poll, and a stop ends the wait between two polls at once.
 * A poll that sleeps longer in the driver (up to 5 s when a pause comes
 * meanwhile) is not waited for; the video device is then left open.
 */
#ifndef VIDEO_EVENT_CHECK_MS
#define VIDEO_EVENT_CHECK_MS 200
#endif
/* longer than a poll that sleeps in the driver while the decoder is full */
#ifndef VIDEO_EVENT_END_MS
#define VIDEO_EVENT_END_MS 500
#endif
typedef struct
{
    int fd;
    bool stop;
    Context_t *context;
} VideoEventThread_t;
static pthread_mutex_t eventThreadMutex = PTHREAD_MUTEX_INITIALIZER;
/* on CLOCK_MONOTONIC, see LinuxDvbEventThreadInit() */
static pthread_cond_t eventThreadCond;
static pthread_once_t eventThreadOnce = PTHREAD_ONCE_INIT;
static VideoEventThread_t *eventThreadState;
static bool eventThreadPaused;
/* no thread could be started for this open: Write() polls itself */
static bool eventThreadFailed;
/* the decoder is stopped: no thread is started until the close */
static bool eventThreadEnded;
/* threads that have not ended yet, also one a stop did not wait for */
static int eventThreadsRunning;
/* read without eventThreadMutex under videoInfoMutex (lock order) */
static volatile bool eventThread;

static void LinuxDvbEventThreadCondInit(void)
{
    pthread_condattr_t attr;

    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&eventThreadCond, &attr);
    pthread_condattr_destroy(&attr);
}

/* The timed waits of the thread and of its end do not follow a clock that
 * is set while they run. Called before every use of eventThreadCond. */
static void LinuxDvbEventThreadInit(void)
{
    pthread_once(&eventThreadOnce, LinuxDvbEventThreadCondInit);
}

static void LinuxDvbEventThreadDeadline(struct timespec *until, long ms)
{
    clock_gettime(CLOCK_MONOTONIC, until);
    until->tv_sec += ms / 1000;
    until->tv_nsec += (ms % 1000) * 1000000L;
    if (until->tv_nsec >= 1000000000L)
    {
        until->tv_sec++;
        until->tv_nsec -= 1000000000L;
    }
}

/* One video event, read and reported as Write() does it; called by the
 * event thread under eventThreadMutex. Returns true when one was read. */
static bool LinuxDvbTakeVideoEvent(Context_t *context)
{
    bool progressive = false, values = false, report = false, read, noSize;
    struct DVBApiVideoInfo_s known, now;

    pthread_mutex_lock(&videoInfoMutex);
    known = videoInfo;
    read = LinuxDvbReadVideoEvent(&progressive, &values);
    now = videoInfo;
    noSize = videoInfoNoSize;
    if (!noSize && progressive)
    {
        /* the flag a known picture was waiting for, or a new one */
        videoInfoWanted = false;
        report = true;
    }
    else if (videoInfoWanted)
    {
        report = LinuxDvbUpdateVideoInfo(memcmp(&known, &now, sizeof(known)) != 0, NULL);
    }
    pthread_mutex_unlock(&videoInfoMutex);

    if (report)
    {
        context->manager->video->Command(context, MANAGER_UPDATED_TRACK_INFO, NULL);
    }
    if (values)
    {
        LinuxDvbSendVideoEvent(&now);
    }
    return read;
}

static void *LinuxDvbEventThread(void *arg)
{
    VideoEventThread_t *state = (VideoEventThread_t *)arg;
    bool again = false;

    pthread_mutex_lock(&eventThreadMutex);
    while (!state->stop)
    {
        bool pending;

        if (eventThreadPaused)
        {
            /* nothing is decoded in a pause: no poll, no wake-up */
            pthread_cond_wait(&eventThreadCond, &eventThreadMutex);
            continue;
        }
        if (!again)
        {
            /* the wait between two polls, ended by a stop or a pause */
            struct timespec until;
            int waited = 0;

            LinuxDvbEventThreadDeadline(&until, VIDEO_EVENT_CHECK_MS);
            while (!state->stop && !eventThreadPaused && !waited)
                waited = pthread_cond_timedwait(&eventThreadCond, &eventThreadMutex, &until);
            if (state->stop || eventThreadPaused)
                continue;
        }
        /* not stopped right before the poll; a stop that comes during it
         * waits for its end, see LinuxDvbEventThreadEnd() */
        pthread_mutex_unlock(&eventThreadMutex);
        pending = LinuxDvbVideoEventPending(state->fd);
        pthread_mutex_lock(&eventThreadMutex);
        again = pending && !state->stop && LinuxDvbTakeVideoEvent(state->context);
    }
    pthread_mutex_unlock(&eventThreadMutex);
    /* closed before the thread counts as ended: no poll runs on it now */
    close(state->fd);
    free(state);
    pthread_mutex_lock(&eventThreadMutex);
    eventThreadsRunning--;
    pthread_cond_broadcast(&eventThreadCond);
    pthread_mutex_unlock(&eventThreadMutex);
    return NULL;
}

/* With -b: true when the event thread polls for the video events; started
 * here, by the first video frame after the open. */
static bool LinuxDvbEventThreadPolls(Context_t *context)
{
    bool polls;

    if (!isBufferedOutput)
        return false;
    /* running: no wait for the mutex, which the thread holds while it reports */
    if (eventThread)
        return true;
    LinuxDvbEventThreadInit();
    pthread_mutex_lock(&eventThreadMutex);
    if (!eventThreadState && !eventThreadFailed && !eventThreadEnded && videofd >= 0)
    {
        VideoEventThread_t *state = calloc(1, sizeof(*state));
        pthread_attr_t attr;
        pthread_t thread;

        if (state)
        {
            state->context = context;
            state->fd = dup(videofd);
        }
        if (state && state->fd >= 0 && !pthread_attr_init(&attr))
        {
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (!Ext3ThreadCreate(&thread, &attr, LinuxDvbEventThread, state))
            {
                eventThreadState = state;
                eventThreadsRunning++;
            }
            pthread_attr_destroy(&attr);
        }
        if (!eventThreadState)
        {
            linuxdvb_err("no video event thread (%s): the play thread polls\n", strerror(errno));
            if (state && state->fd >= 0)
                close(state->fd);
            free(state);
            eventThreadFailed = true;
        }
        eventThread = eventThreadState != NULL;
    }
    polls = eventThreadState != NULL;
    pthread_mutex_unlock(&eventThreadMutex);
    return polls;
}

/* A pause or stop of the video decoder ends the polls until it plays again. */
static void LinuxDvbEventThreadPause(bool paused)
{
    LinuxDvbEventThreadInit();
    pthread_mutex_lock(&eventThreadMutex);
    eventThreadPaused = paused;
    pthread_cond_broadcast(&eventThreadCond);
    pthread_mutex_unlock(&eventThreadMutex);
}

/*
 * Before the video decoder is stopped: the thread ends, and this waits up to
 * VIDEO_EVENT_END_MS for it, so that no poll of it is in the driver when the
 * decoder is stopped and its device closed. Until the close no thread is
 * started again, and with -b neither Write() nor a position request polls,
 * as while the thread ran. Returns false when a thread has not ended: then
 * its copy of videofd is still open, and the device is not closed either.
 */
static bool LinuxDvbEventThreadEnd(void)
{
    struct timespec until;
    int waited = 0;
    bool ended;

    LinuxDvbEventThreadInit();
    pthread_mutex_lock(&eventThreadMutex);
    if (eventThreadState)
    {
        eventThreadState->stop = true;
        eventThreadState = NULL;
    }
    eventThreadEnded = true;
    if (isBufferedOutput)
        eventThread = true;
    pthread_cond_broadcast(&eventThreadCond);
    if (eventThreadsRunning > 0)
    {
        LinuxDvbEventThreadDeadline(&until, VIDEO_EVENT_END_MS);
        while (eventThreadsRunning > 0 && !waited)
            waited = pthread_cond_timedwait(&eventThreadCond, &eventThreadMutex, &until);
    }
    ended = eventThreadsRunning == 0;
    pthread_mutex_unlock(&eventThreadMutex);
    if (!ended)
        linuxdvb_err("video event thread still in a poll of the driver after %d ms: "
                     "the video device is left open\n", VIDEO_EVENT_END_MS);
    return ended;
}

/* The video device is closed: the next open starts a new thread. */
static void LinuxDvbEventThreadStop(void)
{
    LinuxDvbEventThreadInit();
    pthread_mutex_lock(&eventThreadMutex);
    if (eventThreadState)
    {
        eventThreadState->stop = true;
        eventThreadState = NULL;
        pthread_cond_broadcast(&eventThreadCond);
    }
    eventThread = false;
    eventThreadFailed = false;
    eventThreadPaused = false;
    eventThreadEnded = false;
    pthread_mutex_unlock(&eventThreadMutex);
}

/*
 * The stop before the exit of a fallback of the stop signals in
 * main/exteplayer.c (a second signal, or a stop after a signal that takes
 * longer than STOP_SIGNAL_TIMEOUT): the process ends with _exit() right after
 * it. The devices still open would be released by the end of the process,
 * with their decoders running; on Broadcom boxes that path of the driver has
 * crashed the kernel (a kill -9 during playback, an enigma2 ended by the OOM
 * killer). So what LinuxDvbStop() and LinuxDvbClose() would do is done here,
 * as far as it goes without waiting for a thread of the player:
 *  - LinuxDVBmutex is only tried, every LINUXDVB_FALLBACK_RETRY_MS up to a
 *    deadline per device; a device whose lock another thread keeps (a stop
 *    that hangs in the driver) is left to the end of the process, as before;
 *  - a device closed already (fd -1) is not touched; one that LinuxDvbStop()
 *    has left open (a thread still in the driver) is stopped, not closed;
 *  - the video device only after the event thread has ended, as in
 *    LinuxDvbStop(); while it still polls, the device is left alone;
 *  - the close is a dup2() of /dev/null onto the number: the device is
 *    released, and a thread that uses the number afterwards (a write of the
 *    play or buffering thread, a position request) reaches /dev/null, never
 *    a file opened meanwhile under the same number. The fd is set to -1
 *    under the lock: no close follows.
 * The work runs in a thread of its own; LinuxDvbFallbackStop() waits for it
 * at most LINUXDVB_FALLBACK_STOP_MS, also when an ioctl of it does not return.
 */
#ifndef LINUXDVB_FALLBACK_STOP_MS
#define LINUXDVB_FALLBACK_STOP_MS 1000
#endif
#define LINUXDVB_FALLBACK_RETRY_MS 10
/* deadlines of the lock from the start of the work: the audio device first,
 * the video device after the end of the event thread (VIDEO_EVENT_END_MS) */
#define LINUXDVB_FALLBACK_AUDIO_LOCK_MS 250
#define LINUXDVB_FALLBACK_VIDEO_LOCK_MS 700

static pthread_mutex_t fallbackMutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t fallbackCond;
static pthread_once_t fallbackOnce = PTHREAD_ONCE_INIT;
static bool fallbackStarted;
static int fallbackResult = -1;

static void LinuxDvbFallbackCondInit(void)
{
    pthread_condattr_t attr;

    pthread_condattr_init(&attr);
    pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    pthread_cond_init(&fallbackCond, &attr);
    pthread_condattr_destroy(&attr);
}

static bool LinuxDvbFallbackLock(const struct timespec *start, long deadline_ms)
{
    for (;;)
    {
        if (!pthread_mutex_trylock(&LinuxDVBmutex))
            return true;
        if (LinuxDvbElapsedMs(start) >= deadline_ms)
            return false;
        usleep(LINUXDVB_FALLBACK_RETRY_MS * 1000);
    }
}

/* The caller owns LinuxDVBmutex, *fd is open. */
static bool LinuxDvbFallbackRelease(int *fd, bool leftOpen)
{
    int devnull;

    if (leftOpen)
        return false;
    devnull = open("/dev/null", O_RDWR | O_CLOEXEC);
    if (devnull < 0)
        return false;
    if (dup2(devnull, *fd) < 0)
    {
        close(devnull);
        return false;
    }
    close(devnull);
    *fd = -1;
    return true;
}

static int LinuxDvbFallbackWork(void)
{
    struct timespec start;
    int found = 0, skipped = 0;
    bool videoOpen = false;

    clock_gettime(CLOCK_MONOTONIC, &start);

    if (LinuxDvbFallbackLock(&start, LINUXDVB_FALLBACK_AUDIO_LOCK_MS))
    {
        if (audiofd != -1)
        {
            found++;
            LinuxDvbStopAudioLocked();
            if (!LinuxDvbFallbackRelease(&audiofd, audioLeftOpen))
                skipped++;
        }
        releaseLinuxDVBMutex();
    }
    else
        skipped++;

    if (LinuxDvbFallbackLock(&start, LINUXDVB_FALLBACK_VIDEO_LOCK_MS))
    {
        videoOpen = videofd != -1;
        releaseLinuxDVBMutex();
    }
    else
        skipped++;
    if (videoOpen)
    {
        found++;
        if (!LinuxDvbEventThreadEnd())
            skipped++;
        else if (LinuxDvbFallbackLock(&start, LINUXDVB_FALLBACK_VIDEO_LOCK_MS))
        {
            if (videofd != -1)
            {
                LinuxDvbStopVideoLocked();
                if (!LinuxDvbFallbackRelease(&videofd, videoLeftOpen))
                    skipped++;
            }
            releaseLinuxDVBMutex();
        }
        else
            skipped++;
    }

    if (skipped)
        return LINUXDVB_FALLBACK_PARTIAL;
    return found ? LINUXDVB_FALLBACK_DONE : LINUXDVB_FALLBACK_NOTHING;
}

static void *LinuxDvbFallbackThread(void *arg)
{
    int result = LinuxDvbFallbackWork();

    (void)arg;
    pthread_mutex_lock(&fallbackMutex);
    fallbackResult = result;
    pthread_cond_broadcast(&fallbackCond);
    pthread_mutex_unlock(&fallbackMutex);
    return NULL;
}

/* Returns one of LINUXDVB_FALLBACK_*; the process is expected to end after
 * it (the devices are not usable any more). */
int LinuxDvbFallbackStop(void)
{
    struct timespec until;
    int waited = 0, result;

    pthread_once(&fallbackOnce, LinuxDvbFallbackCondInit);
    pthread_mutex_lock(&fallbackMutex);
    if (!fallbackStarted)
    {
        pthread_attr_t attr;
        pthread_t thread;

        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        fallbackStarted = !Ext3ThreadCreate(&thread, &attr, LinuxDvbFallbackThread, NULL);
        pthread_attr_destroy(&attr);
        if (!fallbackStarted)
        {
            pthread_mutex_unlock(&fallbackMutex);
            return LINUXDVB_FALLBACK_NOT_STARTED;
        }
    }
    LinuxDvbEventThreadDeadline(&until, LINUXDVB_FALLBACK_STOP_MS);
    while (fallbackResult < 0 && !waited)
        waited = pthread_cond_timedwait(&fallbackCond, &fallbackMutex, &until);
    result = fallbackResult < 0 ? LINUXDVB_FALLBACK_TIMEOUT : fallbackResult;
    pthread_mutex_unlock(&fallbackMutex);
    return result;
}

/*
 * A position request: for a track without a picture size or progressive flag
 * the video events are read and the periods go on, also when no more data is
 * written.
 */
static void LinuxDvbVideoInfoPoll(Context_t *context, unsigned long long pts)
{
    bool progressive = false, values = false, report = false, event = false;
    struct DVBApiVideoInfo_s known, now;
    int i;

    pthread_mutex_lock(&videoInfoMutex);
    if (!videoInfoWanted || videoInfoPhase == VIDEO_INFO_DONE)
    {
        pthread_mutex_unlock(&videoInfoMutex);
        return;
    }
    known = videoInfo;
    /* with -b the event thread reads them: no poll that may sleep in the driver here */
    for (i = 0; i < 8 && !eventThread && LinuxDvbVideoEventPending(videofd) &&
                LinuxDvbReadVideoEvent(&progressive, &values); i++)
    {
    }
    now = videoInfo;
    event = memcmp(&known, &now, sizeof(known)) != 0;
    if (!videoInfoNoSize && progressive)
    {
        /* the event has brought the flag a known picture was waiting for */
        videoInfoWanted = false;
        report = true;
    }
    else
    {
        report = LinuxDvbUpdateVideoInfo(event, &pts);
    }
    pthread_mutex_unlock(&videoInfoMutex);

    if (report)
    {
        context->manager->video->Command(context, MANAGER_UPDATED_TRACK_INFO, NULL);
    }
    if (values)
    {
        LinuxDvbSendVideoEvent(&now);
    }
}

/* Where the play thread spends its time, for the status line of the log: the
 * device of a running write (0 none, LINUXDVB_DIAG_VIDEO/_AUDIO) and since
 * when, and the ms spent writing per device in all (they wrap). 32 bit
 * values, written by the play thread only. */
static volatile int32_t diagWriteDev;
static volatile uint32_t diagWriteStartMs;
static volatile uint32_t diagWriteTotalMs[3];

static uint32_t DiagNowMs(void)
{
    struct timespec now;

    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
}

static void DiagWriteBegin(int dev)
{
    diagWriteStartMs = DiagNowMs();
    __atomic_store_n(&diagWriteDev, dev, __ATOMIC_RELEASE);
}

static void DiagWriteEnd(void)
{
    int dev = __atomic_load_n(&diagWriteDev, __ATOMIC_ACQUIRE);

    if (dev > 0 && dev < 3)
        diagWriteTotalMs[dev] += DiagNowMs() - diagWriteStartMs;
    __atomic_store_n(&diagWriteDev, 0, __ATOMIC_RELEASE);
}

void LinuxDvbDiag(LinuxDvbDiag_t *diag)
{
    unsigned long long int pts;

    /* The lead limit asks for every packet read, and the reader runs far ahead of real time at the start: 1600
     * ioctls a second, every one a status query of the decoder with a line in the kernel log, on the driver lock the
     * UI needs too. The clocks of the last 100 ms are good enough for a lead of seconds. */
    static int64_t cachedVideoPts = -1, cachedAudioPts = -1;
    static uint32_t cachedAtMs;
    static int cachedValid;
    uint32_t nowMs = DiagNowMs();

    if (!cachedValid || (uint32_t)(nowMs - cachedAtMs) >= 100)
    {
        cachedVideoPts = cachedAudioPts = -1;
        /* the raw decoder clocks, without the bounds of LinuxDvbPts() */
        if (videofd >= 0 && videoPtsWritten && LinuxDvbVideoPtsDue() && !LinuxDvbVideoClock(&pts))
        {
            cachedVideoPts = (int64_t)pts;
            if (pts != 0)
                videoPtsSeen = 1;
        }
        if (audiofd >= 0 && audioDataWritten && !LinuxDvbAudioClock(&pts))
            cachedAudioPts = (int64_t)pts;
        cachedAtMs = nowMs;
        cachedValid = 1;
    }
    diag->videoPts = videoPtsWritten ? cachedVideoPts : -1;
    diag->audioPts = audioDataWritten ? cachedAudioPts : -1;
    /* audio only after a seek: compared with source PTS (lead_limit.c) */
    if (videofd < 0 && !BcmAoRunning() && diag->audioPts >= 0 && (audioJoined || audioClockBase > 0))
        diag->audioPts = (int64_t)AudioJoinClock((unsigned long long)diag->audioPts +
                                                 (audioClockBase > 0 ? audioClockBase : 0));
    diag->writeDev = __atomic_load_n(&diagWriteDev, __ATOMIC_ACQUIRE);
    diag->writeMs = diag->writeDev ? (int64_t)(uint32_t)(DiagNowMs() - diagWriteStartMs) : 0;
    diag->writeTotalMs[0] = diagWriteTotalMs[LINUXDVB_DIAG_VIDEO];
    diag->writeTotalMs[1] = diagWriteTotalMs[LINUXDVB_DIAG_AUDIO];
}

static int Write(void  *_context, void *_out)
{
    Context_t          *context  = (Context_t  *) _context;
    AudioVideoOut_t    *out      = (AudioVideoOut_t*) _out;
    int32_t            ret       = cERR_LINUXDVB_NO_ERROR;
    int32_t            res       = 0;
    uint8_t            video     = 0;
    uint8_t            audio     = 0;
    Writer_t           *writer   = NULL;
    WriterAVCallData_t call;

    if (out == NULL)
    {
       linuxdvb_err("null pointer passed\n");
       return cERR_LINUXDVB_ERROR;
    }

    video = !strcmp("video", out->type);
    audio = !strcmp("audio", out->type);

    LinuxDvbAudioStartIfDeferred();
    LinuxDvbAudioReannounceIfDue();
    LinuxDvbVideoKickIfDue();

    linuxdvb_printf(20, "DataLength=%u PrivateLength=%u Pts=%"PRIu64" FrameRate=%d\n",
                                                    out->len, out->extralen, out->pts, out->frameRate);
    linuxdvb_printf(20, "v%d a%d\n", video, audio);

    if (video)
    {
        char *Encoding = NULL;
        context->manager->video->Command(context, MANAGER_GETENCODING, &Encoding);

        linuxdvb_printf(20, "Encoding = %s\n", Encoding);

        writer = getWriter(Encoding);

        if (writer == NULL)
        {
            linuxdvb_printf(20, "searching default writer ... %s\n", Encoding);
            writer = getDefaultVideoWriter();
        }

        if (writer == NULL)
        {
            linuxdvb_err("unknown video codec and no default writer %s\n",Encoding);
            ret = cERR_LINUXDVB_ERROR;
        }
        else
        {
            /* FFmpeg has no picture size: the decoder's values complete the track */
            bool complete = out->width == 0 || out->height == 0;
            bool progressive = false, values = false, report = false;
            struct DVBApiVideoInfo_s known, now;
            /* Before the mutex: the driver may sleep in its poll, see there.
             * With -b the event thread polls, see LinuxDvbEventThread(). */
            bool threadPolls = LinuxDvbEventThreadPolls(context);
            bool pending = !threadPolls && LinuxDvbVideoEventPending(videofd);

            pthread_mutex_lock(&videoInfoMutex);
            known = videoInfo;
            if (pending)
                LinuxDvbReadVideoEvent(&progressive, &values);
            now = videoInfo;
            /* a known picture still waits for the progressive flag */
            videoInfoNoSize = complete;
            videoInfoWanted = complete || videoInfo.progressive == -1;
            if (videoInfoWanted)
            {
                report = LinuxDvbUpdateVideoInfo(memcmp(&known, &now, sizeof(known)) != 0, NULL);
            }
            pthread_mutex_unlock(&videoInfoMutex);

            /*
             * A track without a picture size is reported once, after the
             * last event, also for a progressive event. A track with one is
             * reported for a progressive event, or once with the flag the
             * decoder shows when no event brings it.
             */
            if ((progressive && !complete) || report)
            {
                context->manager->video->Command(context, MANAGER_UPDATED_TRACK_INFO, NULL);
            }
            if (values)
            {
                LinuxDvbSendVideoEvent(&now);
            }

            call.fd           = videofd;
            call.data         = out->data;
            call.len          = out->len;
            call.Pts          = out->pts;
            call.Dts          = out->dts;
            call.private_data = out->extradata;
            call.private_size = out->extralen;
            call.FrameRate    = out->frameRate;
            call.FrameScale   = out->timeScale;
            call.Width        = out->width;
            call.Height       = out->height;
            call.InfoFlags    = out->infoFlags;
            call.Version      = 0;
            call.WriteV       = isBufferedOutput ? BufferingWriteV : writev_with_retry;

            if (writer->writeData)
            {
                DiagWriteBegin(LINUXDVB_DIAG_VIDEO);
                res = writer->writeData(&call);
                DiagWriteEnd();
            }

            if (res < 0)
            {
                linuxdvb_err("failed to write data %d - %d\n", res, errno);
                linuxdvb_err("%s\n", strerror(errno));
                ret = cERR_LINUXDVB_ERROR;
            }
            else
            {
                PosBoundWritten(&videoPosBound, out->pts);
                if (res > 0 && call.Pts != 0 && call.Pts != INVALID_PTS_VALUE)
                {
                    videoPtsWritten = 1;
                }
            }
        }

        free(Encoding);
    }
    else if (audio)
    {
        char *Encoding = NULL;
        context->manager->audio->Command(context, MANAGER_GETENCODING, &Encoding);

        linuxdvb_printf(20, "Encoding = %s\n", Encoding);

        writer = getWriter(Encoding);

        if (writer == NULL)
        {
            linuxdvb_printf(20, "searching default writer ... %s\n", Encoding);
            writer = getDefaultAudioWriter();
        }

        if (writer == NULL)
        {
            linuxdvb_err("unknown audio codec %s and no default writer\n",Encoding);
            ret = cERR_LINUXDVB_ERROR;
        }
        else
        {
            call.fd             = audiofd;
            call.data           = out->data;
            call.len            = out->len;
            call.Pts            = out->pts;
            call.Dts            = out->dts;
            call.private_data   = out->extradata;
            call.private_size   = out->extralen;
            call.FrameRate      = out->frameRate;
            call.FrameScale     = out->timeScale;
            call.InfoFlags      = out->infoFlags;
            call.Version        = 0;
            call.WriteV         = isBufferedOutput ? BufferingWriteV : writev_with_retry;

            if (videofd < 0 && AUDIOTYPE_RAW == writer->caps->dvbStreamType)
                call.Pts = AudioJoinWrite(call.Pts);

            if (dts_hd_pending && AUDIOTYPE_DTS == writer->caps->dvbStreamType)
                LinuxDvbDtsHdStart(context, out->data, out->len);

            if (writer->writeData)
            {
                DiagWriteBegin(LINUXDVB_DIAG_AUDIO);
                res = writer->writeData(&call);
                DiagWriteEnd();
            }

            if (res >= 0)
            {
                PosBoundWritten(&audioPosBound, out->pts);
                audioDataWritten = 1;
                lastAudioWriter = writer;
            }

            if (res >= 0 && AUDIOTYPE_AC3_PLUS == writer->caps->dvbStreamType)
            {
                __sync_bool_compare_and_swap(&eac3Restart, 1, 2);
            }

            if (res < 0)
            {
                linuxdvb_err("failed to write data %d - %d\n", res, errno);
                linuxdvb_err("%s\n", strerror(errno));
                ret = cERR_LINUXDVB_ERROR;
            }
        }

        free(Encoding);
    }

    if (audio && timing_after_switch)
    {
        LinuxDvbTiming("first-selected-audio");
        timing_after_switch = 0;
    }
    return ret;
}

/* Every command arrives once per type ("video", "audio"): reset the writer
 * of that type only. */
static int reset(Context_t  *context, char *type)
{
    int ret = cERR_LINUXDVB_NO_ERROR;
    Writer_t*   writer;
    char * Encoding = NULL;
    uint8_t video = !strcmp("video", type);

    if (video)
        context->manager->video->Command(context, MANAGER_GETENCODING, &Encoding);
    else
        context->manager->audio->Command(context, MANAGER_GETENCODING, &Encoding);

    writer = getWriter(Encoding);

    if (writer == NULL)
    {
        linuxdvb_err("unknown %s codec %s\n", video ? "video" : "audio", Encoding);
        ret = cERR_LINUXDVB_ERROR;
    } else
    {
        if (writer->reset)
            writer->reset();
    }

    free(Encoding);

    if (isBufferedOutput)
        LinuxDvbBuffFlush(context);

    return ret;
}

static int Command(void  *_context, OutputCmd_t command, void * argument) {
    Context_t* context = (Context_t*) _context;
    int ret = cERR_LINUXDVB_NO_ERROR;

    linuxdvb_printf(50, "Command %d\n", command);

    switch(command) {
    case OUTPUT_OPEN: {
        ret = LinuxDvbOpen(context, (char*)argument);
        break;
    }
    case OUTPUT_CLOSE: {
        ret = LinuxDvbClose(context, (char*)argument);
        if (!strcmp("audio", (char*)argument))
            AudioJoinReset();
        reset(context, (char*)argument);
        PosBoundReset((char*)argument);
        sCURRENT_PTS = 0;
        videoPtsWritten = 0;
        videoPtsSeen = 0;
        audioDataWritten = 0;
        break;
    }
    case OUTPUT_PLAY: {	// 4
        if (!strcmp("audio", (char*)argument))
            AudioJoinReset();
        PosBoundStart((char*)argument);
        sCURRENT_PTS = 0;
        videoPtsWritten = 0;
        videoPtsSeen = 0;
        audioDataWritten = 0;
        ret = LinuxDvbPlay(context, (char*)argument);
        if (!strcmp("video", (char*)argument))
            LinuxDvbEventThreadPause(false);
        break;
    }
    case OUTPUT_STOP: {
        reset(context, (char*)argument);
        ret = LinuxDvbStop(context, (char*)argument);
        if (!strcmp("video", (char*)argument))
            LinuxDvbEventThreadPause(true);
        PosBoundReset((char*)argument);
        sCURRENT_PTS = 0;
        videoPtsWritten = 0;
        videoPtsSeen = 0;
        audioDataWritten = 0;
        break;
    }
    case OUTPUT_FLUSH: {
        ret = LinuxDvbFlush(context, (char*)argument);
        reset(context, (char*)argument);
        PosBoundReset((char*)argument);
        sCURRENT_PTS = 0;
        videoPtsWritten = 0;
        videoPtsSeen = 0;
        audioDataWritten = 0;
        break;
    }
    case OUTPUT_PAUSE: {
        ret = LinuxDvbPause(context, (char*)argument);
        if (!strcmp("video", (char*)argument))
            LinuxDvbEventThreadPause(true);
        break;
    }
    case OUTPUT_CONTINUE: {
        ret = LinuxDvbContinue(context, (char*)argument);
        if (!strcmp("video", (char*)argument))
            LinuxDvbEventThreadPause(false);
        break;
    }
    case OUTPUT_AVSYNC: {
        ret = LinuxDvbAVSync(context, (char*)argument);
        break;
    }
    case OUTPUT_FASTFORWARD: {
        /* smooth fast forward (playback.c): Speed while isForwarding, else off */
        int speed = context->playback->isForwarding && context->playback->Speed > 1 ? context->playback->Speed : 0;
        getLinuxDVBMutex();
        if (!strcmp("video", (char*)argument) && videofd != -1)
        {
            if (ioctl(videofd, VIDEO_SLOWMOTION, 0) == -1)
                linuxdvb_err("VIDEO_SLOWMOTION: ERROR %d, %s\n", errno, strerror(errno));
            if (ioctl(videofd, VIDEO_FAST_FORWARD, speed) == -1)
            {
                linuxdvb_err("VIDEO_FAST_FORWARD: ERROR %d, %s\n", errno, strerror(errno));
                ret = cERR_LINUXDVB_ERROR;
            }
            if (ioctl(videofd, VIDEO_CONTINUE, 0) == -1)
                linuxdvb_err("VIDEO_CONTINUE: ERROR %d, %s\n", errno, strerror(errno));
            LinuxDvbVideoClockReset();
        }
        /* what is queued would play on at its own pace */
        else if (!strcmp("audio", (char*)argument) && audiofd != -1 && speed)
        {
            if (ioctl(audiofd, AUDIO_CLEAR_BUFFER, 0) == -1)
                linuxdvb_err("AUDIO_CLEAR_BUFFER: ERROR %d, %s\n", errno, strerror(errno));
        }
        releaseLinuxDVBMutex();
        break;
    }
    case OUTPUT_CLEAR: {
        if (videofd < 0 && !strcmp("audio", (char*)argument))
        {
            char *encoding = NULL;
            context->manager->audio->Command(context, MANAGER_GETENCODING, &encoding);
            Writer_t *writer = encoding ? getWriter(encoding) : NULL;
            bool join = writer && AUDIOTYPE_RAW == writer->caps->dvbStreamType && audioDataWritten;
            free(encoding);
            if (join)
            {
                /* see audioShift: the decoder is left alone */
                pthread_mutex_lock(&posBoundMutex);
                audioJoin = true;
                linuxdvb_err("seek: requested, the decoder is not cleared\n");
                pthread_mutex_unlock(&posBoundMutex);
                break;
            }
        }
        reset(context, (char*)argument);
        ret = LinuxDvbClear(context, (char*)argument);
        reset(context, (char*)argument);
        PosBoundReset((char*)argument);
        sCURRENT_PTS = 0;
        videoPtsWritten = 0;
        videoPtsSeen = 0;
        audioDataWritten = 0;
        break;
    }
    case OUTPUT_PTS: {
        unsigned long long int pts = 0;
        ret = LinuxDvbPts(context, &pts);
        *((unsigned long long int*)argument) = (unsigned long long int)pts;
        break;
    }
    case OUTPUT_SWITCH: {
        /* a switch is the restart the DD+ start was waiting for */
        if (!strcmp("audio", (char*)argument))
            eac3Restart = 0;
        ret = LinuxDvbSwitch(context, (char*)argument);
        /* the decoder starts again with the data written after the switch */
        PosBoundRestart((char*)argument);
        break;
    }
    case OUTPUT_SLOWMOTION: {
        ret = LinuxDvbSlowMotion(context, (char*)argument);
        LinuxDvbVideoClockReset();
        return ret;
    }
    case OUTPUT_AUDIOMUTE: {
        return LinuxDvbAudioMute(context, (char*)argument);
    }
    case OUTPUT_GET_FRAME_COUNT: {
        unsigned long long int frameCount = 0;
        ret = LinuxDvbGetFrameCount(context, &frameCount);
        *((unsigned long long int*)argument) = (unsigned long long int)frameCount;
        break;
    }
    case OUTPUT_GET_PROGRESSIVE: {
        int progressive;
        ret = cERR_LINUXDVB_NO_ERROR;
        pthread_mutex_lock(&videoInfoMutex);
        progressive = videoInfo.progressive;
        /* no event brought it: the flag the decoder showed once it had settled */
        if (progressive == -1 && videoInfoReported)
            progressive = videoInfoAsked.progressive;
        pthread_mutex_unlock(&videoInfoMutex);
        *((int*)argument) = progressive;
        break;
    }
    case OUTPUT_GET_VIDEO_INFO: {
        TrackDescription_t *track = (TrackDescription_t*)argument;
        ret = cERR_LINUXDVB_NO_ERROR;
        pthread_mutex_lock(&videoInfoMutex);
        if ((track->width <= 0 || track->height <= 0) && videoInfoReported)
        {
            /* FFmpeg did not see a picture: its frame rate is a guess too */
            if (videoInfo.width > 0 && videoInfo.height > 0)
            {
                track->width  = videoInfo.width;
                track->height = videoInfo.height;
            }
            else if (videoInfoAsked.width > 0 && videoInfoAsked.height > 0)
            {
                track->width  = videoInfoAsked.width;
                track->height = videoInfoAsked.height;
            }
            if (videoInfo.frame_rate > 0)
                track->frame_rate = videoInfo.frame_rate;
            else if (videoInfoAsked.frame_rate > 0)
                track->frame_rate = videoInfoAsked.frame_rate;
            if (track->progressive == -1)
                track->progressive = videoInfoAsked.progressive;
        }
        pthread_mutex_unlock(&videoInfoMutex);
        break;
    }
    case OUTPUT_SET_BUFFER_SIZE: {
        ret = cERR_LINUXDVB_ERROR;
        if (!isBufferedOutput)
        {
            uint32_t bufferSize = *((uint32_t*)argument);
            ret = cERR_LINUXDVB_NO_ERROR;
            if (bufferSize > 0)
            {
                LinuxDvbBuffSetSize(bufferSize);
                isBufferedOutput = true;
            }
        }
        break;
    }
    case OUTPUT_GET_BUFFER_SIZE: {
        ret = cERR_LINUXDVB_NO_ERROR;
        *((uint32_t*)argument) = LinuxDvbBuffGetSize();
        break;
    }
    case OUTPUT_AUDIO_CHANNEL: {
        int channel = *((int*)argument);
        if (channel < OUTPUT_AUDIO_CHANNEL_LEFT || channel > OUTPUT_AUDIO_CHANNEL_RIGHT)
        {
            ret = cERR_LINUXDVB_ERROR;
            break;
        }
        getLinuxDVBMutex();
        /* kept also when the driver refuses it: the decoder starts try again */
        audioChannel = channel;
        /* before the audio device is open the start of the decoder sets it */
        ret = audiofd != -1 ? LinuxDvbSetAudioChannel(channel) : cERR_LINUXDVB_NO_ERROR;
        releaseLinuxDVBMutex();
        break;
    }
    default:
        linuxdvb_err("ContainerCmd %d not supported!\n", command);
        ret = cERR_LINUXDVB_ERROR;
        break;
    }

    linuxdvb_printf(50, "exiting with value %d\n", ret);

    switch(command) {
    case OUTPUT_OPEN:
    case OUTPUT_CLOSE:
    case OUTPUT_PLAY:
    case OUTPUT_STOP:
    case OUTPUT_FLUSH:
    case OUTPUT_PAUSE:
    case OUTPUT_CONTINUE:
    case OUTPUT_CLEAR:
    case OUTPUT_SWITCH:
        LinuxDvbVideoClockReset();
        break;
    default:
        break;
    }

    return ret;
}

static char *LinuxDvbCapabilities[] = { "audio", "video", NULL };

struct Output_s LinuxDvbOutput = {
    "LinuxDvb",
    &Command,
    &Write,
    LinuxDvbCapabilities
};