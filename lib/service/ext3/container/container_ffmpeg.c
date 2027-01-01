/*
 * Container handling for all stream's handled by ffmpeg
 * konfetti 2010; based on code from crow
 *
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

 /* Support Large File */
#define _FILE_OFFSET_BITS 64

/* ***************************** */
/* Includes                      */
/* ***************************** */
#include "debug.h"

#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <fcntl.h>
#include <unistd.h>
#include <memory.h>
#include <string.h>

#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/poll.h>
#include <pthread.h>
#include <sys/prctl.h>
#include <stdint.h>
#include <ctype.h>

#include <libavutil/avutil.h>
#include <libavutil/time.h>
#include <libavformat/avformat.h>
#include <libswresample/swresample.h>
#include <libavutil/opt.h>
#include <libavutil/avstring.h>
#include <libavutil/bprint.h>
//#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(59, 0, 100)
#include <libavcodec/bsf.h>
#include <libavcodec/avcodec.h>
//#endif
#include <libavutil/pixdesc.h>
#if LIBAVCODEC_VERSION_MAJOR >= 59
#include <libavutil/dovi_meta.h>
#include <libavutil/mastering_display_metadata.h>
#include <math.h>
#endif

#include <ffmpeg/mpeg4audio.h>

#include "common.h"
#include "misc.h"
#include "hisi_ao.h"
#include "bcm_ao.h"
#include "hisi_avplay.h"
#include "debug.h"
#include "aac.h"
#include "pcm.h"
#include "pcm_export.h"
#include "pts_clock.h"
#include "ffmpeg_metadata.h"
#include "hevc_hdr.h"

/* ***************************** */
/* Macros/Constants              */
/* ***************************** */

#define HAVE_CH_LAYOUT (LIBAVUTIL_VERSION_INT >= AV_VERSION_INT(59, 0, 100))

/* Some STB with old kernels have problem with default
 * read/write functions in ffmpeg which use open/read
 * due to this we set own which use fopen/fread from
 * std library.
 */
#define USE_CUSTOM_IO

/* Error Constants */
#define cERR_CONTAINER_FFMPEG_NO_ERROR        0
#define cERR_CONTAINER_FFMPEG_INIT           -1
#define cERR_CONTAINER_FFMPEG_NOT_SUPPORTED  -2
#define cERR_CONTAINER_FFMPEG_INVALID_FILE   -3
#define cERR_CONTAINER_FFMPEG_RUNNING        -4
#define cERR_CONTAINER_FFMPEG_NOMEM          -5
#define cERR_CONTAINER_FFMPEG_OPEN           -6
#define cERR_CONTAINER_FFMPEG_STREAM         -7
#define cERR_CONTAINER_FFMPEG_NULL           -8
#define cERR_CONTAINER_FFMPEG_ERR            -9
#define cERR_CONTAINER_FFMPEG_END_OF_FILE    -10

#define IPTV_AV_CONTEXT_MAX_NUM 2

#define DEFAULT_HTTP_USER_AGENT "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/150.0.0.0 Safari/537.36"
/* ***************************** */
/* Types                         */
/* ***************************** */
typedef enum {RTMP_NATIVE, RTMP_LIBRTMP, RTMP_NONE} eRTMPProtoImplType;

/* ***************************** */
/* Variables                     */
/* ***************************** */

static pthread_rwlock_t mutex = PTHREAD_RWLOCK_INITIALIZER;
static pthread_mutex_t seek_mutex = PTHREAD_MUTEX_INITIALIZER;
/* a track update of a list command that found the lock busy, done by the
 * play thread before its next read: update_tracks itself, set only there, so
 * the play thread does not link it (unit tests build the thread without it) */
typedef int32_t (*UpdateTracksFn)(Context_t *context, char *filename, int32_t initial, int32_t wait);
static UpdateTracksFn tracksUpdatePending = NULL;
static UpdateTracksFn lateAudioUpdate = NULL;
static UpdateTracksFn dashTracksUpdate = NULL;

static pthread_t PlayThread;
/* 1 from before pthread_create() of the play thread until the thread clears
 * it as its last statement. The stop waits for 0 and then closes and frees
 * what the thread used: the clear is a release store and every test of the
 * flag an acquire load, so whoever sees 0 also sees all the thread wrote
 * before (a plain int gives no such order on ARM and MIPS). */
static int32_t hasPlayThreadStarted = 0;

static inline int32_t PlayThreadRunning(void)
{
    return __atomic_load_n(&hasPlayThreadStarted, __ATOMIC_ACQUIRE);
}

static inline void PlayThreadSetRunning(int32_t running)
{
    __atomic_store_n(&hasPlayThreadStarted, running, __ATOMIC_RELEASE);
}

/* 1 while the play thread has read to the end and waits for the decoders to
 * play out what they have: the position stands then without a stall. */
static int32_t readAtEnd = 0;

static inline void ReadAtEndSet(int32_t atEnd)
{
    __atomic_store_n(&readAtEnd, atEnd, __ATOMIC_RELAXED);
}

int container_ffmpeg_read_at_end(void)
{
    return __atomic_load_n(&readAtEnd, __ATOMIC_RELAXED);
}

static AVFormatContext *avContextTab[IPTV_AV_CONTEXT_MAX_NUM] = {NULL, NULL};
static int32_t use_custom_io[IPTV_AV_CONTEXT_MAX_NUM] = {0, 0};
static AVDictionary *g_avio_opts = NULL;

static uint8_t isContainerRunning = 0;

/* latestPts belongs to the play thread (and to the open before it starts).
 * The position query and the seek of main() read latestPtsShared, which the
 * writer publishes after each change (latest_pts_publish): a 64-bit load or
 * store is two 32-bit ones on ARM and MIPS32, a plain read from the other
 * thread could take half of an old and half of a new PTS. A mutex, as a
 * lock-free 64-bit atomic is not there on MIPS32. */
static int64_t latestPts = 0;
static int64_t latestPtsShared = 0;
static pthread_mutex_t latestPtsMutex = PTHREAD_MUTEX_INITIALIZER;

static void latest_pts_publish(void)
{
    pthread_mutex_lock(&latestPtsMutex);
    latestPtsShared = latestPts;
    pthread_mutex_unlock(&latestPtsMutex);
}

static int64_t latest_pts_read(void)
{
    int64_t pts;
    pthread_mutex_lock(&latestPtsMutex);
    pts = latestPtsShared;
    pthread_mutex_unlock(&latestPtsMutex);
    return pts;
}

static int32_t restart_audio_resampling = 0;

static int64_t g_seek_target_seconds = 0;
static bool g_do_seek_target_seconds = false;

#ifdef HAVE_KEYFRAME_TRICK
/* DreamNextGen: after a seek audio starts with the first video keyframe: the
 * kernel syncs the audio to the clock the video sets, audio from before the
 * keyframe stays late by up to a GOP. Packets before the keyframe, and the
 * count to give up on streams that mark no keyframes. Other outputs wait for
 * the keyframe only after the seeks of the trick play. */
static bool seekWaitVideoKey = false;
static int64_t seekVideoKeyPts = INVALID_PTS_VALUE;
static int32_t seekVideoSkipped = 0;

/* Trick play: the decoder plays at its normal pace, it gets keyframes only.
 * Each one is a seek from the last one by speed times TRICK_STEP_90K, its PTS
 * are scaled by the speed from the start; backwards they are mirrored and
 * keep rising. Audio and subtitles are not fed. */
#define TRICK_STEP_90K 27000
static int32_t trickSpeed = 0;              /* >1 forwards, <0 backwards, 0 off */
static bool trickStep = false;              /* the seek to the next keyframe is due */
static int64_t trickAnchorPts = INVALID_PTS_VALUE;  /* stream PTS at the start */
static int64_t trickBasePts = INVALID_PTS_VALUE;    /* output PTS at the start */
static int64_t trickOutPts = INVALID_PTS_VALUE;     /* output PTS of the last keyframe */
static int64_t trickKeyPts = INVALID_PTS_VALUE;     /* stream PTS of the last keyframe */
static int64_t trickDueNs = 0;              /* the last keyframe is on screen then */
static int64_t trickStartNs = 0;
static int32_t trickMiss = 0;               /* the step is doubled so often (a GOP longer than it) */
static int32_t trickMissRun = 0;            /* seeks in a row that found no keyframe beyond the last one */
static int64_t trickReadOnPts = INVALID_PTS_VALUE;  /* forwards: keyframes before it are read over */
static int64_t trickKeyPos = -1;            /* byte position of the last keyframe */
static bool trickUseBytes = false;          /* MPEG-TS/PS: steps by bytes, see the seek */
/* The first keyframe after the start or a change of the speed is shown a
 * step after the picture on screen, however far it is (a GOP of 5 s at
 * speed 2 would stand 2.5 s; speed changes in quick succession none). */
static bool trickFirst = false;
/* Packets are taken only after a seek of the trick play: the one the play
 * thread had read before the start (up to the read-ahead of the decoder
 * buffers, a minute and more) is not a keyframe of the trick play. */
static bool trickSought = false;
/* A command waits for the container lock: the play thread, which drops
 * packet after packet while it winds, leaves it a gap. */
static int trickCmdWaiting = 0;
/* After the end the play thread reads nothing until the seek to the picture
 * on screen comes (or the trick play starts again): what it would read and
 * write from the last step on fills the decoder and holds up that seek. */
static bool trickHold = false;
static int64_t trickHoldNs = 0;
/* A progressive http(s) input whose server sends data from before the range
 * asked for (an Xtream catch-up server sends from the start of the minute
 * the range falls in): no step lands where it should. The first packet after
 * a step tells: see trick_landing(). Then the input is not wound any more. */
#define TRICK_FAKE_SHORT_US (10 * AV_TIME_BASE)
static bool trickHttp = false;              /* progressive http(s): the steps are checked */
static int64_t trickCheckUs = AV_NOPTS_VALUE;   /* the target of the step to check, from the start */
static int64_t trickCheckKeyUs = AV_NOPTS_VALUE; /* the keyframe it went from, none: not known */
/* The stream PTS of the keyframe at trickKeyPos (at the start: one before
 * the picture on screen, see read_key_find()) */
static int64_t trickKeyPosPts = INVALID_PTS_VALUE;
/* The video keyframes read while it plays, PTS and byte position: the first
 * step by bytes goes from the keyframe before the picture on screen, not
 * from a position at the mean rate (minutes off in a long recording with a
 * varying rate). Written by the play thread under the read lock, read under
 * the write lock. */
#define READ_KEY_MAX 256
static int64_t readKeyPts[READ_KEY_MAX];
static int64_t readKeyPos[READ_KEY_MAX];
static int readKeyCount = 0;
static int readKeyNext = 0;

static void read_key_add(int64_t pts, int64_t pos)
{
    readKeyPts[readKeyNext] = pts;
    readKeyPos[readKeyNext] = pos;
    readKeyNext = (readKeyNext + 1) % READ_KEY_MAX;
    if (readKeyCount < READ_KEY_MAX)
        readKeyCount++;
}

/* the last keyframe read at or before pts (at most 60 s before it), its
 * byte position; -1: none */
static int64_t read_key_find(int64_t pts, int64_t *keyPts)
{
    int64_t best = -1, bestDiff = 60 * 90000LL + 1;
    int i;
    for (i = 0; i < readKeyCount; i++)
    {
        int64_t diff = pts_clock_difference(pts, readKeyPts[i]);
        if (diff >= 0 && diff < bestDiff)
        {
            bestDiff = diff;
            best = readKeyPos[i];
            *keyPts = readKeyPts[i];
        }
    }
    return best;
}
static int64_t trickCheckStepUs = 0;        /* its length, signed */
static bool trickUnwindable = false;
/* Called when the input turns out not to be windable: main/exteplayer.c
 * sends EPLAYER3_EXTENDED again with "trick":0 (ServiceApp winds with jumps
 * from the next key press on). */
void (*ffmpeg_trick_lost_cb)(void) = NULL;
/* The keyframes written while winding, output PTS and stream PTS: the
 * position is the one on screen, not where the decoder clock runs on to
 * (a Vu+ decoder clock runs on after the last picture). */
#define TRICK_SHOWN_MAX 64
static pthread_mutex_t trickShownMutex = PTHREAD_MUTEX_INITIALIZER;
static int64_t trickShownOut[TRICK_SHOWN_MAX];
static int64_t trickShownKey[TRICK_SHOWN_MAX];
static int64_t trickShownPos[TRICK_SHOWN_MAX];
static int trickShownCount = 0;             /* entries, up to TRICK_SHOWN_MAX */
static int trickShownNext = 0;              /* the next one written */
static int64_t trickShownFirst = INVALID_PTS_VALUE; /* stream PTS before the first one */
static int64_t trickShownFirstPos = -1;     /* a byte position to step from, -1: not known */
static int64_t trickShownFirstPosPts = INVALID_PTS_VALUE; /* the stream PTS there */

static void trick_shown_reset(int64_t anchor, int64_t pos, int64_t posPts)
{
    pthread_mutex_lock(&trickShownMutex);
    trickShownCount = trickShownNext = 0;
    trickShownFirst = anchor;
    trickShownFirstPos = pos;
    trickShownFirstPosPts = posPts;
    pthread_mutex_unlock(&trickShownMutex);
}

static void trick_shown_add(int64_t out, int64_t key, int64_t pos)
{
    pthread_mutex_lock(&trickShownMutex);
    trickShownOut[trickShownNext] = out;
    trickShownKey[trickShownNext] = key;
    trickShownPos[trickShownNext] = pos;
    trickShownNext = (trickShownNext + 1) % TRICK_SHOWN_MAX;
    if (trickShownCount < TRICK_SHOWN_MAX)
        trickShownCount++;
    pthread_mutex_unlock(&trickShownMutex);
}

/* The stream PTS of the keyframe on screen at the output PTS screen: the
 * last one written whose output PTS is not after it; *pos (if not NULL) a
 * byte position to step from, *posPts the stream PTS there (the keyframe,
 * before the first one the one read before the picture on screen). */
static int64_t trick_shown_key(int64_t screen, int64_t *pos, int64_t *posPts)
{
    int64_t key, keyPos, keyPosPts;
    int i;
    pthread_mutex_lock(&trickShownMutex);
    key = trickShownFirst;
    keyPos = trickShownFirstPos;
    keyPosPts = trickShownFirstPosPts;
    for (i = 0; i < trickShownCount; i++)
    {
        int idx = (trickShownNext - trickShownCount + i + TRICK_SHOWN_MAX) % TRICK_SHOWN_MAX;
        if (i == 0 && trickShownCount == TRICK_SHOWN_MAX)
        {
            key = keyPosPts = trickShownKey[idx];   /* older ones are gone */
            keyPos = trickShownPos[idx];
        }
        if (pts_clock_difference(screen, trickShownOut[idx]) < 0)
            break;
        key = keyPosPts = trickShownKey[idx];
        keyPos = trickShownPos[idx];
    }
    pthread_mutex_unlock(&trickShownMutex);
    if (pos)
        *pos = keyPos;
    if (posPts)
        *posPts = keyPosPts;
    return key;
}

/* MPEG-TS and PS: a step can go by bytes (see the trick step) */
static int trick_bytes_ok(const AVFormatContext *in)
{
    return in && in->pb && in->iformat && !(in->iformat->flags & AVFMT_NO_BYTE_SEEK) && in->iformat->name &&
           (!strcmp(in->iformat->name, "mpegts") || !strcmp(in->iformat->name, "mpeg"));
}

/* a progressive http(s) input: not HLS or DASH, which seek by segments */
static int url_is_http(const char *url); /* live_preroll.c */

static int trick_http_input(const AVFormatContext *in)
{
    return in && in->iformat && in->iformat->name && url_is_http(in->url) &&
           strcmp(in->iformat->name, "hls") && strcmp(in->iformat->name, "dash");
}

/* The first packet after a step of a progressive http input, at t_us from
 * the start: true when it shows a server that sends data from before the
 * range asked for. Forwards a step goes beyond the byte of the keyframe it
 * goes from: data before that keyframe cannot come from a server that
 * answers right (2 s: audio muxed ahead of the video). From
 * byte 0 or more than 10 s before the target as for a normal seek (http
 * fake range); backwards more than 10 s and the step before it: a step at
 * the mean rate of a recording with a varying rate lands before its target. */
static int trick_landing(int64_t t_us)
{
    int64_t want = trickCheckUs;

    trickCheckUs = AV_NOPTS_VALUE;
    if (want < TRICK_FAKE_SHORT_US)
        return 0;
    if (trickCheckStepUs > 0)
        return t_us < trickCheckKeyUs - 2 * AV_TIME_BASE || t_us < want - TRICK_FAKE_SHORT_US;
    return t_us < want + trickCheckStepUs - TRICK_FAKE_SHORT_US;
}
#endif
static bool g_zero_seek = false;
/* absolute seek on the first keyframe at or after the target (ga) */
static bool g_seek_after = false;
/* relative seek: the decoder position it counts from (90 kHz) and its offset */
static int64_t g_seek_from_pts = INVALID_PTS_VALUE;
static int64_t g_seek_offset_us = 0;
static void *g_stamp;
static PtsClock ptsClock;
static int dashAudioResetPending;
static int pcm_audio_export_enabled;
static PcmExport pcmExport = {.fd = -1};

void pcm_audio_export_set(int enabled)
{
    pcm_audio_export_enabled = enabled != 0;
}

/* ***************************** */
/* Prototypes                    */
/* ***************************** */
static int32_t container_ffmpeg_seek_bytes(off_t pos);
static int32_t container_ffmpeg_seek(Context_t *context, int64_t sec, uint8_t absolute);
static int32_t container_ffmpeg_get_length(Context_t *context, int64_t *length);
static int32_t container_ffmpeg_stop(Context_t *context);
static int64_t calcPts(uint32_t avContextIdx, AVStream *stream, int64_t pts);
static int64_t calcDts(uint32_t avContextIdx, AVStream *stream, int64_t pts);
static int64_t calcConvertedPts(AVStream *stream, AVRational time_base, int64_t pts, int dts);
static int64_t doCalcPts(int64_t start_time, const AVRational time_base, int64_t pts);
void LinuxDvbBuffSetStamp(void *stamp);

/* Progressive playback means that we play local file
 * but this local file can grows up, for example
 * we start playback before download was finished
 */
static int32_t progressive_playback = 0;
void progressive_playback_set(int32_t val)
{
    progressive_playback = val;
}

/* --start: the position the play thread seeks to before it reads the first
 * packet, in us; 0 for none */
static int64_t g_start_position_us = 0;

void start_position_set(int64_t us)
{
    g_start_position_us = us;
}

#define getMutex(...) getMutex_uni(0, ##__VA_ARGS__)
#define getMutex_wr(...) getMutex_uni(1, ##__VA_ARGS__)

static void getMutex_uni(int type, const char *filename __attribute__((unused)), const char *function __attribute__((unused)), int32_t line)
{
    ffmpeg_printf(100, "::%d requesting mutex\n", line);
    if(type == 0)
    {
        pthread_rwlock_rdlock(&mutex);
    }
    else
    {
        pthread_rwlock_wrlock(&mutex);
    }

    ffmpeg_printf(100, "::%d received mutex\n", line);
}

static void releaseMutex(const char *filename __attribute__((unused)), const char *function __attribute__((unused)), int32_t line)
{
    pthread_rwlock_unlock(&mutex);

    ffmpeg_printf(100, "::%d released mutex\n", line);
}

static void getSeekMutex()
{
    pthread_mutex_lock(&seek_mutex);
}

static void releaseSeekMutex()
{
    pthread_mutex_unlock(&seek_mutex);
}

#include "output_pacing.c"
#include "lead_limit.c"
#include "live_preroll.c"

/* used by the read thread only */
static LivePreroll_t livePreroll;

typedef int32_t (* Write_FN) (void  *, void *);

/* Without the buffered output: the stamp the play thread took before it read
 * the packet it writes (FFMPEGThread), checked in Write() right before the
 * packet goes out, see PlaybackStampSet() in playback.c. Only the play thread
 * uses these two. */
static int g_checkStamp = 0;
static void *g_readStamp = NULL;

static int32_t Write(Write_FN WriteFun, void *context, void *privateData, int64_t pts)
{
    /* Because Write is blocking we will release mutex which protect
     * avformat structures, during write time
     */
    int32_t ret = 0;
    Context_t *ctx = context;
    uint8_t **extra;
    uint32_t size;
    uint8_t *saved, *copy = NULL;
    if (WriteFun == ctx->output->subtitle->Write)
    {
        SubtitleOut_t *out = privateData;
        extra = &out->extradata;
        size = out->extralen;
    }
    else
    {
        AudioVideoOut_t *out = privateData;
        extra = &out->extradata;
        size = out->extralen;
    }
    saved = *extra;
    if (saved && size)
    {
        copy = malloc(size);
        if (!copy)
        {
            ffmpeg_err("allocating output codec data failed\n");
            return -1;
        }
        memcpy(copy, saved, size);
        *extra = copy;
    }
    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    if (OutputPacingLeadMs() > 0)
    {
        if (ctx->output->video && WriteFun == ctx->output->video->Write)
            OutputPacingWait(ctx, PACING_STREAM_VIDEO, pts);
        else if (ctx->output->audio && WriteFun == ctx->output->audio->Write)
            OutputPacingWait(ctx, PACING_STREAM_AUDIO, pts);
    }
    /* the decoders hold at most EP3_LEAD_LIMIT_MS, see lead_limit.c */
    if (ctx->output->video && WriteFun == ctx->output->video->Write)
        LeadLimitWait(ctx, 0, pts);
    else if (ctx->output->audio && WriteFun == ctx->output->audio->Write)
        LeadLimitWait(ctx, 1, pts);
    /* A seek may have come since the packet was read: its clear is done or
     * follows, the packet of the old position must not go out after it.
     * Checked right before the write, after the pacing wait. */
    if (g_checkStamp && WriteFun != ctx->output->subtitle->Write &&
        __atomic_load_n(&ctx->playback->stamp, __ATOMIC_SEQ_CST) != g_readStamp)
    {
        ffmpeg_printf(20, "packet of the position before a seek dropped\n");
        getMutex(__FILE__, __FUNCTION__,__LINE__);
        *extra = saved;
        free(copy);
        return 0;
    }
    ret = WriteFun(context, privateData);
    getMutex(__FILE__, __FUNCTION__,__LINE__);
    *extra = saved;
    free(copy);
    return ret;
}


#include "buff_ffmpeg.c"
#include "wrapped_ffmpeg.c"
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
#include "mpeg4p2_ffmpeg.c"
#endif

#ifdef HAVE_FLV2MPEG4_CONVERTER
#include "flv2mpeg4_ffmpeg.c"
#endif

/* changes when a closed caption track is added, read by the command thread */
static int ccTrackGen = 0;

int container_ffmpeg_subtitle_info_gen(void)
{
    return __atomic_load_n(&ccTrackGen, __ATOMIC_RELAXED);
}

#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(57, 64, 101)
#define HAVE_CLOSED_CAPTIONS 1
#include "cc_ffmpeg.c"
#endif

/* This is also bad solution
 * such configuration should passed maybe
 * via struct
 */
static int32_t wma_software_decode = 0;
static int32_t aac_software_decode = 0;
#ifdef __sh__
static int32_t aac_latm_software_decode = 1;
#else
static int32_t aac_latm_software_decode = 0;
#endif

/* Max. allowed difference (ms) between stream and smoothed AAC/DTS PTS
 * (a DASH remux can leave the stream PTS 80 ms off the sample count),
 * 0 - smoothing disabled.
 */
static int32_t aac_pts_dejitter_ms = 200;

static int32_t ac3_software_decode = 0;
static int32_t eac3_software_decode = 0;
static int32_t dts_software_decode = 0;
static int32_t amr_software_decode = 1;
static int32_t vorbis_software_decode = 1;
static int32_t opus_software_decode = 1;

static int32_t pcm_resampling = 1;
static int32_t stereo_software_decoder = 0;
/* left (0), stereo (1) or right (2) of dual mono audio for the software
 * decoded PCM; set from the command loop while the play thread reads it */
static volatile int32_t pcm_audio_channel = 1;
static int32_t insert_pcm_as_lpcm = 0;
static int32_t mp3_software_decode = 0;
static int32_t rtmp_proto_impl = 0; // 0 - auto, 1 - native, 2 - librtmp

static int32_t g_sel_program_id = -1;
static int32_t g_quality_mode;
static int32_t g_default_audio_only;
static int32_t g_h264_max_width, g_h264_max_height;

#ifdef HAVE_FLV2MPEG4_CONVERTER
static int32_t flv2mpeg4_converter = 1;
#else
static int32_t flv2mpeg4_converter = 0;
#endif

/* ***************************** */
/* MISC Functions                */
/* ***************************** */

/* A copy of text for a {"log":...} line: the query of every URL left out
 * (tokens, signatures), quotes and backslashes escaped, no control
 * characters, the line end taken off. */
static void ffmpeg_log_note_text(char *out, size_t size, const char *in)
{
    size_t n = 0;
    int in_query = 0;

    for (; *in && n + 2 < size; in++)
    {
        unsigned char c = (unsigned char)*in;
        if (in_query)
        {
            if (c == ' ' || c == '\'' || c == '"' || c == '\n')
                in_query = 0;
            else
                continue;
        }
        if (c == '?' )
        {
            in_query = 1;
            continue;
        }
        if (c < 0x20)
            continue;
        if (c == '"' || c == '\\')
            out[n++] = '\\';
        out[n++] = (char)c;
    }
    out[n] = '\0';
}

/* libavformat's http protocol is about to open its connection again (option
 * reconnect, and in the live TS mode reconnect_at_eof / reconnect_streamed):
 * "Will reconnect at <offset> in <n> second(s)[, error=<text>]." becomes
 * {"reconnect":{"at":<offset>,"delay":<n>}} on stderr. Front ends see it
 * without a debug level; a stream that is not seekable and starts again at
 * byte 0 cannot be told from one that plays on by its PTS alone. */
static int ffmpeg_log_reconnect(const char *line)
{
    const char *text = strstr(line, "Will reconnect at ");
    unsigned long long at;
    int delay;

    if (!text || sscanf(text + 18, "%llu in %d", &at, &delay) != 2)
        return 0;
    E2iSendMsg("{\"reconnect\":{\"at\":%llu,\"delay\":%d}}\n", at, delay);
    return 1;
}

/* An HTTP error or a segment that could not be opened, also without the
 * debug levels: one {"log":...} line on stdout, with the last URL FFmpeg
 * opened (without its query). The same text at most once in 5 s. */
static void ffmpeg_log_note(int level, const char *line)
{
    static char opened[256];
    static char last[512];
    static int64_t last_ms;
    char text[512];
    struct timespec now;
    int64_t now_ms;
    const char *start = strstr(line, "Opening '");
    const char *quote = start ? strchr(start + 9, '\'') : NULL;

    if (level <= AV_LOG_WARNING && ffmpeg_log_reconnect(line))
        return;

    /* "[hls @ 0x...] Opening '<url>' for reading" */
    if (quote)
    {
        size_t len = (size_t)(quote - (start + 9));
        if (len >= sizeof(opened))
            len = sizeof(opened) - 1;
        memcpy(opened, start + 9, len);
        opened[len] = '\0';
        return;
    }
    if (level > AV_LOG_WARNING ||
        !(strstr(line, "HTTP error") || strstr(line, "Failed to open segment") ||
          strstr(line, "Failed to open fragment") || strstr(line, "Failed to open an initialization section") ||
          strstr(line, "Unable to open")))
        return;
    ffmpeg_log_note_text(text, sizeof(text), line);
    clock_gettime(CLOCK_MONOTONIC, &now);
    now_ms = (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
    if (!strcmp(text, last) && now_ms - last_ms < 5000)
        return;
    snprintf(last, sizeof(last), "%s", text);
    last_ms = now_ms;
    if (opened[0])
    {
        char url[300];
        ffmpeg_log_note_text(url, sizeof(url), opened);
        printf("{\"log\":\"ffmpeg: %s (last opened: %s)\"}\n", text, url);
    }
    else
        printf("{\"log\":\"ffmpeg: %s\"}\n", text);
    fflush(stdout);
}

/* The log callback of FFmpeg:
 * - with AV_DEBUG_LEVEL its lines up to that level on stderr, as the default
 *   callback writes them; with -L LOG_TIME each line starts with the time,
 *   and at the verbose level (40) the http and tcp lines ("Starting
 *   connection attempt", "Successfully connected", the requests, every
 *   opened segment) show where the time of a slow segment went;
 * - its warnings and errors in the ring of the last lines (log_ring_add());
 * - HTTP errors and segments that could not be opened as {"log":...};
 * - a new connection of the http input as {"reconnect":...}. */
static void ffmpeg_log_callback(void *avcl, int level, const char *fmt, va_list vl)
{
    static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    static int print_prefix = 1;
    char line[1024];
    int line_start;
    int show = AV_DEBUG_LEVEL > 0 && level <= av_log_get_level();
    static int dashTrace = -1;

    /* /tmp/ffplayer_dash_trace: which segments the DASH demuxer asks for and when it goes on to the next Period */
    if (dashTrace < 0)
        dashTrace = access("/tmp/ffplayer_dash_trace", F_OK) == 0;
    if (dashTrace && level <= AV_LOG_VERBOSE &&
        (strstr(fmt, "fragment:") || strstr(fmt, "next period") || strstr(fmt, "DASH request")))
    {
        char text[512];
        va_list copy;

        va_copy(copy, vl);
        vsnprintf(text, sizeof(text), fmt, copy);
        va_end(copy);
        text[strcspn(text, "?\n")] = '\0'; /* no query: it can hold a token */
        ffmpeg_err("dash trace: %p %s\n", avcl, text);
    }

    if (!show && level > AV_LOG_INFO)
        return;
    pthread_mutex_lock(&lock);
    line_start = print_prefix;
    av_log_format_line2(avcl, level, fmt, vl, line, sizeof(line), &print_prefix);
    if (show)
        fprintf(stderr, "%s%s", line_start ? log_time_prefix() : "", line);
    if (level <= AV_LOG_WARNING)
        log_ring_add("ffmpeg: %s", line);
    ffmpeg_log_note(level, line);
    pthread_mutex_unlock(&lock);
}

void sel_program_id_set(const int32_t val)
{
    g_sel_program_id = val;
}

void adaptive_quality_set(int32_t mode, int32_t default_audio)
{
    g_quality_mode = mode;
    g_default_audio_only = default_audio;
}

void h264_resolution_limit_set(int32_t width, int32_t height)
{
    g_h264_max_width = width;
    g_h264_max_height = height;
}

static int video_allowed(AVStream *stream)
{
    AVCodecParameters *par = get_codecpar(stream);
    return par->codec_type == AVMEDIA_TYPE_VIDEO &&
           !(stream->disposition & AV_DISPOSITION_ATTACHED_PIC) &&
           (par->codec_id != AV_CODEC_ID_H264 ||
            ((!g_h264_max_width || par->width <= g_h264_max_width) &&
             (!g_h264_max_height || par->height <= g_h264_max_height)));
}

static char* VideoCodec2Encoding(int32_t codec_id, int32_t *version);

/* video is never decoded here: a codec without an encoding (AV1, VVC, ...)
 * gets no track and no writer, so a variant with it has no picture */
static int video_has_writer(AVStream *stream)
{
    int32_t version = 0;
    return VideoCodec2Encoding((int32_t)get_codecpar(stream)->codec_id, &version) != NULL;
}

/* set for the second open of an HLS input: hls_quality_mode is not passed,
 * the demuxer opens every variant and select_program() chooses */
static int32_t g_hls_all_variants;

/* With hls_quality_mode the HLS demuxer opens one variant by bandwidth alone
 * and leaves the programs of the others empty. True when the playlist has
 * more variants and no video stream of the opened one has a writer. */
static int hls_preselection_without_writer(AVFormatContext *av)
{
    int video = 0;
    unsigned int i;
    if (av->nb_programs < 2)
        return 0;
    for (i = 0; i < av->nb_streams; i++)
    {
        AVStream *stream = av->streams[i];
        if (get_codecpar(stream)->codec_type != AVMEDIA_TYPE_VIDEO ||
            (stream->disposition & AV_DISPOSITION_ATTACHED_PIC))
            continue;
        if (video_has_writer(stream))
            return 0;
        video = 1;
    }
    return video;
}

static int64_t variant_bandwidth(AVDictionary *metadata)
{
    AVDictionaryEntry *tag = av_dict_get(metadata, "variant_bitrate", NULL, 0);
    char *end;
    long long value;
    if (!tag)
        return 0;
    errno = 0;
    value = strtoll(tag->value, &end, 10);
    if (errno || *end || value < 0)
    {
        ffmpeg_err("invalid variant bandwidth: %s\n", tag->value);
        return 0;
    }
    return value;
}

static AVProgram *select_program(AVFormatContext *av)
{
    AVProgram *best = NULL, *audio = NULL;
    int64_t bandwidth = 0;
    int best_sized = 0;
    int best_writer = 0;
    unsigned int i, j;
    for (i = 0; i < av->nb_programs; i++)
    {
        AVProgram *p = av->programs[i];
        int64_t candidate;
        int has_video = 0, has_audio = 0, sized;
        int writer;
        if (!p->nb_stream_indexes)
            continue;
        if (g_sel_program_id > 0)
        {
            if (p->id == g_sel_program_id)
                return p;
            continue;
        }
        for (j = 0; j < p->nb_stream_indexes; j++)
        {
            AVStream *stream = av->streams[p->stream_index[j]];
            has_audio |= get_codecpar(stream)->codec_type == AVMEDIA_TYPE_AUDIO;
            has_video |= get_codecpar(stream)->codec_type == AVMEDIA_TYPE_VIDEO &&
                         !(stream->disposition & AV_DISPOSITION_ATTACHED_PIC);
            if (video_allowed(stream))
                break;
        }
        if (j == p->nb_stream_indexes)
        {
            if (!has_video && has_audio && !audio)
                audio = p;
            continue;
        }
        /* a program without a writer for its video is taken only when no
         * program has one */
        writer = video_has_writer(av->streams[p->stream_index[j]]);
        if (best && writer != best_writer)
        {
            ffmpeg_printf(1, "program %d skipped: no writer for its video codec\n", writer ? best->id : p->id);
            if (!writer)
                continue;
            best = NULL;
        }
        candidate = variant_bandwidth(p->metadata);
        /* no picture size: the video of this program was never probed
         * (scrambled program of a multi program TS) */
        sized = get_codecpar(av->streams[p->stream_index[j]])->width > 0;
        if (!best || (g_quality_mode == 1 ? candidate < bandwidth : candidate > bandwidth) ||
            (candidate == bandwidth && sized && !best_sized))
        {
            best = p;
            bandwidth = candidate;
            best_sized = sized;
            best_writer = writer;
        }
    }
    return best ? best : (g_sel_program_id > 0 ? NULL : audio);
}

static int select_dash_video(AVFormatContext *av)
{
    int best = -1;
    int64_t bandwidth = 0, resolution = 0;
    int best_writer = 0;
    unsigned int i;
    for (i = 0; i < av->nb_streams; i++)
    {
        AVStream *stream = av->streams[i];
        AVCodecParameters *par = get_codecpar(stream);
        int64_t candidate, pixels;
        int writer;
        if (!video_allowed(stream))
            continue;
        /* a representation without a writer is taken only when none has one */
        writer = video_has_writer(stream);
        if (best >= 0 && writer != best_writer)
        {
            ffmpeg_printf(1, "video stream %d skipped: no writer for its codec\n", writer ? best : (int)i);
            if (!writer)
                continue;
            best = -1;
        }
        candidate = variant_bandwidth(stream->metadata);
        pixels = (int64_t)par->width * par->height;
        if (best < 0 ||
            (g_quality_mode == 1 ? candidate < bandwidth : candidate > bandwidth) ||
            (candidate == bandwidth && (g_quality_mode == 1 ? pixels < resolution : pixels > resolution)))
        {
            best = i;
            bandwidth = candidate;
            resolution = pixels;
            best_writer = writer;
        }
    }
    return best;
}

/* Bandwidth of a DASH audio representation from the manifest, else the bit
 * rate of the codec parameters, 0 if unknown. */
static int64_t dash_audio_bandwidth(AVStream *stream)
{
    int64_t rate = variant_bandwidth(stream->metadata);
    if (rate <= 0 && get_codecpar(stream)->bit_rate > 0)
        rate = get_codecpar(stream)->bit_rate;
    return rate;
}

/* > 0 if audio track a is the better start track, < 0 if b is, 0 if equal:
 * the disposition weighted as av_find_best_stream() does (not impaired, then
 * default), then a track the decoder of the box takes over one decoded or
 * transcoded here, then the channel count (when known for both), then the
 * bandwidth. -Q 1 (lowest) prefers fewer channels and less bandwidth.
 * Decoded here comes before channels: the PCM of the software decoder
 * reaches HDMI as PCM 2.0 on Vu+ boxes, so a software 5.1 track (AC-4,
 * E-AC-3 with -e) brings no surround, only CPU load. */
static int dash_audio_compare(const Track_t *a, const Track_t *b)
{
    AVStream *sa = a->stream, *sb = b->stream;
    int da = !(sa->disposition & (AV_DISPOSITION_HEARING_IMPAIRED | AV_DISPOSITION_VISUAL_IMPAIRED)) +
             !!(sa->disposition & AV_DISPOSITION_DEFAULT);
    int db = !(sb->disposition & (AV_DISPOSITION_HEARING_IMPAIRED | AV_DISPOSITION_VISUAL_IMPAIRED)) +
             !!(sb->disposition & AV_DISPOSITION_DEFAULT);
    int ha = !a->inject_as_pcm && !a->transcode;
    int hb = !b->inject_as_pcm && !b->transcode;
    int64_t ba = dash_audio_bandwidth(sa), bb = dash_audio_bandwidth(sb);
    int lowest = g_quality_mode == 1;

    if (da != db)
        return da > db ? 1 : -1;
    if (ha != hb)
        return ha ? 1 : -1;
    if (a->channels > 0 && b->channels > 0 && a->channels != b->channels)
        return (a->channels > b->channels) != lowest ? 1 : -1;
    if (ba != bb)
        return (ba > bb) != lowest ? 1 : -1;
    return 0;
}

/* Language codes compared as the same language: case-insensitive, and a
 * code of the ISO 639-2 local-use range written as 'q' and a two-letter code
 * ("qde" for a German Dolby track, as some broadcasters label them) counts
 * as that two-letter code. Only for comparing: the track keeps its name. */
static const char *lang_base(const char *lang)
{
    if (lang == NULL)
        return "";
    if (strlen(lang) == 3 && (lang[0] == 'q' || lang[0] == 'Q') &&
        isalpha((unsigned char)lang[1]) && isalpha((unsigned char)lang[2]))
        return lang + 1;
    return lang;
}

static int lang_equal(const char *a, const char *b)
{
    return !strcasecmp(lang_base(a), lang_base(b));
}

/* MPEG-DASH exports every audio representation as a stream of its own, in
 * manifest order. Without a requested track the player starts with the best
 * one (dash_audio_compare()) of the language of the first track instead of
 * the first one; the language itself stays the choice of the front end (-t).
 * Other inputs, -P and an audio_rep_index (-1, &1=) keep the first track.
 * Returns the index in tracks of the track to start with. */
static int32_t select_dash_audio(Track_t *tracks, int32_t count, int32_t first)
{
    AVFormatContext *av;
    AVDictionaryEntry *rep;
    const char *lang;
    int32_t best = first, i;

    if (first < 0 || first >= count || !tracks[first].stream ||
        tracks[first].AVIdx < 0 || tracks[first].AVIdx >= IPTV_AV_CONTEXT_MAX_NUM)
        return first;
    av = avContextTab[tracks[first].AVIdx];
    if (!av || !av->iformat || strcmp(av->iformat->name, "dash") || g_sel_program_id > 0)
        return first;
    rep = av_dict_get(g_avio_opts, "audio_rep_index", NULL, 0);
    if (rep && atoi(rep->value) >= 0)
        return first;
    lang = tracks[first].Name ? tracks[first].Name : "";
    for (i = first + 1; i < count; i++)
    {
        if (tracks[i].pending || tracks[i].Id < 0 || !tracks[i].stream ||
            tracks[i].AVIdx != tracks[first].AVIdx ||
            !lang_equal(tracks[i].Name, lang))
            continue;
        if (dash_audio_compare(&tracks[i], &tracks[best]) > 0)
            best = i;
    }
    if (best != first)
        ffmpeg_printf(1, "DASH: audio track %d (%d channels, %" PRId64 " bit/s) instead of the first %d\n",
                      tracks[best].Id, tracks[best].channels, dash_audio_bandwidth(tracks[best].stream),
                      tracks[first].Id);
    return best;
}

/* DASH: the demuxer lists the representations from the manifest and opens
 * only those that are selected (dash_open_on_demand). Every one that is
 * opened costs two requests, one after the other, before the start: with all
 * qualities and languages of a channel that is seconds. An FFmpeg without
 * the option opens all, as with dashOpenAll. */
static int32_t g_start_audio_track = -1; /* -t: index in the list of tracks */
static int32_t dashOpenAll;
static const AVStream *dashStartAudio;

void start_audio_track_set(int32_t index)
{
    g_start_audio_track = index;
}

static int dash_not_opened(const AVStream *stream)
{
    return av_dict_get(stream->metadata, "dash_on_demand", NULL, 0) != NULL;
}

static char* Codec2Encoding(int32_t codec_id, int32_t media_type, uint8_t *extradata, int extradata_size, int profile, int32_t *version);
static int AudioTranscoderTarget(AVStream *stream, const char *encoding);
static int stream_track_id(const AVFormatContext *av, const AVStream *stream);

/* the audio stream to start with: the track of -t, else the one
 * select_dash_audio() takes, by what the manifest says */
static AVStream *dash_start_audio(AVFormatContext *av)
{
    Track_t *tracks = calloc(av->nb_streams ? av->nb_streams : 1, sizeof(*tracks));
    AVStream *stream = NULL;
    int32_t count = 0, best = 0;
    unsigned int i;

    if (!tracks)
        return NULL;
    for (i = 0; i < av->nb_streams; i++)
    {
        AVStream *st = av->streams[i];
        AVCodecParameters *par = get_codecpar(st);
        AVDictionaryEntry *lang = av_dict_get(st->metadata, "language", NULL, 0);
        int32_t version = 0;
        const char *encoding;

        if (par->codec_type != AVMEDIA_TYPE_AUDIO)
            continue;
        encoding = Codec2Encoding((int32_t)par->codec_id, (int32_t)par->codec_type, (uint8_t *)par->extradata,
                                  (int)par->extradata_size, (int)par->profile, &version);
        if (!encoding)
            continue;
        tracks[count].stream = st;
        tracks[count].Id = stream_track_id(av, st);
        tracks[count].Name = lang ? lang->value : "und";
        tracks[count].channels = par->ch_layout.nb_channels;
        tracks[count].transcode = AudioTranscoderTarget(st, encoding);
        tracks[count].inject_as_pcm = !tracks[count].transcode &&
            (!strncmp(encoding, "A_IPCM", 6) || !strncmp(encoding, "A_LPCM", 6));
        count++;
    }
    if (count)
    {
        best = g_start_audio_track >= 0 && g_start_audio_track < count ?
            g_start_audio_track : select_dash_audio(tracks, count, 0);
        stream = tracks[best].stream;
    }
    free(tracks);
    return stream;
}

/* after the open: selects the video and the audio to start with, the only
 * ones that are opened. 0 when the demuxer has opened all. */
static int dash_select_start(AVFormatContext *av, int audio)
{
    AVStream *start;
    int video;
    unsigned int i;

    dashStartAudio = NULL;
    for (i = 0; i < av->nb_streams && !dash_not_opened(av->streams[i]); i++)
        ;
    if (i == av->nb_streams)
        return 0;
    video = select_dash_video(av);
    dashStartAudio = start = audio ? dash_start_audio(av) : NULL;
    for (i = 0; i < av->nb_streams; i++)
    {
        AVStream *st = av->streams[i];
        enum AVMediaType type = get_codecpar(st)->codec_type;
        if (type == AVMEDIA_TYPE_VIDEO)
            st->discard = (int)i == video ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
        else if (type == AVMEDIA_TYPE_AUDIO)
            st->discard = st == start ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
    }
    ffmpeg_err("DASH: %u streams listed, opened: video %d, audio %d\n", av->nb_streams,
               video, start ? start->index : -1);
    return 1;
}

/* after the stream info: what was selected gave no packet, or its real
 * parameters make the player take another video */
static int dash_start_failed(AVFormatContext *av)
{
    int video = select_dash_video(av);
    return (video >= 0 && dash_not_opened(av->streams[video])) ||
           (dashStartAudio && dash_not_opened(dashStartAudio));
}

static int subtitle_is_forced(AVStream *stream)
{
    AVDictionaryEntry *title;
    const char *p;
    if (stream->disposition & AV_DISPOSITION_FORCED)
        return 1;
    title = av_dict_get(stream->metadata, "title", NULL, 0);
    if (!title)
        return 0;
    for (p = title->value; *p; p++)
    {
        if ((p == title->value || !isalnum((unsigned char)p[-1])) &&
            !strncasecmp(p, "forced", 6) && !isalnum((unsigned char)p[6]))
            return 1;
    }
    return 0;
}

static int is_hls_input(const AVFormatContext *av)
{
    return av->iformat &&
        (av_match_name("hls", av->iformat->name) ||
         av_match_name("applehttp", av->iformat->name));
}

/* An audio description or a track for the impaired, by its flags or, HLS, by
 * the NAME of the rendition: not one to start with. */
static int is_description_track(const AVStream *stream)
{
    AVDictionaryEntry *name = av_dict_get(stream->metadata, "comment", NULL, 0);

    return (stream->disposition & (AV_DISPOSITION_HEARING_IMPAIRED | AV_DISPOSITION_VISUAL_IMPAIRED)) ||
           (name && (av_stristr(name->value, "descripti") || av_stristr(name->value, "impaired")));
}

/* Title of a track for display, NULL if it has none. The HLS demuxer exports
 * the NAME of a rendition (#EXT-X-MEDIA) as "comment". */
static char *stream_title(const AVFormatContext *av, const AVStream *stream)
{
    AVDictionaryEntry *title = av_dict_get(stream->metadata, "title", NULL, 0);

    if (!title && is_hls_input(av))
    {
        title = av_dict_get(stream->metadata, "comment", NULL, 0);
    }
    return title ? title->value : NULL;
}

/* Bit rate of a stream in bit/s, 0 if unknown: the one of the codec
 * parameters, else the statistics tag mkvmerge writes for each track
 * ("BPS", "BPS-eng" from older versions). The HLS "variant_bitrate" is the
 * BANDWIDTH of a whole variant, not of the track, and is not used. */
static int stream_bit_rate(AVStream *stream)
{
    int64_t rate = get_codecpar(stream)->bit_rate;

    if (rate <= 0)
    {
        AVDictionaryEntry *tag = av_dict_get(stream->metadata, "BPS", NULL, 0);

        if (!tag)
            tag = av_dict_get(stream->metadata, "BPS-eng", NULL, 0);
        rate = tag ? strtoll(tag->value, NULL, 10) : 0;
    }
    if (rate <= 0)
        return 0;
    return rate > INT_MAX ? INT_MAX : (int)rate;
}

static int packet_matches_track(const Track_t *track, unsigned int context_index,
                                const AVStream *stream)
{
    return track && track->AVIdx == context_index && track->stream == stream;
}

/* Compressed bytes of the selected video and audio track, for a live bit
 * rate in the front end (stdin "BR", from OpenBH, BlackHole/exteplayer3
 * 3bc8790): every packet the demuxer reads for the track selected at that
 * moment counts, for the whole process; a track switch or a seek does not
 * reset them. 32 bit, wrapping at 4 GiB: the front end takes the difference
 * of two readings modulo 2^32. Written by the demuxer thread only, read by
 * the command thread: 32 bit atomic loads and stores, so a reading is never
 * torn. */
static uint32_t bitrate_video_bytes;
static uint32_t bitrate_audio_bytes;
static int      bitrate_have_video;
static int      bitrate_have_audio;

/* The answer to "BR" is the bytes PLAYED, not read: the demuxer reads a
 * local file far ahead of the playback (the decoder buffers of a Vu+ took a
 * 40 s file within 5 s), the read counters then stood still and the front
 * end measured 0 kbit/s. Each track keeps samples (last read PTS, read
 * counter), one per 100 ms of PTS; "BR" gives the read counter of the last
 * sample at or before the playback position. It goes on from its value
 * across a seek, a jump back of the PTS (a discontinuity) and the samples
 * that are cut away, and never goes back: the front end takes the
 * difference of two readings modulo 2^32. */
#define BITRATE_SAMPLES     2048
#define BITRATE_SAMPLE_STEP 9000    /* 100 ms at 90 kHz */
#define BITRATE_JUMP_BACK   90000   /* PTS going back by more: a discontinuity */

typedef struct
{
    int64_t  pts;
    uint32_t bytes;     /* read counter after the packets up to pts */
} BitrateSample_t;

typedef struct
{
    BitrateSample_t sample[BITRATE_SAMPLES];
    unsigned int    head;   /* oldest sample */
    unsigned int    count;
    uint32_t        ref;    /* read counter at the last restart */
    uint32_t        base;   /* played counter at the last restart */
    uint32_t        last;   /* played counter last given */
} BitratePlayed_t;

static BitratePlayed_t bitratePlayed[2]; /* 0 video, 1 audio */
static pthread_mutex_t bitratePlayedMutex = PTHREAD_MUTEX_INITIALIZER;

/* under bitratePlayedMutex: the samples start again from the read counter */
static void bitrate_played_restart(BitratePlayed_t *b, uint32_t readBytes)
{
    b->head  = 0;
    b->count = 0;
    b->ref   = readBytes;
    b->base  = b->last;
}

/* the play thread, after a seek: the samples of the old position are void */
static void bitrate_played_reset(void)
{
    pthread_mutex_lock(&bitratePlayedMutex);
    bitrate_played_restart(&bitratePlayed[0], __atomic_load_n(&bitrate_video_bytes, __ATOMIC_RELAXED));
    bitrate_played_restart(&bitratePlayed[1], __atomic_load_n(&bitrate_audio_bytes, __ATOMIC_RELAXED));
    pthread_mutex_unlock(&bitratePlayedMutex);
}

static void bitrate_played_add(BitratePlayed_t *b, int64_t pts, uint32_t before, uint32_t after)
{
    BitrateSample_t *last;

    if (pts < 0)
        return;
    pthread_mutex_lock(&bitratePlayedMutex);
    last = b->count ? &b->sample[(b->head + b->count - 1) % BITRATE_SAMPLES] : NULL;
    if (last && pts < last->pts - BITRATE_JUMP_BACK)
    {
        bitrate_played_restart(b, before);
        last = NULL;
    }
    if (last && pts < last->pts + BITRATE_SAMPLE_STEP)
    {
        last->bytes = after;
    }
    else
    {
        if (b->count == BITRATE_SAMPLES)
        {
            b->head = (b->head + 1) % BITRATE_SAMPLES;
            b->count--;
        }
        b->sample[(b->head + b->count) % BITRATE_SAMPLES].pts = pts;
        b->sample[(b->head + b->count) % BITRATE_SAMPLES].bytes = after;
        b->count++;
    }
    pthread_mutex_unlock(&bitratePlayedMutex);
}

/* under bitratePlayedMutex: the played counter at the playback position pos
 * (90 kHz), -1 if unknown (it stands then) */
static uint32_t bitrate_played_at(BitratePlayed_t *b, int64_t pos)
{
    uint32_t value = b->last;
    unsigned int i;

    if (pos >= 0)
    {
        uint32_t readBytes = b->ref;

        for (i = b->count; i > 0; i--)
        {
            const BitrateSample_t *s = &b->sample[(b->head + i - 1) % BITRATE_SAMPLES];
            if (s->pts <= pos)
            {
                readBytes = s->bytes;
                break;
            }
        }
        value = b->base + (readBytes - b->ref);
        /* never back (modulo 2^32): a position before the samples kept */
        if ((int32_t)(value - b->last) < 0)
            value = b->last;
    }
    b->last = value;
    return value;
}

static void bitrate_bytes_add(uint32_t *bytes, int *have, BitratePlayed_t *played, int size)
{
    uint32_t before;

    if (size <= 0)
        return;
    before = __atomic_load_n(bytes, __ATOMIC_RELAXED);
    __atomic_store_n(bytes, before + (uint32_t)size, __ATOMIC_RELAXED);
    __atomic_store_n(have, 1, __ATOMIC_RELAXED);
    bitrate_played_add(played, latestPts, before, before + (uint32_t)size);
}

/* bytes read: -1 for a track the stream has not had (yet) */
void container_ffmpeg_get_bitrate_bytes(int64_t *video, int64_t *audio)
{
    *video = __atomic_load_n(&bitrate_have_video, __ATOMIC_RELAXED) ?
             (int64_t)__atomic_load_n(&bitrate_video_bytes, __ATOMIC_RELAXED) : -1;
    *audio = __atomic_load_n(&bitrate_have_audio, __ATOMIC_RELAXED) ?
             (int64_t)__atomic_load_n(&bitrate_audio_bytes, __ATOMIC_RELAXED) : -1;
}

/* Where the play thread spends its time, for the status line of the log: the
 * context of a running av_read_frame() (-1 none) and since when, and the
 * milliseconds spent reading per context in all (they wrap). 32 bit values,
 * written by the play thread only. */
static volatile int32_t diagReadIdx = -1;
static volatile uint32_t diagReadStartMs;
static volatile uint32_t diagReadTotalMs[IPTV_AV_CONTEXT_MAX_NUM];

static uint32_t diag_now_ms(void)
{
    return (uint32_t)(av_gettime_relative() / 1000);
}

static void diag_read_begin(int idx)
{
    diagReadStartMs = diag_now_ms();
    __atomic_store_n(&diagReadIdx, idx, __ATOMIC_RELEASE);
}

static void diag_read_end(void)
{
    int idx = __atomic_load_n(&diagReadIdx, __ATOMIC_ACQUIRE);

    if (idx >= 0 && idx < IPTV_AV_CONTEXT_MAX_NUM)
        diagReadTotalMs[idx] += diag_now_ms() - diagReadStartMs;
    __atomic_store_n(&diagReadIdx, -1, __ATOMIC_RELEASE);
}

/* *idx: context of the running read, -1 none; *sinceMs: how long it runs;
 * total[0..1]: ms read from context 0 and 1 in all */
void container_ffmpeg_get_read_state(int *idx, int64_t *sinceMs, uint32_t total[2])
{
    *idx = __atomic_load_n(&diagReadIdx, __ATOMIC_ACQUIRE);
    *sinceMs = *idx >= 0 ? (int64_t)(uint32_t)(diag_now_ms() - diagReadStartMs) : 0;
    total[0] = diagReadTotalMs[0];
    total[1] = diagReadTotalMs[1];
}

/* bytes played up to the playback position pos (90 kHz, -1 unknown), the
 * answer to "BR": -1 for a track the stream has not had (yet) */
void container_ffmpeg_get_played_bytes(int64_t pos, int64_t *video, int64_t *audio)
{
    int haveVideo = __atomic_load_n(&bitrate_have_video, __ATOMIC_RELAXED);
    int haveAudio = __atomic_load_n(&bitrate_have_audio, __ATOMIC_RELAXED);

    pthread_mutex_lock(&bitratePlayedMutex);
    *video = haveVideo ? (int64_t)bitrate_played_at(&bitratePlayed[0], pos) : -1;
    *audio = haveAudio ? (int64_t)bitrate_played_at(&bitratePlayed[1], pos) : -1;
    pthread_mutex_unlock(&bitratePlayedMutex);
}

/* HDR type of the selected video stream, HEVC_HDR_*. The play thread finds it
 * in the parameter sets and SEI of the stream, the track info message reads
 * it from other threads. */
static HevcHdrDetector hevcHdrDetector;
static const AVStream *hevcHdrStream = NULL;
static int32_t hevcHdrType = HEVC_HDR_SDR;

int32_t container_ffmpeg_get_hdr_type(void)
{
    return __atomic_load_n(&hevcHdrType, __ATOMIC_RELAXED);
}

static void hevc_hdr_publish(Context_t *context, int type)
{
    if (type < HEVC_HDR_SDR || type > HEVC_HDR_GENERIC ||
        type == __atomic_load_n(&hevcHdrType, __ATOMIC_RELAXED))
        return;

    __atomic_store_n(&hevcHdrType, type, __ATOMIC_RELAXED);
    ffmpeg_printf(10, "HDR type of the video stream: %d\n", type);
    context->manager->video->Command(context, MANAGER_UPDATED_TRACK_INFO, NULL);
}

/* The HDR type of a stream the HEVC detector does not read (VP9, AV1,
 * H.264): from the transfer characteristic of its codec parameters, which
 * the demuxer (Matroska Colour, MP4 colr/vpcC) or the parser fills in. */
static int color_trc_hdr_type(const AVCodecParameters *par)
{
    switch (par->color_trc)
    {
    case AVCOL_TRC_SMPTE2084:
        return HEVC_HDR_HDR10;
    case AVCOL_TRC_ARIB_STD_B67:
        return HEVC_HDR_HLG;
    case AVCOL_TRC_BT2020_10:
    case AVCOL_TRC_BT2020_12:
        return HEVC_HDR_GENERIC;
    default:
        return HEVC_HDR_SDR;
    }
}

/* Looks at the packets of the selected video stream until the type is known;
 * hevc_hdr.c bounds how much of the stream that takes. Other codecs follow
 * the codec parameters, which an HLS variant switch can change. */
static void hevc_hdr_update(Context_t *context, AVStream *stream, const AVPacket *packet)
{
    AVCodecParameters *par = get_codecpar(stream);

    if (par->codec_id != AV_CODEC_ID_HEVC)
    {
        /* HEVC after this, even in the same stream, starts the detector anew */
        hevcHdrStream = NULL;
        hevc_hdr_publish(context, color_trc_hdr_type(par));
        return;
    }

    if (hevcHdrStream != stream)
    {
        hevc_hdr_detector_reset(&hevcHdrDetector);
        hevcHdrStream = stream;
        hevc_hdr_publish(context, HEVC_HDR_SDR);
        if (par->extradata && par->extradata_size > 0)
        {
            hevc_hdr_detector_configure(&hevcHdrDetector, par->extradata, (size_t)par->extradata_size);
            hevc_hdr_publish(context, hevc_hdr_detector_result(&hevcHdrDetector));
        }
    }

    if (!hevcHdrDetector.done && packet->data && packet->size > 0)
    {
        hevc_hdr_detector_feed(&hevcHdrDetector, packet->data, (size_t)packet->size);
        hevc_hdr_publish(context, hevc_hdr_detector_result(&hevcHdrDetector));
    }
}

/* MPEG-TS stream_type 0x11 is AAC in LATM (ISO/IEC 13818-1). FFmpeg with
 * the LOAS demuxer leaves its codec to probing. With the short analysis of
 * a live stream the probe of such a track can end inside
 * avformat_find_stream_info() only at its final flush (one PES packet, score
 * 25): the probed codec goes to the stream and is then overwritten by the
 * not updated codec context, codec none, type unknown, for good. The track
 * is not added and the demuxer hands over whole PES packets of it.
 * Seen on DVB-T2 Prima (CZ) via TVheadend: main audio 0xfca lost, only the
 * audio description track 0xfcb played. With the codec set the parser of
 * FFmpeg splits the PES into LOAS frames as for any LATM track. */
static void mpegts_latm_codec_fix(AVFormatContext *avContext)
{
    uint32_t i;
    if (!avContext || !avContext->iformat || strcmp(avContext->iformat->name, "mpegts"))
        return;
    for (i = 0; i < avContext->nb_streams; i++)
    {
        AVStream *stream = avContext->streams[i];
        AVCodecParameters *par = get_codecpar(stream);
        if (par->codec_id == AV_CODEC_ID_NONE && par->codec_tag == 0x11 &&
            (par->codec_type == AVMEDIA_TYPE_UNKNOWN || par->codec_type == AVMEDIA_TYPE_DATA ||
             par->codec_type == AVMEDIA_TYPE_AUDIO))
        {
            par->codec_type = AVMEDIA_TYPE_AUDIO;
            par->codec_id = AV_CODEC_ID_AAC_LATM;
            ffmpeg_printf(1, "stream %d (pid 0x%x): MPEG-TS type 0x11 without codec after the probe, set to AAC LATM\n",
                          stream->index, stream->id);
        }
    }
}

/* The track ID of a stream. AVStream.id belongs to the demuxer, which may
 * find the stream of a packet by it (FLV: the track number, 0 for every
 * stream of a file without multitrack), so it is read here, never changed.
 * HLS IDs identify playlists, so embedded audio and video share one. */
static int stream_track_id(const AVFormatContext *av, const AVStream *stream)
{
    if (!stream->id || is_hls_input(av))
        return stream->index;
    return stream->id;
}

static unsigned int g_startStreams; /* of the first input, when playing began */

/* HLS: a part of a playlist with other PIDs (an ad) comes as new streams, the
 * programme after it as the old ones again. A track whose playlist (the stream
 * id) had one stream of its type at the start goes with the packets. */
static void follow_playlist_stream(Track_t *track, AVStream *stream)
{
    AVFormatContext *av = avContextTab[0];
    AVStream *current = track ? (AVStream *)track->stream : NULL;
    unsigned int i, count = 0;

    if (!current || current == stream || track->AVIdx != 0 || !is_hls_input(av) ||
        stream->id != current->id ||
        get_codecpar(stream)->codec_type != get_codecpar(current)->codec_type ||
        get_codecpar(stream)->codec_id != get_codecpar(current)->codec_id)
        return;
    for (i = 0; i < g_startStreams && i < av->nb_streams; i++)
        if (av->streams[i]->id == stream->id &&
            get_codecpar(av->streams[i])->codec_type == get_codecpar(stream)->codec_type)
            count++;
    if (count != 1)
        return;
    ffmpeg_printf(1, "track %d goes on in stream %d\n", track->Id, stream->index);
    track->stream = stream;
}

/* A stream whose codec is not known yet (codec_id NONE, e.g. a private
 * MPEG-TS stream_type 0x80-0xFF) is left open by container_ffmpeg_update_tracks():
 * the MPEG-TS demuxer skips a discarded stream before it asks for probing
 * (request_probe), so discarding it at once prevented FFmpeg from ever
 * finding the codec. FFmpeg returns no packet of a stream while it probes
 * it; a packet that still comes with codec_id NONE means the probing found
 * nothing: the stream is discarded now (1, the packet is to be dropped),
 * so it costs no reading from here on. */
static int unprobed_stream_ended(AVStream *stream)
{
    enum AVMediaType type = get_codecpar(stream)->codec_type;
    if (stream->discard == AVDISCARD_ALL ||
        get_codecpar(stream)->codec_id != AV_CODEC_ID_NONE ||
        type == AVMEDIA_TYPE_AUDIO || type == AVMEDIA_TYPE_VIDEO ||
        type == AVMEDIA_TYPE_SUBTITLE)
        return 0;
    stream->discard = AVDISCARD_ALL;
    ffmpeg_printf(10, "stream %d: codec not found by probing, discarded\n", stream->index);
    return 1;
}

/*
 * Audio track switch of a live stream. The demuxer is seconds ahead of the
 * picture and nothing can be seeked: a track taken at the read position is
 * silent until the picture has got there. So the last packets of every audio
 * track are kept, and after a switch those of the new track are played again
 * from the position on screen, before anything else is read.
 *
 * Written by the play thread under the read lock, the switch takes the write
 * lock.
 */
#define AUDIO_BACKLOG_PACKETS 8192

typedef struct
{
    AVPacket *packet;
    int64_t pts; /* as written to the decoder */
} AudioBacklog_t;

static AudioBacklog_t audioBacklog[AUDIO_BACKLOG_PACKETS];
static uint32_t audioBacklogHead;    /* packets stored in all */
static uint32_t audioBacklogNext;    /* replay: the next one to look at */
static uint32_t audioBacklogEnd;     /* replay: up to here, none when equal */
static int audioBacklogStream = -1;  /* replay: the stream of the new track */
/* The position last read while playing, for a switch at which the decoder
 * gives none (a PTS of 0, as right after the flush of the switch before). */
#define AUDIO_POSITION_SAMPLE_US 500000
#define AUDIO_POSITION_MAX_AGE_US (10 * 1000000LL)
static unsigned long long int audioPosition;
static int64_t audioPositionUs;      /* when it was read */
static int64_t audioPositionAskedUs;
/* Now and then the decoder takes the whole replay at once instead of playing it
 * (gbquad4kpro, AAC): its clock is then seconds ahead of the picture and what
 * follows is silent until the picture gets there. For a while after a switch
 * the two clocks are compared, and the track is played again if so. */
#define AUDIO_CHECK_US (10 * 1000000LL)
#define AUDIO_CHECK_AHEAD (3 * 90000)
#define AUDIO_CHECK_CONFIRM_US 500000
static int64_t audioCheckUntilUs;    /* 0: nothing to watch */
static int64_t audioCheckAheadUs;    /* since when it is ahead, 0: it is not */
static int audioCheckTries;
extern int g_audioSwitchRestart __attribute__((weak)); /* linuxdvb_mipsel.c */

static void audio_backlog_clear(void)
{
    uint32_t i;
    for (i = 0; i < AUDIO_BACKLOG_PACKETS; i++)
        av_packet_free(&audioBacklog[i].packet);
    audioBacklogHead = audioBacklogNext = audioBacklogEnd = 0;
    audioPosition = 0;
    audioCheckUntilUs = 0;
}

static void audio_position_sample(Context_t *context)
{
    const int64_t now = av_gettime_relative();
    unsigned long long int position = 0;
    if (context->playback->isPaused)
    {
        /* the estimate would run on: none after a pause */
        audioPosition = 0;
        return;
    }
    if (now - audioPositionAskedUs < AUDIO_POSITION_SAMPLE_US)
        return;
    audioPositionAskedUs = now;
    if (context->output->Command(context, OUTPUT_PTS, &position) >= 0 && position)
    {
        audioPosition = position;
        audioPositionUs = now;
    }
}

/* the position now going by the last one read, 0: none */
static unsigned long long int audio_position_estimate(void)
{
    const int64_t age = av_gettime_relative() - audioPositionUs;
    if (!audioPosition || age < 0 || age > AUDIO_POSITION_MAX_AGE_US)
        return 0;
    return (audioPosition + age * 9 / 100) & (PTS_CLOCK_WRAP - 1);
}

static int32_t drm_audio_stream_dropped(const AVStream *st); /* drm_key_ffmpeg.c */

static int audio_backlog_usable(const Context_t *context)
{
    const AVFormatContext *av = avContextTab[0];
    if (!av || !av->iformat || avContextTab[1] || context->playback->isDash)
        return 0;
    const char *name = av->iformat->name;
    const int ts = !strcmp(name, "mpegts") || is_hls_input(av);
    /* live */
    if (av->duration <= 0)
        return !use_custom_io[0] && ts;
    /* files and VOD: also Matroska and MP4, which carry all their tracks */
    return ts || !strncmp(name, "matroska", 8) || !strncmp(name, "mov,", 4);
}

/* The demuxer is to give the packets of the other audio tracks too. HLS: only
 * those in the segments of the selected one (the stream id is the playlist),
 * a rendition of its own would have to be downloaded for this. */
static void audio_backlog_keep_streams(const Track_t *selected)
{
    AVFormatContext *av = avContextTab[0];
    const AVStream *current = selected ? (const AVStream *)selected->stream : NULL;
    unsigned int i;
    if (!current)
        return;
    for (i = 0; i < av->nb_streams; i++)
    {
        AVStream *st = av->streams[i];
        if (st->discard == AVDISCARD_ALL &&
            get_codecpar(st)->codec_type == AVMEDIA_TYPE_AUDIO &&
            get_codecpar(st)->codec_id != AV_CODEC_ID_NONE &&
            (!is_hls_input(av) || st->id == current->id) &&
            !drm_audio_stream_dropped(st))
            st->discard = AVDISCARD_DEFAULT;
    }
} 

static void audio_backlog_store(const AVPacket *packet, const AVStream *stream)
{
    AudioBacklog_t *entry = &audioBacklog[audioBacklogHead % AUDIO_BACKLOG_PACKETS];
    int64_t pts = INVALID_PTS_VALUE;
    /* before the clock has its base it maps to the timestamp of the source
     * itself: a replay from such a packet puts the audio hours ahead and the
     * decoder waits for it, silent. Only the first packets of a playback. */
    if (ptsClock.base_ready && packet->pts != AV_NOPTS_VALUE &&
        stream->time_base.den > 0 && stream->time_base.num > 0)
    {
        /* reads the clock only, it does not move it */
        pts = pts_clock_map(&ptsClock, 1, av_rescale_q(packet->pts, stream->time_base, (AVRational){1, 90000}));
        pts = pts < 0 ? INVALID_PTS_VALUE : pts & (PTS_CLOCK_WRAP - 1);
    }
    av_packet_free(&entry->packet);
    entry->packet = av_packet_clone(packet);
    entry->pts = pts;
    audioBacklogHead++;
}

/* the packets of stream_index from the position on are to be played again */
static void audio_backlog_replay(int stream_index, int64_t position)
{
    uint32_t i = audioBacklogHead > AUDIO_BACKLOG_PACKETS ? audioBacklogHead - AUDIO_BACKLOG_PACKETS : 0;
    audioBacklogNext = audioBacklogEnd = audioBacklogHead;
    audioBacklogStream = stream_index;
    for (; i != audioBacklogHead; i++)
    {
        const AudioBacklog_t *entry = &audioBacklog[i % AUDIO_BACKLOG_PACKETS];
        if (entry->packet && entry->packet->stream_index == stream_index &&
            entry->pts != INVALID_PTS_VALUE && pts_clock_difference(entry->pts, position) >= 0)
        {
            audioBacklogNext = i;
            break;
        }
    }
}

/* 1: the packets of stream_index reach back to the position */
static int audio_backlog_covers(int stream_index, int64_t position)
{
    uint32_t i = audioBacklogHead > AUDIO_BACKLOG_PACKETS ? audioBacklogHead - AUDIO_BACKLOG_PACKETS : 0;
    int first = 1;
    for (; i != audioBacklogHead; i++)
    {
        const AudioBacklog_t *entry = &audioBacklog[i % AUDIO_BACKLOG_PACKETS];
        if (!entry->packet || entry->packet->stream_index != stream_index ||
            entry->pts == INVALID_PTS_VALUE)
            continue;
        const int64_t after = pts_clock_difference(entry->pts, position);
        /* half a second may be missing at the start */
        if (first && after > 45000)
            return 0;
        first = 0;
        if (after >= 0)
            return 1;
    }
    return 0;
}

/* 1: packet is the next one to play again */
static int audio_backlog_read(AVPacket *packet, int64_t *pts)
{
    while (audioBacklogNext != audioBacklogEnd)
    {
        const AudioBacklog_t *entry = &audioBacklog[audioBacklogNext++ % AUDIO_BACKLOG_PACKETS];
        if (entry->packet && entry->packet->stream_index == audioBacklogStream)
        {
            AVPacket *copy = av_packet_clone(entry->packet);
            if (!copy)
                continue;
            av_packet_move_ref(packet, copy);
            av_packet_free(&copy);
            *pts = entry->pts;
            return 1;
        }
    }
    return 0;
}

/* play thread, with no replay running */
static void audio_switch_check(Context_t *context)
{
    const int64_t now = av_gettime_relative();
    int64_t video, audio;

    if (!audioCheckUntilUs || context->playback->isPaused)
        return;
    if (now > audioCheckUntilUs)
    {
        audioCheckUntilUs = 0;
        return;
    }
    video = LeadClock(0);
    audio = LeadClock(1);
    if (video <= 0 || audio <= 0 || pts_clock_difference(audio, video) < AUDIO_CHECK_AHEAD)
    {
        audioCheckAheadUs = 0;
        return;
    }
    if (!audioCheckAheadUs)
        audioCheckAheadUs = now;
    if (now - audioCheckAheadUs < AUDIO_CHECK_CONFIRM_US)
        return;
    audioCheckAheadUs = 0;
    audioCheckUntilUs = ++audioCheckTries < 2 ? now + AUDIO_CHECK_US : 0;
    ffmpeg_err("audio switch: the audio clock is %"PRId64" ms ahead of the picture, replaying again%s\n",
        pts_clock_difference(audio, video) / 90, audioCheckTries > 1 ? " with a decoder restart" : "");
    /* the second time the flush has not been enough */
    if (&g_audioSwitchRestart)
        g_audioSwitchRestart = audioCheckTries > 1;
    context->output->audio->Command(context, OUTPUT_SWITCH, (void *)"audio");
    if (&g_audioSwitchRestart)
        g_audioSwitchRestart = 0;
    audio_backlog_replay(audioBacklogStream, video);
}

static void select_subtitle_stream(AVFormatContext *av, int id)
{
    unsigned int i;
    if (!av->iformat || (!is_hls_input(av) &&
                         strcmp(av->iformat->name, "dash")))
        return;
    for (i = 0; i < av->nb_streams; i++)
        if (get_codecpar(av->streams[i])->codec_type == AVMEDIA_TYPE_SUBTITLE)
            av->streams[i]->discard = stream_track_id(av, av->streams[i]) == id ?
                AVDISCARD_DEFAULT : AVDISCARD_ALL;
}

void wma_software_decoder_set(const int32_t val)
{
    wma_software_decode = val;
}

void aac_software_decoder_set(const int32_t val)
{
    aac_software_decode = val;
}

void aac_latm_software_decoder_set(const int32_t val)
{
    aac_latm_software_decode = val;
}

void aac_pts_dejitter_set(const int32_t val)
{
    aac_pts_dejitter_ms = val > 0 ? val : 0;
}

void ac3_software_decoder_set(const int32_t val)
{
    ac3_software_decode = val;
}

void eac3_software_decoder_set(const int32_t val)
{
    eac3_software_decode = val;
}

void dts_software_decoder_set(const int32_t val)
{
    dts_software_decode = val;
}

void amr_software_decoder_set(const int32_t val)
{
    amr_software_decode = val;
}

void vorbis_software_decoder_set(const int32_t val)
{
    vorbis_software_decode = val;
}

void opus_software_decoder_set(const int32_t val)
{
    opus_software_decode = val;
}

/* picture in picture (--pip N): the number of the second video decoder, 0 for the main picture */
static int32_t pip_decoder = 0;

void pip_mode_set(const int32_t decoder)
{
    pip_decoder = decoder;
}

void stereo_software_decoder_set(const int32_t val)
{
    stereo_software_decoder = val;
}

/* The PCM writers take at most 8 channels (lpcm.c refuses more). A decoded
 * source with more, AC-4 7.1.4 has 12, is mixed down to 7.1. */
#define PCM_MAX_CHANNELS 8

static int32_t pcm_out_channels(const int32_t in_channels)
{
    return in_channels > PCM_MAX_CHANNELS ? PCM_MAX_CHANNELS : in_channels;
}

/* For S16 output swresample scales a downmix matrix until no output can
 * clip (rematrix_maxval 1.0). With the four height channels folded in that
 * costs 5 dB on 7.1 and up to 12 dB on stereo (-s) against the source;
 * 3.0 keeps the level of the AC-4 7.1.4 samples of the FFmpeg test suite
 * without a clipped sample. Fewer channels keep the swresample default. */
static double pcm_rematrix_maxval(const int32_t in_channels)
{
    return in_channels > PCM_MAX_CHANNELS ? 3.0 : 0.0;
}

void pcm_audio_channel_set(const int32_t val)
{
    pcm_audio_channel = val;
}

/* Interleaved S16 stereo: the left or the right channel on both. */
static void pcm_select_channel(int16_t *samples, int32_t frames, int32_t channel)
{
    int32_t from = 0 == channel ? 0 : 1;
    int32_t i;
    if (1 == channel || 0 > channel || 2 < channel)
        return;
    for (i = 0; i < frames; i++)
        samples[2 * i + 1 - from] = samples[2 * i + from];
}

void insert_pcm_as_lpcm_set(const int32_t val)
{
    insert_pcm_as_lpcm = val;
}

void pcm_resampling_set(const int32_t val)
{
    pcm_resampling = val;
}

void mp3_software_decoder_set(const int32_t val)
{
    mp3_software_decode = val;
}

void rtmp_proto_impl_set(const int32_t val)
{
    rtmp_proto_impl = val;
}

void flv2mpeg4_converter_set(const int32_t val)
{
    flv2mpeg4_converter = val;
}

int32_t ffmpeg_av_dict_set(const char *key, const char *value, int32_t flags)
{
    return av_dict_set(&g_avio_opts, key, value, flags);
}

/* The video part of Codec2Encoding(): NULL for a codec without an encoding.
 * On its own, so that the variant selection can ask without the audio part. */
static char* VideoCodec2Encoding(int32_t codec_id, int32_t *version)
{
    switch (codec_id)
    {
    case AV_CODEC_ID_MPEG1VIDEO:
        return "V_MPEG1";
    case AV_CODEC_ID_MPEG2VIDEO:
        return "V_MPEG2";
    case AV_CODEC_ID_MJPEG:
        return "V_MJPEG";
    case AV_CODEC_ID_H263:
    case AV_CODEC_ID_H263P:
    case AV_CODEC_ID_H263I:
        return "V_H263";
    case AV_CODEC_ID_FLV1:
        return flv2mpeg4_converter ? "V_MPEG4" : "V_FLV";
    case AV_CODEC_ID_VP5:
    case AV_CODEC_ID_VP6:
    case AV_CODEC_ID_VP6F:
        return "V_VP6";
    case AV_CODEC_ID_VP8:
        return "V_VP8";
#if LIBAVCODEC_VERSION_MAJOR > 54
    case AV_CODEC_ID_VP9:
        return "V_VP9";
#endif
    case AV_CODEC_ID_RV10:
    case AV_CODEC_ID_RV20:
        return "V_RV20";
    case AV_CODEC_ID_RV30:
        return "V_RV30";
    case AV_CODEC_ID_RV40:
        return "V_RV40";
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(58, 21, 100)
    case AV_CODEC_ID_AVS2:
        return "V_AVS2";
#endif
    case AV_CODEC_ID_MPEG4:
        return "V_MPEG4";
#if LIBAVCODEC_VERSION_MAJOR < 53
    case AV_CODEC_ID_XVID:
#endif
#ifdef HAVE_DREAMNEXTGEN
    case AV_CODEC_ID_MSMPEG4V3:
        return "V_DIVX3";
#endif
    case AV_CODEC_ID_MSMPEG4V1:
    case AV_CODEC_ID_MSMPEG4V2:
#ifndef HAVE_DREAMNEXTGEN
    case AV_CODEC_ID_MSMPEG4V3:
#endif
        return "V_MPEG4"; //"V_DIVX3";
    case AV_CODEC_ID_WMV1:
        *version = 1;
        return "V_WMV";
    case AV_CODEC_ID_WMV2:
        *version = 2;
        return "V_WMV";
    case AV_CODEC_ID_WMV3:
        *version = 3;
        return "V_WMV";
    case AV_CODEC_ID_VC1:
        return "V_VC1";
    case AV_CODEC_ID_H264:
#if LIBAVCODEC_VERSION_MAJOR < 54
    case AV_CODEC_ID_FFH264:
#endif
        return "V_MPEG4/ISO/AVC";
#if LIBAVCODEC_VERSION_INT > AV_VERSION_INT(55, 92, 100)
    case AV_CODEC_ID_HEVC:
    // case AV_CODEC_ID_H265:
        return "V_HEVC";
#endif
#ifdef HAVE_DREAMNEXTGEN
    /* AVS video from libav is AV_CODEC_ID_CAVS, AV_CODEC_ID_AVS is an
     * unrelated game codec */
    case AV_CODEC_ID_CAVS:
#else
    case AV_CODEC_ID_AVS:
#endif
        return "V_AVS";
    }
    return NULL;
}

static int TrueHDPassthrough(void);
static int HisiPassthrough(void);
static int BcmPassthrough(void);
static int HisiSetToDownmix(void);
static char* HisiAvPlayEncoding(int32_t codec_id);

static char* Codec2Encoding(int32_t codec_id, int32_t media_type, uint8_t *extradata, int extradata_size, int profile, int32_t *version)
{
    char *video = VideoCodec2Encoding(codec_id, version);
    ffmpeg_printf(10, "Codec ID: %d (%.8x)\n", codec_id, codec_id);
    if (video)
        return video;
    /* the AVPLAY output takes decoded audio only */
    if (AVMEDIA_TYPE_AUDIO == media_type && HisiAvPlayWanted())
        return HisiAvPlayEncoding(codec_id);
    switch (codec_id)
    {
    case AV_CODEC_ID_MP2:
        return "A_MPEG/L3";
    case AV_CODEC_ID_MP3:
        return (mp3_software_decode) ? "A_IPCM" : "A_MP3";
    case AV_CODEC_ID_AAC:
        if (extradata_size >= 2) {
            MPEG4AudioConfig m4ac;
            int off;
            /* the log line below reads object_type also when the parse fails */
            memset(&m4ac, 0, sizeof(m4ac));
            off = avpriv_mpeg4audio_get_config(&m4ac, extradata, extradata_size * 8, 1);
            ffmpeg_printf(1,"aac [%d] off[%d]\n", m4ac.object_type, off);
            if (off < 0) {
                return "A_IPCM";
            }
            else if (AOT_USAC_NOSBR == m4ac.object_type) {
                // xHE-AAC (USAC) is object type 42: the bundled mpeg4audio.h still names that AOT_USAC_NOSBR
                // ADTS has no profile for it, the AAC writer would send it as AAC-LC
                return "A_IPCM";
            }
            else if (m4ac.chan_config > 7) {
                // 11-13 (6.1, 7.1): the ADTS header of the AAC writer has 3 bits
                // for the channel configuration and would make 3-5 of them
                return "A_IPCM";
            }
            else if (0 == m4ac.chan_config && STB_HISILICON != GetSTBType()) {
                // according to https://wiki.multimedia.cx/index.php/ADTS
                // "MPEG-4 Channel Configuration  - in the case of 0, the channel configuration is sent via an inband PCE"
                // we already have AAC_LATM formatter which will include PCE
                return (aac_latm_software_decode) ? "A_IPCM" : "A_AAC_LATM";
            }
        }
        return (aac_software_decode) ? "A_IPCM" : "A_AAC";
    case AV_CODEC_ID_AAC_LATM:
        return (aac_latm_software_decode) ? "A_IPCM" : "A_AAC_LATM";
    case AV_CODEC_ID_AC3:
        return  (ac3_software_decode) ? "A_IPCM" : "A_AC3";
    case AV_CODEC_ID_EAC3:
        return  (eac3_software_decode) ? "A_IPCM" : "A_EAC3";
    case AV_CODEC_ID_DTS:
        return (dts_software_decode) ? "A_IPCM" : "A_DTS";
    case AV_CODEC_ID_WMAV1:
        return "A_IPCM";
    /* The Vu+ audio driver plays the WMA bypass values of the writers
     * (0x20, 0x21) as MPEG without an error, and its own WMA modes do not
     * take this data either; the Vu+ images build their GStreamer sink
     * without WMA. Vorbis and Opus have no decoder there at all. */
    case AV_CODEC_ID_WMAV2:
        return (wma_software_decode || STB_VUPLUS == GetSTBType()) ? "A_IPCM" : "A_WMA";
    case AV_CODEC_ID_WMAPRO:
        return (wma_software_decode || STB_VUPLUS == GetSTBType()) ? "A_IPCM" : "A_WMA/PRO";
    case AV_CODEC_ID_WMALOSSLESS:
        return "A_IPCM";
    /* decoded to PCM, except on the GTX Combo: its audio service plays
     * TrueHD/MLP as PCM or HBR passthrough by the TrueHD setting of enigma2;
     * still decoded there for -K and when it is to be transcoded */
    case AV_CODEC_ID_TRUEHD:
    case AV_CODEC_ID_MLP:
        if (AV_CODEC_ID_TRUEHD == codec_id && HisiPassthrough())
            return HISI_AO_TRUEHD;
        if (AV_CODEC_ID_TRUEHD == codec_id && BcmPassthrough())
            return BCM_AO_TRUEHD;
        return TrueHDPassthrough() ? "A_TRUEHD" : "A_IPCM";
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 21, 100)
    /* no receiver decodes AC-4: always the software decoder */
    case AV_CODEC_ID_AC4:
        return "A_IPCM";
#endif
    case AV_CODEC_ID_RA_144:
        return "A_IPCM";
    case AV_CODEC_ID_RA_288:
        return "A_IPCM";
    case AV_CODEC_ID_FLAC:
        return "A_IPCM";
    case AV_CODEC_ID_PCM_S8:
    case AV_CODEC_ID_PCM_U8:
    case AV_CODEC_ID_PCM_S16LE:
    case AV_CODEC_ID_PCM_S16BE:
    case AV_CODEC_ID_PCM_U16LE:
    case AV_CODEC_ID_PCM_U16BE:
    case AV_CODEC_ID_PCM_S24LE:
    case AV_CODEC_ID_PCM_S24BE:
    case AV_CODEC_ID_PCM_U24LE:
    case AV_CODEC_ID_PCM_U24BE:
    case AV_CODEC_ID_PCM_S32LE:
    case AV_CODEC_ID_PCM_S32BE:
    case AV_CODEC_ID_PCM_U32LE:
    case AV_CODEC_ID_PCM_U32BE:
        /* HiSilicon set to downmix: always through the resampler, which
         * makes stereo of at most 48 kHz */
        return (pcm_resampling || (STB_HISILICON == GetSTBType() && HisiSetToDownmix())) ? "A_IPCM" : "A_PCM";
    /* DVD and Blu-ray LPCM: decoded, and written as DVD LPCM */
    case AV_CODEC_ID_PCM_DVD:
    case AV_CODEC_ID_PCM_BLURAY:
        return "A_LPCM";
    case AV_CODEC_ID_AMR_NB:
    case AV_CODEC_ID_AMR_WB:
        return amr_software_decode ? "A_IPCM" : "A_AMR";
    case AV_CODEC_ID_VORBIS:
        return (vorbis_software_decode || STB_VUPLUS == GetSTBType()) ? "A_IPCM" : "A_VORBIS";
    case AV_CODEC_ID_OPUS :
        return (opus_software_decode || STB_VUPLUS == GetSTBType()) ? "A_IPCM" : "A_OPUS";

/* In exteplayer3 embedded text subtitle simple printed
 * to output like other data.  Maybe worth to consider is to use
 * linux socket or pipe to put
 */

/* subtitle */
    case AV_CODEC_ID_SSA:
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(55, 3, 100)
    case AV_CODEC_ID_ASS:
#endif
        return "S_TEXT/ASS"; /* Hellmaster1024: seems to be ASS instead of SSA */
    case AV_CODEC_ID_DVD_SUBTITLE:
    case AV_CODEC_ID_DVB_TELETEXT:
//    case CODEC_ID_DVB_TELETEXT:
//        return "S_TEXT/SRT"; /* fixme */
    case AV_CODEC_ID_MOV_TEXT:
        return "S_TEXT/MOV";
    case AV_CODEC_ID_TEXT: ///< raw UTF-8 text
        return "S_TEXT/UTF-8";
    case AV_CODEC_ID_SRT:
        return "S_TEXT/SRT";
    case AV_CODEC_ID_SUBRIP:
        return "S_TEXT/SUBRIP";
    case AV_CODEC_ID_WEBVTT:
        return "S_TEXT/WEBVTT";
    case AV_CODEC_ID_HDMV_PGS_SUBTITLE:
        return "S_GRAPHIC/PGS";
    case AV_CODEC_ID_DVB_SUBTITLE:
        return "S_GRAPHIC/DVB";
    case AV_CODEC_ID_XSUB:
        return "S_GRAPHIC/XSUB";
    case AV_CODEC_ID_EIA_608:
        return "S_TEXT/EIA608";
    default:
        ffmpeg_err("Codec ID %d (%.8x) not found\n", codec_id, codec_id);
        // Default to injected-pcm for unhandled audio types.
        if (media_type == AVMEDIA_TYPE_AUDIO)
        {
            return "A_IPCM";
        }
        ffmpeg_err("Codec ID %d (%.8x) not found\n", codec_id, codec_id);
    }
    return NULL;
}

/* FFmpeg before 6.1 has the FF_PROFILE_ names only, FFmpeg 8 the AV_PROFILE_
 * names only. The profiles that came with 6.1 or later are tested with
 * #ifdef where they are used. */
#ifndef AV_PROFILE_AAC_LOW
#define AV_PROFILE_AAC_LOW       FF_PROFILE_AAC_LOW
#define AV_PROFILE_AAC_HE        FF_PROFILE_AAC_HE
#define AV_PROFILE_AAC_HE_V2     FF_PROFILE_AAC_HE_V2
#define AV_PROFILE_AAC_LD        FF_PROFILE_AAC_LD
#define AV_PROFILE_AAC_ELD       FF_PROFILE_AAC_ELD
#define AV_PROFILE_MPEG2_AAC_LOW FF_PROFILE_MPEG2_AAC_LOW
#define AV_PROFILE_MPEG2_AAC_HE  FF_PROFILE_MPEG2_AAC_HE
#define AV_PROFILE_DTS_ES        FF_PROFILE_DTS_ES
#define AV_PROFILE_DTS_96_24     FF_PROFILE_DTS_96_24
#define AV_PROFILE_DTS_HD_HRA    FF_PROFILE_DTS_HD_HRA
#define AV_PROFILE_DTS_HD_MA     FF_PROFILE_DTS_HD_MA
#define AV_PROFILE_DTS_EXPRESS   FF_PROFILE_DTS_EXPRESS
#endif

#define AUDIO_DESC_EAC3       "Dolby Digital +"
#define AUDIO_DESC_EAC3_ATMOS "Dolby Atmos"

/* Name of an audio codec for display, as precise as codec id and profile
 * allow. The result is a constant string, NULL if FFmpeg has no name. */
static const char *Codec2AudioDescription(int32_t codec_id, int profile)
{
    const char *name;

    switch (codec_id)
    {
    case AV_CODEC_ID_DTS:
        /* the names of eServiceMP3: DTS:X is carried in DTS-HD MA */
#ifdef AV_PROFILE_DTS_HD_MA_X_IMAX
        if (profile == AV_PROFILE_DTS_HD_MA_X_IMAX)
            return "DTS-HD MA + DTS:X IMAX";
#endif
#ifdef AV_PROFILE_DTS_HD_MA_X
        if (profile == AV_PROFILE_DTS_HD_MA_X)
            return "DTS-HD MA + DTS:X";
#endif
        if (profile == AV_PROFILE_DTS_HD_MA)
            return "DTS-HD MA";
        if (profile == AV_PROFILE_DTS_HD_HRA)
            return "DTS-HD HRA";
        if (profile == AV_PROFILE_DTS_EXPRESS)
            return "DTS Express";
        if (profile == AV_PROFILE_DTS_ES)
            return "DTS-ES";
        if (profile == AV_PROFILE_DTS_96_24)
            return "DTS 96/24";
        return "DTS";
    case AV_CODEC_ID_AC3:
        return "Dolby Digital";
    case AV_CODEC_ID_EAC3:
#ifdef AV_PROFILE_EAC3_DDP_ATMOS
        if (profile == AV_PROFILE_EAC3_DDP_ATMOS)
            return AUDIO_DESC_EAC3_ATMOS;
#endif
        return AUDIO_DESC_EAC3;
    case AV_CODEC_ID_TRUEHD:
        return "Dolby TrueHD";
    case AV_CODEC_ID_MLP:
        return "MLP";
    case AV_CODEC_ID_MP2:
        return "MP2";
    case AV_CODEC_ID_MP3:
        return "MP3";
    case AV_CODEC_ID_AAC:
    case AV_CODEC_ID_AAC_LATM:
        if (profile == AV_PROFILE_AAC_LOW || profile == AV_PROFILE_MPEG2_AAC_LOW)
            return "AAC-LC";
        if (profile == AV_PROFILE_AAC_HE || profile == AV_PROFILE_MPEG2_AAC_HE)
            return "HE-AAC";
        if (profile == AV_PROFILE_AAC_HE_V2)
            return "HE-AAC v2";
        if (profile == AV_PROFILE_AAC_LD)
            return "AAC-LD";
        if (profile == AV_PROFILE_AAC_ELD)
            return "AAC-ELD";
#ifdef AV_PROFILE_AAC_USAC
        if (profile == AV_PROFILE_AAC_USAC)
            return "xHE-AAC";
#endif
        return "AAC";
    case AV_CODEC_ID_WMAV1:
    case AV_CODEC_ID_WMAV2:
        return "WMA";
    case AV_CODEC_ID_WMAPRO:
        return "WMA Pro";
    case AV_CODEC_ID_WMALOSSLESS:
        return "WMA Lossless";
    case AV_CODEC_ID_RA_144:
        return "RealAudio 14.4";
    case AV_CODEC_ID_RA_288:
        return "RealAudio 28.8";
    case AV_CODEC_ID_FLAC:
        return "FLAC";
    case AV_CODEC_ID_AMR_NB:
        return "AMR";
    case AV_CODEC_ID_AMR_WB:
        return "AMR-WB";
    case AV_CODEC_ID_VORBIS:
        return "Vorbis";
    case AV_CODEC_ID_OPUS:
        return "Opus";
    case AV_CODEC_ID_MP1:
        return "MPEG Layer I";
    case AV_CODEC_ID_ALAC:
        return "ALAC";
    case AV_CODEC_ID_WAVPACK:
        return "WavPack";
    case AV_CODEC_ID_APE:
        return "APE";
    case AV_CODEC_ID_TTA:
        return "TTA";
    case AV_CODEC_ID_SPEEX:
        return "Speex";
    case AV_CODEC_ID_PCM_ALAW:
        return "A-law";
    case AV_CODEC_ID_PCM_MULAW:
        return "mu-law";
    case AV_CODEC_ID_PCM_DVD:
    case AV_CODEC_ID_PCM_BLURAY:
        return "LPCM";
    default:
        break;
    }

    /* the name FFmpeg has for the codec, "unknown_codec" if it has none */
    name = avcodec_get_name((enum AVCodecID)codec_id);
    if (!name)
        return NULL;
    if (!strncmp(name, "pcm_", 4))
        return "PCM";
    if (!strncmp(name, "dsd_", 4))
        return "DSD";
    return name;
}

/* ------------------------------------------------------------------ */
/* Dolby Atmos in E-AC-3                                              */
/*                                                                    */
/* The profile FFmpeg reports is a snapshot of the frames it probed   */
/* when the stream was opened. In a broadcast Atmos can start later   */
/* and end again. Atmos in E-AC-3 is Joint Object Coding, signalled   */
/* in the additional bitstream information of the syncframe header    */
/* (ETSI TS 103 420: flag_ec3_extension_type_a and a complexity index */
/* other than 0). The headers of the packets that are played anyway   */
/* are parsed; nothing is read or decoded for it.                     */
/* ------------------------------------------------------------------ */
typedef struct
{
    const uint8_t *data;
    size_t         size;
    size_t         bitpos;
    int            ok;
} eac3_bits_t;

static uint32_t eac3_bits_read(eac3_bits_t *br, unsigned int n)
{
    uint32_t value = 0;

    if (!br->ok || n > br->size * 8 - br->bitpos)
    {
        br->ok = 0;
        return 0;
    }
    while (n--)
    {
        value = (value << 1) | ((br->data[br->bitpos >> 3] >> (7 - (br->bitpos & 7))) & 1);
        ++br->bitpos;
    }
    return value;
}

static void eac3_bits_skip(eac3_bits_t *br, unsigned int n)
{
    if (!br->ok || n > br->size * 8 - br->bitpos)
        br->ok = 0;
    else
        br->bitpos += n;
}

/* Parses the header (bsi) of one E-AC-3 syncframe, ETSI TS 102 366 E.1.2.
 * Returns 1 for a valid frame of substream 0 with its size in *frame_size;
 * *atmos is set if the frame signals JOC. */
static int eac3_parse_frame(const uint8_t *data, size_t size, unsigned int *frame_size, int *atmos)
{
    eac3_bits_t br = { data, size, 0, 1 };
    unsigned int i, frame_type, substreamid, sr_code, num_blocks, channel_mode, lfe_on, bitstream_id;

    *frame_size = 0;
    *atmos = 0;

    if (!data || size < 7)
        return 0;
    if (eac3_bits_read(&br, 16) != 0x0b77)
        return 0;

    frame_type  = eac3_bits_read(&br, 2);
    substreamid = eac3_bits_read(&br, 3);
    *frame_size = (eac3_bits_read(&br, 11) + 1) << 1;
    sr_code     = eac3_bits_read(&br, 2);

    num_blocks = 6;
    if (sr_code == 3)
    {
        if (eac3_bits_read(&br, 2) == 3)
            return 0;
    }
    else
    {
        static const unsigned int blocks[4] = { 1, 2, 3, 6 };
        num_blocks = blocks[eac3_bits_read(&br, 2)];
    }

    channel_mode = eac3_bits_read(&br, 3);
    lfe_on       = eac3_bits_read(&br, 1);

    if (!br.ok || frame_type == 3 || substreamid != 0 || *frame_size < 7 || *frame_size > size)
        return 0;

    /* the header is inside the frame, nothing behind it is looked at */
    br.size = *frame_size;

    bitstream_id = eac3_bits_read(&br, 5);
    if (!br.ok || bitstream_id <= 10 || bitstream_id > 16)
        return 0;

    /* volume control parameters */
    for (i = 0; i < (channel_mode ? 1U : 2U); ++i)
    {
        eac3_bits_skip(&br, 5);                 /* dialnorm */
        if (eac3_bits_read(&br, 1))
            eac3_bits_skip(&br, 8);             /* compression */
    }

    /* dependent stream channel map */
    if (frame_type == 1)
    {
        if (eac3_bits_read(&br, 1))
            eac3_bits_skip(&br, 16);
    }

    /* mixing metadata */
    if (eac3_bits_read(&br, 1))
    {
        if (channel_mode > 2)
        {
            eac3_bits_skip(&br, 2);             /* preferred downmix */
            if (channel_mode & 1)
                eac3_bits_skip(&br, 6);         /* center mix levels */
            if (channel_mode & 4)
                eac3_bits_skip(&br, 6);         /* surround mix levels */
        }

        if (lfe_on && eac3_bits_read(&br, 1))
            eac3_bits_skip(&br, 5);

        if (frame_type == 0)
        {
            for (i = 0; i < (channel_mode ? 1U : 2U); ++i)
            {
                if (eac3_bits_read(&br, 1))
                    eac3_bits_skip(&br, 6);     /* program scale factor */
            }

            if (eac3_bits_read(&br, 1))
                eac3_bits_skip(&br, 6);         /* external program scale factor */

            switch (eac3_bits_read(&br, 2))     /* mix control type */
            {
                case 1:
                    eac3_bits_skip(&br, 5);
                    break;
                case 2:
                    eac3_bits_skip(&br, 12);
                    break;
                case 3:
                {
                    unsigned int mix_data_size = (eac3_bits_read(&br, 5) + 2) << 3;
                    eac3_bits_skip(&br, mix_data_size);
                    break;
                }
                default:
                    break;
            }

            if (channel_mode < 2)
            {
                for (i = 0; i < (channel_mode ? 1U : 2U); ++i)
                {
                    if (eac3_bits_read(&br, 1))
                        eac3_bits_skip(&br, 14); /* pan information */
                }
            }

            if (eac3_bits_read(&br, 1))         /* frame mixing configuration */
            {
                for (i = 0; i < num_blocks; ++i)
                {
                    if (num_blocks == 1 || eac3_bits_read(&br, 1))
                        eac3_bits_skip(&br, 5);
                }
            }
        }
    }

    /* informational metadata */
    if (eac3_bits_read(&br, 1))
    {
        eac3_bits_skip(&br, 3);                 /* bsmod */
        eac3_bits_skip(&br, 2);                 /* copyright + original */

        if (channel_mode == 2)
            eac3_bits_skip(&br, 4);             /* surround + headphone mode */
        if (channel_mode >= 6)
            eac3_bits_skip(&br, 2);             /* surround EX mode */

        for (i = 0; i < (channel_mode ? 1U : 2U); ++i)
        {
            if (eac3_bits_read(&br, 1))
                eac3_bits_skip(&br, 8);         /* audio production information */
        }

        if (sr_code != 3)
            eac3_bits_skip(&br, 1);             /* source sample rate code */
    }

    if (frame_type == 0 && num_blocks != 6)
        eac3_bits_skip(&br, 1);                 /* converter sync */

    if (frame_type == 2)
    {
        int have_original_size = (num_blocks == 6);
        if (!have_original_size)
            have_original_size = eac3_bits_read(&br, 1) != 0;
        if (have_original_size)
            eac3_bits_skip(&br, 6);
    }

    if (!br.ok)
        return 0;

    /* additional bitstream information */
    if (eac3_bits_read(&br, 1))
    {
        unsigned int addbsil = eac3_bits_read(&br, 6);
        unsigned int flag, complexity = 0;

        if (!br.ok)
            return 0;

        eac3_bits_skip(&br, 7);
        flag = eac3_bits_read(&br, 1);
        if (br.ok && flag && addbsil >= 1)
            complexity = eac3_bits_read(&br, 8);
        *atmos = br.ok && flag && addbsil >= 1 && complexity >= 1;
    }

    return br.ok;
}

/* Size of an AC-3 syncframe (bsid <= 10), 0 if it is not valid. */
static unsigned int ac3_core_frame_size(const uint8_t *data, size_t size)
{
    static const unsigned int bitrates[19] = {
        32, 40, 48, 56, 64, 80, 96, 112, 128, 160,
        192, 224, 256, 320, 384, 448, 512, 576, 640
    };
    unsigned int fscod, frame_size_code, bitrate;

    if (size < 7 || data[0] != 0x0b || data[1] != 0x77)
        return 0;

    fscod           = data[4] >> 6;
    frame_size_code = data[4] & 0x3f;
    if ((data[5] >> 3) > 10 || fscod == 3 || frame_size_code > 37)
        return 0;

    bitrate = bitrates[frame_size_code >> 1];
    switch (fscod)
    {
        case 0:  return bitrate * 4;
        case 1:  return (((bitrate * 320) / 147) + (frame_size_code & 1)) * 2;
        case 2:  return bitrate * 6;
        default: return 0;
    }
}

/* Walks the syncframes of one packet, 8 at most; 1 if one signals JOC. */
static int eac3_packet_has_atmos(const uint8_t *data, size_t size)
{
    size_t offset = 0;
    unsigned int frame;

    if (!data || size < 7 || data[0] != 0x0b || data[1] != 0x77)
        return 0;

    for (frame = 0; frame < 8 && offset + 7 <= size; ++frame)
    {
        unsigned int frame_size = 0;
        int atmos = 0;

        if ((data[offset + 5] >> 3) <= 10)
        {
            /* AC-3 frame in front of the E-AC-3 frames */
            frame_size = ac3_core_frame_size(data + offset, size - offset);
            if (!frame_size || frame_size > size - offset)
                break;
            offset += frame_size;
            continue;
        }

        if (!eac3_parse_frame(data + offset, size - offset, &frame_size, &atmos))
            break;
        if (atmos)
            return 1;
        offset += frame_size;
    }
    return 0;
}

/* Bits per sample of a lossless audio stream (PCM, FLAC, TrueHD, DTS-HD
 * MA, ...), 0 for lossy codecs, whose sample format says nothing about
 * the source. */
static int audio_bits_per_sample(const AVCodecParameters *par)
{
    const AVCodecDescriptor *desc = avcodec_descriptor_get(par->codec_id);
    int lossless = desc && (desc->props & AV_CODEC_PROP_LOSSLESS) && !(desc->props & AV_CODEC_PROP_LOSSY);

    if (par->codec_id == AV_CODEC_ID_DTS)
    {
        lossless = par->profile == AV_PROFILE_DTS_HD_MA;
#ifdef AV_PROFILE_DTS_HD_MA_X
        lossless = lossless || par->profile == AV_PROFILE_DTS_HD_MA_X;
#endif
#ifdef AV_PROFILE_DTS_HD_MA_X_IMAX
        lossless = lossless || par->profile == AV_PROFILE_DTS_HD_MA_X_IMAX;
#endif
    }
    if (!lossless)
        return 0;
    if (par->bits_per_raw_sample > 0)
        return par->bits_per_raw_sample;
    return par->bits_per_coded_sample > 0 ? par->bits_per_coded_sample : 0;
}

/* The values of an audio stream for a_l and a_c. */
static void audio_stream_info(AVStream *stream, AudioStreamInfo_t *info)
{
    AVCodecParameters *par = get_codecpar(stream);

    memset(info, 0, sizeof(*info));
    info->sample_rate = par->sample_rate > 0 ? par->sample_rate : 0;
    info->bit_rate = stream_bit_rate(stream);
    info->bits_per_sample = audio_bits_per_sample(par);
#if HAVE_CH_LAYOUT
    if (par->ch_layout.order != AV_CHANNEL_ORDER_UNSPEC && par->ch_layout.nb_channels > 0 &&
        av_channel_layout_describe(&par->ch_layout, info->channel_layout, sizeof(info->channel_layout)) < 0)
    {
        info->channel_layout[0] = '\0';
    }
#else
    if (par->channel_layout && par->channels > 0)
    {
        av_get_channel_layout_string(info->channel_layout, sizeof(info->channel_layout), par->channels, par->channel_layout);
    }
#endif
}

/* The name of the default layout of a channel count ("stereo", "5.1"),
 * "" if FFmpeg has none */
static void audio_default_layout(int channels, char *buf, size_t size)
{
#if HAVE_CH_LAYOUT
    AVChannelLayout layout;

    av_channel_layout_default(&layout, channels);
    if (layout.order == AV_CHANNEL_ORDER_UNSPEC || av_channel_layout_describe(&layout, buf, size) < 0)
        buf[0] = '\0';
    av_channel_layout_uninit(&layout);
#else
    int64_t layout = av_get_default_channel_layout(channels);

    buf[0] = '\0';
    if (layout)
        av_get_channel_layout_string(buf, size, channels, layout);
#endif
}

/* Profile and level as ffprobe and media players name them: "High@4.1",
 * "Main 10@5.1"; the profile alone if the level is unknown, "" without a
 * profile. */
static void video_profile_level(const AVCodecParameters *par, char *buf, size_t size)
{
    const char *profile = avcodec_profile_name(par->codec_id, par->profile);
    const int level = par->level;

    buf[0] = '\0';
    if (!profile)
        return;
    if (level <= 0)
        snprintf(buf, size, "%s", profile);
    else if (par->codec_id == AV_CODEC_ID_H264 && level == 9)
        snprintf(buf, size, "%s@1b", profile);
    else if (par->codec_id == AV_CODEC_ID_H264 || par->codec_id == AV_CODEC_ID_VP9)
        snprintf(buf, size, "%s@%d.%d", profile, level / 10, level % 10);
    else if (par->codec_id == AV_CODEC_ID_HEVC)
        snprintf(buf, size, "%s@%d.%d", profile, level / 30, level % 30 / 3);
    else if (par->codec_id == AV_CODEC_ID_AV1)
        snprintf(buf, size, "%s@%d.%d", profile, 2 + (level >> 2), level & 3);
    else
        snprintf(buf, size, "%s@%d", profile, level);
}

/* Dolby Vision profile of the configuration record of the stream, 0 if none. */
static int video_dv_profile(AVStream *stream)
{
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 100)
    const AVCodecParameters *par = get_codecpar(stream);
    const AVPacketSideData *sd = av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data,
                                                         AV_PKT_DATA_DOVI_CONF);

    if (sd && sd->size >= sizeof(AVDOVIDecoderConfigurationRecord))
        return ((const AVDOVIDecoderConfigurationRecord *)sd->data)->dv_profile;
#elif LIBAVCODEC_VERSION_MAJOR >= 59
    size_t size = 0;
    const uint8_t *data = av_stream_get_side_data(stream, AV_PKT_DATA_DOVI_CONF, &size);

    if (data && size >= sizeof(AVDOVIDecoderConfigurationRecord))
        return ((const AVDOVIDecoderConfigurationRecord *)data)->dv_profile;
#else
    (void)stream;
#endif
    return 0;
}

/* The HDR10 metadata of the stream (Matroska Colour, MP4 mdcv / clli) as a prefix SEI NAL unit in Annex B form, with the
 * mastering display colour volume (137) and the content light level (144) messages. Returns its length, 0 if the
 * stream has none. */
static const uint8_t *video_side_data(AVStream *stream, enum AVPacketSideDataType type, size_t *size)
{
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(60, 31, 100)
    const AVCodecParameters *par = get_codecpar(stream);
    const AVPacketSideData *sd = av_packet_side_data_get(par->coded_side_data, par->nb_coded_side_data, type);

    *size = sd ? sd->size : 0;
    return sd ? sd->data : NULL;
#elif LIBAVCODEC_VERSION_MAJOR >= 59
    *size = 0;
    return av_stream_get_side_data(stream, type, size);
#else
    (void)stream; (void)type;
    *size = 0;
    return NULL;
#endif
}

static size_t video_hdr_sei(AVStream *stream, uint8_t *out, size_t cap)
{
    uint8_t rbsp[48];
    size_t n = 0, size = 0, o = 0;
    int zeros = 0;
    const uint8_t *data;
    unsigned int i;

    data = video_side_data(stream, AV_PKT_DATA_MASTERING_DISPLAY_METADATA, &size);
    if (data && size >= sizeof(AVMasteringDisplayMetadata))
    {
        const AVMasteringDisplayMetadata *m = (const AVMasteringDisplayMetadata *)data;

        if (m->has_primaries && m->has_luminance)
        {
            /* G, B, R as H.265 D.2.28 has them; FFmpeg has R, G, B */
            static const int order[3] = { 1, 2, 0 };
            uint32_t v[10];
            uint32_t maxl = (uint32_t)lrint(av_q2d(m->max_luminance) * 10000);
            uint32_t minl = (uint32_t)lrint(av_q2d(m->min_luminance) * 10000);

            for (i = 0; i < 3; i++)
            {
                v[2 * i]     = (uint32_t)lrint(av_q2d(m->display_primaries[order[i]][0]) * 50000);
                v[2 * i + 1] = (uint32_t)lrint(av_q2d(m->display_primaries[order[i]][1]) * 50000);
            }
            v[6] = (uint32_t)lrint(av_q2d(m->white_point[0]) * 50000);
            v[7] = (uint32_t)lrint(av_q2d(m->white_point[1]) * 50000);
            rbsp[n++] = 137;
            rbsp[n++] = 24;
            for (i = 0; i < 8; i++)
            {
                rbsp[n++] = (uint8_t)(v[i] >> 8);
                rbsp[n++] = (uint8_t)v[i];
            }
            for (i = 0; i < 4; i++)
                rbsp[n++] = (uint8_t)(maxl >> (24 - 8 * i));
            for (i = 0; i < 4; i++)
                rbsp[n++] = (uint8_t)(minl >> (24 - 8 * i));
        }
    }
    data = video_side_data(stream, AV_PKT_DATA_CONTENT_LIGHT_LEVEL, &size);
    if (data && size >= sizeof(AVContentLightMetadata))
    {
        const AVContentLightMetadata *c = (const AVContentLightMetadata *)data;

        if (c->MaxCLL || c->MaxFALL)
        {
            rbsp[n++] = 144;
            rbsp[n++] = 4;
            rbsp[n++] = (uint8_t)(c->MaxCLL >> 8);
            rbsp[n++] = (uint8_t)c->MaxCLL;
            rbsp[n++] = (uint8_t)(c->MaxFALL >> 8);
            rbsp[n++] = (uint8_t)c->MaxFALL;
        }
    }
    if (!n)
        return 0;
    rbsp[n++] = 0x80; /* rbsp_trailing_bits */
    if (cap < 6 + n * 3 / 2 + 2)
        return 0;
    out[o++] = 0; out[o++] = 0; out[o++] = 0; out[o++] = 1;
    out[o++] = 0x4E; /* prefix SEI */
    out[o++] = 0x01;
    for (i = 0; i < n; i++)
    {
        if (zeros >= 2 && rbsp[i] <= 3)
        {
            out[o++] = 3; /* emulation prevention */
            zeros = 0;
        }
        out[o++] = rbsp[i];
        zeros = rbsp[i] ? 0 : zeros + 1;
    }
    return o;
}

/* The values of a video stream for v_c and v_l. */
static void video_stream_info(AVStream *stream, VideoStreamInfo_t *info)
{
    AVCodecParameters *par = get_codecpar(stream);
    const AVPixFmtDescriptor *pix = av_pix_fmt_desc_get((enum AVPixelFormat)par->format);

    memset(info, 0, sizeof(*info));
    video_profile_level(par, info->profile_level, sizeof(info->profile_level));
    if (pix && pix->nb_components > 0)
        info->bit_depth = pix->comp[0].depth;
    else if (par->bits_per_raw_sample > 0)
        info->bit_depth = par->bits_per_raw_sample;
    info->bit_rate = stream_bit_rate(stream);
    info->dv_profile = video_dv_profile(stream);
    if (par->color_primaries != AVCOL_PRI_UNSPECIFIED && par->color_primaries != AVCOL_PRI_RESERVED &&
        par->color_primaries != AVCOL_PRI_RESERVED0)
        info->color_primaries = av_color_primaries_name(par->color_primaries);
    if (par->color_trc != AVCOL_TRC_UNSPECIFIED && par->color_trc != AVCOL_TRC_RESERVED &&
        par->color_trc != AVCOL_TRC_RESERVED0)
        info->color_transfer = av_color_transfer_name(par->color_trc);
}

static int video_stream_info_equal(const VideoStreamInfo_t *a, const VideoStreamInfo_t *b)
{
    return !strcmp(a->profile_level, b->profile_level) && a->bit_depth == b->bit_depth &&
           a->bit_rate == b->bit_rate && a->dv_profile == b->dv_profile &&
           a->color_primaries == b->color_primaries && a->color_transfer == b->color_transfer;
}

/* What the demuxer thread knows about the video stream it plays, for v_c:
 * the codec parameters change with an HLS variant of another resolution
 * or codec. Under video_live_mutex, no other lock is taken while it is held. */
static pthread_mutex_t   video_live_mutex    = PTHREAD_MUTEX_INITIALIZER;
static int32_t           video_live_track_id = -1;
static VideoStreamInfo_t video_live_stream;

/* For v_c. Returns 0 if track_id is not the track that plays. */
int container_ffmpeg_video_live_info(int32_t track_id, VideoStreamInfo_t *info)
{
    int ret = 0;

    pthread_mutex_lock(&video_live_mutex);
    if (track_id >= 0 && track_id == video_live_track_id)
    {
        *info = video_live_stream;
        ret = 1;
    }
    pthread_mutex_unlock(&video_live_mutex);
    return ret;
}

/* Called for every packet of the video track that plays; listed: the values
 * of the track when it was listed. A change is sent as v_c. */
static void video_live_packet(Context_t *context, const Track_t *track, AVStream *stream)
{
    VideoStreamInfo_t info;
    int changed;

    video_stream_info(stream, &info);
    pthread_mutex_lock(&video_live_mutex);
    if (track->Id != video_live_track_id)
        changed = !video_stream_info_equal(&info, &track->video_info);
    else
        changed = !video_stream_info_equal(&info, &video_live_stream);
    video_live_track_id = track->Id;
    video_live_stream = info;
    pthread_mutex_unlock(&video_live_mutex);

    if (changed)
    {
        ffmpeg_printf(10, "video track %d: %s, %d bit, %d bit/s, DV %d, %s, %s\n", (int)track->Id,
                      info.profile_level, info.bit_depth, info.bit_rate, info.dv_profile,
                      info.color_primaries ? info.color_primaries : "-",
                      info.color_transfer ? info.color_transfer : "-");
        context->manager->video->Command(context, MANAGER_UPDATED_TRACK_INFO, NULL);
    }
}

static void video_live_reset(void)
{
    pthread_mutex_lock(&video_live_mutex);
    video_live_track_id = -1;
    pthread_mutex_unlock(&video_live_mutex);
}

/* Packets with JOC that make it Atmos, with no more than STALE packets
 * without JOC in between; packets without JOC that end it again. Frames
 * without JOC are normal inside an Atmos stream (dependent substreams). */
#define EAC3_ATMOS_CONFIRM_PACKETS 3
#define EAC3_ATMOS_STALE_PACKETS   16
#define EAC3_ATMOS_LOST_PACKETS    48

/* What the demuxer thread knows about the audio track it plays. Written by
 * the demuxer thread, read by the command thread through the audio manager:
 * under audio_live_mutex. No other lock is taken while it is held. */
static pthread_mutex_t audio_live_mutex    = PTHREAD_MUTEX_INITIALIZER;
static int32_t         audio_live_track_id = -1;
static int             audio_live_channels = 0;   /* of the decoded frames or the passthrough frame headers, 0 = unknown */
static int             audio_live_rate     = 0;   /* of the passthrough frame headers (ADTS), 0 = unknown */
static int             audio_live_atmos    = -1;  /* E-AC-3: -1 unknown, 0 no, 1 yes */
static AudioStreamInfo_t audio_live_stream;       /* of the stream now */
static int             audio_live_gen      = 0;   /* counts the changes of the values above */
static int             audio_live_change_gen = 0; /* of them, those of more than the bit rate */
/* demuxer thread only */
static unsigned int    audio_live_atmos_pos = 0;
static unsigned int    audio_live_atmos_neg = 0;

/* The values above are those of the packets READ; the demuxer reads a local
 * file up to 30 s ahead of the playback. A change waits here with the PTS of
 * the packet that brought it until the playback position passes that PTS;
 * a_c and a_l give the values of audio_live_played. */
typedef struct
{
    int64_t           pts;      /* INVALID_PTS_VALUE: given at once */
    int32_t           track_id;
    int               channels;
    int               rate;
    int               atmos;
    AudioStreamInfo_t stream;
} AudioLiveState_t;

#define AUDIO_LIVE_PENDING   32
/* a change further ahead of the position (a PTS jump) is given at once */
#define AUDIO_LIVE_AHEAD_MAX (INT64_C(120) * 90000)

static AudioLiveState_t audio_live_pending[AUDIO_LIVE_PENDING];
static unsigned int     audio_live_pending_head  = 0;
static unsigned int     audio_live_pending_count = 0;
static AudioLiveState_t audio_live_played = { INVALID_PTS_VALUE, -1, 0, 0, -1, { 0 } };
static int64_t          audio_live_play_pos = -1;  /* 90 kHz, -1 unknown: the changes at once */
static int64_t          audio_live_read_pts = INVALID_PTS_VALUE; /* demuxer thread: the packet now */

/* under audio_live_mutex: the oldest change waiting becomes the one given */
static void audio_live_apply_one(void)
{
    audio_live_played = audio_live_pending[audio_live_pending_head];
    audio_live_pending_head = (audio_live_pending_head + 1) % AUDIO_LIVE_PENDING;
    --audio_live_pending_count;
    ++audio_live_gen;
    ++audio_live_change_gen;
}

/* under audio_live_mutex: the changes the playback has reached */
static void audio_live_apply(void)
{
    while (audio_live_pending_count)
    {
        const AudioLiveState_t *s = &audio_live_pending[audio_live_pending_head];

        if (audio_live_play_pos >= 0 && s->pts != (int64_t)INVALID_PTS_VALUE)
        {
            int64_t ahead = pts_clock_difference(s->pts, audio_live_play_pos);

            if (ahead > 0 && ahead <= AUDIO_LIVE_AHEAD_MAX)
                break;
        }
        audio_live_apply_one();
    }
}

/* under audio_live_mutex: the values read now wait for the PTS pts */
static void audio_live_queue(int64_t pts)
{
    AudioLiveState_t *s;

    if (audio_live_pending_count == AUDIO_LIVE_PENDING)
        audio_live_apply_one();
    s = &audio_live_pending[(audio_live_pending_head + audio_live_pending_count) % AUDIO_LIVE_PENDING];
    s->pts      = pts;
    s->track_id = audio_live_track_id;
    s->channels = audio_live_channels;
    s->rate     = audio_live_rate;
    s->atmos    = audio_live_atmos;
    s->stream   = audio_live_stream;
    ++audio_live_pending_count;
}

/* The command thread: the playback position (90 kHz), -1 if unknown. */
void container_ffmpeg_audio_live_position(int64_t pos)
{
    pthread_mutex_lock(&audio_live_mutex);
    audio_live_play_pos = pos;
    pthread_mutex_unlock(&audio_live_mutex);
}

/* The demuxer thread after a seek: what waits was read for the old position */
static void audio_live_seek(void)
{
    pthread_mutex_lock(&audio_live_mutex);
    while (audio_live_pending_count)
        audio_live_apply_one();
    pthread_mutex_unlock(&audio_live_mutex);
}

/* Changes when a value of container_ffmpeg_audio_live_info() has changed. */
int container_ffmpeg_audio_info_gen(void)
{
    int gen;

    pthread_mutex_lock(&audio_live_mutex);
    audio_live_apply();
    gen = audio_live_gen;
    pthread_mutex_unlock(&audio_live_mutex);
    return gen;
}

/* Changes when a value other than the bit rate has changed, which moves
 * with every packet of a stream that is read: the trigger of a_c without a
 * request. */
int container_ffmpeg_audio_info_change_gen(void)
{
    int gen;

    pthread_mutex_lock(&audio_live_mutex);
    audio_live_apply();
    gen = audio_live_change_gen;
    pthread_mutex_unlock(&audio_live_mutex);
    return gen;
}

/* under audio_live_mutex: one more change, of more than the bit rate or not.
 * The bit rate (the running mean of the parser) is given as read. */
static void audio_live_changed(int not_only_bit_rate)
{
    if (not_only_bit_rate)
    {
        audio_live_queue(audio_live_read_pts);
        return;
    }
    if (audio_live_played.track_id == audio_live_track_id)
        audio_live_played.stream.bit_rate = audio_live_stream.bit_rate;
    ++audio_live_gen;
}

/* 1 if a and b differ in more than the bit rate */
static int audio_stream_info_differs(const AudioStreamInfo_t *a, const AudioStreamInfo_t *b)
{
    return a->sample_rate != b->sample_rate || a->bits_per_sample != b->bits_per_sample ||
           strcmp(a->channel_layout, b->channel_layout) != 0;
}

/* For the audio manager. Returns 0 if track_id is not the track that plays.
 * *channels: channel count of the decoded frames or, for passthrough audio,
 * of the frame headers; 0 if unknown. *description: a constant string if the packets say more than
 * the codec parameters did, else NULL. *info: the values of the stream
 * while it plays (the codec parameters change with an HLS variant of another
 * audio format). */
int container_ffmpeg_audio_live_info(int32_t track_id, int *channels, const char **description,
                                     AudioStreamInfo_t *info)
{
    int ret = 0;

    pthread_mutex_lock(&audio_live_mutex);
    audio_live_apply();
    if (track_id >= 0 && track_id == audio_live_played.track_id)
    {
        *channels    = audio_live_played.channels;
        *info        = audio_live_played.stream;
        *description = audio_live_played.atmos == 1 ? AUDIO_DESC_EAC3_ATMOS :
                       (audio_live_played.atmos == 0 ? AUDIO_DESC_EAC3 : NULL);
        if (info->sample_rate <= 0)
            info->sample_rate = audio_live_played.rate;
        ret = 1;
    }
    pthread_mutex_unlock(&audio_live_mutex);
    /* codec parameters without a layout (MPEG-TS read with little probing):
     * the default layout of the channel count of the frames */
    if (ret && !info->channel_layout[0] && *channels > 0)
        audio_default_layout(*channels, info->channel_layout, sizeof(info->channel_layout));
    return ret;
}

/* Channel count of passthrough audio from the frame headers, as eServiceMP3
 * counts it (from OpenBH, BlackHole/exteplayer3 8e743eb and 5540ba2). A track
 * that is not decoded here had only the channels of the codec parameters, so
 * a change such as 5.1 programme audio to 2.0 in an ad break was not seen. */

/* AC-3 (bsid <= 10) syncframe: acmod and lfeon from the bsi, 1 if valid */
static int ac3_frame_acmod(const uint8_t *data, size_t size, unsigned int *acmod, unsigned int *lfeon)
{
    eac3_bits_t br = { data, size, 0, 1 };
    unsigned int bsid;

    if (!data || size < 8 || data[0] != 0x0b || data[1] != 0x77)
        return 0;
    eac3_bits_skip(&br, 16 + 16 + 2 + 6);       /* syncword, crc1, fscod, frmsizecod */
    bsid   = eac3_bits_read(&br, 5);
    eac3_bits_skip(&br, 3);                     /* bsmod */
    *acmod = eac3_bits_read(&br, 3);
    if (!br.ok || bsid > 10)
        return 0;
    if ((*acmod & 1) && *acmod != 1)
        eac3_bits_skip(&br, 2);                 /* cmixlev */
    if (*acmod & 4)
        eac3_bits_skip(&br, 2);                 /* surmixlev */
    if (*acmod == 2)
        eac3_bits_skip(&br, 2);                 /* dsurmod */
    *lfeon = eac3_bits_read(&br, 1);
    return br.ok;
}

/* E-AC-3 speaker locations as the 16 bit chanmap of a dependent substream
 * numbers them (location 0 in the most significant bit), and which of them
 * are pairs (ETSI TS 102 366 E.1.3.1.8): L C R Ls Rs Lc/Rc Lrs/Rrs Cs Ts
 * Lsd/Rsd Lw/Rw Vhl/Vhr Vhc Lts/Rts LFE2 LFE. */
#define EAC3_LOC(n) (1u << (15 - (n)))
#define EAC3_LOC_PAIRS (EAC3_LOC(5) | EAC3_LOC(6) | EAC3_LOC(9) | EAC3_LOC(10) | EAC3_LOC(11) | EAC3_LOC(13))

/* the locations of acmod / lfeon, as chanmap bits */
static unsigned int eac3_acmod_locations(unsigned int acmod, unsigned int lfeon)
{
    static const unsigned int loc[8] = {
        EAC3_LOC(0) | EAC3_LOC(2),                                            /* 1+1 */
        EAC3_LOC(1),                                                          /* 1/0 */
        EAC3_LOC(0) | EAC3_LOC(2),                                            /* 2/0 */
        EAC3_LOC(0) | EAC3_LOC(1) | EAC3_LOC(2),                              /* 3/0 */
        EAC3_LOC(0) | EAC3_LOC(2) | EAC3_LOC(7),                              /* 2/1 */
        EAC3_LOC(0) | EAC3_LOC(1) | EAC3_LOC(2) | EAC3_LOC(7),                /* 3/1 */
        EAC3_LOC(0) | EAC3_LOC(2) | EAC3_LOC(3) | EAC3_LOC(4),                /* 2/2 */
        EAC3_LOC(0) | EAC3_LOC(1) | EAC3_LOC(2) | EAC3_LOC(3) | EAC3_LOC(4),  /* 3/2 */
    };
    return loc[acmod & 7] | (lfeon ? EAC3_LOC(15) : 0);
}

static unsigned int eac3_locations_channels(unsigned int locations)
{
    unsigned int n = 0, bit;

    for (bit = 0; bit < 16; bit++)
        if (locations & (1u << bit))
            n += (EAC3_LOC_PAIRS & (1u << bit)) ? 2 : 1;
    return n;
}

/* E-AC-3 syncframe header. *frame_size is set when the header is valid.
 * Returns 1 for an independent frame of substream 0 with its locations in
 * *locations, 2 for a dependent frame of substream 0 with a chanmap in
 * *locations, 0 for any other frame. */
static int eac3_frame_locations(const uint8_t *data, size_t size, unsigned int *frame_size, unsigned int *locations)
{
    eac3_bits_t br = { data, size, 0, 1 };
    unsigned int frame_type, substreamid, sr_code, rate_or_blocks, acmod, lfeon, bsid, i;

    *frame_size = 0;
    *locations = 0;
    if (!data || size < 7 || eac3_bits_read(&br, 16) != 0x0b77)
        return 0;
    frame_type     = eac3_bits_read(&br, 2);
    substreamid    = eac3_bits_read(&br, 3);
    *frame_size    = (eac3_bits_read(&br, 11) + 1) << 1;
    sr_code        = eac3_bits_read(&br, 2);
    rate_or_blocks = eac3_bits_read(&br, 2);    /* fscod2 or numblkscod */
    acmod          = eac3_bits_read(&br, 3);
    lfeon          = eac3_bits_read(&br, 1);
    bsid           = eac3_bits_read(&br, 5);
    if (!br.ok || frame_type == 3 || bsid <= 10 || bsid > 16 || (sr_code == 3 && rate_or_blocks == 3))
    {
        *frame_size = 0;
        return 0;
    }
    if (substreamid != 0)
        return 0;
    if (frame_type != 1)
    {
        *locations = eac3_acmod_locations(acmod, lfeon);
        return 1;
    }
    /* dependent: dialnorm and compr (twice for 1+1), then the chanmap */
    for (i = 0; i < (acmod ? 1U : 2U); ++i)
    {
        eac3_bits_skip(&br, 5);                 /* dialnorm */
        if (eac3_bits_read(&br, 1))
            eac3_bits_skip(&br, 8);             /* compr */
    }
    if (eac3_bits_read(&br, 1) && br.ok)        /* chanmape */
    {
        *locations = eac3_bits_read(&br, 16);
        if (br.ok)
            return 2;
    }
    *locations = 0;
    return 0;
}

/* Channels of an AC-3 / E-AC-3 packet: the independent frame of substream 0
 * (or the AC-3 core in front of E-AC-3) with the locations a dependent frame
 * adds, so 7.1 (5.1 + Lrs/Rrs) counts 8. 0 if the packet has no such frame. */
static unsigned int ac3_packet_channels(const uint8_t *data, size_t size)
{
    size_t offset = 0;
    unsigned int frame, locations = 0;
    int have_independent = 0;

    for (frame = 0; frame < 8 && offset + 8 <= size; ++frame)
    {
        const uint8_t *d = data + offset;
        unsigned int frame_size = 0, loc = 0, acmod = 0, lfeon = 0;
        int type;

        if (d[0] != 0x0b || d[1] != 0x77)
            break;
        if ((d[5] >> 3) <= 10)
        {
            /* AC-3, or the AC-3 core of an E-AC-3 stream */
            if (!have_independent && ac3_frame_acmod(d, size - offset, &acmod, &lfeon))
            {
                locations = eac3_acmod_locations(acmod, lfeon);
                have_independent = 1;
            }
            frame_size = ac3_core_frame_size(d, size - offset);
        }
        else
        {
            type = eac3_frame_locations(d, size - offset, &frame_size, &loc);
            if (type == 1 && !have_independent)
            {
                locations = loc;
                have_independent = 1;
            }
            else if (type == 2 && have_independent)
            {
                locations |= loc;
            }
        }
        if (!frame_size || frame_size > size - offset)
            break;
        offset += frame_size;
    }
    return have_independent ? eac3_locations_channels(locations) : 0;
}

/* ADTS AAC: channel_configuration; 0 (a program config element) is unknown */
static unsigned int adts_packet_channels(const uint8_t *data, size_t size)
{
    unsigned int config;

    if (!data || size < 7 || data[0] != 0xFF || (data[1] & 0xF6) != 0xF0)
        return 0;
    config = ((data[2] & 0x01) << 2) | (data[3] >> 6);
    if (config >= 1 && config <= 6)
        return config;
    return config == 7 ? 8 : 0;
}

/* ADTS header: the sample rate, 0 if not an ADTS frame or no rate */
static int adts_packet_rate(const uint8_t *data, size_t size)
{
    static const int rates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
    unsigned int index;

    if (!data || size < 7 || data[0] != 0xFF || (data[1] & 0xF6) != 0xF0)
        return 0;
    index = (data[2] >> 2) & 0x0F;
    return index < sizeof(rates) / sizeof(rates[0]) ? rates[index] : 0;
}

/* a change is taken after this many packets in a row with the new count */
#define AUDIO_HEADER_CHANNELS_CONFIRM 3

/* demuxer thread only */
static int32_t      audio_header_track_id  = -1;
static unsigned int audio_header_candidate = 0;
static unsigned int audio_header_count     = 0;

static void audio_live_frame(int32_t track_id, int channels);
static void audio_live_header_rate(int32_t track_id, int rate);

/* Called for every packet of the audio track that plays when it is passed
 * on to the receiver (not decoded or transcoded here). */
static void audio_live_header_channels(int32_t track_id, AVStream *stream, const uint8_t *data, size_t size)
{
    const int codec_id = (int)get_codecpar(stream)->codec_id;
    unsigned int channels = 0;

    if (codec_id == AV_CODEC_ID_AC3 || codec_id == AV_CODEC_ID_EAC3)
        channels = ac3_packet_channels(data, size);
    else if (codec_id == AV_CODEC_ID_AAC)
    {
        channels = adts_packet_channels(data, size);
        audio_live_header_rate(track_id, adts_packet_rate(data, size));
    }

    if (track_id != audio_header_track_id)
    {
        audio_header_track_id  = track_id;
        audio_header_candidate = 0;
        audio_header_count     = 0;
    }
    if (!channels)
        return;

    if (channels == audio_header_candidate)
    {
        if (audio_header_count < AUDIO_HEADER_CHANNELS_CONFIRM)
            ++audio_header_count;
    }
    else
    {
        audio_header_candidate = channels;
        audio_header_count     = 1;
    }
    if (audio_header_count >= AUDIO_HEADER_CHANNELS_CONFIRM)
        audio_live_frame(track_id, (int)channels);
}

/* Called for every packet of the audio track that plays. */
static void audio_live_packet(int32_t track_id, AVStream *stream, const uint8_t *data, size_t size)
{
    const int codec_id = (int)get_codecpar(stream)->codec_id;
    AudioStreamInfo_t info;
    int is_eac3 = codec_id == AV_CODEC_ID_EAC3;
    int detected = is_eac3 ? eac3_packet_has_atmos(data, size) : 0;
    int changed = 0;

    audio_stream_info(stream, &info);
    pthread_mutex_lock(&audio_live_mutex);
    if (track_id != audio_live_track_id)
    {
        audio_live_track_id  = track_id;
        audio_live_channels  = 0;
        audio_live_rate      = 0;
        audio_live_atmos     = -1;
        audio_live_atmos_pos = 0;
        audio_live_atmos_neg = 0;
        audio_live_stream    = info;
        /* another track: what waits was the old one; the new one at once */
        audio_live_pending_count = 0;
        audio_live_queue(INVALID_PTS_VALUE);
    }
    else if (memcmp(&info, &audio_live_stream, sizeof(info)))
    {
        int more = audio_stream_info_differs(&info, &audio_live_stream);

        audio_live_stream    = info;
        audio_live_changed(more);
    }

    if (is_eac3)
    {
        if (detected)
        {
            ++audio_live_atmos_pos;
            audio_live_atmos_neg = 0;
        }
        else
        {
            ++audio_live_atmos_neg;
            if (audio_live_atmos != 1 && audio_live_atmos_neg > EAC3_ATMOS_STALE_PACKETS)
                audio_live_atmos_pos = 0;
        }

        if (audio_live_atmos != 1 && audio_live_atmos_pos >= EAC3_ATMOS_CONFIRM_PACKETS)
        {
            audio_live_atmos = 1;
            changed = 1;
        }
        else if (audio_live_atmos == 1 && audio_live_atmos_neg >= EAC3_ATMOS_LOST_PACKETS)
        {
            audio_live_atmos     = 0;
            audio_live_atmos_pos = 0;
            changed = 1;
        }
        if (changed)
            audio_live_changed(1);
    }
    pthread_mutex_unlock(&audio_live_mutex);

    if (changed)
        ffmpeg_printf(1, "E-AC-3 Atmos (JOC) %s on audio track %d\n", detected ? "detected" : "no longer present", (int)track_id);
}

/* Called for every decoded frame of the audio track that plays. The codec
 * parameters do not follow a stream that changes its channel layout, as a
 * broadcast does between programme and commercials. */
static void audio_live_frame(int32_t track_id, int channels)
{
    int old = 0;

    pthread_mutex_lock(&audio_live_mutex);
    if (track_id == audio_live_track_id && channels > 0 && channels != audio_live_channels)
    {
        old = audio_live_channels;
        audio_live_channels = channels;
        audio_live_changed(1);
    }
    else
    {
        channels = 0;
    }
    pthread_mutex_unlock(&audio_live_mutex);

    if (channels)
        ffmpeg_printf(10, "audio track %d: %d channels (before: %d)\n", (int)track_id, channels, old);
}

/* The sample rate of the frame headers of passthrough audio (ADTS), for a
 * stream whose codec parameters have none (MPEG-TS read with little probing). */
static void audio_live_header_rate(int32_t track_id, int rate)
{
    pthread_mutex_lock(&audio_live_mutex);
    if (track_id == audio_live_track_id && rate > 0 && rate != audio_live_rate)
    {
        audio_live_rate = rate;
        audio_live_changed(1);
    }
    pthread_mutex_unlock(&audio_live_mutex);
}

static int64_t doCalcPts(int64_t start_time, const AVRational time_base, int64_t pts)
{
    if (pts == AV_NOPTS_VALUE)
        return INVALID_PTS_VALUE;
    if (time_base.den > 0)
    {
        pts = av_rescale(pts, (int64_t)time_base.num * 90000, time_base.den);
        /* av_rescale() gives INT64_MIN on an overflow: the cue FFmpeg puts
         * at the end of a WebVTT stream has the PTS INT64_MAX - 2 */
        if (pts == INT64_MIN)
            return INVALID_PTS_VALUE;
    }

    if (start_time != AV_NOPTS_VALUE)
    {
        pts = av_sat_sub64(pts, 90000 * start_time / AV_TIME_BASE);
    }

    if (pts & 0x8000000000000000ull)
    {
        pts = INVALID_PTS_VALUE;
    }
    else
    {
        pts &= 0x01FFFFFFFFull; // PES header can handle only 33 bit PTS
    }

    return pts;
}

/* A hole or a step back in what goes to a decoder (an advert join): one line, with where the other stream is, to
 * tell a source with missing data from a player that lost some. kind: 0 video (by DTS), 1 audio */
#define TS_GAP_90K (90000 * 3 / 10)
static void log_timestamp_gap(int kind, int64_t ts)
{
    static int64_t last[2] = { INVALID_PTS_VALUE, INVALID_PTS_VALUE };
    int64_t step;

    if (ts == INVALID_PTS_VALUE || ts < 0)
        return;
    step = last[kind] == INVALID_PTS_VALUE ? 0 : pts_clock_difference(ts, last[kind]);
    if (step > TS_GAP_90K || step < -TS_GAP_90K)
        ffmpeg_err("timestamp gap: %s %"PRId64" -> %"PRId64" ms (%+"PRId64" ms), %s at %"PRId64" ms\n",
                   kind ? "audio" : "video", last[kind] / 90, ts / 90, step / 90,
                   kind ? "video" : "audio", last[!kind] == INVALID_PTS_VALUE ? -1 : last[!kind] / 90);
    last[kind] = ts;
}

static int64_t calcPts(uint32_t avContextIdx, AVStream *stream, int64_t pts)
{
    (void)avContextIdx;
    if (!stream)
        return INVALID_PTS_VALUE;
    return calcConvertedPts(stream, stream->time_base, pts, 0);
}

static int64_t calcDts(uint32_t avContextIdx, AVStream *stream, int64_t pts)
{
    (void)avContextIdx;
    if (!stream)
        return INVALID_PTS_VALUE;
    return calcConvertedPts(stream, stream->time_base, pts, 1);
}

static int64_t calcConvertedPts(AVStream *stream, AVRational time_base, int64_t pts, int dts)
{
    int kind = get_codecpar(stream)->codec_type == AVMEDIA_TYPE_AUDIO;
    int64_t raw, corrected;
    if (pts == AV_NOPTS_VALUE || time_base.den <= 0 || time_base.num <= 0)
        return INVALID_PTS_VALUE;
    raw = av_rescale_q(pts, time_base, (AVRational){1, 90000});
    if (dts || get_codecpar(stream)->codec_type == AVMEDIA_TYPE_SUBTITLE)
        corrected = pts_clock_map(&ptsClock, kind, raw);
    else
        corrected = pts_clock_update(&ptsClock, kind, stream, raw, av_gettime_relative());
    if (corrected < 0 || corrected == PTS_CLOCK_INVALID)
        return INVALID_PTS_VALUE;
    return corrected & (PTS_CLOCK_WRAP - 1);
}

/* Some muxers stamp AAC (and DTS) frames from a coarse clock, so PES PTS jitter
 * around the real sample position (e.g. +-15 ms sawtooth). HW decoders
 * (Broadcom) do TSM per PES and react to such jumps with gaps/drops,
 * which is audible as periodic stuttering. To avoid it, PTS of AAC
 * frames are generated from the number of injected samples and the
 * stream PTS is used only to (re)synchronize.
 */
typedef struct
{
    int64_t  anchorPts;  // 90 kHz, INVALID_PTS_VALUE - not synchronized
    int64_t  samples;    // samples injected since anchorPts
    int32_t  sampleRate;
    int32_t  trackId;
    uint32_t avIdx;
} AacPtsDejitter_t;

static void aac_pts_dejitter_reset(AacPtsDejitter_t *s)
{
    s->anchorPts  = INVALID_PTS_VALUE;
    s->samples    = 0;
    s->sampleRate = 0;
    s->trackId    = -1;
    s->avIdx      = 0;
}

static int32_t aac_get_frame_samples(const AVPacket *packet, AVStream *stream, int32_t *sampleRate)
{
    static const int32_t adtsSampleRates[] = {96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050, 16000, 12000, 11025, 8000, 7350};
    const uint8_t *d = packet->data;

    if (d && packet->size >= 7 && 0xFF == d[0] && 0xF0 == (d[1] & 0xF6))
    {
        uint32_t sfi = (d[2] >> 2) & 0x0F;
        if (sfi < sizeof(adtsSampleRates) / sizeof(adtsSampleRates[0]))
        {
            *sampleRate = adtsSampleRates[sfi];
            return ((d[6] & 0x03) + 1) * 1024;
        }
        return 0;
    }

    if (get_codecpar(stream)->codec_id == AV_CODEC_ID_DTS)
    {
        /* Core frame: NBLKS (7 bits) after the sync word, 32 samples per
         * block, at the core rate SFREQ (4 bits, 66 bits in). The rate of the
         * stream is the one of the decoder output: 96 kHz for DTS 96/24 and
         * DTS-HD over a 48 kHz core, whose frames still have the 512 samples
         * of the core. */
        static const int32_t dtsCoreSampleRates[16] = {0, 8000, 16000, 32000, 0, 0, 11025, 22050,
                                                       44100, 0, 0, 12000, 24000, 48000, 96000, 192000};
        int32_t blocks = -1;
        uint32_t sfreq = 0;

        if (d && packet->size >= 10 && d[0] == 0x7F && d[1] == 0xFE && d[2] == 0x80 && d[3] == 0x01)
        {
            blocks = ((d[4] & 1) << 6) | (d[5] >> 2);
            sfreq = (d[8] >> 2) & 0x0F;
        }
        else if (d && packet->size >= 10 && d[0] == 0xFE && d[1] == 0x7F && d[2] == 0x01 && d[3] == 0x80)
        {
            blocks = ((d[5] & 1) << 6) | (d[4] >> 2);
            sfreq = (d[9] >> 2) & 0x0F;
        }

        if (blocks >= 0)
        {
            *sampleRate = dtsCoreSampleRates[sfreq];
            return *sampleRate > 0 ? (blocks + 1) * 32 : 0;
        }

        *sampleRate = get_codecpar(stream)->sample_rate;
        return *sampleRate > 0 && get_codecpar(stream)->frame_size > 0 ? get_codecpar(stream)->frame_size : 0;
    }

    *sampleRate = get_codecpar(stream)->sample_rate;
    if (*sampleRate <= 0)
    {
        return 0;
    }

    if (get_codecpar(stream)->frame_size > 0)
    {
        return get_codecpar(stream)->frame_size;
    }

    if (packet->duration > 0)
    {
        int32_t samples = (int32_t)av_rescale_q(packet->duration, stream->time_base, (AVRational){1, *sampleRate});
        int32_t profile = get_codecpar(stream)->profile;

        /* A coarse container clock (e.g. 1 ms in mkv) gives 2016 instead of 2048 samples,
         * so the generated PTS would drift. AAC frames are 1024 samples, 2048 with SBR. */
        if (profile != AV_PROFILE_AAC_LD && profile != AV_PROFILE_AAC_ELD && samples >= 512)
        {
            int32_t snapped = ((samples + 512) / 1024) * 1024;
            if (FFABS(snapped - samples) * 20 <= snapped)
            {
                return snapped;
            }
        }
        return samples;
    }

    return 0;
}

/* Dolby Digital (Plus) is passed through as it is, and an advert is encoded on its own: at a join the timestamps
 * leave a gap or an overlap of some ms. A decoder to PCM hides that, a passthrough output can mute over it. So its
 * frames get continuous timestamps too, moved back to the ones of the stream by DD_SLEW_90K a frame; only further
 * off than DD_RESYNC_90K they are taken over at once. /tmp/ffplayer_no_dd_smooth turns it off, to compare. */
#define DD_RESYNC_90K (90 * 150)
#define DD_SLEW_90K   45

/* the samples of the (first independent) syncframe, 0: no Dolby Digital header. A line when the format changes. */
static int32_t dd_frame_samples(const AVPacket *packet, int32_t *sampleRate)
{
    static const int32_t rates[3] = { 48000, 44100, 32000 };
    static uint32_t lastFormat;
    const uint8_t *d = packet->data;
    uint32_t bsid, fscod, blocks = 6, acmod, lfe, format;

    if (!d || packet->size < 7 || d[0] != 0x0B || d[1] != 0x77)
        return 0;
    bsid = d[5] >> 3;
    fscod = d[4] >> 6;
    if (fscod > 2)
        return 0;
    if (bsid > 10) /* E-AC-3 */
    {
        static const uint32_t numblks[4] = { 1, 2, 3, 6 };
        blocks = numblks[(d[4] >> 4) & 3];
        acmod = (d[4] >> 1) & 7;
        lfe = d[4] & 1;
    }
    else
    {
        acmod = d[6] >> 5;
        lfe = 0; /* its place depends on acmod, not needed here */
    }
    *sampleRate = rates[fscod];
    format = 1u << 31 | bsid << 16 | fscod << 14 | blocks << 8 | acmod << 1 | lfe;
    if (format != lastFormat)
    {
        lastFormat = format;
        ffmpeg_err("Dolby Digital format: bsid %u, %d Hz, %u blocks, acmod %u, lfe %u, packet %d bytes\n",
                   bsid, *sampleRate, blocks, acmod, lfe, packet->size);
    }
    return (int32_t)blocks * 256;
}

static int64_t aac_pts_dejitter(AacPtsDejitter_t *s, const AVPacket *packet, AVStream *stream, int32_t trackId, uint32_t avIdx, int64_t pts)
{
    int32_t sampleRate = 0;
    int32_t frameSamples = 0;
    int dd = get_codecpar(stream)->codec_id == AV_CODEC_ID_AC3 || get_codecpar(stream)->codec_id == AV_CODEC_ID_EAC3;
    static int ddOff; /* a join is logged once */

    if (pts == INVALID_PTS_VALUE || (dd ? 0 == access("/tmp/ffplayer_no_dd_smooth", F_OK) : 0 == aac_pts_dejitter_ms) ||
        (frameSamples = dd ? dd_frame_samples(packet, &sampleRate)
                           : aac_get_frame_samples(packet, stream, &sampleRate)) <= 0)
    {
        aac_pts_dejitter_reset(s);
        return pts;
    }

    /* a packet of several syncframes: the header of the first one does not give its length, left as it is */
    if (dd && packet->duration > 0)
    {
        int64_t samples = av_rescale_q(packet->duration, stream->time_base, (AVRational){1, sampleRate});
        if (FFABS(samples - frameSamples) * 10 > frameSamples)
        {
            aac_pts_dejitter_reset(s);
            return pts;
        }
    }

    if (s->anchorPts != INVALID_PTS_VALUE && s->sampleRate == sampleRate &&
        s->trackId == trackId && s->avIdx == avIdx)
    {
        int64_t expected = (s->anchorPts + av_rescale(s->samples, 90000, sampleRate)) & 0x1FFFFFFFFLL;
        /* difference with 33-bit PTS wrap-around handling */
        int64_t diff = ((pts - expected + 0x100000000LL) & 0x1FFFFFFFFLL) - 0x100000000LL;

        if (dd && FFABS(diff) > 90 * 5 && !ddOff)
        {
            ffmpeg_err("Dolby Digital join: the timestamps are %"PRId64" ms off\n", diff / 90);
            ddOff = 1;
        }
        else if (dd && FFABS(diff) <= 90)
            ddOff = 0;

        if (FFABS(diff) <= (dd ? DD_RESYNC_90K : (int64_t)aac_pts_dejitter_ms * 90))
        {
            if (dd && diff)
            {
                int64_t slew = diff > DD_SLEW_90K ? DD_SLEW_90K : diff < -DD_SLEW_90K ? -DD_SLEW_90K : diff;
                s->anchorPts = (s->anchorPts + slew) & 0x1FFFFFFFFLL;
                expected = (expected + slew) & 0x1FFFFFFFFLL;
            }
            ffmpeg_printf(200, "AAC PTS %"PRId64" -> %"PRId64" (diff %"PRId64")\n", pts, expected, diff);
            s->samples += frameSamples;
            return expected;
        }

        ffmpeg_printf(10, "AAC PTS resync, diff %"PRId64" ms\n", diff / 90);
    }

    s->anchorPts  = pts;
    s->samples    = frameSamples;
    s->sampleRate = sampleRate;
    s->trackId    = trackId;
    s->avIdx      = avIdx;
    return pts;
}

/* search for metadata in context and stream
 * and map it to our metadata.
 */

static char* searchMeta(void * metadata, char* ourTag)
{
#if LIBAVCODEC_VERSION_MAJOR < 54
   AVMetadataTag *tag = NULL;
#else
   AVDictionaryEntry *tag = NULL;
#endif
   int i = 0;

   while (metadata_map[i] != NULL)
   {
      if (strcmp(ourTag, metadata_map[i]) == 0)
      {
#if LIBAVCODEC_VERSION_MAJOR < 54
          while ((tag = av_metadata_get(metadata, "", tag, AV_METADATA_IGNORE_SUFFIX)))
#else
          while ((tag = av_dict_get(metadata, "", tag, AV_DICT_IGNORE_SUFFIX)))
#endif
          {
              if (strcmp(tag->key, metadata_map[ i + 1 ]) == 0)
              {
                  return tag->value;
              }
          }
      }
      i++;
   }

   return NULL;
}

/* **************************** */
/* Worker Thread                */
/* **************************** */

/* Stall watchdog of http(s) contexts: one av_read_frame() that runs longer
 * than the limit of its context is ended through the interrupt callback.
 * A limit of 0 means not armed. 32 bit values only: the callback can run in
 * another thread, which must not see half of a 64 bit value. */
static uint32_t readStallLimitMs[IPTV_AV_CONTEXT_MAX_NUM] = {0, 0};
static volatile uint32_t readStallStartMs = 0;
static volatile uint32_t readStallActiveMs = 0; /* limit of the running read */
static volatile uint32_t readStallFired = 0;    /* the callback ended a call */

static uint32_t read_stall_now_ms(void)
{
    return (uint32_t)(av_gettime_relative() / 1000);
}

/* The same bound for the calls that open a context, avformat_open_input()
 * and avformat_find_stream_info(): each gets the limit for itself. With pb
 * the clock restarts whenever that context has read from its connection, so
 * the limit is on the time without a byte. pb must stay valid until
 * read_stall_disarm(); both are used by the opening thread only. */
static AVIOContext *readStallPb = NULL;
static uint32_t readStallBytes = 0;

static void read_stall_arm(uint32_t limit, AVIOContext *pb)
{
    readStallFired = 0;
    readStallPb = pb;
    readStallBytes = pb ? (uint32_t)pb->bytes_read : 0;
    readStallStartMs = read_stall_now_ms();
    readStallActiveMs = limit;
}

static void read_stall_disarm(void)
{
    readStallActiveMs = 0;
    readStallPb = NULL;
}

static int network_read_retry(int64_t start, int64_t now)
{
    return now >= start && now - start < 10 * AV_TIME_BASE;
}

/* An http(s) open that fails the way a CDN edge in trouble does is tried
 * again: a 5xx answer, an error page under a success status (the probe finds
 * no media: AVERROR_INVALIDDATA), a connection that was reset or timed out,
 * or closed before the answer (AVERROR_EOF).
 * At most OPEN_HTTP_ATTEMPTS in all, after a pause of OPEN_HTTP_RETRY_PAUSE_MS
 * times the attempt, and no new attempt once the first one started more than
 * the http timeout (-T, 10 s by default, at least that) ago, except one more
 * after a timeout (ETIMEDOUT: the server sent nothing). */
#define OPEN_HTTP_ATTEMPTS        3
#define OPEN_HTTP_RETRY_PAUSE_MS  500
#define OPEN_HTTP_RETRY_WINDOW_MS 10000

static int open_err_transient(int err)
{
    return err == AVERROR_INVALIDDATA ||
           err == AVERROR_HTTP_SERVER_ERROR ||
           err == AVERROR(EAGAIN) ||
           err == AVERROR(ETIMEDOUT) ||
           err == AVERROR(ECONNRESET) ||
           err == AVERROR_EOF;
}

/* q (abortRequested, set by the stdin thread) or the end of the playback */
static int open_stop_requested(PlaybackHandler_t *p)
{
    return __atomic_load_n(&p->abortRequested, __ATOMIC_ACQUIRE) || PlaybackDieNow(0);
}

/* the pause before the next attempt, ended by a stop; 1: go on */
static int open_retry_pause(PlaybackHandler_t *p, uint32_t ms)
{
    while (ms)
    {
        uint32_t step = ms < 20 ? ms : 20;
        if (open_stop_requested(p))
            return 0;
        usleep(step * 1000);
        ms -= step;
    }
    return !open_stop_requested(p);
}

/* Why the interrupt callback ended an open (AVERROR_EXIT): logged once, at
 * the end of the open, not from the callback that FFmpeg polls in loops. */
static void open_log_interrupted(PlaybackHandler_t *p, int err)
{
    if (err != AVERROR_EXIT || readStallFired)
        return;
    ffmpeg_printf(10, "open interrupted: abortRequested=%u dieNow=%d\n",
                  (unsigned)__atomic_load_n(&p->abortRequested, __ATOMIC_ACQUIRE), (int)PlaybackDieNow(0));
}

static int64_t context_duration_ms(AVFormatContext *av)
{
    return av->duration > 0 && av->duration != AV_NOPTS_VALUE ? av->duration / 1000 : 0;
}

/* 1 when the input has a length (a file or a stream on demand), 0 for a live
 * input: no duration, or played in live TS mode (-v) */
int container_ffmpeg_has_length(Context_t *context)
{
    AVFormatContext *av = avContextTab[0];

    if (!av || (context && context->playback && context->playback->isTSLiveMode))
        return 0;
    return context_duration_ms(av) > 0;
}

static int64_t ts_seek_position(int64_t time_us, int64_t duration_us,
                                int64_t bytes, int packet_size)
{
    int64_t target;
    if (time_us < 0 || duration_us <= 0 || bytes <= 0 ||
        (packet_size != 188 && packet_size != 192 && packet_size != 204))
        return -1;
    target = av_rescale(time_us, bytes, duration_us);
    if (target < 0)
        return -1;
    if (target >= bytes)
        target = bytes > packet_size ? bytes - packet_size : 0;
    return target / packet_size * packet_size;
}

static int fast_http_ts_seek(AVFormatContext *av, int64_t relative_us)
{
    int64_t packet_size, target;
    if (!av->pb || !(av->pb->seekable & AVIO_SEEKABLE_NORMAL) ||
        !av->iformat || strcmp(av->iformat->name, "mpegts") ||
        !av->url || (strncmp(av->url, "http://", 7) && strncmp(av->url, "https://", 8)) ||
        av_opt_get_int(av->priv_data, "ts_packetsize", 0, &packet_size) < 0)
        return -1;
    target = ts_seek_position(relative_us, av->duration, avio_size(av->pb), packet_size);
    if (target < 0)
        return -1;
    return avformat_seek_file(av, -1, INT64_MIN, target, INT64_MAX, AVSEEK_FLAG_BYTE);
}

/* An http(s) server that answers a Range with 206 and the Content-Range
 * asked for, but sends the data from an earlier byte (an Xtream catch-up
 * server behind a redirect sends from the start of the minute the range
 * falls in, the first minute from byte 0): a seek played up to a minute
 * before the target, a seek in the first minute the start of the file.
 * The first packet after a seek tells: far before the target, the packets
 * up to the target are dropped, up to a video keyframe at or after it. */
#define FAKE_RANGE_MIN_TARGET_US (10 * AV_TIME_BASE) /* a target this far from the start is checked */
#define FAKE_RANGE_START_US      (3 * AV_TIME_BASE)  /* a first packet this close to the start: read from byte 0 */
#define FAKE_RANGE_SHORT_US      (10 * AV_TIME_BASE) /* a first packet this far before the target: read on to it */

/* All times count from the start of the input (its start_time). */
typedef struct
{
    int64_t checkUs;      /* the target of the seek to check, AV_NOPTS_VALUE: none */
    int64_t skipUntilUs;  /* packets before it are dropped, AV_NOPTS_VALUE: none */
    int     skipWaitKey;  /* then also the video up to a keyframe */
} FakeRange_t;

static FakeRange_t fakeRange;

static void fake_range_reset(FakeRange_t *f)
{
    f->checkUs = f->skipUntilUs = AV_NOPTS_VALUE;
    f->skipWaitKey = 0;
}

/* a progressive http(s) input: not HLS or DASH, which seek by segments */
static int fake_range_input(const AVFormatContext *av)
{
    return av && av->iformat && url_is_http(av->url) &&
           strcmp(av->iformat->name, "hls") && strcmp(av->iformat->name, "dash");
}

/* a seek of the first context to target_us: its first packet is checked */
static void fake_range_seek(FakeRange_t *f, int64_t target_us, int checked_input)
{
    fake_range_reset(f);
    if (checked_input && target_us >= FAKE_RANGE_MIN_TARGET_US)
        f->checkUs = target_us;
}

/* A packet of the first context at t_us (AV_NOPTS_VALUE: no time): 0 keep
 * it, 1 drop it, 2 drop it and read again from byte 0: the start of the
 * file came, and the answer ends the length of the range after where it
 * starts, before a target in the second half of a server that sends byte 0
 * for any range. have_video: the input has a video track to wait for a
 * keyframe of. */
static int fake_range_packet(FakeRange_t *f, int64_t t_us,
                             int have_video, int is_video, int is_key)
{
    if (t_us == AV_NOPTS_VALUE)
        return f->skipUntilUs != AV_NOPTS_VALUE;
    if (f->checkUs != AV_NOPTS_VALUE)
    {
        int fromStart = t_us < FAKE_RANGE_START_US;

        if (fromStart || t_us < f->checkUs - FAKE_RANGE_SHORT_US)
        {
            ffmpeg_err("seek to %"PRId64" us landed at %"PRId64" us: the server sent "
                       "data before the range, reads on to the target%s\n",
                       f->checkUs, t_us, fromStart ? " from byte 0" : "");
            f->skipUntilUs = f->checkUs;
            f->skipWaitKey = 1;
        }
        f->checkUs = AV_NOPTS_VALUE;
        if (fromStart)
            return 2;
    }
    if (f->skipUntilUs == AV_NOPTS_VALUE)
        return 0;
    if (t_us < f->skipUntilUs)
        return 1;
    if (f->skipWaitKey && have_video && (!is_video || !is_key))
        return 1;
    ffmpeg_printf(10, "read on to %"PRId64" us\n", t_us);
    f->skipUntilUs = AV_NOPTS_VALUE;
    f->skipWaitKey = 0;
    return 0;
}

static char *json_escape_metadata(const char *text)
{
    const uint8_t *p = (const uint8_t *)text, *end = p + strlen(text);
    char *result, *out;
    /* an escaped character takes up to six bytes (\u00XX) */
    size_t size = (size_t)(end - p) * 6 + 1;
    if ((size_t)(end - p) > (SIZE_MAX - 1) / 6 ||
        !(result = av_malloc((end - p) * 6 + 1)))
    {
        ffmpeg_err("cannot allocate escaped radio metadata\n");
        return NULL;
    }
    out = result;
    while (p < end)
    {
        if (*p == '"' || *p == '\\')
        {
            *out++ = '\\';
            *out++ = *p++;
        }
        else if (*p < 32)
        {
            out += snprintf(out, size - (size_t)(out - result), "\\u%04x", *p++);
        }
        else if (*p >= 128)
        {
            const uint8_t *next = p;
            int32_t code;
            if (av_utf8_decode(&code, &next, end, 0) >= 0)
            {
                memcpy(out, p, next - p);
                out += next - p;
                p = next;
            }
            else
                out += snprintf(out, size - (size_t)(out - result), "\\u%04x", *p++);
        }
        else
            *out++ = *p++;
    }
    *out = 0;
    return result;
}

static char *radio_message(const char *rt, const char *title, const char *artist)
{
    char *r = json_escape_metadata(rt), *t = json_escape_metadata(title);
    char *a = json_escape_metadata(artist), *message = NULL;
    if (r && t && a)
    {
        message = av_asprintf("{\"m_t\":{\"rt\":\"%s\",\"t\":\"%s\",\"a\":\"%s\"}}\n", r, t, a);
        if (!message)
            ffmpeg_err("cannot allocate radio metadata notification\n");
    }
    av_free(r);
    av_free(t);
    av_free(a);
    return message;
}

static char *radio_icy_message(const char *packet)
{
    const char *start = strstr(packet, "StreamTitle='"), *end;
    char *full, *artist = NULL, *message, *sep;
    if (!start || !(end = strstr(start += 13, "';")))
        return NULL;
    full = av_strndup(start, end - start);
    if (!full)
    {
        ffmpeg_err("cannot allocate ICY title\n");
        return NULL;
    }
    sep = strstr(full, " - ");
    if (sep)
        artist = av_strndup(full, sep - full);
    if (sep && !artist)
    {
        ffmpeg_err("cannot allocate ICY artist\n");
        av_free(full);
        return NULL;
    }
    message = radio_message(full, sep ? sep + 3 : full, artist ? artist : "");
    av_free(artist);
    av_free(full);
    return message;
}

static void radio_metadata_update(AVFormatContext *av, AVStream *stream,
                                  char **last, int has_video)
{
    uint8_t *icy = NULL;
    char *message = NULL, *rt;
    AVDictionaryEntry *title, *artist;
    AVDictionary *metadata = av->metadata;
    int updated = av->event_flags & AVFMT_EVENT_FLAG_METADATA_UPDATED;
    if (has_video)
        return;
    if (stream && (stream->event_flags & AVSTREAM_EVENT_FLAG_METADATA_UPDATED))
    {
        updated = 1;
        metadata = stream->metadata;
        stream->event_flags &= ~AVSTREAM_EVENT_FLAG_METADATA_UPDATED;
    }
    if (av->pb && av_opt_get(av->pb, "icy_metadata_packet", AV_OPT_SEARCH_CHILDREN, &icy) >= 0 && icy)
        message = radio_icy_message((char *)icy);
    av_free(icy);
    if (!message && (updated || !*last))
    {
        title = av_dict_get(metadata, "title", NULL, 0);
        if (!title)
            title = av_dict_get(metadata, "TIT2", NULL, 0);
        artist = av_dict_get(metadata, "artist", NULL, 0);
        if (!artist)
            artist = av_dict_get(metadata, "TPE1", NULL, 0);
        if (updated || title || artist)
        {
            rt = av_asprintf("%s%s%s", artist ? artist->value : "",
                             artist && title ? " - " : "", title ? title->value : "");
            if (rt)
            {
                message = radio_message(rt, title ? title->value : "", artist ? artist->value : "");
                av_free(rt);
            }
            else
                ffmpeg_err("cannot allocate radio text\n");
        }
    }
    av->event_flags &= ~AVFMT_EVENT_FLAG_METADATA_UPDATED;
    if (message && (!*last || strcmp(message, *last)))
    {
        E2iSendMsg("%s", message);
        av_freep(last);
        *last = message;
    }
    else
        av_free(message);
}

/* The file tags of the container (ID3, Vorbis comments, MP4 atoms) as one {"tags":{...}} line, for the front end's
 * title, artist, album ... info. A key is looked up under the names the formats use for it; case does not matter. */
static void send_file_tags(AVFormatContext *av)
{
    static const char *const map[][5] = {
        {"title", "title", "TIT2", NULL, NULL},
        {"artist", "artist", "TPE1", NULL, NULL},
        {"album", "album", "TALB", NULL, NULL},
        {"title-sort", "title-sort", "sort_name", "TSOT", NULL},
        {"artist-sort", "artist-sort", "sort_artist", "TSOP", NULL},
        {"album-sort", "album-sort", "sort_album", "TSOA", NULL},
        {"date", "date", "year", "TDRC", "TYER"},
        {"composer", "composer", "TCOM", NULL, NULL},
        {"genre", "genre", "TCON", NULL, NULL},
        {"comment", "comment", "COMM", NULL, NULL},
        {"track", "track", "TRCK", NULL, NULL},
        {"disc", "disc", "TPOS", NULL, NULL},
        {"copyright", "copyright", "TCOP", NULL, NULL},
        {"encoder", "encoder", "encoded_by", "TSSE", NULL},
        {"language", "language", "TLAN", NULL, NULL},
        {"description", "description", "synopsis", NULL, NULL},
        {"publisher", "publisher", "TPUB", NULL, NULL},
        {"isrc", "isrc", "TSRC", NULL, NULL},
        {"keywords", "keywords", NULL, NULL, NULL},
        {"bpm", "bpm", "TBPM", NULL, NULL},
        {"rg_track_gain", "replaygain_track_gain", NULL, NULL, NULL},
        {"rg_track_peak", "replaygain_track_peak", NULL, NULL, NULL},
        {"rg_album_gain", "replaygain_album_gain", NULL, NULL, NULL},
        {"rg_album_peak", "replaygain_album_peak", NULL, NULL, NULL},
    };
    AVBPrint out;
    unsigned i, j;
    int count = 0;

    if (!av)
        return;
    av_bprint_init(&out, 0, AV_BPRINT_SIZE_UNLIMITED);
    av_bprintf(&out, "{\"tags\":{");
    for (i = 0; i < sizeof(map) / sizeof(map[0]); i++)
    {
        AVDictionaryEntry *e = NULL;
        char *value;
        for (j = 1; j < 5 && map[i][j] && !e; j++)
            e = av_dict_get(av->metadata, map[i][j], NULL, 0);
        if (!e || !e->value[0])
            continue;
        value = json_escape_metadata(e->value);
        if (!value)
            continue;
        av_bprintf(&out, "%s\"%s\":\"%s\"", count++ ? "," : "", map[i][0], value);
        av_free(value);
    }
    if (av->bit_rate > 0)
        av_bprintf(&out, "%s\"bitrate\":\"%lld\"", count++ ? "," : "", (long long)av->bit_rate);
    av_bprintf(&out, "}}\n");
    if (count && av_bprint_is_complete(&out))
        E2iSendMsg("%s", out.str);
    av_bprint_finalize(&out, NULL);
}

/* DreamOS live A/V start sync: in live TS audio can trail video by >1 s and
 * Dreambox drops it as late. Hold the output at start until enough audio is
 * buffered (PTS gap + 800 ms). On by default on Dreambox only;
 * EP3_LIVE_SYNC=1 enables it on other boxes, EP3_LIVE_SYNC=0 disables it. */
#include <time.h>
/* 0 not started, 1 holding, 2 done/off; written by the play thread and by
 * ls_thread, so every access is atomic (ls_get_state/ls_put_state) */
static int              ls_state  = 0;
static int              ls_default = 0;  /* default of the box, set by FFMPEGThread() */
/* ls_thread, started by the play thread in ls_on_video() and joined by it
 * before it ends (ls_join): the stop frees the context only after the play
 * thread has ended, so ls_thread never reads it after the free. Only the play
 * thread touches these two. */
static pthread_t        ls_tid;
static int              ls_tid_valid = 0;

static inline int ls_get_state(void)
{
    return __atomic_load_n(&ls_state, __ATOMIC_ACQUIRE);
}

static inline void ls_put_state(int state)
{
    __atomic_store_n(&ls_state, state, __ATOMIC_RELEASE);
}
/* written by the demuxer thread, read by ls_thread: under ls_pts_mutex,
 * a 64-bit load or store is not atomic on 32-bit ARM and MIPS */
static pthread_mutex_t  ls_pts_mutex = PTHREAD_MUTEX_INITIALIZER;
static int64_t          ls_last_v = INVALID_PTS_VALUE;
static int64_t          ls_last_a = INVALID_PTS_VALUE;

static void ls_set_pts(int64_t *dst, int64_t pts)
{
    pthread_mutex_lock(&ls_pts_mutex);
    *dst = pts;
    pthread_mutex_unlock(&ls_pts_mutex);
}

static int64_t ls_get_pts(const int64_t *src)
{
    int64_t pts;
    pthread_mutex_lock(&ls_pts_mutex);
    pts = *src;
    pthread_mutex_unlock(&ls_pts_mutex);
    return pts;
}

static int64_t ls_now_ms(void)
{
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void *ls_thread(void *arg)
{
    Context_t *context = (Context_t *)arg;
    int64_t t0 = ls_now_ms(), maxgap = 0, need = -1;
    /* safety margin on top of the measured gap; the watch below resyncs later
     * if it was not enough, so keep zapping fast. EP3_LIVE_SYNC_MARGIN=ms */
    const char *menv = getenv("EP3_LIVE_SYNC_MARGIN");
    int64_t margin = menv ? atoi(menv) : 400;
    while (ls_get_state() == 1 && context->playback && context->playback->isPlaying)
    {
        int64_t el = ls_now_ms() - t0;
        int64_t last_v = ls_get_pts(&ls_last_v);
        int64_t last_a = ls_get_pts(&ls_last_a);
        need = -1;
        if (last_v != INVALID_PTS_VALUE && last_a != INVALID_PTS_VALUE)
        {
            int64_t gap = (last_v - last_a) / 90;
            if (gap > maxgap) maxgap = gap;
            need = maxgap > 200 ? maxgap + margin : 0;
            if (need > 3000) need = 3000;
        }
        else if (el >= 2000)
            need = 0;                     /* no audio seen: do not hold video */
        if ((need >= 0 && el >= need) || el >= 3500)
            break;
        usleep(50000);
    }
    if (ls_get_state() == 1)
    {
        ls_put_state(2);
        if (context->playback && context->playback->isPlaying && !context->playback->isPaused)
            context->output->Command(context, OUTPUT_CONTINUE, NULL);
        printf("{\"log\":\"live sync: audio gap %lld ms, held %lld ms\"}\n", (long long)maxgap, (long long)(ls_now_ms() - t0));
        fflush(stdout);
    }
    else
        return NULL;

    /* Keep watching while the live stream plays: when the audio buffered in the
     * decoder runs out (audio would come after its presentation time and be
     * dropped for the rest of the channel), hold the picture briefly until
     * there is enough audio again. EP3_LIVE_SYNC_WATCH=0 disables it. */
    const char *env = getenv("EP3_LIVE_SYNC_WATCH");
    if (env && env[0] == '0')
        return NULL;
    int low = 0;
    int64_t last_resync = 0;
    while (context->playback && context->playback->isPlaying)
    {
        usleep(250000);
        int64_t last_a = ls_get_pts(&ls_last_a);
        if (context->playback->isPaused || last_a == INVALID_PTS_VALUE)
        {
            low = 0;
            continue;
        }
        unsigned long long int cur = 0;
        if (context->output->Command(context, OUTPUT_PTS, &cur) != 0 || cur == 0)
            continue;
        int64_t d = (last_a - (int64_t)cur) & 0x1FFFFFFFFLL;
        if (d >= 0x100000000LL)
            d -= 0x200000000LL;
        int64_t slack = d / 90;
        if (slack < -10000 || slack > 30000)    /* discontinuity, not a buffer state */
        {
            low = 0;
            continue;
        }
        low = slack < 150 ? low + 1 : 0;
        if (low < 2 || ls_now_ms() - last_resync < 5000)
            continue;
        /* hold until about 1 s of audio is buffered ahead of the picture */
        int64_t t1 = ls_now_ms();
        context->output->Command(context, OUTPUT_PAUSE, NULL);
        while (context->playback && context->playback->isPlaying && !context->playback->isPaused &&
               ls_now_ms() - t1 < 3000)
        {
            int64_t dd = (ls_get_pts(&ls_last_a) - (int64_t)cur) & 0x1FFFFFFFFLL;
            if (dd >= 0x100000000LL)
                dd -= 0x200000000LL;
            if (dd / 90 >= 1000)
                break;
            usleep(50000);
        }
        if (context->playback && context->playback->isPlaying && !context->playback->isPaused)
            context->output->Command(context, OUTPUT_CONTINUE, NULL);
        last_resync = ls_now_ms();
        low = 0;
        printf("{\"log\":\"live sync: audio ran out (%lld ms), held %lld ms\"}\n", (long long)slack, (long long)(last_resync - t1));
        fflush(stdout);
    }
    return NULL;
}

static void ls_on_video(Context_t *context, int64_t pts)
{
    if (pts != INVALID_PTS_VALUE) ls_set_pts(&ls_last_v, pts);
    if (ls_get_state() != 0) return;
    const char *env = getenv("EP3_LIVE_SYNC");
    int enabled = env ? env[0] != '0' : ls_default;
    if (!enabled || !avContextTab[0] ||
        (avContextTab[0]->duration != AV_NOPTS_VALUE && avContextTab[0]->duration > 0))
    {
        ffmpeg_printf(10, "live sync bypass: enabled=%d duration_us=%"PRId64"\n",
                      enabled,
                      avContextTab[0] ? avContextTab[0]->duration : AV_NOPTS_VALUE);
        ls_put_state(2);
        return;
    }
    ls_put_state(1);
    context->output->Command(context, OUTPUT_PAUSE, NULL);
    if (Ext3ThreadCreate(&ls_tid, NULL, ls_thread, context) != 0)
    {
        ls_put_state(2);
        context->output->Command(context, OUTPUT_CONTINUE, NULL);
    }
    else
    {
        ls_tid_valid = 1;
    }
}

/* the play thread at its end, after isPlaying = 0: ls_thread leaves its
 * loops within one sleep (at most 250 ms) */
static void ls_join(void)
{
    if (ls_tid_valid)
    {
        pthread_join(ls_tid, NULL);
        ls_tid_valid = 0;
    }
}

/* ************************************************************************ */
/* Optional audio transcoding for outputs that cannot take the codec of the */
/* stream. The track is decoded as for the PCM injection, but the samples   */
/* are encoded again and written as if the stream carried the new codec.    */
/* ************************************************************************ */
#include <libavutil/audio_fifo.h>

/* Track_t::transcode, and the bits of audio_transcode_caps() */
#define AUDIO_XCODE_AC3 1
#define AUDIO_XCODE_AAC 2
#define AUDIO_XCODE_EAC3 4
/* E-AC-3 5.1: more than AC3 can have (640 kbit/s), and inside what the
 * encoder takes with six blocks in a frame (1024 kbit/s at 48 kHz) */
#define AUDIO_XCODE_EAC3_BITRATE 768000
/* avcodec_send_frame() and encoders that are found without registration */
#define HAVE_AUDIO_XCODE (LIBAVCODEC_VERSION_MAJOR >= 58)
/* the timestamps of the stream may differ this much (90 kHz) from the
 * count of the samples before the count starts again from the stream */
#define AUDIO_XCODE_MAX_DRIFT (200 * 90)

/* per codec of the stream: 0 off, 1 to AC3, 2 to E-AC-3 */
static int32_t dts_ac3_transcode = 0;
static int32_t truehd_ac3_transcode = 0;
static int32_t aac_he_transcode = 0;

void aac_he_transcoder_set(const int32_t val)
{
    aac_he_transcode = val;
}

void dts_ac3_transcoder_set(const int32_t val)
{
    dts_ac3_transcode = val;
}

void truehd_ac3_transcoder_set(const int32_t val)
{
    truehd_ac3_transcode = val;
}

/* TrueHD/MLP to the TrueHD writer instead of the decoder: GTX Combo only,
 * not with -K (PCM export) and not when it is to be transcoded */
static int TrueHDPassthrough(void)
{
    return STB_GTXCOMBO == GetSTBType() && !pcm_audio_export_enabled && !truehd_ac3_transcode;
}

static int HisiSetToDownmix(void)
{
    char mode[16] = "";
    FILE *file = fopen("/proc/stb/audio/ac3", "r");

    if (!file)
        return 0;
    if (!fgets(mode, sizeof(mode), file))
        mode[0] = 0;
    fclose(file);
    return 0 == strncmp(mode, "downmix", 7);
}

/* TrueHD to the HiSilicon audio track (output/hisi_ao.c): a receiver
 * set to passthrough, and nothing asked for that needs the audio decoded */
static int HisiPassthrough(void)
{
    if (pcm_audio_export_enabled || stereo_software_decoder)
        return 0;
    if (truehd_ac3_transcode)
        return 0;
    return HisiAoAvailable();
}

/* AVPLAY (output/hisi_avplay.c): PCM, or with passthrough set the bitstream,
 * unless an option asks for the audio to be decoded */
static char* HisiAvPlayEncoding(int32_t codec_id)
{
    char *encoding = NULL;

    switch (codec_id)
    {
    case AV_CODEC_ID_AC3:
        encoding = ac3_software_decode ? NULL : "A_AC3";
        break;
    case AV_CODEC_ID_EAC3:
        encoding = eac3_software_decode ? NULL : "A_EAC3";
        break;
    case AV_CODEC_ID_DTS:
        encoding = dts_software_decode || dts_ac3_transcode ? NULL : "A_DTS";
        break;
    case AV_CODEC_ID_TRUEHD:
        encoding = truehd_ac3_transcode ? NULL : "A_TRUEHD";
        break;
    default:
        break;
    }
    if (!encoding || pcm_audio_export_enabled || stereo_software_decoder || !HisiAvPlayPassthrough(encoding))
        return "A_IPCM";
    return encoding;
}

/* the same on Broadcom receivers (output/bcm_ao.c) */
static int BcmPassthrough(void)
{
    if (pcm_audio_export_enabled || stereo_software_decoder)
        return 0;
    if (truehd_ac3_transcode)
        return 0;
    return BcmAoAvailable();
}

/* the encoders of the linked FFmpeg: AUDIO_XCODE_AC3 | AUDIO_XCODE_AAC | AUDIO_XCODE_EAC3 */
int32_t audio_transcode_caps(void)
{
#if HAVE_AUDIO_XCODE
    return (avcodec_find_encoder(AV_CODEC_ID_AC3) ? AUDIO_XCODE_AC3 : 0) |
           (avcodec_find_encoder(AV_CODEC_ID_AAC) ? AUDIO_XCODE_AAC : 0) |
           (avcodec_find_encoder(AV_CODEC_ID_EAC3) ? AUDIO_XCODE_EAC3 : 0);
#else
    return 0;
#endif
}

typedef struct
{
    AVCodecContext *encoder;
    SwrContext *swr;
    AVAudioFifo *fifo;
    AVPacket *packet;
    /* what the set-up is for: track, target and format of the decoded frames */
    const void *stream;
    int target;
    int in_channels;
    int in_rate;
    int in_format;
    int out_channels;
    /* the set-up failed for this input, said once */
    int failed;
    /* 90 kHz time of the first sample sent to the encoder, and their count */
    int64_t base_pts;
    int64_t sent;
    /* AAC: the packet with its ADTS header */
    uint8_t *adts;
    unsigned int adts_size;
} AudioTranscoder_t;

/* HE-AAC that says so: by the profile the demuxer or the parser found, or
 * by SBR/PS in the AudioSpecificConfig. A stream that brings SBR without
 * any signalling looks like AAC-LC here and is not caught. */
static int AudioTranscoderIsHEAAC(AVStream *stream)
{
    const int profile = get_codecpar(stream)->profile;

#ifdef AV_PROFILE_AAC_HE
    if (profile == AV_PROFILE_AAC_HE || profile == AV_PROFILE_AAC_HE_V2 || profile == AV_PROFILE_MPEG2_AAC_HE)
#else
    if (profile == FF_PROFILE_AAC_HE || profile == FF_PROFILE_AAC_HE_V2 || profile == FF_PROFILE_MPEG2_AAC_HE)
#endif
        return 1;

    if (get_codecpar(stream)->codec_id == AV_CODEC_ID_AAC && get_codecpar(stream)->extradata_size >= 2)
    {
        MPEG4AudioConfig m4ac;
        if (avpriv_mpeg4audio_get_config(&m4ac, get_codecpar(stream)->extradata,
                                         get_codecpar(stream)->extradata_size * 8, 1) >= 0)
            return m4ac.sbr == 1 || m4ac.ps == 1;
    }
    return 0;
}

/* Dreambox: AC-3 or E-AC-3 at a rate other than 48 kHz (44.1 kHz in most
 * cases) that would go to the decoder of the box is encoded again to AC3
 * 5.1 at 48 kHz. The box changes the rate of its HDMI output between
 * 48 and 44.1 kHz with the stream, and soundbars and receivers on HDMI ARC
 * stutter after that until the next seek, also at a clean start.
 * EP3_AC3_48K=0 turns it off. As in Blacker91/exteplayer3-dreamos e1eef5a. */
static int AudioTranscoderAc3To48k(AVStream *stream, const char *encoding)
{
    enum AVCodecID id = get_codecpar(stream)->codec_id;
    const char *env;

    if ((id != AV_CODEC_ID_AC3 && id != AV_CODEC_ID_EAC3) ||
        (strcmp(encoding, "A_AC3") && strcmp(encoding, "A_EAC3")) ||
        get_codecpar(stream)->sample_rate <= 0 || get_codecpar(stream)->sample_rate == 48000 ||
        GetSTBType() != STB_DREAMBOX)
        return 0;
    env = getenv("EP3_AC3_48K");
    return !env || strcmp(env, "0");
}

/* 0, or the codec the audio stream is to be encoded to */
static int AudioTranscoderTarget(AVStream *stream, const char *encoding)
{
    enum AVCodecID id = get_codecpar(stream)->codec_id;
    int target = 0;
    int32_t dolby = 0;

    /* the PCM export needs the decoded samples of every track */
    if (pcm_audio_export_enabled)
        return 0;

    if (id == AV_CODEC_ID_DTS)
        dolby = dts_ac3_transcode;
    else if (id == AV_CODEC_ID_TRUEHD || id == AV_CODEC_ID_MLP)
        dolby = truehd_ac3_transcode;
    else if (AudioTranscoderAc3To48k(stream, encoding))
        dolby = 1;

    if (dolby)
        /* AC3 also when E-AC-3 is asked for and its encoder is missing */
        target = (dolby == 2 && (audio_transcode_caps() & AUDIO_XCODE_EAC3)) ? AUDIO_XCODE_EAC3 : AUDIO_XCODE_AC3;
    /* only AAC that would go to the decoder of the box: not what is decoded
     * in software by an option or because no ADTS header can describe it */
    else if (aac_he_transcode && (!strcmp(encoding, "A_AAC") || !strcmp(encoding, "A_AAC_LATM")) &&
             AudioTranscoderIsHEAAC(stream))
        target = AUDIO_XCODE_AAC;

    return target ? (target & audio_transcode_caps()) : 0;
}

/* Marks the track for transcoding and opens its decoder.
 * 0: the track is played as without the option. */
static int AudioTranscoderSetupTrack(Track_t *track, uint32_t avIdx, AVStream *stream, const char *encoding)
{
    int target = AudioTranscoderTarget(stream, encoding);
    const AVCodec *codec;
    AVCodecContext *c;
    const enum AVCodecID id = get_codecpar(stream)->codec_id;

    if (HisiAvPlayWanted())
        return 0;

    /* always logged: whether a DTS / TrueHD track is to be transcoded */
    if (id == AV_CODEC_ID_DTS || id == AV_CODEC_ID_TRUEHD || id == AV_CODEC_ID_MLP)
        ffmpeg_err("audio stream %d %s: transcode target %d (dts %d, truehd %d, pcm export %d, encoders 0x%x)\n",
                   track->Id, encoding, target, (int)dts_ac3_transcode, (int)truehd_ac3_transcode,
                   (int)pcm_audio_export_enabled, (unsigned)audio_transcode_caps());

    if (!target)
        return 0;

    codec = avcodec_find_decoder(get_codecpar(stream)->codec_id);
    c = codec ? wrapped_avcodec_get_context(avIdx, stream) : NULL;
    if (!c || (!avcodec_is_open(c) && avcodec_open2(c, codec, NULL) < 0))
    {
        ffmpeg_err("no decoder to transcode audio stream %d, it is played as it is\n", track->Id);
        return 0;
    }

    track->avCodecCtx = c;
    track->transcode = target;
    return 1;
}

#if HAVE_AUDIO_XCODE
/* the sample format for an encoder, planar float if it takes that */
static enum AVSampleFormat AudioTranscoderSampleFmt(const AVCodec *codec)
{
    const enum AVSampleFormat *fmt = NULL;
    const enum AVSampleFormat *it;
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(61, 13, 100)
    int count = 0;
    if (avcodec_get_supported_config(NULL, codec, AV_CODEC_CONFIG_SAMPLE_FORMAT, 0, (const void **)&fmt, &count) < 0)
        fmt = NULL;
#else
    fmt = codec->sample_fmts;
#endif
    if (!fmt || *fmt == AV_SAMPLE_FMT_NONE)
        return AV_SAMPLE_FMT_FLTP;
    for (it = fmt; *it != AV_SAMPLE_FMT_NONE; ++it)
    {
        if (*it == AV_SAMPLE_FMT_FLTP)
            return AV_SAMPLE_FMT_FLTP;
    }
    return *fmt;
}

static int AudioTranscoderFrameChannels(const AVFrame *frame)
{
#if HAVE_CH_LAYOUT
    return frame->ch_layout.nb_channels;
#else
    return frame->channels;
#endif
}

/* the channel layout the encoder is opened with, 0: none for this input */
static uint64_t AudioTranscoderLayout(int target, int channels)
{
    /* AAC: the layouts of the channel configurations 1 to 6, which the ADTS
     * header can name; more channels are mixed down to 5.1 */
    static const uint64_t aac[] = { 0, AV_CH_LAYOUT_MONO, AV_CH_LAYOUT_STEREO, AV_CH_LAYOUT_SURROUND,
                                    AV_CH_LAYOUT_4POINT0, AV_CH_LAYOUT_5POINT0_BACK, AV_CH_LAYOUT_5POINT1_BACK };

    if (target == AUDIO_XCODE_AC3 || target == AUDIO_XCODE_EAC3)
        return AV_CH_LAYOUT_5POINT1;
    if (channels < 1)
        return 0;
    return aac[channels > 6 ? 6 : channels];
}

/* the 7 bytes in front of a raw AAC-LC frame; len counts them */
static void AudioTranscoderAdtsHeader(uint8_t *adts, int rate_index, int chan_config, int len)
{
    adts[0] = 0xFF;
    adts[1] = 0xF1;
    adts[2] = (1 << 6) | (rate_index << 2) | ((chan_config >> 2) & 1);
    adts[3] = ((chan_config & 3) << 6) | ((len >> 11) & 3);
    adts[4] = (len >> 3) & 0xFF;
    adts[5] = ((len & 7) << 5) | 0x1F;
    adts[6] = 0xFC;
}

/* 90 kHz time of a sample counted from base, as it goes into a PES header */
static int64_t AudioTranscoderPts(int64_t base, int64_t samples, int rate)
{
    int64_t pts;

    if (base == (int64_t)INVALID_PTS_VALUE)
        return INVALID_PTS_VALUE;
    pts = base + av_rescale(samples, 90000, rate);
    return pts < 0 ? (int64_t)INVALID_PTS_VALUE : (pts & 0x01FFFFFFFFLL);
}

/* The time of the next decoded frame against the count of the samples that
 * are ahead of it (sent and buffered): the new base when the count has to
 * start again from the stream, else the old one. */
static int64_t AudioTranscoderBase(int64_t base, int64_t samples, int rate, int64_t frame_pts)
{
    int64_t ahead = av_rescale(samples, 90000, rate);

    if (frame_pts == (int64_t)INVALID_PTS_VALUE)
        return base;
    if (base != (int64_t)INVALID_PTS_VALUE &&
        pts_clock_abs(pts_clock_difference(frame_pts, base + ahead)) <= AUDIO_XCODE_MAX_DRIFT)
        return base;
    return frame_pts - ahead;
}

static void AudioTranscoderFree(AudioTranscoder_t *state)
{
    if (state->fifo)
        av_audio_fifo_free(state->fifo);
    state->fifo = NULL;
    swr_free(&state->swr);
    avcodec_free_context(&state->encoder);
    av_packet_free(&state->packet);
    av_freep(&state->adts);
    state->adts_size = 0;
}

/* drops the encoder and what it has buffered: after a seek, for another
 * track and at the end */
static void AudioTranscoderClose(AudioTranscoder_t *state)
{
    AudioTranscoderFree(state);
    state->stream = NULL;
    state->target = 0;
    state->failed = 0;
}

static int AudioTranscoderInit(AudioTranscoder_t *state, const AVFrame *in)
{
    const int target = state->target;
    const AVCodec *codec = avcodec_find_encoder(target == AUDIO_XCODE_AC3 ? AV_CODEC_ID_AC3 :
                                                target == AUDIO_XCODE_EAC3 ? AV_CODEC_ID_EAC3 : AV_CODEC_ID_AAC);
    const uint64_t layout = AudioTranscoderLayout(target, state->in_channels);
    AVCodecContext *enc;
    int channels;
    int ret;

    /* AAC keeps the rate of the decoder: one an ADTS header can name */
    if (!codec || !layout || in->sample_rate <= 0 ||
        (target == AUDIO_XCODE_AAC && avpriv_mpeg4audio_sample_rates[aac_get_sample_rate_index(in->sample_rate)] != in->sample_rate))
    {
        ffmpeg_err("no encoder for %d channels %d Hz\n", state->in_channels, in->sample_rate);
        return -1;
    }

    state->encoder = enc = avcodec_alloc_context3(codec);
    state->swr = swr_alloc();
    state->packet = av_packet_alloc();
    if (!enc || !state->swr || !state->packet)
        return -1;

#if HAVE_CH_LAYOUT
    av_channel_layout_from_mask(&enc->ch_layout, layout);
    channels = enc->ch_layout.nb_channels;
#else
    enc->channel_layout = layout;
    enc->channels = channels = av_get_channel_layout_nb_channels(layout);
#endif
    if (target == AUDIO_XCODE_AC3)
    {
        enc->bit_rate = 640000;
        enc->sample_rate = 48000;
    }
    else if (target == AUDIO_XCODE_EAC3)
    {
        enc->bit_rate = AUDIO_XCODE_EAC3_BITRATE;
        enc->sample_rate = 48000;
    }
    else
    {
        enc->bit_rate = 64000 * channels;
        enc->sample_rate = in->sample_rate;
#ifdef AV_PROFILE_AAC_LOW
        enc->profile = AV_PROFILE_AAC_LOW;
#else
        enc->profile = FF_PROFILE_AAC_LOW;
#endif
        /* raw frames from every encoder, the ADTS header is written here */
        enc->flags |= AV_CODEC_FLAG_GLOBAL_HEADER;
    }
    enc->sample_fmt = AudioTranscoderSampleFmt(codec);
    enc->time_base = (AVRational){1, enc->sample_rate};

    ret = avcodec_open2(enc, codec, NULL);
    if (ret < 0 || enc->frame_size <= 0)
    {
        ffmpeg_err("encoder init failed: %d\n", ret);
        return -1;
    }

#if HAVE_CH_LAYOUT
    {
        AVChannelLayout in_layout = {0};
        if (av_channel_layout_check(&in->ch_layout))
            av_channel_layout_copy(&in_layout, &in->ch_layout);
        else
            av_channel_layout_default(&in_layout, state->in_channels);
        av_opt_set_chlayout(state->swr, "in_chlayout", &in_layout, 0);
        av_opt_set_chlayout(state->swr, "out_chlayout", &enc->ch_layout, 0);
        av_channel_layout_uninit(&in_layout);
    }
#else
    av_opt_set_int(state->swr, "in_channel_layout",
                   in->channel_layout ? in->channel_layout : (uint64_t)av_get_default_channel_layout(state->in_channels), 0);
    av_opt_set_int(state->swr, "out_channel_layout", layout, 0);
#endif
    av_opt_set_sample_fmt(state->swr, "in_sample_fmt", in->format, 0);
    av_opt_set_sample_fmt(state->swr, "out_sample_fmt", enc->sample_fmt, 0);
    av_opt_set_int(state->swr, "in_sample_rate", in->sample_rate, 0);
    av_opt_set_int(state->swr, "out_sample_rate", enc->sample_rate, 0);
    /* as the PCM path: no clipping when channels are mixed down */
    av_opt_set_double(state->swr, "rematrix_maxval", 1.0, 0);

    ret = swr_init(state->swr);
    if (ret < 0)
    {
        ffmpeg_err("resampler init failed: %d\n", ret);
        return -1;
    }

    state->fifo = av_audio_fifo_alloc(enc->sample_fmt, channels, enc->frame_size * 2);
    if (!state->fifo)
        return -1;

    state->out_channels = channels;
    state->base_pts = INVALID_PTS_VALUE;
    state->sent = 0;
    /* always logged: the channels in and out tell where a channel count is lost */
    ffmpeg_err("audio transcoder ready: %d channels in, %s %d channels %d Hz %d kbit/s\n", state->in_channels,
                  codec->name, channels, enc->sample_rate, (int)(enc->bit_rate / 1000));
    return 0;
}

/* writes one packet of the encoder */
static void AudioTranscoderWrite(AudioTranscoder_t *state, Context_t *context)
{
    AVPacket *packet = state->packet;
    AudioVideoOut_t out;
    /* the encoder counts in samples and takes its own delay off */
    int64_t pts = AudioTranscoderPts(state->base_pts,
                                     packet->pts != AV_NOPTS_VALUE ? packet->pts : state->sent - state->encoder->frame_size,
                                     state->encoder->sample_rate);

    memset(&out, 0, sizeof(out));
    out.data = packet->data;
    out.len = packet->size;
    out.pts = pts;
    out.type = "audio";
    if (state->target == AUDIO_XCODE_AAC)
    {
        const int len = packet->size + AAC_HEADER_LENGTH;

        av_fast_malloc(&state->adts, &state->adts_size, len);
        /* 13 bits for the length of the frame */
        if (!state->adts || len > 0x1FFF)
            return;
        AudioTranscoderAdtsHeader(state->adts, aac_get_sample_rate_index(state->encoder->sample_rate),
                                  get_chan_config(state->out_channels), len);
        memcpy(state->adts + AAC_HEADER_LENGTH, packet->data, packet->size);
        out.data = state->adts;
        out.len = len;
    }
    if (!context->playback->BackWard && Write(context->output->audio->Write, context, &out, pts) < 0)
    {
        ffmpeg_err("(transcoded) writing data to audio device failed\n");
    }
}

/* encodes the full frames of the FIFO */
static int AudioTranscoderEncode(AudioTranscoder_t *state, Context_t *context)
{
    AVCodecContext *enc = state->encoder;
    int ret = 0;

    while (ret >= 0 && av_audio_fifo_size(state->fifo) >= enc->frame_size)
    {
        AVFrame *frame = wrapped_frame_alloc();
        if (!frame)
            return -1;

        frame->nb_samples = enc->frame_size;
        frame->format = enc->sample_fmt;
        frame->sample_rate = enc->sample_rate;
        frame->pts = state->sent;
#if HAVE_CH_LAYOUT
        ret = av_channel_layout_copy(&frame->ch_layout, &enc->ch_layout);
#else
        frame->channel_layout = enc->channel_layout;
        frame->channels = enc->channels;
#endif
        if (ret >= 0)
            ret = av_frame_get_buffer(frame, 0);
        if (ret >= 0 && av_audio_fifo_read(state->fifo, (void **)frame->extended_data, frame->nb_samples) < frame->nb_samples)
            ret = -1;
        if (ret >= 0)
            ret = avcodec_send_frame(enc, frame);
        wrapped_frame_free(&frame);
        if (ret < 0)
            break;

        state->sent += enc->frame_size;
        while ((ret = avcodec_receive_packet(enc, state->packet)) >= 0)
        {
            AudioTranscoderWrite(state, context);
            av_packet_unref(state->packet);
        }
        if (ret == AVERROR(EAGAIN))
            ret = 0;
    }
    return ret < 0 ? -1 : 0;
}

/* Takes one decoded frame of the track. The container mutex is released
 * while the output is written: track and frame are not used after that.
 * -1: nothing is written for this input until it changes or a seek. */
static int AudioTranscoderProcess(AudioTranscoder_t *state, Context_t *context, Track_t *track, AVFrame *decoded, uint32_t avIdx, int64_t packet_pts)
{
    const int in_channels = AudioTranscoderFrameChannels(decoded);
    uint8_t **converted = NULL;
    int64_t frame_pts;
    int out_samples;
    int ret;

    /* the set-up is for the first frame: another track, or a change from
     * 5.1 to stereo or of the rate inside the stream, needs a new one */
    if (state->stream != track->stream || state->target != track->transcode || in_channels != state->in_channels ||
        decoded->sample_rate != state->in_rate || decoded->format != state->in_format)
    {
        AudioTranscoderClose(state);
        state->stream = track->stream;
        state->target = track->transcode;
        state->in_channels = in_channels;
        state->in_rate = decoded->sample_rate;
        state->in_format = decoded->format;
        if (AudioTranscoderInit(state, decoded) < 0)
        {
            ffmpeg_err("audio transcoder set-up failed, no audio for this track\n");
            AudioTranscoderFree(state);
            state->failed = 1;
        }
    }
    if (state->failed)
        return -1;

    /* The packet went through calcPts(), which moves the clock; the frames
     * are only mapped with it. The count of the samples gives the time of
     * the packets, the stream is followed when it jumps or drifts away. */
    frame_pts = calcDts(avIdx, track->stream, wrapped_frame_get_best_effort_timestamp(decoded));
    if (frame_pts == (int64_t)INVALID_PTS_VALUE && state->base_pts == (int64_t)INVALID_PTS_VALUE)
        frame_pts = packet_pts;
    state->base_pts = AudioTranscoderBase(state->base_pts, state->sent + av_audio_fifo_size(state->fifo),
                                          state->encoder->sample_rate, frame_pts);

    out_samples = av_rescale_rnd(swr_get_delay(state->swr, decoded->sample_rate) + decoded->nb_samples,
                                 state->encoder->sample_rate, decoded->sample_rate, AV_ROUND_UP);
    ret = av_samples_alloc_array_and_samples(&converted, NULL, state->out_channels, out_samples,
                                             state->encoder->sample_fmt, 0);
    if (ret >= 0)
    {
        ret = swr_convert(state->swr, converted, out_samples,
                          (const uint8_t **)decoded->extended_data, decoded->nb_samples);
        if (ret > 0 && av_audio_fifo_write(state->fifo, (void **)converted, ret) < ret)
            ret = -1;
        av_freep(&converted[0]);
        av_freep(&converted);
    }
    if (ret >= 0)
        ret = AudioTranscoderEncode(state, context);
    if (ret < 0)
    {
        ffmpeg_err("audio transcoding failed, no audio for this track\n");
        AudioTranscoderFree(state);
        state->failed = 1;
        return -1;
    }
    return 0;
}
#else
/* not reached: audio_transcode_caps() is 0, no track is marked */
static void AudioTranscoderClose(AudioTranscoder_t *state)
{
    (void)state;
}

static int AudioTranscoderProcess(AudioTranscoder_t *state, Context_t *context, Track_t *track, AVFrame *decoded, uint32_t avIdx, int64_t packet_pts)
{
    (void)state; (void)context; (void)track; (void)decoded; (void)avIdx; (void)packet_pts;
    return -1;
}
#endif

#include "drm_key_ffmpeg.c"

/* The first packet of an audio track that was only listed until now (an audio
 * switch): its stream has the real parameters since this read, the track gets
 * its header and decoder from them. Called with the lock of the read held. */
static void dash_track_opened(Context_t *context, AVStream *stream)
{
    Track_t *track = NULL;
    char encoding[32];
    int transcode, inject;

    if (get_codecpar(stream)->codec_type != AVMEDIA_TYPE_AUDIO || dash_not_opened(stream) ||
        context->manager->audio->Command(context, MANAGER_GET_TRACK, &track) < 0 ||
        !track || !track->manifest_only || track->stream != stream)
        return;
    snprintf(encoding, sizeof(encoding), "%s", track->Encoding ? track->Encoding : "");
    transcode = track->transcode;
    inject = track->inject_as_pcm;
    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    dashTracksUpdate(context, context->playback->uri, 0, 1);
    track = NULL;
    if (context->manager->audio->Command(context, MANAGER_GET_TRACK, &track) >= 0 && track &&
        (transcode != track->transcode || inject != track->inject_as_pcm ||
         strcmp(encoding, track->Encoding ? track->Encoding : "")) && context->output->audio)
    {
        /* the output was set up for what the manifest said */
        ffmpeg_err("DASH: audio track %d is %s, not %s\n", track->Id, track->Encoding, encoding);
        context->output->audio->Command(context, OUTPUT_SWITCH, "audio");
    }
    getMutex(__FILE__, __FUNCTION__,__LINE__);
}

static void FFMPEGThread(Context_t *context)
{
    char *lastRadioMessage[IPTV_AV_CONTEXT_MAX_NUM] = {NULL, NULL};
    int pcm_export_failed = 0;
    dashAudioResetPending = 0;
#ifdef HAVE_KEYFRAME_TRICK
    trickUnwindable = false;
    trickHold = false;
#endif
    ls_default = STB_DREAMBOX == GetSTBType();
    fake_range_reset(&fakeRange);
    ptsClock.preserve_timeline = context->playback->isDash;
    pts_clock_reset(&ptsClock, 0);
    g_startStreams = avContextTab[0] ? avContextTab[0]->nb_streams : 0;
    if (avContextTab[0] && (use_custom_io[0] || avContextTab[0]->duration > 0) &&
        avContextTab[0]->start_time != AV_NOPTS_VALUE)
    {
        ptsClock.base = av_rescale_q(avContextTab[0]->start_time, AV_TIME_BASE_Q, (AVRational){1, 90000});
        ptsClock.base_ready = 1;
#if LIBAVFORMAT_VERSION_MAJOR >= 63
        /* FFmpeg 9 counts the start of an audio track after its encoder
         * priming (initial_padding, 256 samples of E-AC-3 / AC-3 in MKV and
         * MP4): start_time is 0, the first packets still start before it.
         * FFmpeg 6 had them in start_time (-5 ms). Without the priming the
         * first DD+ frame got a negative PTS and went to the decoder without
         * one, the rest 5 ms earlier than with FFmpeg 6: silent DD+ / Atmos
         * files on the Vu+ Ultimo 4K. The base goes back by the priming,
         * the timing of FFmpeg 6. */
        {
            unsigned int i;
            for (i = 0; i < avContextTab[0]->nb_streams; i++)
            {
                AVStream *st = avContextTab[0]->streams[i];
                AVCodecParameters *par = st->codecpar;
                int64_t first;

                if (par->codec_type != AVMEDIA_TYPE_AUDIO || par->initial_padding <= 0 ||
                    par->sample_rate <= 0 || st->start_time == AV_NOPTS_VALUE)
                    continue;
                /* in the time base of the track, as its packets (MKV: ms) */
                first = av_rescale_q(st->start_time -
                                     av_rescale_q(par->initial_padding, (AVRational){1, par->sample_rate}, st->time_base),
                                     st->time_base, (AVRational){1, 90000});
                if (first < ptsClock.base)
                    ptsClock.base = first;
            }
        }
#endif
    }
    if (avContextTab[0])
        ffmpeg_printf(10, "playback timing: duration_us=%"PRId64" start_us=%"PRId64
                      " format=%s preserve_timeline=%d\n",
                      avContextTab[0]->duration, avContextTab[0]->start_time,
                      avContextTab[0]->iformat->name, ptsClock.preserve_timeline);
    char threadname[17];
    strncpy(threadname, __func__, sizeof(threadname));
    threadname[16] = 0;
    prctl (PR_SET_NAME, (unsigned long)&threadname);
    AVPacket   packet;
    int64_t currentVideoPts = -1;
    int64_t currentAudioPts = -1;
    int64_t lastVideoWriteUs = 0;
    const AVStream *lastAudioStream = NULL;
    uint32_t lastAudioContextIdx = 0;

    /* lastVideoDts and lastAudioDts
     * used in isTSLiveMode
     */
    int64_t lastVideoDts = -1;
    int64_t lastAudioDts = -1;

    /* the packet in hand comes from the audio backlog, with this pts */
    int replayed = 0, replaying = 0;
    int64_t replayPts = INVALID_PTS_VALUE;

    int64_t multiContextLastPts[IPTV_AV_CONTEXT_MAX_NUM] = {INVALID_PTS_VALUE, INVALID_PTS_VALUE};
    /* the second input (-x) has ended: the playback goes on with the first */
    int8_t multiContextEnded[IPTV_AV_CONTEXT_MAX_NUM] = {0, 0};

    AacPtsDejitter_t aacPtsDejitter;
    aac_pts_dejitter_reset(&aacPtsDejitter);

    AudioVideoOut_t avOut;

    g_context = context;

    SwrContext *swr = NULL;
    /* input format the resampler was set up for */
    int32_t swr_in_channels = 0;
    int32_t swr_in_rate = 0;
    int32_t swr_in_format = -1;
    /* the resampler has got a timestamp to count on from */
    int32_t swr_has_pts = 0;
    /* timestamp of the last packet the audio decoder has taken */
    int64_t decoder_pkt_pts = AV_NOPTS_VALUE;
    /* the PCM writer has to renew its header with the next frame it gets */
    int32_t renew_pcm_header = 0;
    AudioTranscoder_t audioTranscoder;
    memset(&audioTranscoder, 0, sizeof(audioTranscoder));
    AVFrame *decoded_frame = NULL;
    int32_t out_sample_rate = 44100;
#if HAVE_CH_LAYOUT
    AVChannelLayout out_channel_layout;
    av_channel_layout_default(&out_channel_layout, 2);
#else
    uint64_t out_channel_layout = AV_CH_LAYOUT_STEREO;
#endif
    int32_t out_channels = 2;
    uint32_t cAVIdx = 0;
    int64_t readErrorSince[IPTV_AV_CONTEXT_MAX_NUM] = {0, 0};
    /* TS live mode: the read error that has been reported, 0 after a packet */
    int liveReadError = 0;
    /* why reading has stopped, when it is not the end of the input: the
     * stall limit or a network error that outlasted its retries; sent as
     * FF_ERROR when playback ends on it, 0 after a packet */
    int endError = 0;

    // for seek
    int64_t seek_target_seconds = 0;
    bool do_seek_target_seconds = false;
    bool zero_seek = false;
    bool seek_after = false;
    int64_t seek_from_pts = INVALID_PTS_VALUE;
    int64_t seek_offset_us = 0;
    /* where reading has started: 0 or the last seek target, -1 unknown */
    int64_t read_origin_us = 0;

    int64_t seek_target_bytes = 0;
    bool do_seek_target_bytes = false;
    int64_t prev_seek_time_sec = -1;
    void *stamp;

#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
#ifdef __sh__
    Mpeg4P2Context *mpeg4p2_context = NULL;
#else
    Mpeg4P2Context *mpeg4p2_context = mpeg4p2_context_open();
#endif
#endif
#ifdef HAVE_FLV2MPEG4_CONVERTER
    Flv2Mpeg4Context flv2mpeg4_context;
    memset(&flv2mpeg4_context, 0, sizeof(Flv2Mpeg4Context));
#endif
    ffmpeg_printf(10, "\n");
    while ( context->playback->isCreationPhase )
    {
        ffmpeg_printf(10, "Thread waiting for end of init phase...\n");
        usleep(1000);
    }
    ffmpeg_printf(10, "Running!\n");

    uint32_t bufferSize = 0;
    context->output->Command(context, OUTPUT_GET_BUFFER_SIZE, &bufferSize);
    ffmpeg_printf(10, "bufferSize [%u]\n", bufferSize);
    /* the buffered output drops the packets of an old stamp itself */
    g_checkStamp = 0 == bufferSize;
    g_readStamp = __atomic_load_n(&context->playback->stamp, __ATOMIC_SEQ_CST);

    /* The start position goes through the seek of the loop below before the
     * first packet is read, so nothing from 0 is written. Not for live
     * streams (no duration) and not at or behind the end. Once only, a loop
     * restart starts at 0. */
    if (g_start_position_us > 0)
    {
        int64_t duration = avContextTab[0] ? avContextTab[0]->duration : AV_NOPTS_VALUE;
        if (context->playback->isTSLiveMode || duration == AV_NOPTS_VALUE || duration <= 0)
        {
            ffmpeg_err("start position ignored: the stream has no duration\n");
        }
        else if (g_start_position_us >= duration)
        {
            ffmpeg_err("start position ignored: %"PRId64" us is not before the end (%"PRId64" us)\n",
                       g_start_position_us, duration);
        }
        else
        {
            ffmpeg_printf(10, "start at %"PRId64" us\n", g_start_position_us);
            do_seek_target_seconds = true;
            seek_target_seconds = g_start_position_us;
            seek_offset_us = g_start_position_us;
        }
        g_start_position_us = 0;
    }

    /* An HLS ad can start with video only. Open the audio output when the
     * first audio stream arrives, outside the demuxer's read lock. */
    UpdateTracksFn awaitAudio = lateAudioUpdate;
    int startAudio = 0;
    int8_t isWaitingForFinish = 0;
    ReadAtEndSet(0);
    /* a live http TS: the first seconds go to the decoder at once */
    if (avContextTab[0] && !avContextTab[1] &&
        live_preroll_wanted(avContextTab[0], context->playback->isTSLiveMode, use_custom_io[0]))
        live_preroll_start(&livePreroll, avContextTab[0], av_gettime_relative() / 1000);
    else
        live_preroll_drop(&livePreroll);
    while ( context && context->playback && context->playback->isPlaying )
    {
        /* When user press PAUSE we call pause on AUDIO and VIDEO decoders,
         * we will not wait here because we can still fill
         * DVB drivers buffers at PAUSE time
         *
         */
#ifdef __sh__
        /* ST DVB drivers skip data if they are written during pause
         * so, we must wait here if there is not buffering queue
         */
        if (0 == bufferSize && context->playback->isPaused)
        {
            ffmpeg_printf(20, "paused\n");
            reset_finish_timeout();
            usleep(10000);
            continue;
        }
#endif

        if (context->playback->isSeeking || context->playback->isAudioSwitching)
        {
            ffmpeg_printf(10, "seeking\n");
            reset_finish_timeout();
            usleep(10000);
            continue;
        }

        {
            UpdateTracksFn update = __atomic_exchange_n(&tracksUpdatePending, NULL, __ATOMIC_ACQ_REL);
            if (update || startAudio)
            {
                (startAudio ? awaitAudio : update)(context, context->playback->uri, 0, 1);
            }
            if (startAudio)
            {
                startAudio = 0;
                awaitAudio = NULL;
                if (context->playback->isAudio && context->output->audio)
                {
                    if (context->output->audio->Command(context, OUTPUT_OPEN, "audio") == 0)
                    {
                        context->output->Command(context, OUTPUT_AVSYNC, NULL);
                        context->output->audio->Command(context, OUTPUT_PLAY, "audio");
                        pthread_mutex_lock(&audio_live_mutex);
                        ++audio_live_gen;
                        pthread_mutex_unlock(&audio_live_mutex);
                        E2iSendMsg("{\"a_added\":{}}\n");
                    }
                }
            }
        }

#ifdef HAVE_KEYFRAME_TRICK
        /* the read lock is taken again at once while packets are dropped:
         * a trick command waiting for the write lock gets it now */
        if (__atomic_load_n(&trickCmdWaiting, __ATOMIC_SEQ_CST))
            usleep(2000);
#endif
        getMutex(__FILE__, __FUNCTION__,__LINE__);

        /* The stamp of what is read in this round, taken before the test of
         * isSeeking below and before the queued seek is taken: a seek sets
         * isSeeking, then changes the stamp, then queues and clears. Seen the
         * new stamp, isSeeking is seen too; an old stamp makes Write() drop
         * the packet once the stamp has changed (see PlaybackStampSet()). */
        if (context->playback)
        {
            g_readStamp = __atomic_load_n(&context->playback->stamp, __ATOMIC_SEQ_CST);
        }

        if (!context->playback || !context->playback->isPlaying ||
            context->playback->isSeeking || context->playback->isAudioSwitching)
        {
            releaseMutex(__FILE__, __FUNCTION__,__LINE__);
            if(!isWaitingForFinish)
            {
                reset_finish_timeout();
            }
            continue;
        }

        getSeekMutex();
        if (g_do_seek_target_seconds)
        {
            do_seek_target_seconds = g_do_seek_target_seconds;
            seek_target_seconds = g_seek_target_seconds;
            zero_seek = g_zero_seek;
            seek_after = g_seek_after;
            seek_from_pts = g_seek_from_pts;
            seek_offset_us = g_seek_offset_us;
            g_do_seek_target_seconds = false;
#ifdef HAVE_KEYFRAME_TRICK
            trickHold = false;
#endif
        }
        releaseSeekMutex();

        if (dashAudioResetPending)
        {
            dashAudioResetPending = 0;
            restart_audio_resampling = 1;
            currentVideoPts = currentAudioPts = -1;
            aac_pts_dejitter_reset(&aacPtsDejitter);
            wrapped_avcodec_flush_buffers(0);
        }
        if (do_seek_target_seconds || do_seek_target_bytes)
        {
            /* "BR": what was read for the old position is not played */
            bitrate_played_reset();
            /* what the start buffer holds is of the old position */
            live_preroll_drop(&livePreroll);
            /* a_c: the changes read for the old position at once */
            audio_live_seek();
            /* The read again of a live TS (-v) goes on with its clock: the
             * stream goes on, what is read twice is skipped by its DTS. A
             * reset there put the DTS behind the last one written. */
            if (do_seek_target_seconds ? !zero_seek : !context->playback->isTSLiveMode)
            {
                pts_clock_reset(&ptsClock, 1);
                lastVideoDts = lastAudioDts = -1;
            }
            isWaitingForFinish = 0;
            ReadAtEndSet(0);
            seek_finish_timeout();
            if (do_seek_target_seconds)
            {
                /* A decoder that has not shown a frame of this playback yet can
                 * report the PTS of the frame it showed before: of the previous
                 * playback or of the position before the last seek. Such a
                 * position lies after all that has been written since: count
                 * from where the reading has started instead. */
                if (seek_from_pts != INVALID_PTS_VALUE && read_origin_us >= 0 &&
                    seek_from_pts > latestPts + 2 * 90000)
                {
                    ffmpeg_printf(10, "decoder position %"PRId64" not written yet (%"PRId64"), seek from %"PRId64" us\n",
                                  seek_from_pts, latestPts, read_origin_us);
                    seek_target_seconds = av_sat_add64(read_origin_us, seek_offset_us);
                    if (seek_target_seconds < 0)
                        seek_target_seconds = 0;
                }
                seek_from_pts = INVALID_PTS_VALUE;
                read_origin_us = seek_target_seconds;
                ffmpeg_printf(10, "seek_target_seconds[%"PRId64"]\n", seek_target_seconds);
                int64_t relative_us = seek_target_seconds;
                uint32_t i = 0;
                for(; i<IPTV_AV_CONTEXT_MAX_NUM; i+=1)
                {
                    readErrorSince[i] = 0;
                    multiContextLastPts[i] = INVALID_PTS_VALUE;
                    multiContextEnded[i] = 0;
                    if(NULL != avContextTab[i])
                    {
                        int64_t target_us = relative_us;
                        if (i == 1)
                        {
                            prev_seek_time_sec = seek_target_seconds;
                        }
                        if (avContextTab[i]->start_time != AV_NOPTS_VALUE)
                        {
                            target_us = av_sat_add64(target_us, avContextTab[i]->start_time);
                        }
                        if (i == 0)
                        {
                            /* a server that sends data before the range: see fake_range_packet() */
                            fake_range_seek(&fakeRange, relative_us,
                                            !zero_seek && !use_custom_io[0] && fake_range_input(avContextTab[0]));
                        }
                        if (!(zero_seek && !use_custom_io[i] && avContextTab[i]->duration <= 0) &&
                            (zero_seek || seek_after || fast_http_ts_seek(avContextTab[i], relative_us) < 0))
                        {
                            /* ga: the first keyframe at or after the target (the
                             * decoder of the box shows what it gets, from the
                             * keyframe on); none there (the end): the one before */
                            int seeked = -1;
                            if (seek_after)
                            {
                                seeked = avformat_seek_file(avContextTab[i], -1, target_us, target_us, INT64_MAX, 0);
                                if (seeked < 0)
                                    ffmpeg_printf(10, "no keyframe after %"PRId64" us in context %u\n", target_us, i);
                            }
                            if (seeked < 0)
                                seeked = avformat_seek_file(avContextTab[i], -1, INT64_MIN, target_us, INT64_MAX, 0);
                            if (seeked < 0)
                                ffmpeg_err("timestamp seek failed for context %u\n", i);
                            else if (zero_seek)
                            {
                                pts_clock_reset(&ptsClock, 1);
                                lastVideoDts = lastAudioDts = -1;
                            }
                        }
                    }
                    else
                    {
                        break;
                    }
                }
                reset_finish_timeout();
                /*
                if (bufferSize > 0)
                {
                    context->output->Command(context, OUTPUT_CLEAR, NULL);
                }
                */
            }
            else
            {
                container_ffmpeg_seek_bytes(seek_target_bytes);
                read_origin_us = -1;
            }
            do_seek_target_seconds = false;
            do_seek_target_bytes = false;
            seek_after = false;
            /* of the old position */
            audio_backlog_clear();
            if (OutputPacingLeadMs() > 0)
                OutputPacingReset();

            restart_audio_resampling = 1;
            currentVideoPts = -1;
            currentAudioPts = -1;
            latestPts = 0;
            latest_pts_publish();
#ifdef HAVE_KEYFRAME_TRICK
#ifdef HAVE_DREAMNEXTGEN
            seekWaitVideoKey = true;
#else
            /* a trick step may have been waiting */
            seekWaitVideoKey = false;
#endif
            seekVideoKeyPts = INVALID_PTS_VALUE;
            seekVideoSkipped = 0;
#endif
            aac_pts_dejitter_reset(&aacPtsDejitter);

            // flush streams
            uint32_t i = 0;
            for(i=0; i<IPTV_AV_CONTEXT_MAX_NUM; i+=1)
            {
                if(NULL != avContextTab[i])
                {
                    if (i != 1)
                    {
                        wrapped_avcodec_flush_buffers(i);
                    }
                }
                else
                {
                    break;
                }
            }
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
            mpeg4p2_context_reset(mpeg4p2_context);
#endif
#ifdef HAVE_FLV2MPEG4_CONVERTER
            flv2mpeg4_context_reset(&flv2mpeg4_context);
#endif
#ifdef HAVE_CLOSED_CAPTIONS
            cc_reset();
#endif
        }

#ifdef HAVE_KEYFRAME_TRICK
        if (trickHold)
        {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            /* a front end that does not seek after the end: on after 2 s */
            if ((int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec < trickHoldNs)
            {
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                usleep(5000);
                continue;
            }
            trickHold = false;
        }
        if (trickSpeed && trickStep && avContextTab[0])
        {
            struct timespec ts;
            clock_gettime(CLOCK_MONOTONIC, &ts);
            if ((int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec < trickDueNs)
            {
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                usleep(10000);
                continue;
            }
            int64_t key = av_rescale(trickKeyPts, AV_TIME_BASE, 90000);
            /* a GOP longer than the step lands on the same keyframe: the step
             * doubles until the next one is in reach */
            int64_t step90 = (int64_t)trickSpeed * TRICK_STEP_90K * (1LL << trickMiss);
            int64_t target = key + av_rescale(step90, AV_TIME_BASE, 90000);
            /* forwards a seek can land far short of the target (the binary
             * search of MPEG-TS with its cached index): keyframes before
             * half the step are read over */
            trickReadOnPts = trickSpeed > 0 ? trickKeyPts + step90 / 2 : INVALID_PTS_VALUE;
            /* the step of a progressive http input is checked, see trick_landing() */
            trickCheckUs = AV_NOPTS_VALUE;
            trickCheckKeyUs = key;
            trickCheckStepUs = target - key;
            if (avContextTab[0]->start_time != AV_NOPTS_VALUE)
            {
                key += avContextTab[0]->start_time;
                target += avContextTab[0]->start_time;
            }
            AVFormatContext *in = avContextTab[0];
            /* MPEG-TS and PS find a time by a binary search over their
             * timestamps; backwards it can land after the target, even
             * after the last keyframe. After a seek that found no keyframe
             * in the direction they go by the bytes of the step at the
             * mean rate, and so when a time seek fails; over http from the
             * start (a binary search there is a request for each probe). */
            int bytesOk = trick_bytes_ok(in);
            int ret = -1;
            if (!trickUseBytes || !bytesOk)
            {
                /* the next keyframe in the direction, not the last one again */
                ret = trickSpeed > 0 ?
                    avformat_seek_file(in, -1, key + 1, target, INT64_MAX, 0) :
                    avformat_seek_file(in, -1, INT64_MIN, target, key - 1, 0);
                ffmpeg_printf(10, "trick: seek from %"PRId64" to %"PRId64" us: %d\n", key, target, ret);
                if (ret >= 0 && trickHttp)
                    trickCheckUs = trickCheckKeyUs + trickCheckStepUs;
            }
            if (ret < 0 && bytesOk)
            {
                int64_t size = avio_size(in->pb);
                int64_t rate = in->bit_rate > 0 ? in->bit_rate / 8 :
                               (size > 0 && in->duration > 0 ? av_rescale(size, AV_TIME_BASE, in->duration) : 0);
                if (rate > 0)
                {
                    /* from the last keyframe, at the start from the one read
                     * before the picture on screen (else from the position
                     * on screen at the mean rate) */
                    int64_t from = trickKeyPos >= 0 ? trickKeyPos : av_rescale(trickKeyPts, rate, 90000);
                    int64_t pos = from + av_rescale(step90, rate, 90000);
                    if (pos < 0 && from > 0)
                        pos = 0;
                    ret = -1;
                    if (pos >= 0 && (size <= 0 || pos < size))
                    {
                        ret = avformat_seek_file(in, -1, INT64_MIN, pos, INT64_MAX, AVSEEK_FLAG_BYTE);
                        ffmpeg_printf(10, "trick: seek from byte %"PRId64" to %"PRId64": %d\n", from, pos, ret);
                    }
                    /* checked from the keyframe of the byte it went from;
                     * a position at the mean rate can be far off: not */
                    if (ret >= 0 && trickHttp && trickKeyPos >= 0 && trickKeyPosPts != INVALID_PTS_VALUE)
                    {
                        trickCheckKeyUs = av_rescale(trickKeyPosPts, AV_TIME_BASE, 90000);
                        trickCheckUs = trickCheckKeyUs + trickCheckStepUs;
                    }
                }
            }
            if (ret < 0)
            {
                /* the end or the start: the last picture stays */
                ffmpeg_printf(10, "trick: no keyframe beyond %"PRId64"\n", trickKeyPts);
                trickDueNs = INT64_MAX;
                E2iSendMsg("{\"PLAYBACK_TRICK_END\":{\"dir\":%d}}\n", trickSpeed > 0 ? 1 : -1);
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                continue;
            }
            /* as after any seek: the clock would take the jump for a
             * discontinuity of the stream (MPEG-TS) and carry the PTS on */
            pts_clock_reset(&ptsClock, 1);
            lastVideoDts = lastAudioDts = -1;
            trickStep = false;
            trickSought = true;
            seekWaitVideoKey = true;
            seekVideoKeyPts = INVALID_PTS_VALUE;
            seekVideoSkipped = 0;
            isWaitingForFinish = 0;
            ReadAtEndSet(0);
        }
#endif

        if (drm_key_fatal())
        {
            /* a video without a key: the command loop stops the playback */
            releaseMutex(__FILE__, __FUNCTION__,__LINE__);
            usleep(100000);
            continue;
        }

        int ffmpegStatus = 0;
        if(!isWaitingForFinish)
        {
            if(NULL != avContextTab[1] && !multiContextEnded[1])
            {
                if (prev_seek_time_sec >= 0)
                {
                    if (multiContextLastPts[0] != INVALID_PTS_VALUE) {
                        int64_t target = av_rescale(multiContextLastPts[0], AV_TIME_BASE, 90000);
                        /* multiContextLastPts counts from the start of its context */
                        if (avContextTab[1]->start_time != AV_NOPTS_VALUE)
                        {
                            target = av_sat_add64(target, avContextTab[1]->start_time);
                        }
                        avformat_seek_file(avContextTab[1], -1, INT64_MIN, target, INT64_MAX, 0);
                        prev_seek_time_sec = -1;
                        wrapped_avcodec_flush_buffers(1);
                        cAVIdx = 1;
                    } else {
                        cAVIdx = 0;
                    }
                } else {
                    if (multiContextLastPts[0] != INVALID_PTS_VALUE && multiContextLastPts[1] != INVALID_PTS_VALUE) {
                        cAVIdx = multiContextLastPts[0] < multiContextLastPts[1] ? 0 : 1;
                    } else {
                        cAVIdx = !cAVIdx;
                    }
                }
            }
            else
            {
                cAVIdx = 0;
            }
#ifdef HAVE_KEYFRAME_TRICK
            /* the keyframes come from the video context */
            if (trickSpeed)
            {
                cAVIdx = 0;
            }
#endif
        }

        if (bufferSize > 0)
        {
            stamp = context->playback->stamp;
            LinuxDvbBuffSetStamp(stamp);
        }

        if( !isWaitingForFinish )
        {
            readStallStartMs = read_stall_now_ms();
            readStallActiveMs = readStallLimitMs[cAVIdx];
            const int backlogUsable = cAVIdx == 0 && audio_backlog_usable(context);
            if (backlogUsable && context->playback->isAudio)
            {
                Track_t *selected = NULL;
                context->manager->audio->Command(context, MANAGER_GET_TRACK, &selected);
                audio_backlog_keep_streams(selected);
            }
            if (backlogUsable)
                audio_position_sample(context);
            if (backlogUsable && !replaying)
                audio_switch_check(context);
            replayed = backlogUsable && audio_backlog_read(&packet, &replayPts);
            if (replayed && !replaying)
            {
                /* the track starts further back than the other one ended */
                lastAudioDts = -1;
                aac_pts_dejitter_reset(&aacPtsDejitter);
                restart_audio_resampling = 1;
            }
            replaying = replayed;
            if (replayed)
                ffmpegStatus = 0;
            else
            {
                diag_read_begin(cAVIdx);
                ffmpegStatus = cAVIdx == 0 && livePreroll.state != LIVE_PREROLL_OFF ?
                    live_preroll_read(&livePreroll, avContextTab[0], &packet,
                                      av_gettime_relative() / 1000, av_read_frame) :
                    av_read_frame(avContextTab[cAVIdx], &packet);
                diag_read_end();
            }
            if (ffmpegStatus == LIVE_PREROLL_PENDING)
            {
                /* held for the start buffer: the next one */
                readStallActiveMs = 0;
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                continue;
            }
            if (ffmpegStatus < 0 && readStallActiveMs &&
                read_stall_now_ms() - readStallStartMs > readStallActiveMs)
            {
                ffmpeg_err("no packet for more than %u s, read ended (%d)\n", readStallActiveMs / 1000, ffmpegStatus);
            }
            readStallActiveMs = 0;
        }

        if (!isWaitingForFinish && ffmpegStatus == 0 && !replayed &&
            drm_key_check_packet(context, cAVIdx, &packet))
        {
            /* still encrypted: its stream has no key and is dropped */
            wrapped_packet_unref(&packet);
            releaseMutex(__FILE__, __FUNCTION__,__LINE__);
            continue;
        }

        if (!isWaitingForFinish && ffmpegStatus == 0 &&
            unprobed_stream_ended(avContextTab[cAVIdx]->streams[packet.stream_index]))
        {
            /* a stream left open for probing whose codec was not found */
            wrapped_packet_unref(&packet);
            releaseMutex(__FILE__, __FUNCTION__,__LINE__);
            continue;
        }

        if (!isWaitingForFinish && (ffmpegStatus == 0) )
        {
            radio_metadata_update(avContextTab[cAVIdx],
                avContextTab[cAVIdx]->streams[packet.stream_index],
                &lastRadioMessage[cAVIdx], context->playback->isVideo);
            readErrorSince[cAVIdx] = 0;
            liveReadError = 0;
            endError = 0;
            int64_t pts = 0;
            int64_t dts = 0;
            Track_t *videoTrack = NULL;
            Track_t *audioTrack = NULL;
            Track_t *subtitleTrack = NULL;

            int32_t pid = stream_track_id(avContextTab[cAVIdx],
                                          avContextTab[cAVIdx]->streams[packet.stream_index]);
            if (awaitAudio && cAVIdx == 0 &&
                get_codecpar(avContextTab[0]->streams[packet.stream_index])->codec_type == AVMEDIA_TYPE_AUDIO)
            {
                startAudio = 1;
            }

            if (dashTracksUpdate && cAVIdx == 0 && !replayed)
                dash_track_opened(context, avContextTab[0]->streams[packet.stream_index]);

            multiContextLastPts[cAVIdx] = doCalcPts(avContextTab[cAVIdx]->start_time,
                avContextTab[cAVIdx]->streams[packet.stream_index]->time_base, packet.pts);
            ffmpeg_printf(200, "Ctx %d PTS: %"PRId64" PTS[1] %"PRId64"\n", cAVIdx, multiContextLastPts[cAVIdx], multiContextLastPts[1]);

            reset_finish_timeout();
            if (!replayed && cAVIdx == 0 && audio_backlog_usable(context) &&
                get_codecpar(avContextTab[0]->streams[packet.stream_index])->codec_type == AVMEDIA_TYPE_AUDIO)
                audio_backlog_store(&packet, avContextTab[0]->streams[packet.stream_index]);
            if(avContextTab[cAVIdx]->streams[packet.stream_index]->discard != AVDISCARD_ALL)
            {
                if (context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack) < 0)
                {
                    ffmpeg_err("error getting video track\n");
                }

                if (context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack) < 0)
                {
                    ffmpeg_err("error getting audio track\n");
                }

                if (context->manager->subtitle->Command(context, MANAGER_GET_TRACK, &subtitleTrack) < 0)
                {
                    ffmpeg_err("error getting subtitle track\n");
                }

                if (cAVIdx == 0)
                {
                    follow_playlist_stream(videoTrack, avContextTab[0]->streams[packet.stream_index]);
                    follow_playlist_stream(audioTrack, avContextTab[0]->streams[packet.stream_index]);
                }
            }
            else
            {
                ffmpeg_printf(1, "SKIP DISCARDED PACKET packed_size[%d] stream_index[%d] pid[%d]\n", packet.size, (int)packet.stream_index, pid);
            }

            ffmpeg_printf(200, "packet.size %d - index %d\n", packet.size, pid);

            /* a server that sends data before the range of a seek: see fake_range_packet() */
            if (!replayed && cAVIdx == 0 && avContextTab[0]->streams[packet.stream_index]->discard != AVDISCARD_ALL)
            {
                AVStream *st = avContextTab[0]->streams[packet.stream_index];
                int64_t ts = packet.pts != AV_NOPTS_VALUE ? packet.pts : packet.dts;
                int64_t t_us = AV_NOPTS_VALUE;

                if (ts != AV_NOPTS_VALUE)
                {
                    t_us = av_rescale_q(ts, st->time_base, AV_TIME_BASE_Q);
                    if (avContextTab[0]->start_time != AV_NOPTS_VALUE)
                        t_us -= avContextTab[0]->start_time;
                }
                int fakeRangeDrop = fake_range_packet(&fakeRange, t_us, videoTrack != NULL && videoTrack->AVIdx == 0,
                                                      packet_matches_track(videoTrack, 0, st),
                                                      (packet.flags & AV_PKT_FLAG_KEY) != 0);
                if (fakeRangeDrop)
                {
                    wrapped_packet_unref(&packet);
                    if (fakeRangeDrop == 2 &&
                        avformat_seek_file(avContextTab[0], -1, INT64_MIN, 0, INT64_MAX, AVSEEK_FLAG_BYTE) < 0)
                        ffmpeg_err("seek to the start failed\n");
                    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                    continue;
                }
            }

#ifdef HAVE_KEYFRAME_TRICK
            if (trickSpeed && trickSought && trickCheckUs != AV_NOPTS_VALUE && cAVIdx == 0)
            {
                AVStream *st = avContextTab[0]->streams[packet.stream_index];
                int64_t t = packet.pts != AV_NOPTS_VALUE ? packet.pts : packet.dts;

                if (t != AV_NOPTS_VALUE)
                {
                    int64_t want = trickCheckUs;

                    t = av_rescale_q(t, st->time_base, AV_TIME_BASE_Q);
                    if (avContextTab[0]->start_time != AV_NOPTS_VALUE)
                        t -= avContextTab[0]->start_time;
                    if (trick_landing(t))
                    {
                        /* every step lands at the same place again: the
                         * picture on screen stays, c plays on there; the
                         * input is not wound any more */
                        ffmpeg_err("trick: step to %"PRId64" us landed at %"PRId64" us: the server sent data "
                                   "before the range, this input is not wound\n", want, t);
                        trickUnwindable = true;
                        trickDueNs = INT64_MAX;
                        trickStep = true;
                        trickSought = false;
                        E2iSendMsg("{\"PLAYBACK_TRICK_FAILED\":{\"dir\":%d}}\n", trickSpeed > 0 ? 1 : -1);
                        if (ffmpeg_trick_lost_cb)
                            ffmpeg_trick_lost_cb();
                        wrapped_packet_unref(&packet);
                        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                        continue;
                    }
                }
            }
            if (trickSpeed && !packet_matches_track(videoTrack, cAVIdx, avContextTab[cAVIdx]->streams[packet.stream_index]))
            {
                wrapped_packet_unref(&packet);
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                continue;
            }
#endif

            if (packet_matches_track(videoTrack, cAVIdx,
                                     avContextTab[cAVIdx]->streams[packet.stream_index]))
            {
                bitrate_bytes_add(&bitrate_video_bytes, &bitrate_have_video, &bitratePlayed[0], packet.size);
                hevc_hdr_update(context, avContextTab[cAVIdx]->streams[packet.stream_index], &packet);
                video_live_packet(context, videoTrack, avContextTab[cAVIdx]->streams[packet.stream_index]);
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
                AVCodecContext *codec_context = videoTrack->avCodecCtx;
                if (codec_context && codec_context->codec_id == AV_CODEC_ID_MPEG4 && NULL != mpeg4p2_context)
                {
#ifdef HAVE_DREAMNEXTGEN
                    /* the converter writes whole frames on its own, audio does not wait */
                    seekWaitVideoKey = false;
                    seekVideoKeyPts = INVALID_PTS_VALUE;
#endif
                    mpeg4p2_write_packet(context, mpeg4p2_context, videoTrack, cAVIdx, &currentVideoPts, &latestPts, &packet);
                    latest_pts_publish();
                    update_max_injected_pts(latestPts);
                }
                else
#endif
#ifdef HAVE_FLV2MPEG4_CONVERTER
                if (get_codecpar(avContextTab[cAVIdx]->streams[packet.stream_index])->codec_id == AV_CODEC_ID_FLV1 &&
                    0 == strcmp(videoTrack->Encoding, "V_MPEG4") )
                {
#ifdef HAVE_DREAMNEXTGEN
                    seekWaitVideoKey = false;
                    seekVideoKeyPts = INVALID_PTS_VALUE;
#endif
                    flv2mpeg4_write_packet(context, &flv2mpeg4_context, videoTrack, cAVIdx, &currentVideoPts, &latestPts, &packet);
                    latest_pts_publish();
                    update_max_injected_pts(latestPts);
                }
                else
#endif
                {
                    AVStream *stream = videoTrack->stream;
                    bool skipPacket = false;
                    int first_packet = currentVideoPts == -1;
                    currentVideoPts = videoTrack->pts = pts = calcPts(cAVIdx, stream, packet.pts);
                    videoTrack->dts = dts = calcDts(cAVIdx, stream, packet.dts);
                    log_timestamp_gap(0, dts != INVALID_PTS_VALUE ? dts : pts);
                    if (first_packet && stream)
                        ffmpeg_printf(10, "first video: raw_pts=%"PRId64" tb=%d/%d pts90=%"PRId64" dts90=%"PRId64"\n",
                                      packet.pts, stream->time_base.num,
                                      stream->time_base.den, pts, dts);
                    if (first_packet)
                        ffmpeg_printf(10, "video clock: raw90=%"PRId64" base90=%"PRId64
                                      " offset90=%"PRId64"\n",
                                      ptsClock.track[0].raw, ptsClock.base,
                                      ptsClock.track[0].offset);
                    if (pts == INVALID_PTS_VALUE && first_packet && stream &&
                        (packet.flags & AV_PKT_FLAG_KEY) && packet.pts != AV_NOPTS_VALUE &&
                        stream->time_base.num > 0 && stream->time_base.den > 0 &&
                        pts_clock_early_key(&ptsClock, av_rescale_q(packet.pts, stream->time_base,
                                                                    (AVRational){1, 90000})))
                    {
                        /* See pts_clock_early_key(): the first keyframe a little
                         * before the start is played at 0, not dropped. */
                        ffmpeg_printf(10, "first video keyframe before the start time, played at 0\n");
                        currentVideoPts = videoTrack->pts = pts = 0;
                    }
                    if (pts == INVALID_PTS_VALUE)
                    {
                        wrapped_packet_unref(&packet);
                        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                        continue;
                    }
                    {
                        int64_t now = av_gettime_relative();
                        if (pts_clock_video_gap(now, lastVideoWriteUs, PlaybackLastContinue(),
                                                context->playback->isPaused))
                        {
                            ffmpeg_printf(10, "Reinitializing video output after a long gap\n");
                            if (context->output->video->Command(context, OUTPUT_SWITCH, "video") < 0)
                                ffmpeg_err("video output recovery failed\n");
                        }
                        lastVideoWriteUs = now;
                    }

                    if ((currentVideoPts != INVALID_PTS_VALUE) && (currentVideoPts > latestPts))
                    {
                        latestPts = currentVideoPts;
                        latest_pts_publish();
                        update_max_injected_pts(latestPts);
                    }

#ifdef HAVE_KEYFRAME_TRICK
                    if (!trickSpeed && cAVIdx == 0 && (packet.flags & AV_PKT_FLAG_KEY) && packet.pos >= 0)
                    {
                        read_key_add(pts, packet.pos);
                    }
                    if (seekWaitVideoKey)
                    {
                        if (!(packet.flags & AV_PKT_FLAG_KEY))
                            seekVideoSkipped++;
                        if ((packet.flags & AV_PKT_FLAG_KEY) || seekVideoSkipped > 250)
                        {
                            seekWaitVideoKey = false;
                            seekVideoKeyPts = pts;
                            ffmpeg_printf(10, "first video %s after the seek, pts %"PRId64"\n", seekVideoSkipped > 250 ? "packet" : "keyframe", pts);
                        }
                        else
                        {
                            skipPacket = true;
                        }
                    }
#endif

                    if (context->playback->isTSLiveMode)
                    {
                        if (dts != INVALID_PTS_VALUE)
                        {
                            if (pts_clock_after(dts, lastVideoDts))
                            {
                                lastVideoDts = dts;
                            }
                            else
                            {
                                // skip already injected VIDEO packet
                                ffmpeg_printf(200, "skip already injected VIDEO packet\n");
                                skipPacket = true;
                            }
                        }
                        else
                        {
                            // skip VIDEO packet with unknown DTS
                            ffmpeg_printf(200, "skip VIDEO packet with unknown DTS\n");
                            skipPacket = true;
                        }
                    }

                    if (skipPacket)
                    {
                        wrapped_packet_unref(&packet);
                        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                        continue;
                    }

                    ffmpeg_printf(200, "VideoTrack index = %d %"PRId64"\n",pid, currentVideoPts);

#ifdef HAVE_KEYFRAME_TRICK
                    if (trickSpeed && !trickSought)
                    {
                        /* read before the start or the last step: not from a seek of the trick play */
                        ffmpeg_printf(20, "trick: packet %"PRId64" from before the seek dropped\n", pts);
                        wrapped_packet_unref(&packet);
                        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                        continue;
                    }
                    if (trickSpeed && pts != INVALID_PTS_VALUE &&
                        (trickSpeed > 0 ? pts <= trickKeyPts : pts >= trickKeyPts))
                    {
                        /* not beyond the last keyframe (at the start: the picture
                         * on screen): the next seek goes further, by bytes where
                         * that is possible, at the start or the end the last
                         * picture stays */
                        ffmpeg_printf(10, "trick: keyframe %"PRId64" not beyond %"PRId64"\n", pts, trickKeyPts);
                        trickStep = true;
                        trickUseBytes = true;
                        if (trickMiss < 12)
                            trickMiss++;
                        if (++trickMissRun > 8)
                        {
                            ffmpeg_printf(10, "trick: no keyframe beyond %"PRId64"\n", trickKeyPts);
                            trickDueNs = INT64_MAX;
                            E2iSendMsg("{\"PLAYBACK_TRICK_END\":{\"dir\":%d}}\n", trickSpeed > 0 ? 1 : -1);
                        }
                        wrapped_packet_unref(&packet);
                        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                        continue;
                    }
                    if (trickSpeed > 0 && pts != INVALID_PTS_VALUE && trickReadOnPts != INVALID_PTS_VALUE &&
                        pts < trickReadOnPts)
                    {
                        /* short of the target: on to the next keyframe */
                        ffmpeg_printf(20, "trick: keyframe %"PRId64" read over\n", pts);
                        seekWaitVideoKey = true;
                        seekVideoSkipped = 0;
                        wrapped_packet_unref(&packet);
                        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                        continue;
                    }
                    if (trickSpeed)
                    {
                        /* the step stays longer after a long GOP, a step less each time */
                        trickMissRun = 0;
                        if (trickMiss > 0)
                            trickMiss--;
                        /* the distance in the stream, scaled by the speed */
                        int64_t dist = (pts == INVALID_PTS_VALUE) ? 0 : (pts - trickAnchorPts) * (trickSpeed > 0 ? 1 : -1);
                        if (dist < 0)
                        {
                            dist = 0;
                        }
                        if (trickFirst)
                        {
                            /* the first one a step after the picture on screen:
                             * the anchor moves up to it */
                            int64_t cap = (int64_t)abs(trickSpeed) * TRICK_STEP_90K;
                            if (pts != INVALID_PTS_VALUE && dist > cap)
                            {
                                trickAnchorPts = pts - (trickSpeed > 0 ? cap : -cap);
                                dist = cap;
                            }
                            trickFirst = false;
                        }
                        dist /= abs(trickSpeed);
                        if (pts != INVALID_PTS_VALUE)
                        {
                            trickKeyPts = pts;
                        }
                        trickKeyPos = packet.pos;
                        trickKeyPosPts = trickKeyPts;
                        trickOutPts = pts = dts = (trickBasePts + dist) & 0x1FFFFFFFFLL;
                        trickDueNs = trickStartNs + av_rescale(dist, 1000000000LL, 90000);
                        trick_shown_add(trickOutPts, trickKeyPts, trickKeyPos);
                        trickStep = true;
                        trickSought = false;
                        ffmpeg_printf(10, "trick: keyframe %"PRId64" as %"PRId64"\n", trickKeyPts, pts);
                    }
#endif

                    avOut.data       = packet.data;
                    avOut.len        = packet.size;
                    avOut.pts        = pts;
                    avOut.dts        = dts;
                    avOut.extradata  = videoTrack->extraData;
                    avOut.extralen   = videoTrack->extraSize;
                    avOut.frameRate  = videoTrack->frame_rate;
                    avOut.timeScale  = videoTrack->TimeScale;
                    avOut.width      = videoTrack->width;
                    avOut.height     = videoTrack->height;
                    avOut.type       = "video";
                    avOut.infoFlags  = 0;

                    if (avContextTab[cAVIdx]->iformat->flags & AVFMT_TS_DISCONT)
                    {
                        avOut.infoFlags = 1; // TS container
                    }

                    ls_on_video(context, pts);
                    /* the output pacing (EP3_OUTPUT_PACING_MS) goes by the DTS:
                     * it grows with every frame in decoding order, the PTS of
                     * B-frames goes back and forth */
                    if (Write(context->output->video->Write, context, &avOut,
                              dts != INVALID_PTS_VALUE ? dts : pts) < 0)
                    {
                        ffmpeg_err("writing data to video device failed\n");
                    }
#ifdef HAVE_CLOSED_CAPTIONS
                    cc_video_packet(context, cAVIdx, stream, &packet, pts, dts);
#endif
                }
            }
            else if (packet_matches_track(audioTrack, cAVIdx,
                                          avContextTab[cAVIdx]->streams[packet.stream_index]))
            {
                AVStream *stream = audioTrack->stream;
                uint8_t skipPacket = 0;
                int64_t mapped_pts;
                int first_packet = currentAudioPts == -1;
                bitrate_bytes_add(&bitrate_audio_bytes, &bitrate_have_audio, &bitratePlayed[1], packet.size);
                /* the clock must not see a replayed packet as a jump back */
                currentAudioPts = audioTrack->pts = pts = replayed ? replayPts : calcPts(cAVIdx, stream, packet.pts);
                mapped_pts = pts;
                dts = calcDts(cAVIdx, stream, packet.dts);
                if (!replayed)
                    log_timestamp_gap(1, pts);
                if (first_packet && stream)
                    ffmpeg_printf(10, "first audio: raw_pts=%"PRId64" tb=%d/%d pts90=%"PRId64" dts90=%"PRId64"\n",
                                  packet.pts, stream->time_base.num,
                                  stream->time_base.den, pts, dts);
                if (currentAudioPts != INVALID_PTS_VALUE) ls_set_pts(&ls_last_a, currentAudioPts);

                if ((currentAudioPts != INVALID_PTS_VALUE) && (currentAudioPts > latestPts) && (!videoTrack))
                {
                    latestPts = currentAudioPts;
                    latest_pts_publish();
                    update_max_injected_pts(latestPts);
                }

#ifdef HAVE_DREAMNEXTGEN
                if (videoTrack && seekWaitVideoKey)
                {
                    skipPacket = 1;
                }
                else if (seekVideoKeyPts != INVALID_PTS_VALUE)
                {
                    if (pts != INVALID_PTS_VALUE && pts < seekVideoKeyPts)
                        skipPacket = 1;
                    else
                        seekVideoKeyPts = INVALID_PTS_VALUE;
                }
#endif

                if (context->playback->isTSLiveMode)
                {
                    if (dts != INVALID_PTS_VALUE)
                    {
                        if (pts_clock_after(dts, lastAudioDts))
                        {
                            lastAudioDts = dts;
                        }
                        else
                        {
                            // skip already injected AUDIO packet
                            ffmpeg_printf(200, "skip already injected AUDIO packet\n");
                            skipPacket = 1;
                        }
                    }
                    else
                    {
                        // skip AUDIO packet with unknown PTS
                        ffmpeg_printf(200, "skip AUDIO packet with unknown PTS\n");
                        skipPacket = 1;
                    }
                }

                /* smooth fast forward: the picture alone */
                if (context->playback->isForwarding)
                    skipPacket = 1;

                if (skipPacket)
                {
                    wrapped_packet_unref(&packet);
                    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                    continue;
                }

                if (packet.data && packet.size > 0)
                {
                    /* a change these bring is given when the playback reaches pts */
                    audio_live_read_pts = pts;
                    audio_live_packet(audioTrack->Id, audioTrack->stream, packet.data, (size_t)packet.size);
                    /* a decoded or transcoded track takes its channels from the frames */
                    if (audioTrack->inject_as_pcm != 1 && audioTrack->inject_raw_pcm != 1 && !audioTrack->transcode)
                        audio_live_header_channels(audioTrack->Id, audioTrack->stream, packet.data, (size_t)packet.size);
                }

                if (audioTrack->inject_raw_pcm != 1 && audioTrack->inject_as_pcm != 1 &&
                    (get_codecpar(audioTrack->stream)->codec_id == AV_CODEC_ID_AAC ||
                     get_codecpar(audioTrack->stream)->codec_id == AV_CODEC_ID_AAC_LATM ||
                     get_codecpar(audioTrack->stream)->codec_id == AV_CODEC_ID_DTS ||
                     get_codecpar(audioTrack->stream)->codec_id == AV_CODEC_ID_AC3 ||
                     get_codecpar(audioTrack->stream)->codec_id == AV_CODEC_ID_EAC3))
                {
                    pts = aac_pts_dejitter(&aacPtsDejitter, &packet, audioTrack->stream, audioTrack->Id, cAVIdx, pts);
                }
                if (lastAudioStream != stream || lastAudioContextIdx != cAVIdx)
                {
                    ffmpeg_printf(10, "audio selection timing: context=%u stream=%d raw_pts=%"PRId64
                                  " tb=%d/%d pts90=%"PRId64" video_pts90=%"PRId64"\n",
                                  cAVIdx, stream->index, packet.pts, stream->time_base.num,
                                  stream->time_base.den, pts, currentVideoPts);
                    ffmpeg_printf(10, "audio selection clock: raw90=%"PRId64
                                  " video_raw90=%"PRId64" base90=%"PRId64
                                  " audio_offset90=%"PRId64" video_offset90=%"PRId64
                                  " before_aac90=%"PRId64" preserve_timeline=%d\n",
                                  ptsClock.track[1].raw, ptsClock.track[0].raw,
                                  ptsClock.base, ptsClock.track[1].offset,
                                  ptsClock.track[0].offset, mapped_pts,
                                  ptsClock.preserve_timeline);
                    lastAudioStream = stream;
                    lastAudioContextIdx = cAVIdx;
                }

                /* the writers get the whole struct: the codec data pointer
                 * and its size are only set for Vorbis, Opus and WMA */
                pcmPrivateData_t pcmExtradata;
                memset(&pcmExtradata, 0, sizeof(pcmExtradata));
#if HAVE_CH_LAYOUT
                pcmExtradata.channels              = get_codecpar(audioTrack->stream)->ch_layout.nb_channels;
#else
                pcmExtradata.channels              = get_codecpar(audioTrack->stream)->channels;
#endif
                pcmExtradata.bits_per_coded_sample = get_codecpar(audioTrack->stream)->bits_per_coded_sample;
                pcmExtradata.sample_rate           = get_codecpar(audioTrack->stream)->sample_rate;
                pcmExtradata.bit_rate              = get_codecpar(audioTrack->stream)->bit_rate;
                pcmExtradata.block_align           = get_codecpar(audioTrack->stream)->block_align;
                pcmExtradata.frame_size            = get_codecpar(audioTrack->stream)->frame_size;

                pcmExtradata.codec_id              = get_codecpar(audioTrack->stream)->codec_id;
                pcmExtradata.bResampling           = restart_audio_resampling;

                uint8_t *pAudioExtradata    = get_codecpar(audioTrack->stream)->extradata;
                uint32_t audioExtradataSize = get_codecpar(audioTrack->stream)->extradata_size;

                ffmpeg_printf(200, "AudioTrack index = %d\n",pid);
                /* nothing of a transcoded track is kept for its next turn */
                if (audioTranscoder.stream && !audioTrack->transcode)
                    AudioTranscoderClose(&audioTranscoder);
                if (audioTrack->inject_raw_pcm == 1)
                {
                    ffmpeg_printf(200,"write audio raw pcm\n");
                    restart_audio_resampling = 0;

                    avOut.data       = packet.data;
                    avOut.len        = packet.size;
                    avOut.pts        = pts;
                    avOut.extradata  = (uint8_t *) &pcmExtradata;
                    avOut.extralen   = sizeof(pcmExtradata);
                    avOut.frameRate  = 0;
                    avOut.timeScale  = 0;
                    avOut.width      = 0;
                    avOut.height     = 0;
                    avOut.type       = "audio";

                    if (Write(context->output->audio->Write, context, &avOut, pts) < 0)
                    {
                        ffmpeg_err("(raw pcm) writing data to audio device failed\n");
                    }
                }
                else if ((audioTrack->inject_as_pcm == 1 || audioTrack->transcode) && audioTrack->avCodecCtx)
                {
                    AVCodecContext *c = audioTrack->avCodecCtx;

                    if (restart_audio_resampling)
                    {
                        restart_audio_resampling = 0;
                        renew_pcm_header = 1;
                        decoder_pkt_pts = AV_NOPTS_VALUE;
                        if (swr)
                        {
                            swr_free(&swr);
                            swr = NULL;
                        }
                        if (decoded_frame)
                        {
                            wrapped_frame_free(&decoded_frame);
                            decoded_frame = NULL;
                        }
                        if (audioTranscoder.stream)
                            AudioTranscoderClose(&audioTranscoder);
                    }
#if (LIBAVFORMAT_VERSION_MAJOR > 57) || ((LIBAVFORMAT_VERSION_MAJOR == 57) && (LIBAVFORMAT_VERSION_MINOR > 32))
                    while (packet.size > 0 || (!packet.size && !packet.data))
#else
                    while(packet.size > 0)
#endif
                    {
                        Track_t *selected = NULL;
                        context->manager->audio->Command(context, MANAGER_GET_TRACK, &selected);
                        if (!selected || selected->avCodecCtx != c ||
                            !packet_matches_track(selected, cAVIdx,
                                avContextTab[cAVIdx]->streams[packet.stream_index]))
                            break;
                        audioTrack = selected;
                        if(do_seek_target_seconds || do_seek_target_bytes)
                        {
                            break;
                        }

                        if (!decoded_frame)
                        {
                            decoded_frame = wrapped_frame_alloc();
                            if (!decoded_frame)
                            {
                                ffmpeg_err("out of memory\n");
                                exit(1);
                            }
                        }
                        else
                        {
                            wrapped_frame_unref(decoded_frame);
                        }
#if (LIBAVFORMAT_VERSION_MAJOR > 57) || ((LIBAVFORMAT_VERSION_MAJOR == 57) && (LIBAVFORMAT_VERSION_MINOR > 32))
                        int ret = avcodec_send_packet(c, &packet);
                        if (ret < 0 && ret != AVERROR(EAGAIN) && ret != AVERROR_EOF)
                        {
                            restart_audio_resampling = 1;
                            break;
                        }

                        if (ret >= 0)
                        {
                            packet.size = 0;
                            decoder_pkt_pts = packet.pts;
                        }

                        ret = avcodec_receive_frame(c, decoded_frame);
                        if (ret < 0)
                        {
                            if (ret != AVERROR(EAGAIN) && ret != AVERROR_EOF)
                            {
                                /* only this frame is broken: the decoder goes
                                 * on with the next one, and a packet it has
                                 * refused is still to be sent */
                                ffmpeg_printf(10, "avcodec_receive_frame: %d\n", ret);
                                continue;
                            }
                            else
                            {
                                continue;
                            }
                        }
#else
                        int32_t got_frame = 0;
                        int32_t len = avcodec_decode_audio4(c, decoded_frame, &got_frame, &packet);
                        if (len < 0)
                        {
                            ffmpeg_err("avcodec_decode_audio4: %d\n", len);
                            break;
                        }

                        packet.data += len;
                        packet.size -= len;

                        if (!got_frame)
                        {
                            continue;
                        }
#endif
                        if (audioTrack->transcode)
                        {
                            /* the reset above asked for a new PCM header:
                             * this track has none */
                            renew_pcm_header = 0;
                            if (AudioTranscoderProcess(&audioTranscoder, context, audioTrack, decoded_frame, cAVIdx, pts) < 0)
                                break;
                            continue;
                        }
                        int32_t e = 0;
#if HAVE_CH_LAYOUT
                        const int32_t frame_channels = decoded_frame->ch_layout.nb_channels;
#else
                        const int32_t frame_channels = decoded_frame->channels;
#endif
                        audio_live_frame(audioTrack->Id, frame_channels);
                        /* the resampler is set up for the format of the first
                         * frame: a stream that changes its channels or rate
                         * (5.1 to stereo at a programme change) needs a new one */
                        if (swr && (frame_channels != swr_in_channels || decoded_frame->sample_rate != swr_in_rate || decoded_frame->format != swr_in_format))
                        {
                            ffmpeg_printf(10, "audio format changed, new resampler\n");
                            swr_free(&swr);
                            swr = NULL;
                            renew_pcm_header = 1;
                        }
                        if (!swr)
                        {
                            swr_in_channels = frame_channels;
                            swr_in_rate = decoded_frame->sample_rate;
                            swr_in_format = decoded_frame->format;
                            swr_has_pts = 0;
                            /* AVPLAY takes stereo, without its PCM decoder 48 kHz only */
                            const int avplay = HisiAvPlayWanted();
                            if(insert_pcm_as_lpcm || (avplay && !HisiAvPlayAnyRate()))
                            {
                                out_sample_rate = 48000;
                            }
                            else
                            {
                                int32_t rates[] = { 48000, 96000, 192000, 44100, 88200, 176400, 0 };
                                int32_t *rate = rates;
                                int32_t in_rate = c->sample_rate;
                                while (*rate && ((*rate / in_rate) * in_rate != *rate) && (in_rate / *rate) * *rate != in_rate)
                                {
                                    rate++;
                                }
                                out_sample_rate = *rate ? *rate : 44100;
                            }

                            /* HiSilicon set to downmix: multichannel and high
                             * rate PCM does not play there, of any codec. In any
                             * other setting the channels stay, the box may encode
                             * them again (Dolby Digital +) */
                            const int32_t hisi_downmix = STB_HISILICON == GetSTBType() &&
                                HisiSetToDownmix();
                            if (hisi_downmix && out_sample_rate > 48000)
                            {
                                out_sample_rate = 48000;
                            }

                            swr = swr_alloc();
                            if (!swr)
                            {
                                ffmpeg_err("swr_alloc failed\n");
                                break;
                            }
#if HAVE_CH_LAYOUT
                            out_channels = c->ch_layout.nb_channels;
                            if( !av_channel_layout_check(&c->ch_layout) )
                            {
                                av_channel_layout_default( &c->ch_layout, out_channels );
                            }

                            av_channel_layout_copy(&out_channel_layout, &c->ch_layout);
#else
                            out_channels = c->channels;

                            if (c->channel_layout == 0)
                            {
                                c->channel_layout = av_get_default_channel_layout( c->channels );
                            }
                            out_channel_layout = c->channel_layout;
#endif

                            uint8_t downmix = ((stereo_software_decoder || hisi_downmix) && out_channels > 2) ||
                                (avplay && out_channels != 2) ? 1 : 0;
#ifdef __sh__
                            // player2 won't play mono
                            if (out_channel_layout == AV_CH_LAYOUT_MONO)
                            {
                                downmix = 1;
                            }
#endif
                            int32_t in_channels = out_channels;
                            double rematrix_maxval = pcm_rematrix_maxval(in_channels);

#if HAVE_CH_LAYOUT
                            if(downmix)
                            {
                                av_channel_layout_default(&out_channel_layout, 2);
                                out_channels = 2;
                            }
                            else if (pcm_out_channels(in_channels) != in_channels)
                            {
                                out_channels = pcm_out_channels(in_channels);
                                av_channel_layout_uninit(&out_channel_layout);
                                av_channel_layout_default(&out_channel_layout, out_channels);
                            }

                            av_opt_set_chlayout(swr, "in_chlayout", &c->ch_layout,	0);
                            av_opt_set_chlayout(swr, "out_chlayout", &out_channel_layout,	0);
#else
                            if(downmix)
                            {
                                out_channel_layout = AV_CH_LAYOUT_STEREO_DOWNMIX;
                                out_channels = 2;
                            }
                            else if (pcm_out_channels(in_channels) != in_channels)
                            {
                                out_channels = pcm_out_channels(in_channels);
                                out_channel_layout = av_get_default_channel_layout(out_channels);
                            }

                            av_opt_set_int(swr, "in_channel_layout",    c->channel_layout,	0);
                            av_opt_set_int(swr, "out_channel_layout",   out_channel_layout,	0);
#endif
                            if (out_channels != in_channels)
                            {
                                ffmpeg_printf(10, "PCM: %d channels mixed down to %d\n", in_channels, out_channels);
                            }
                            if (rematrix_maxval > 0)
                            {
                                av_opt_set_double(swr, "rematrix_maxval", rematrix_maxval, 0);
                            }
                            av_opt_set_int(swr, "in_sample_rate",		c->sample_rate,		0);
                            av_opt_set_int(swr, "out_sample_rate",		out_sample_rate,	0);
                            av_opt_set_int(swr, "in_sample_fmt",		c->sample_fmt,		0);
                            av_opt_set_int(swr, "out_sample_fmt",		AV_SAMPLE_FMT_S16,	0);


                            /* always logged: audio that goes out as PCM */
                            ffmpeg_err("PCM output: codec %d, %d channels in, %d out, %d Hz\n", (int)c->codec_id,
                                       (int)in_channels, (int)out_channels, (int)out_sample_rate);

                            e = swr_init(swr);
                            if (e < 0)
                            {
#if HAVE_CH_LAYOUT
                                char icl[128];
                                char ocl[128];
                                av_channel_layout_describe(&c->ch_layout, icl, sizeof(icl));
                                av_channel_layout_describe(&out_channel_layout, ocl, sizeof(ocl));
                                ffmpeg_err("swr_init: %d (icl=%s ocl=%s isr=%d osr=%d isf=%d osf=%d\n",
                                    -e, icl, ocl, c->sample_rate, out_sample_rate, c->sample_fmt, AV_SAMPLE_FMT_S16);
#else
                                ffmpeg_err("swr_init: %d (icl=%d ocl=%d isr=%d osr=%d isf=%d osf=%d\n",
                                    -e, (int32_t)c->channel_layout, (int32_t)out_channel_layout, c->sample_rate, out_sample_rate, c->sample_fmt, AV_SAMPLE_FMT_S16);
#endif
                                swr_free(&swr);
                                swr = NULL;
                                continue;
                            }
                        }

                        uint8_t *output[8] = {NULL};
                        int32_t in_samples = decoded_frame->nb_samples;
                        int32_t out_samples = av_rescale_rnd(swr_get_delay(swr, c->sample_rate) + in_samples, out_sample_rate, c->sample_rate, AV_ROUND_UP);
                        e = av_samples_alloc(&output[0], NULL, out_channels, out_samples, AV_SAMPLE_FMT_S16, 1);
                        if (e < 0)
                        {
                            ffmpeg_err("av_samples_alloc: %d\n", -e);
                            continue;
                        }
                        int64_t best_effort_ts = wrapped_frame_get_best_effort_timestamp(decoded_frame);
                        /* a decoder that makes several frames of one packet
                         * (WMA Pro) can leave all of them without a timestamp:
                         * a new resampler then starts from the packet's one */
                        if (best_effort_ts == AV_NOPTS_VALUE && !swr_has_pts)
                        {
                            best_effort_ts = decoder_pkt_pts;
                        }
                        int64_t next_in_pts = INT64_MIN;
                        int64_t next_out_pts = AV_NOPTS_VALUE;
                        if (best_effort_ts != AV_NOPTS_VALUE)
                        {
                            next_in_pts = av_rescale(best_effort_ts,
                                         ((AVStream*) audioTrack->stream)->time_base.num * (int64_t)out_sample_rate * c->sample_rate,
                                         ((AVStream*) audioTrack->stream)->time_base.den);
                            swr_has_pts = 1;
                        }
                        /* a frame without a timestamp goes on from the samples
                         * converted since the last one that had it */
                        if (swr_has_pts)
                        {
                            next_out_pts = av_rescale(swr_next_pts(swr, next_in_pts),
                                         ((AVStream*) audioTrack->stream)->time_base.den,
                                         ((AVStream*) audioTrack->stream)->time_base.num * (int64_t)out_sample_rate * c->sample_rate);
                        }

                        /* the decoder gives its frames out behind the packets
                         * the clock has seen (WMA Pro: up to three packets of
                         * 1.5 s): map them like a DTS, they must not move the
                         * clock back as a jump */
                        currentAudioPts = audioTrack->pts = pts = calcDts(cAVIdx, audioTrack->stream, next_out_pts);
                        out_samples = swr_convert(swr, &output[0], out_samples, (const uint8_t **) decoded_frame->extended_data, in_samples);
                        if (out_samples < 0)
                        {
                            ffmpeg_err("PCM resampling failed: %d\n", out_samples);
                            av_freep(&output[0]);
                            continue;
                        }
                        /* dual mono: the decoder of the box may not get the
                         * PCM channel selection, so it is made here */
                        if (2 == out_channels)
                        {
                            pcm_select_channel((int16_t *)output[0], out_samples, pcm_audio_channel);
                        }

                        //////////////////////////////////////////////////////////////////////
                        // Update pcmExtradata according to decode parameters
#if HAVE_CH_LAYOUT
                        pcmExtradata.channels              = out_channel_layout.nb_channels;
#else
                        pcmExtradata.channels              = av_get_channel_layout_nb_channels(out_channel_layout);
#endif
                        pcmExtradata.bits_per_coded_sample = 16;
                        pcmExtradata.sample_rate           = out_sample_rate;
                        // The data described by the sample format is always in native-endian order
#ifdef WORDS_BIGENDIAN
                        pcmExtradata.codec_id       = AV_CODEC_ID_PCM_S16BE;
#else
                        pcmExtradata.codec_id       = AV_CODEC_ID_PCM_S16LE;
#endif

                        //////////////////////////////////////////////////////////////////////

                        avOut.data       = output[0];
                        avOut.len        = out_samples * sizeof(int16_t) * out_channels;

                        avOut.pts        = pts;
                        avOut.extradata  = (unsigned char *) &pcmExtradata;
                        avOut.extralen   = sizeof(pcmExtradata);
                        avOut.frameRate  = 0;
                        avOut.timeScale  = 0;
                        avOut.width      = 0;
                        avOut.height     = 0;
                        avOut.type       = "audio";

                        /* the packet that carried the request may have given
                         * no frame: keep it until one goes to the writer */
                        if (renew_pcm_header && !context->playback->BackWard)
                        {
                            renew_pcm_header = 0;
                            pcmExtradata.bResampling = 1;
                        }
                        if (!context->playback->BackWard && Write(context->output->audio->Write, context, &avOut, pts) < 0)
                        {
                            ffmpeg_err("writing data to audio device failed\n");
                        }
                        if (pcm_audio_export_enabled && !pcm_export_failed && !context->playback->BackWard)
                        {
                            int result = pcm_export_write(&pcmExport, output[0], avOut.len,
                                pcmExtradata.sample_rate, pcmExtradata.channels,
                                pcmExtradata.codec_id == AV_CODEC_ID_PCM_S16BE);
                            if (result < 0)
                            {
                                ffmpeg_err("PCM export disabled for this session: %s\n", strerror(errno));
                                pcm_export_failed = 1;
                                pcm_export_close(&pcmExport);
                            }
                            else if (result && pcmExport.dropped_chunks == 1)
                                ffmpeg_printf(0, "PCM export dropping chunks: reader absent, slow or disconnected\n");
                        }
                        av_freep(&output[0]);
                    }
                }
                else if (audioTrack->have_aacheader == 1)
                {
                    ffmpeg_printf(200, "write audio aac\n");
                    ffmpeg_printf(200, "> %hhx %hhx %hhx %hhx %x %hhx %hhx\n", packet.data[0], packet.data[1], packet.data[2], packet.data[3], packet.data[4], packet.data[5], packet.data[6]);

                    avOut.data       = packet.data;
                    avOut.len        = packet.size;
                    avOut.pts        = pts;
                    avOut.extradata  = audioTrack->aacbuf;
                    avOut.extralen   = audioTrack->aacbuflen;
                    avOut.frameRate  = 0;
                    avOut.timeScale  = 0;
                    avOut.width      = 0;
                    avOut.height     = 0;
                    avOut.type       = "audio";

                    if (!context->playback->BackWard && Write(context->output->audio->Write, context, &avOut, pts) < 0)
                    {
                        ffmpeg_err("(aac) writing data to audio device failed\n");
                    }
                }
                else if (pcmExtradata.codec_id == AV_CODEC_ID_VORBIS || pcmExtradata.codec_id == AV_CODEC_ID_OPUS ||
                         pcmExtradata.codec_id == AV_CODEC_ID_WMAV1 || pcmExtradata.codec_id == AV_CODEC_ID_WMAV2 ||
                         pcmExtradata.codec_id == AV_CODEC_ID_WMAPRO || pcmExtradata.codec_id == AV_CODEC_ID_WMALOSSLESS) {
                    avOut.data       = packet.data;
                    avOut.len        = packet.size;
                    avOut.pts        = pts;
                    avOut.extradata  = (uint8_t *) &pcmExtradata;
                    avOut.extralen   = sizeof(pcmExtradata);
                    avOut.frameRate  = 0;
                    avOut.timeScale  = 0;
                    avOut.width      = 0;
                    avOut.height     = 0;
                    avOut.type       = "audio";

                    pcmExtradata.private_data = pAudioExtradata;
                    pcmExtradata.private_size = audioExtradataSize;

                    if (!context->playback->BackWard && Write(context->output->audio->Write, context, &avOut, pts) < 0) {
                        ffmpeg_err("writing data to audio device failed\n");
                    }
                }
                else
                {
                    avOut.data       = packet.data;
                    avOut.len        = packet.size;
                    avOut.pts        = pts;
                    avOut.extradata  = pAudioExtradata;
                    avOut.extralen   = audioExtradataSize;
                    avOut.frameRate  = 0;
                    avOut.timeScale  = 0;
                    avOut.width      = 0;
                    avOut.height     = 0;
                    avOut.type       = "audio";

                    if (!context->playback->BackWard && Write(context->output->audio->Write, context, &avOut, pts) < 0)
                    {
                        ffmpeg_err("writing data to audio device failed\n");
                    }
                }
            }
#ifdef HAVE_CLOSED_CAPTIONS
            else if (packet_matches_track(subtitleTrack, cAVIdx,
                                          avContextTab[cAVIdx]->streams[packet.stream_index]) &&
                     get_codecpar(subtitleTrack->stream)->codec_id == AV_CODEC_ID_EIA_608)
            {
                cc_stream_packet(context, pid, &packet,
                                 calcPts(cAVIdx, subtitleTrack->stream, packet.pts));
            }
#endif
            else if (packet_matches_track(subtitleTrack, cAVIdx,
                                          avContextTab[cAVIdx]->streams[packet.stream_index]))
            {
                int64_t duration = -1;
                AVStream *stream = subtitleTrack->stream;
                int64_t subPts = packet.pts;
                /* A subtitle file of its own (-x) counts from the start of the
                 * main input, which need not be 0 (TS, HLS): its cues are put
                 * on the timestamps of the main input. Cues with MPEG-TS
                 * timestamps (WebVTT with an HLS X-TIMESTAMP-MAP) have them. */
                if (cAVIdx != 0 && subPts != AV_NOPTS_VALUE && stream->pts_wrap_bits > 33 &&
                    avContextTab[0]->start_time != AV_NOPTS_VALUE)
                {
                    subPts = av_sat_add64(subPts, av_rescale_q(avContextTab[0]->start_time,
                                                               AV_TIME_BASE_Q, stream->time_base));
                }
                int64_t pts = calcPts(cAVIdx, stream, subPts);

                if (packet.duration != 0)
                {
                    // duration in milliseconds
                    duration = (int64_t)av_rescale(packet.duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);
                }
                else if(get_packet_duration(&packet) != 0 && get_packet_duration(&packet) != AV_NOPTS_VALUE )
                {
                    // duration in milliseconds
                    duration = (int64_t)av_rescale(get_packet_duration(&packet), (int64_t)stream->time_base.num * 1000, stream->time_base.den);
                }

                /* the cue that fake_last_subtitle adds at the end of a WebVTT
                 * stream (pts INT64_MAX - 2) has no time: it is not sent */
                if ((duration > 0 || duration == -1) && pts != INVALID_PTS_VALUE)
                {
                    SubtitleOut_t subOut;
                    memset(&subOut, 0, sizeof(subOut));
                    subOut.trackId = pid;
                    subOut.data = (uint8_t *)packet.data;
                    subOut.len = packet.size;
                    subOut.pts = pts;
                    subOut.durationMS = duration;
                    subOut.extradata = get_codecpar(stream)->extradata;
                    subOut.extralen  = get_codecpar(stream)->extradata_size;
                    subOut.width     = get_codecpar(stream)->width;
                    subOut.height    = get_codecpar(stream)->height;
                    if (Write(context->output->subtitle->Write, context, &subOut, pts) < 0)
                    {
                        ffmpeg_err("writing data to teletext fifo failed\n");
                    }
                }
            }
        }
        else
        {
            int repeatedReadError = 0;

            if (ffmpegStatus < 0 && ffmpegStatus != AVERROR_EOF &&
                ffmpegStatus != AVERROR_EXIT && !PlaybackDieNow(0) &&
                avContextTab[cAVIdx]->url &&
                (!strncmp(avContextTab[cAVIdx]->url, "http://", 7) ||
                 !strncmp(avContextTab[cAVIdx]->url, "https://", 8)))
            {
                int64_t now = av_gettime_relative();
                if (!readErrorSince[cAVIdx])
                {
                    readErrorSince[cAVIdx] = now;
                    ffmpeg_err("Network read failed (%d), retrying for up to 10 seconds\n", ffmpegStatus);
                }
                if (network_read_retry(readErrorSince[cAVIdx], now))
                {
                    if (avContextTab[cAVIdx]->pb)
                    {
                        avContextTab[cAVIdx]->pb->eof_reached = 0;
                        avContextTab[cAVIdx]->pb->error = 0;
                    }
                    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                    usleep(100000);
                    continue;
                }
                endError = ffmpegStatus;
            }
            if (cAVIdx > 0 && !isWaitingForFinish && ffmpegStatus < 0 &&
                ffmpegStatus != AVERROR_EXIT && !PlaybackDieNow(0))
            {
                /* the end of the second input is not the end of the playback */
                ffmpeg_printf(10, "context %u ended (%d), going on with context 0\n", cAVIdx, ffmpegStatus);
                multiContextEnded[cAVIdx] = 1;
                readStallFired = 0;
                endError = 0;
                cAVIdx = 0;
                wrapped_packet_unref(&packet);
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                continue;
            }
            if (readStallFired)
            {
                /* the read was ended by the stall limit, whatever the
                 * demuxer has made of the interruption */
                readStallFired = 0;
                endError = AVERROR(ETIMEDOUT);
            }
            if( 0 != ffmpegStatus )
            {
                static char errbuf[256];

                /* a dead live source fails again every 100 ms */
                if (context->playback->isTSLiveMode)
                {
                    repeatedReadError = ffmpegStatus == liveReadError;
                    liveReadError = ffmpegStatus;
                }

                if( !repeatedReadError && 0 == av_strerror(ffmpegStatus, errbuf, sizeof(errbuf)) )
                {
                    /* In this way we inform user about error within the core
                     */
                    printf("{\"log\":\"Frame read error: '%s'\"}\n", errbuf);
                }

                /*
                if( ffmpegStatus == AVERROR(EAGAIN) )
                {
                    continue;
                }
                */
            }

#ifdef HAVE_KEYFRAME_TRICK
            if (trickSpeed && ffmpegStatus < 0 && ffmpegStatus != AVERROR_EXIT && !PlaybackDieNow(0))
            {
                /* the end of the input while winding: the last picture
                 * stays, as when no keyframe is beyond it; c plays on */
                if (trickDueNs != INT64_MAX)
                {
                    ffmpeg_printf(10, "trick: end of the input after %"PRId64"\n", trickKeyPts);
                    trickDueNs = INT64_MAX;
                    E2iSendMsg("{\"PLAYBACK_TRICK_END\":{\"dir\":%d}}\n", trickSpeed > 0 ? 1 : -1);
                }
                trickStep = true;
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                usleep(10000);
                continue;
            }
#endif

            if(!is_finish_timeout() && !context->playback->isTSLiveMode)
            {
                isWaitingForFinish = 1;
                ReadAtEndSet(1);
                update_finish_timeout();
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                usleep(100000);
                continue;
            }
            else
            {
                uint8_t bEndProcess = 1;
                if (context->playback->isTSLiveMode)
                {
                    seek_target_bytes = 0;
                    do_seek_target_bytes = true;
                    bEndProcess = 0;
                }
                else if( 1 == context->playback->isLoopMode )
                {
                    int64_t tmpLength = 0;
                    if( 0 == container_ffmpeg_get_length(context, &tmpLength) && tmpLength > 0 && get_play_pts() > 0)
                    {
                        seek_target_seconds = 0;
                        do_seek_target_seconds = 1;

                        bEndProcess = 0;
                        context->output->Command(context, OUTPUT_CLEAR, NULL);
                        context->output->Command(context, OUTPUT_PLAY, NULL);
                        printf("{\"log\":\"Loop mode: jump to the start.\"}\n");
                    }
                }

                // av_read_frame failed
                if (!repeatedReadError)
                {
                    ffmpeg_err("no data ->end of file reached ? \n");
                }
                wrapped_packet_unref(&packet);
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                if( bEndProcess )
                {
                    if (endError && !PlaybackDieNow(0))
                    {
                        /* not the end of the input: the front end can tell
                         * a lost connection from a stream that has ended */
                        char error[512];
                        av_strerror(endError, error, sizeof(error));
                        E2iSendMsg("{\"FF_ERROR\":{\"msg\":\"%s\",\"code\":%i}}\n", error, endError);
                    }
                    break; // while
                }
                else
                {
                    /* a dead live source fails again at once */
                    if (context->playback->isTSLiveMode)
                    {
                        usleep(100000);
                    }
                    continue;
                }
            }
        }
        wrapped_packet_unref(&packet);
        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    } /* while */

    audio_backlog_clear();

    if (swr)
    {
        swr_free(&swr);
    }

    if (decoded_frame)
    {
        wrapped_frame_free(&decoded_frame);
    }
    AudioTranscoderClose(&audioTranscoder);

#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(56, 34, 100)
    mpeg4p2_context_close(mpeg4p2_context);
#endif
#ifdef HAVE_FLV2MPEG4_CONVERTER
    flv2mpeg4_context_close(&flv2mpeg4_context);
#endif

    {
        unsigned int i;
        for (i = 0; i < IPTV_AV_CONTEXT_MAX_NUM; i++)
            av_free(lastRadioMessage[i]);
    }
    hevc_hdr_detector_reset(&hevcHdrDetector);
    hevcHdrStream = NULL;
    live_preroll_drop(&livePreroll);
    video_live_reset();
#ifdef HAVE_CLOSED_CAPTIONS
    /* update_tracks() of main() reads ccEmbedded (cc_add_track) under the
     * container mutex: cleared under it too */
    getMutex_wr(__FILE__, __FUNCTION__,__LINE__);
    cc_close();
    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
#endif
    if (pcm_audio_export_enabled)
    {
        ffmpeg_printf(0, "PCM export dropped %"PRIu64" chunks\n", pcmExport.dropped_chunks);
        pcm_export_close(&pcmExport);
    }
    context->playback->isPlaying = 0;
    PlaybackDieNow(1);
    /* before the stop may free the context: ls_thread uses it */
    ls_join();
    ffmpeg_printf(10, "terminating\n");
    PlayThreadSetRunning(0);
}

/* **************************** */
/* Container part for ffmpeg    */
/* **************************** */

static int32_t terminating = 0;
static int32_t interrupt_cb(void *ctx)
{
    PlaybackHandler_t *p = (PlaybackHandler_t *)ctx;
    /* rw_timeout bounds one wait on a socket, not the time a demuxer spends
     * in one read: HLS skips a segment that fails and loads the next one,
     * http reconnects, all without returning */
    uint32_t limit = readStallActiveMs;
    if (limit)
    {
        uint32_t now = read_stall_now_ms();
        AVIOContext *pb = readStallPb;
        if (pb && !readStallFired && (uint32_t)pb->bytes_read != readStallBytes)
        {
            /* stream probing: data still arrives */
            readStallBytes = (uint32_t)pb->bytes_read;
            readStallStartMs = now;
        }
        if (p->isPaused)
        {
            /* the time in pause does not count */
            readStallStartMs = now;
        }
        else if (now - readStallStartMs > limit)
        {
            readStallFired = 1;
            return 1;
        }
    }
    /* set by the stdin thread with __atomic_store_n (exteplayer.c) */
    return __atomic_load_n(&p->abortRequested, __ATOMIC_ACQUIRE) || PlaybackDieNow(0);
}

#ifdef USE_CUSTOM_IO
typedef struct CustomIOCtx_t
{
    FILE *pFile;
    FILE *pMoovFile;
    int64_t iOffset;

    char *szFile;
    uint64_t iFileSize;
    char *szMoovAtomFile;
    uint64_t iMoovAtomOffset;
    /* reads in a row that SAM_ReadFuncWait() has waited for */
    uint32_t iOpenWaits;
    /* all reads that it has waited for on this input */
    uint32_t iOpenWaitsTotal;
} CustomIOCtx_t;

CustomIOCtx_t* custom_io_tab[IPTV_AV_CONTEXT_MAX_NUM] = {NULL, NULL};

int SAM_ReadFunc(void *ptr, uint8_t *buffer, int lSize)
{
    CustomIOCtx_t *io = (CustomIOCtx_t *)ptr;
    int ret = 0;

    /* the end-of-file indicator is sticky (glibc 2.28): without clearing
     * it fread does not try again in a file that is still growing */
    clearerr(io->pFile);
    if (io->pMoovFile)
    {
        clearerr(io->pMoovFile);
    }

    if (!io->pMoovFile)
    {
        ret = (int)fread( (void *) buffer, (size_t) 1, (size_t) lSize, io->pFile );
    }
    else
    {
        if (io->iOffset < io->iMoovAtomOffset)
        {
            ret = (int)fread( (void *) buffer, (size_t) 1, (size_t) lSize, io->pFile );
            buffer += ret;
            lSize -= ret;
        }

        if (io->iOffset + ret >= io->iMoovAtomOffset)
        {
            if (ret)
            {
                if (fseeko(io->pMoovFile, io->iOffset + ret - io->iMoovAtomOffset, SEEK_SET))
                {
                    // something goes wrong
                    ffmpeg_err("fseeko on moov atom file fail \n");
                    lSize = 0;
                }
            }

            ret += (int)fread( (void *) buffer, (size_t) 1, (size_t) lSize, io->pMoovFile );
        }

        io->iOffset += ret;
    }
    if (ret == 0 && !progressive_playback)
    {
        if (ferror(io->pFile) || (io->pMoovFile && ferror(io->pMoovFile)))
            return AVERROR(errno ? errno : EIO);
        return AVERROR_EOF;
    }
    return ret;
}

/* Read function while an input is opened in progressive playback. At the
 * current end of a growing file SAM_ReadFunc() returns 0, and libavformat
 * asks again at once: avio_read(), matroska_resync() and avi_sync() loop
 * without a pause until the download has delivered more. Wait 100 ms
 * before the retry, for at most 10 seconds in a row and 60 seconds in all
 * per input; after that, and when the player is closing, the 0 is passed
 * on as SAM_ReadFunc() gives it. */
#define SAM_OPEN_WAITS_MAX 100
#define SAM_OPEN_WAITS_TOTAL_MAX 600
static int SAM_ReadFuncWait(void *ptr, uint8_t *buffer, int lSize)
{
    CustomIOCtx_t *io = (CustomIOCtx_t *)ptr;
    int ret = SAM_ReadFunc(ptr, buffer, lSize);

    if (ret == 0 && io->iOpenWaits < SAM_OPEN_WAITS_MAX &&
        io->iOpenWaitsTotal < SAM_OPEN_WAITS_TOTAL_MAX && !PlaybackDieNow(0))
    {
        io->iOpenWaits += 1;
        io->iOpenWaitsTotal += 1;
        usleep(100000);
        ret = SAM_ReadFunc(ptr, buffer, lSize);
    }
    if (ret > 0)
    {
        io->iOpenWaits = 0;
    }
    return ret;
}

// whence: SEEK_SET, SEEK_CUR, SEEK_END (like fseek) and AVSEEK_SIZE
int64_t SAM_SeekFunc(void *ptr, int64_t pos, int whence)
{
    CustomIOCtx_t *io = (CustomIOCtx_t *)ptr;
    int64_t ret = -1;
    if (!io->pMoovFile)
    {
        if (whence == AVSEEK_SIZE)
        {
            struct stat st;
            if (fstat(fileno(io->pFile), &st) < 0)
                return AVERROR(errno);
            return st.st_size;
        }
        else
        {
            ret = (int64_t)fseeko(io->pFile, (off_t)pos, whence);
            if(0 == ret)
            {
                ret = (int64_t)ftello(io->pFile);
            }
        }
    }
    else
    {
        switch(whence)
        {
            case SEEK_SET:
                ret = pos;
                break;
            case SEEK_CUR:
                ret = io->iOffset + pos;
                break;
            case SEEK_END:
                ret = io->iFileSize + pos;
                break;
            case AVSEEK_SIZE:
                return io->iFileSize;
            default:
                return -1;
        }

        if (ret >= 0 && ret <= io->iFileSize)
        {
            if (ret < io->iMoovAtomOffset)
            {
                if(!fseeko(io->pFile, (off_t)ret, SEEK_SET))
                    io->iOffset = ret;
                else
                    ret = -1;
            }
            else
            {
                if(!fseeko(io->pMoovFile, (off_t)(ret - io->iMoovAtomOffset), SEEK_SET))
                    io->iOffset = ret;
                else
                    ret = -1;
            }
        }
        else
        {
            ret = -1;
        }
    }
    return ret;
}

AVIOContext* container_ffmpeg_get_avio_context(CustomIOCtx_t *custom_io, size_t avio_ctx_buffer_size)
{
    if(strstr(custom_io->szFile, "file://") == custom_io->szFile)
        custom_io->szFile += 7;

    custom_io->pFile = fopen(custom_io->szFile, "rb");
    if(NULL == custom_io->pFile)
    {
        return NULL;
    }

    if (custom_io->szMoovAtomFile && custom_io->szMoovAtomFile[0] != '\0')
    {
        if(strstr(custom_io->szMoovAtomFile, "file://") == custom_io->szMoovAtomFile)
            custom_io->szMoovAtomFile += 7;

        custom_io->pMoovFile = fopen(custom_io->szMoovAtomFile, "rb");
        if(NULL == custom_io->pMoovFile)
        {
            fclose(custom_io->pFile);
            return NULL;
        }
    }

    AVIOContext *avio_ctx = NULL;
    uint8_t *avio_ctx_buffer = NULL;

    avio_ctx_buffer = av_malloc(avio_ctx_buffer_size);
    if (avio_ctx_buffer)
    {
        avio_ctx = avio_alloc_context(avio_ctx_buffer, avio_ctx_buffer_size, 0, custom_io,
                                      progressive_playback ? &SAM_ReadFuncWait : &SAM_ReadFunc, NULL, &SAM_SeekFunc);
    }
    if (!avio_ctx)
    {
        av_free(avio_ctx_buffer);
        if (custom_io->pMoovFile)
        {
            fclose(custom_io->pMoovFile);
            custom_io->pMoovFile = NULL;
        }
        fclose(custom_io->pFile);
        custom_io->pFile = NULL;
        return NULL;
    }
    return avio_ctx;
}

/* Release what container_ffmpeg_get_avio_context() has set up for an input.
 * libavformat does not close an I/O context that the caller has supplied. */
static void container_ffmpeg_free_custom_io(int32_t AVIdx, AVIOContext **pb)
{
    if (*pb)
    {
        av_freep(&(*pb)->buffer);
        av_freep(pb);
    }
    if (custom_io_tab[AVIdx])
    {
        if (custom_io_tab[AVIdx]->pMoovFile)
        {
            fclose(custom_io_tab[AVIdx]->pMoovFile);
        }
        if (custom_io_tab[AVIdx]->pFile)
        {
            fclose(custom_io_tab[AVIdx]->pFile);
        }
        free(custom_io_tab[AVIdx]);
        custom_io_tab[AVIdx] = NULL;
    }
    use_custom_io[AVIdx] = 0;
}
#endif

/* The http protocol of FFmpeg inflates a gzip answer only when built with
 * zlib and fails the request otherwise. Only a build configured with
 * --enable-zlib counts; an autodetected zlib does not show in the string. */
static int ffmpeg_has_zlib(void)
{
    const char *cfg = avformat_configuration();
    return cfg && strstr(cfg, "--enable-zlib") && !strstr(cfg, "--disable-zlib");
}

/* The HLS segments this build plays directly, the bits of "hlsseg" in
 * EPLAYER3_EXTENDED. HLS_SEG_ANY_NAME: segments named .js, .png, .html or
 * without an extension; extension_picky is off for http input below, and
 * FFmpeg before 7.1.1 does not check the names. HLS_SEG_IMAGE_HEAD: a PNG,
 * JPEG, GIF or WebP image in front of the MPEG-TS data of every segment is
 * skipped; the hls demuxer of the linked FFmpeg has skip_image_head. */
#define HLS_SEG_ANY_NAME   1
#define HLS_SEG_IMAGE_HEAD 2

int32_t hls_segment_caps(void)
{
    int32_t caps = HLS_SEG_ANY_NAME;
#if LIBAVFORMAT_VERSION_MAJOR >= 58
    /* demuxers are found without av_register_all() */
    const AVInputFormat *hls = av_find_input_format("hls");
    if (hls && hls->priv_class &&
        av_opt_find((void *)&hls->priv_class, "skip_image_head", NULL, 0, AV_OPT_SEARCH_FAKE_OBJ))
    {
        caps |= HLS_SEG_IMAGE_HEAD;
    }
#endif
    return caps;
}

/* The watchdog ended a call of the open phase although the context is still
 * there. Its reads were cut off at an unknown point, so it is given up like
 * a context that did not open. Closed before the watchdog is taken off: the
 * close then does not wait for the network either. Only http(s) contexts
 * have a limit, so there is no custom IO to release here. */
static int32_t open_stalled(int32_t AVIdx, const char *what)
{
    char error[512];

    ffmpeg_err("%s not finished after %u s, ended\n", what, readStallLimitMs[AVIdx] / 1000);
    readStallPb = NULL;
    avformat_close_input(&avContextTab[AVIdx]);
    read_stall_disarm();
    av_strerror(AVERROR(ETIMEDOUT), error, 512);
    E2iSendMsg("{\"FF_ERROR\":{\"msg\":\"%s\",\"code\":%i}}\n", error, AVERROR(ETIMEDOUT));
    return cERR_CONTAINER_FFMPEG_OPEN;
}

/* avformat_open_input() with the retry of a transient http(s) failure (see
 * open_err_transient()). A failed open has freed the context and taken the
 * options it used from the dictionary: each new attempt gets a new context
 * with the interrupt callback and a copy of the options as they were. A
 * stop during an attempt or the pause ends it at once (AVERROR_EXIT). */
static int open_input_retrying(Context_t *context, int32_t AVIdx, const char *filename,
                               AVInputFormat *fmt, AVDictionary **opts)
{
    PlaybackHandler_t *p = context->playback;
    AVDictionary *saved = NULL;
    /* scheme http: or https: (the inputs the retry is for) */
    int http = !strncmp(filename, "http", 4) &&
               (filename[4] == ':' || (filename[4] == 's' && filename[5] == ':'));
    uint32_t window = p->httpTimeout > OPEN_HTTP_RETRY_WINDOW_MS ? p->httpTimeout : OPEN_HTTP_RETRY_WINDOW_MS;
    int64_t start = av_gettime_relative();
    int attempt, err;
    int lateRetry = 0;

    if (http && av_dict_copy(&saved, *opts, 0) < 0)
    {
        av_dict_free(&saved);
        http = 0;
    }
    for (attempt = 1; ; attempt++)
    {
        err = avformat_open_input(&avContextTab[AVIdx], filename, fmt, opts);
        if (!err || !http || attempt >= OPEN_HTTP_ATTEMPTS || readStallFired || !open_err_transient(err))
            break;
        if ((av_gettime_relative() - start) / 1000 >= (int64_t)window)
        {
            /* A server that sent nothing within the timeout gets one more
             * attempt also after the window: IPTV servers that serve a
             * channel nobody watches only to the next request, after the
             * first one waited in vain. */
            if (err == AVERROR(ETIMEDOUT) && !lateRetry)
            {
                lateRetry = 1;
            }
            else
            {
                ffmpeg_err("open failed %d after %u s, not tried again: %s\n",
                           err, (unsigned)((av_gettime_relative() - start) / AV_TIME_BASE), filename);
                break;
            }
        }
        ffmpeg_err("open failed %d (attempt %d of %d), trying again: %s\n",
                   err, attempt, OPEN_HTTP_ATTEMPTS, filename);
        read_stall_disarm();
        if (!open_retry_pause(p, OPEN_HTTP_RETRY_PAUSE_MS * attempt))
        {
            err = AVERROR_EXIT;
            break;
        }
        avContextTab[AVIdx] = avformat_alloc_context();
        if (!avContextTab[AVIdx])
        {
            err = AVERROR(ENOMEM);
            break;
        }
        avContextTab[AVIdx]->interrupt_callback.callback = interrupt_cb;
        avContextTab[AVIdx]->interrupt_callback.opaque = p;
        av_dict_free(opts);
        if (av_dict_copy(opts, saved, 0) < 0)
        {
            avformat_free_context(avContextTab[AVIdx]);
            avContextTab[AVIdx] = NULL;
            err = AVERROR(ENOMEM);
            break;
        }
        drm_key_prepare(avContextTab[AVIdx], opts);
        read_stall_arm(readStallLimitMs[AVIdx], NULL);
    }
    av_dict_free(&saved);
    return err;
}

/* MP4: FFmpeg gives the packets of audio and video in step and jumps in the file for it when they are stored more than
 * one second apart. Over HTTP a jump is a request, so such a file can play as a slideshow. Read in the order of the
 * file ("interleaved_read" 0) there are no jumps; the decoders then hold what one stream is ahead of the other. The index
 * of the file tells how far that is, and the file order is taken when they can hold it. */
#define FILE_ORDER_MAX_SKEW_S     10
#define FILE_ORDER_MAX_SKEW_BYTES (8 * 1024 * 1024)

#if LIBAVFORMAT_VERSION_INT >= AV_VERSION_INT(59, 17, 100)
/* the farthest the two streams get apart when the file is read from front to end, in seconds; -1: not known */
static double mov_stream_skew(AVStream *video, AVStream *audio)
{
    int nv = avformat_index_get_entries_count(video);
    int na = avformat_index_get_entries_count(audio);
    int i = 0, j = 0;
    int64_t posv = -1, posa = -1;
    double tv, ta, skew = 0;

    if (nv <= 0 || na <= 0)
        return -1;
    tv = avformat_index_get_entry(video, 0)->timestamp * av_q2d(video->time_base);
    ta = avformat_index_get_entry(audio, 0)->timestamp * av_q2d(audio->time_base);
    while (i < nv && j < na)
    {
        const AVIndexEntry *v = avformat_index_get_entry(video, i);
        const AVIndexEntry *a = avformat_index_get_entry(audio, j);
        double diff;

        /* a stream that is not stored in the order it plays cannot be judged this way */
        if (v->pos < posv || a->pos < posa)
            return -1;
        if (v->pos < a->pos)
        {
            posv = v->pos;
            tv = v->timestamp * av_q2d(video->time_base);
            i++;
        }
        else
        {
            posa = a->pos;
            ta = a->timestamp * av_q2d(audio->time_base);
            j++;
        }
        diff = tv > ta ? tv - ta : ta - tv;
        if (diff > skew)
            skew = diff;
    }
    return skew;
}

static void mov_read_in_file_order(AVFormatContext *ic, const char *filename)
{
    AVStream *video = NULL;
    double skew = 0, duration, limit = FILE_ORDER_MAX_SKEW_S;
    int64_t size;
    int n, audios = 0;
    unsigned int i;

    /* local files: a jump costs nothing there */
    if (!ic || !ic->iformat || !strstr(ic->iformat->name, "mp4") || !strstr(filename, "://") ||
        !strncmp(filename, "file://", 7) || av_dict_get(g_avio_opts, "interleaved_read", NULL, 0))
        return;

    for (i = 0; i < ic->nb_streams && !video; i++)
    {
        if (get_codecpar(ic->streams[i])->codec_type == AVMEDIA_TYPE_VIDEO &&
            !(ic->streams[i]->disposition & AV_DISPOSITION_ATTACHED_PIC))
            video = ic->streams[i];
    }
    if (!video || ic->duration == AV_NOPTS_VALUE || ic->duration <= 0)
        return;

    /* a fragmented file has only the start of its index here */
    duration = (double)ic->duration / AV_TIME_BASE;
    n = avformat_index_get_entries_count(video);
    if (n <= 0 || (avformat_index_get_entry(video, n - 1)->timestamp -
                   avformat_index_get_entry(video, 0)->timestamp) * av_q2d(video->time_base) < duration * 0.9)
        return;

    /* every audio track: another one can be selected while it plays */
    for (i = 0; i < ic->nb_streams; i++)
    {
        double s;

        if (get_codecpar(ic->streams[i])->codec_type != AVMEDIA_TYPE_AUDIO)
            continue;
        s = mov_stream_skew(video, ic->streams[i]);
        if (s < 0)
            return;
        if (s > skew)
            skew = s;
        audios++;
    }
    if (!audios)
        return;

    /* high bit rates: less time, the buffers of the decoders are counted in bytes */
    size = ic->pb ? avio_size(ic->pb) : -1;
    if (size > 0 && FILE_ORDER_MAX_SKEW_BYTES / (size / duration) < limit)
        limit = FILE_ORDER_MAX_SKEW_BYTES / (size / duration);

    n = skew > 1.0 && skew <= limit && av_opt_set_int(ic, "interleaved_read", 0, AV_OPT_SEARCH_CHILDREN) >= 0;
    log_write(LOG_TIME != 0, "[ffmpeg] mp4: audio and video up to %.1f s apart (limit for file order %.1f s), %s\n",
              skew, limit, n ? "read in the order of the file" : "read as FFmpeg does");
}
#endif

int32_t container_ffmpeg_init_av_context(Context_t *context, char *filename, uint64_t fileSize, char *moovAtomFile, uint64_t moovAtomOffset, int32_t AVIdx)
{
    int32_t err = 0;
    AVInputFormat *fmt = NULL;
    AVIOContext *custom_pb = NULL;
    avContextTab[AVIdx] = avformat_alloc_context();
    if (!avContextTab[AVIdx])
    {
        ffmpeg_err("cannot allocate the format context\n");
        return cERR_CONTAINER_FFMPEG_NOMEM;
    }
    avContextTab[AVIdx]->interrupt_callback.callback = interrupt_cb;
    avContextTab[AVIdx]->interrupt_callback.opaque = context->playback;

#ifdef USE_CUSTOM_IO
    if(0 == strstr(filename, "://") ||
       0 == strncmp(filename, "file://", 7))
    {
        AVIOContext *avio_ctx = NULL;
        custom_io_tab[AVIdx] = calloc(1, sizeof(CustomIOCtx_t));
        if (!custom_io_tab[AVIdx])
        {
            ffmpeg_err("cannot allocate custom IO context\n");
            avformat_free_context(avContextTab[AVIdx]);
            avContextTab[AVIdx] = NULL;
            return cERR_CONTAINER_FFMPEG_NOMEM;
        }

        custom_io_tab[AVIdx]->szFile = filename;
        custom_io_tab[AVIdx]->iFileSize = fileSize;
        custom_io_tab[AVIdx]->szMoovAtomFile = moovAtomFile;
        custom_io_tab[AVIdx]->iMoovAtomOffset = moovAtomOffset;

        errno = 0;
        avio_ctx = container_ffmpeg_get_avio_context(custom_io_tab[AVIdx], 4096);
        if(avio_ctx)
        {
            avContextTab[AVIdx]->pb = avio_ctx;
            custom_pb = avio_ctx;
            use_custom_io[AVIdx] = 1;
        }
        else
        {
            /* reported like an input that FFmpeg cannot open */
            char error[512];
            int32_t ioErr = AVERROR(errno ? errno : EIO);
            ffmpeg_err("cannot open %s (%d)\n", filename, ioErr);
            av_strerror(ioErr, error, sizeof(error));
            E2iSendMsg("{\"FF_ERROR\":{\"msg\":\"%s\",\"code\":%i}}\n", error, ioErr);
            free(custom_io_tab[AVIdx]);
            custom_io_tab[AVIdx] = NULL;
            avformat_free_context(avContextTab[AVIdx]);
            avContextTab[AVIdx] = NULL;
            return cERR_CONTAINER_FFMPEG_OPEN;
        }
    }
#endif

    AVDictionary *avio_opts = NULL;
    AVDictionary **pavio_opts = NULL;
    av_dict_copy(&avio_opts, g_avio_opts, 0);
    readStallLimitMs[AVIdx] = 0;

    eRTMPProtoImplType rtmpProtoImplType = RTMP_NONE;
    uint8_t numOfRTMPImpl = 0;
    if (0 == strncmp(filename, "ffrtmp", 6))
    {
        filename = filename + 2;
        rtmpProtoImplType = RTMP_NATIVE;
    }

    if (1 == rtmp_proto_impl)
    {
        rtmpProtoImplType = RTMP_NATIVE;
    }
    else if (2 == rtmp_proto_impl)
    {
        rtmpProtoImplType = RTMP_LIBRTMP;
    }

    if (0 == strncmp(filename, "rtmp://", 7) ||
        0 == strncmp(filename, "rtmpe://", 8) ||
        0 == strncmp(filename, "rtmps://", 8) ||
        0 == strncmp(filename, "rtmpt://", 8) ||
        0 == strncmp(filename, "rtmpte://", 9) ||
        0 == strncmp(filename, "rtmpts://", 9))
    {
        /* At first we need to check which protocol
         * implementations we have
         */
        void *opaque = NULL;
        const char *protoName = NULL;
        uint8_t haveNativeProto = 0;

        while (protoName = avio_enum_protocols(&opaque, 1))
        {
            if (0 == strcmp("rtmp", protoName))
            {
                ++numOfRTMPImpl;
            }
            else if (0 == strcmp("ffrtmp", protoName))
            {
                // ffmpeg has patch to have both native and librtmp implementations
                ++numOfRTMPImpl;
                haveNativeProto = 2;
            }
            else if (0 == strncmp("rtmpts", protoName, 6))
            {
                // rtmpts is only available in native implementation
                // rtmpts is listed after rtmp
                haveNativeProto = 1;
            }
        }

        if (haveNativeProto > 0)
        {
            if (numOfRTMPImpl > 1) // we have both
            {
                if (rtmpProtoImplType == RTMP_NONE)
                {
                    /* if we have both impl, we will prefer native
                     * unless uri contain param which can be understandable
                     * only by librtmp
                     */
                    if (strstr(filename, " token=") ||
                        strstr(filename, " jtv="))
                    {
                        rtmpProtoImplType = RTMP_LIBRTMP;
                    }
                    else
                    {
                        rtmpProtoImplType = RTMP_NATIVE;
                    }
                }
            }
            else
            {
                rtmpProtoImplType = RTMP_NATIVE;
            }
        }
        else
        {
            rtmpProtoImplType = RTMP_LIBRTMP;
        }

        if (RTMP_NATIVE == rtmpProtoImplType)
        {
            char *baseUri = strdup(filename);
            char *token  = NULL;
            char *tokenPos = NULL;

            if (!baseUri)
            {
                ffmpeg_err("cannot allocate the rtmp uri\n");
                av_dict_free(&avio_opts);
                avformat_free_context(avContextTab[AVIdx]);
                avContextTab[AVIdx] = NULL;
                return cERR_CONTAINER_FFMPEG_NOMEM;
            }

            // check if uri have additional params
            if (strtok_r(baseUri, " ", &tokenPos) != NULL )
            {
                /* every value comes from the uri behind its first space: the
                 * whole uri with its terminating NUL holds each of them, and
                 * all conn values with the spaces between them */
                size_t paramSize = strlen(filename) + 1;
                char *conn = malloc(paramSize);
                char *swfUrl = malloc(paramSize);
                char *swfVfy = malloc(paramSize);
                char *poseq, *key, *value;
                if (!conn || !swfUrl || !swfVfy)
                {
                    ffmpeg_err("cannot allocate the rtmp parameters\n");
                    free(conn);
                    free(swfUrl);
                    free(swfVfy);
                    free(baseUri);
                    av_dict_free(&avio_opts);
                    avformat_free_context(avContextTab[AVIdx]);
                    avContextTab[AVIdx] = NULL;
                    return cERR_CONTAINER_FFMPEG_NOMEM;
                }
                conn[0] = '\0';
                swfUrl[0] = '\0';
                swfVfy[0] = '\0';
                token = NULL;
                while((token = strtok_r(token, " ", &tokenPos)) != NULL)
                {
                    if ((poseq = strchr(token, '=')) != NULL)
                    {
                        *poseq = '\0';
                        key = token;
                        value = poseq + 1;
                        ffmpeg_printf(20, "rtmp_key = \"%s\", rtmp_value = \"%s\"\n", key, value);
                        /* translate librtmp connection parameters to ffmpeg ones routine provided by @mx3L
                         *
                         * librtmp parameters     - https://rtmpdump.mplayerhq.hu/librtmp.3.html
                         * ffmpeg rtmp parameters - https://ffmpeg.org/ffmpeg-protocols.html#rtmp
                         */
                        if (!strcasecmp(key, "app"))
                        {
                            av_dict_set(&avio_opts, "rtmp_app", value, 0);
                        }
                        else if (!strcasecmp(key, "conn"))
                        {
                            if (conn[0] != '\0')
                            {
                                strcat(conn, " ");
                            }
                            strcat(conn, value);
                        }
                        else if (!strcasecmp(key, "buffer"))
                        {
                            av_dict_set(&avio_opts, "rtmp_buffer", value, 0);
                        }
                        else if (!strcasecmp(key, "flashVer"))
                        {
                            av_dict_set(&avio_opts, "rtmp_flashver", value, 0);
                        }
                        else if (!strcasecmp(key, "live"))
                        {
                            av_dict_set(&avio_opts, "rtmp_live", value, 0);
                        }
                        else if (!strcasecmp(key, "pageUrl"))
                        {
                            av_dict_set(&avio_opts, "rtmp_pageurl", value, 0);
                        }
                        else if (!strcasecmp(key, "playpath"))
                        {
                            av_dict_set(&avio_opts, "rtmp_playpath", value, 0);
                        }
                        else if (!strcasecmp(key, "subscribe"))
                        {
                            av_dict_set(&avio_opts, "rtmp_subscribe", value, 0);
                        }
                        else if (!strcasecmp(key, "swfUrl"))
                        {
                            strcpy(swfUrl, value);
                        }
                        // ffmpeg expects this value to contain url to player swf
                        // not a 1|0|TRUE like librtmp
                        else if (!strcasecmp(key, "swfVfy"))
                        {
                            strcpy(swfVfy, value);
                        }
                        else if (!strcasecmp(key, "tcUrl"))
                        {
                            av_dict_set(&avio_opts, "rtmp_tcurl", value, 0);
                        }
                        // timeout is meant for incoming connections
                        else if (!strcasecmp(key, "timeout"))
                        {
                        }
                        else
                        {
                            // threat as direct options
                            // for example rtmp_swfhash, rtmp_swfsize
                            av_dict_set(&avio_opts, key, value, 0);
                        }
                    }
                    token = NULL;
                }

                if (conn[0] != '\0')
                {
                    av_dict_set(&avio_opts, "rtmp_conn", conn, 0);
                }
                free(conn);

                if (swfUrl[0] != '\0')
                {
                    if (swfVfy[0] == '1' || !strncasecmp(swfVfy, "true", 4))
                    {
                        av_dict_set(&avio_opts, "rtmp_swfverify", swfUrl, 0);
                    }
                    else
                    {
                        av_dict_set(&avio_opts, "rtmp_swfurl", swfUrl, 0);
                    }
                }
                free(swfUrl);
                free(swfVfy);
            }

            if (2 == haveNativeProto)
            {
                filename = malloc(strlen(baseUri) + 2 + 1);
                if (!filename)
                {
                    ffmpeg_err("cannot allocate the rtmp uri\n");
                    free(baseUri);
                    av_dict_free(&avio_opts);
                    avformat_free_context(avContextTab[AVIdx]);
                    avContextTab[AVIdx] = NULL;
                    return cERR_CONTAINER_FFMPEG_NOMEM;
                }
                strncpy(filename, "ff", 2);
                strcpy(filename+2, baseUri);
                free(baseUri);
                // memory leak, only once, so does not matter
            }
            else
            {
                filename = baseUri;
                // memory leak, only once, so does not matter
            }
        }
    }
    else if(0 == strncmp(filename, "http://", 7) ||
            0 == strncmp(filename, "https://", 8))
    {
    	char num[16];

    	snprintf( num, sizeof(num), "%u000", context->playback->httpTimeout );
        av_dict_set(&avio_opts, "timeout", num, 0); // default is 10s
        av_dict_set(&avio_opts, "rw_timeout", num, 0);
        /* a read that returns nothing for 3x the timeout, at least 60 s, is
         * ended; a timeout of 0 (none) leaves that off as well */
        if (context->playback->httpTimeout)
        {
            uint64_t limit = (uint64_t)context->playback->httpTimeout * 3;
            readStallLimitMs[AVIdx] = limit < 60000 ? 60000 : limit > INT32_MAX ? INT32_MAX : (uint32_t)limit;
        }
        av_dict_set(&avio_opts, "reconnect", "1", 0);
        /* the default User-Agent of the FFmpeg 6.1-derived companion tree;
         * libavformat without that change sends "Lavf/<version>", which some
         * servers refuse. -u (or -f user_agent=) replaces it, and a
         * User-Agent line given with -h goes before both, as in libavformat. */
        if (!av_dict_get(avio_opts, "user_agent", NULL, 0))
        {
            av_dict_set(&avio_opts, "user_agent", DEFAULT_HTTP_USER_AGENT, 0);
        }
        if (context->playback->isTSLiveMode) // special mode for live TS stream with skip packet
        {
            av_dict_set(&avio_opts, "seekable", "0", 0);
            av_dict_set(&avio_opts, "reconnect_at_eof", "1", 0);
            av_dict_set(&avio_opts, "reconnect_streamed", "1", 0);
        }

        if (strstr(filename, ".m3u"))
        {
            /* a large live playlist is reloaded every few seconds and comes
             * much smaller with gzip; FFmpeg asks for it only when told.
             * Not without zlib, not over an Accept-Encoding of the caller. */
            AVDictionaryEntry *enc = av_dict_get(avio_opts, "headers", NULL, 0);
            if (ffmpeg_has_zlib() && (!enc || !enc->value || !av_stristr(enc->value, "Accept-Encoding:")))
            {
                if (enc && enc->value && enc->value[0])
                {
                    size_t elen = strlen(enc->value);
                    if (elen < 2 || enc->value[elen - 2] != '\r' || enc->value[elen - 1] != '\n')
                    {
                        av_dict_set(&avio_opts, "headers", "\r\n", AV_DICT_APPEND);
                    }
                }
                av_dict_set(&avio_opts, "headers", "Accept-Encoding: gzip\r\n", AV_DICT_APPEND);
            }
        }
        /* segments behind tracking redirects carry no file extension
         * (FAST channels), others are named .jpg or .php: the content
         * decides. For every http url, a playlist is found by its content
         * type too (.php?id=, a token path), not only by .m3u in its name.
         * Options of the HLS demuxer only, the others leave them unused. */
        av_dict_set(&avio_opts, "allowed_segment_extensions", "ALL", 0);
        av_dict_set(&avio_opts, "extension_picky",          "0", 0);
        /* such segments sometimes carry a picture in front of the TS data
         * (image CDNs): read from the TS data on, see hls_segment_caps() */
        av_dict_set(&avio_opts, "skip_image_head",          "1", 0);
        /* a segment that fails to open is asked for again before the
         * demuxer skips it (default: skipped at the first failure) */
        av_dict_set(&avio_opts, "seg_max_retry",            "3", 0);

        if( strncmp(filename, "http://127.0.0.1", 16) == 0 )
        {
            /* when using with ArchivCZSK, then indicate DRM support */
            /* headers passed with -h need not end with CRLF: add the separator,
               otherwise the new header is glued to the previous one and never
               reaches the server */
            AVDictionaryEntry *hdr = av_dict_get(avio_opts, "headers", NULL, 0);
            if (hdr && hdr->value && hdr->value[0])
            {
                size_t hlen = strlen(hdr->value);
                if (hlen < 2 || hdr->value[hlen - 2] != '\r' || hdr->value[hlen - 1] != '\n')
                {
                    av_dict_set(&avio_opts, "headers", "\r\n", AV_DICT_APPEND);
                }
            }
            av_dict_set(&avio_opts, "headers", "X-DRM-Api-Level: 3\r\n", AV_DICT_APPEND);
        }
    }

    int hls_preselect = g_sel_program_id <= 0 && !g_h264_max_width && !g_h264_max_height &&
                        !g_hls_all_variants;
    if (hls_preselect)
        av_dict_set(&avio_opts, "hls_quality_mode", g_quality_mode == 1 ? "1" : "2", 0);
    if (g_default_audio_only)
        av_dict_set(&avio_opts, "hls_audio_default_only", "1", 0);
    pavio_opts = &avio_opts;

    av_dict_set(&avio_opts, "dash_subtitle_default_discard", "1", 0);
    /* the PCM export needs the decoder of every track at the start */
    int dash_on_demand = 0;
    if (AVIdx == 0 && !dashOpenAll && !pcm_audio_export_enabled && g_sel_program_id <= 0)
        av_dict_set(&avio_opts, "dash_open_on_demand", "1", 0);
    drm_key_prepare(avContextTab[AVIdx], &avio_opts);
    /* http only (limit 0 otherwise). With reconnect=1 one read of a server
     * that went silent is retried by http.c for more than three minutes,
     * and the demuxers read more than once. The whole call is bounded:
     * while it runs the context can be freed under the callback. */
    read_stall_arm(readStallLimitMs[AVIdx], NULL);
    if ((err = open_input_retrying(context, AVIdx, filename, fmt, pavio_opts)) != 0)
    {
        if (rtmp_proto_impl == 0 && //err == AVERROR_UNKNOWN &&
            rtmpProtoImplType == RTMP_NATIVE &&
            numOfRTMPImpl > 1)
        {
            // retry with librtmp
            err = avformat_open_input(&avContextTab[AVIdx], filename+2, fmt, pavio_opts);
            // filename2 - another memory leak, and also only once, so does not matter
        }

        if (err != 0)
        {
            char error[512];

            read_stall_disarm();
            open_log_interrupted(context->playback, err);
            if (readStallFired)
            {
                ffmpeg_err("open not finished after %u s, ended (%d)\n", readStallLimitMs[AVIdx] / 1000, err);
                /* not what the demuxer made of the interruption */
                err = AVERROR(ETIMEDOUT);
            }
            ffmpeg_err("avformat_open_input failed %d (%s)\n", err, filename);
            av_strerror(err, error, 512);
            /* not when q has stopped the open: it did not fail */
            if (!PlaybackDieNow(0))
                E2iSendMsg("{\"FF_ERROR\":{\"msg\":\"%s\",\"code\":%i}}\n", error, err);

            if(avio_opts != NULL)
            {
                av_dict_free(&avio_opts);
            }
#ifdef USE_CUSTOM_IO
            /* avformat_open_input() has freed the context, but not the I/O
             * context that it was given */
            if (custom_pb)
            {
                container_ffmpeg_free_custom_io(AVIdx, &custom_pb);
            }
#endif
            return cERR_CONTAINER_FFMPEG_OPEN;
        }
    }
    /* the options no (de)muxer or protocol has taken are left in here: the
     * HLS demuxer takes hls_quality_mode, with any other input it stays */
    if (av_dict_get(avio_opts, "hls_quality_mode", NULL, 0))
        hls_preselect = 0;
    av_dict_free(&avio_opts);

    if (readStallFired)
    {
        /* a demuxer can swallow the interruption and report success */
        return open_stalled(AVIdx, "open");
    }

    if (AVIdx == 0)
    {
        context->playback->isDash = avContextTab[0]->iformat &&
            !strcmp(avContextTab[0]->iformat->name, "dash");
        dashStartAudio = NULL;
        if (context->playback->isDash)
            dash_on_demand = dash_select_start(avContextTab[0], pip_decoder <= 0);
    }

    //ffmpeg5: error: assignment of member 'flags' in read-only object -> so commented out next line
    //avContextTab[AVIdx]->iformat->flags |= AVFMT_SEEK_TO_PTS;
    avContextTab[AVIdx]->flags |= AVFMT_FLAG_GENPTS;

    /* HLS streams have no parser of their own: what the segment header does
     * not carry (MPEG-TS: picture size, frame rate, audio layout) is only
     * filled in by avformat_find_stream_info() */
    if (context->playback->noprobe && !is_hls_input(avContextTab[AVIdx]))
    {
        /* DASH hands over the codec parameters of a representation, not its
         * frame rate. With 1 us the analysis ended at the second packet of
         * an audio representation, before the video had two frames, and the
         * frame rate was the guess from the time base (WebM 1/1000: 1000
         * fps). One second of media gives FFmpeg the frame spacing; the
         * first segments are loaded already. */
        int dash = avContextTab[AVIdx]->iformat &&
            !strcmp(avContextTab[AVIdx]->iformat->name, "dash");
        wrapped_set_max_analyze_duration(avContextTab[AVIdx], dash ? AV_TIME_BASE : 1);
    }

    ffmpeg_printf(20, "find_streaminfo\n");

    /* A slow source can take long here while data keeps coming, so the time
     * without a byte counts. HLS and DASH read through connections of their
     * own, which cannot be seen from here: for them it stays the time of
     * the whole call. */
    read_stall_arm(readStallLimitMs[AVIdx], avContextTab[AVIdx]->pb);
    if (avformat_find_stream_info(avContextTab[AVIdx], NULL) < 0)
    {
        ffmpeg_err("Error avformat_find_stream_info\n");
    }

    if (readStallFired)
    {
        /* also when the call reports no error: the duration estimate at the
         * end of it has none to report */
        return open_stalled(AVIdx, "stream info");
    }
    read_stall_disarm();

    mpegts_latm_codec_fix(avContextTab[AVIdx]);
    send_file_tags(avContextTab[AVIdx]);

    /* The DVB devices instead of HiSilicon AVPLAY, whatever the setting says, for live streams (they play without
     * sound and freeze through AVPLAY) and for video AVPLAY does not take. Decided here, before the first track asks
     * which output it is for: audio chosen for AVPLAY does not play on the DVB devices. All HLS counts as live: the
     * demuxer gives a running EVENT playlist a duration, as it does a finished one. */
    if (AVIdx == 0 && HisiAvPlayWanted())
    {
        AVFormatContext *av = avContextTab[AVIdx];
        const char *why = NULL;
        unsigned int i;

        if (strstr(filename, "://") && strncmp(filename, "file://", 7) &&
            (context->playback->isTSLiveMode || av->duration == AV_NOPTS_VALUE || av->duration <= 0 ||
             is_hls_input(av)))
            why = "live stream or HLS";
        for (i = 0; !why && i < av->nb_streams; i++)
        {
            AVStream *st = av->streams[i];
            int32_t version = 0;
            const char *encoding;

            if (get_codecpar(st)->codec_type != AVMEDIA_TYPE_VIDEO || (st->disposition & AV_DISPOSITION_ATTACHED_PIC))
                continue;
            encoding = VideoCodec2Encoding((int32_t)get_codecpar(st)->codec_id, &version);
            if (!HisiAvPlayTakesVideo(encoding))
                why = "video codec AVPLAY does not take";
            break;
        }
        if (why)
        {
            HisiAvPlayRequest(0);
            log_write(0, "[ffmpeg] %s: DVB devices instead of AVPLAY\n", why);
        }
    }
#if LIBAVFORMAT_VERSION_INT >= AV_VERSION_INT(59, 17, 100)
    mov_read_in_file_order(avContextTab[AVIdx], filename);
#endif

#ifdef USE_CUSTOM_IO
    /* opened: from here on the plain read function, as without the wait */
    if (avContextTab[AVIdx] != NULL && avContextTab[AVIdx]->pb != NULL &&
        avContextTab[AVIdx]->pb->read_packet == SAM_ReadFuncWait)
    {
        avContextTab[AVIdx]->pb->read_packet = SAM_ReadFunc;
    }
#endif

    /* The demuxer took hls_quality_mode and the one variant it opened has no
     * picture here: open the input once more with all variants. The same for
     * DASH when a representation selected from the manifest cannot be read. */
    int dash_all = dash_on_demand && !PlaybackDieNow(0) && dash_start_failed(avContextTab[AVIdx]);
    if (dash_all || (hls_preselect && hls_preselection_without_writer(avContextTab[AVIdx])))
    {
        if (dash_all)
            ffmpeg_err("DASH: a selected stream could not be read, opening all\n");
        else
            ffmpeg_printf(1, "no writer for the video of the preselected variant, opening all variants\n");
        dashStartAudio = NULL;
#ifdef USE_CUSTOM_IO
        if (use_custom_io[AVIdx])
        {
            /* as in container_ffmpeg_stop() */
            container_ffmpeg_free_custom_io(AVIdx, &(avContextTab[AVIdx]->pb));
        }
#endif
        avformat_close_input(&avContextTab[AVIdx]);
        g_hls_all_variants = !dash_all;
        dashOpenAll = dash_all;
        err = container_ffmpeg_init_av_context(context, filename, fileSize, moovAtomFile, moovAtomOffset, AVIdx);
        g_hls_all_variants = 0;
        dashOpenAll = 0;
        return err;
    }

//for buffered io
    if(avContextTab[AVIdx] != NULL && avContextTab[AVIdx]->pb != NULL && !context->playback->isTSLiveMode)
    {
        /* ffmpeg_read_wrapper() has one read function for all inputs: once
         * the first input reads through it, a second input with another
         * kind of I/O (local file plus http) must not replace that function */
        if (AVIdx > 0 && avContextTab[0] && avContextTab[0]->pb &&
            avContextTab[0]->pb->read_packet == ffmpeg_read_wrapper &&
            avContextTab[AVIdx]->pb->read_packet != ffmpeg_real_read_org)
        {
            return 0;
        }
        ffmpeg_real_read_org = avContextTab[AVIdx]->pb->read_packet;

        if(0 ==AVIdx && strstr(filename, "://") != 0 &&
           strncmp(filename, "file://", 7) != 0)
        {
            if(ffmpeg_buf_size > 0 && ffmpeg_buf_size > FILLBUFDIFF + FILLBUFPAKET)
            {
                if(avContextTab[AVIdx] != NULL && avContextTab[AVIdx]->pb != NULL)
                {
                    ffmpeg_buf = av_malloc(ffmpeg_buf_size);

                    if(ffmpeg_buf != NULL)
                    {
                        ffmpeg_printf(10, "buffer size=%d\n", ffmpeg_buf_size);

                        ffmpeg_read_org = avContextTab[AVIdx]->pb->read_packet;
                        avContextTab[AVIdx]->pb->read_packet = ffmpeg_read;
                        ffmpeg_seek_org = avContextTab[AVIdx]->pb->seek;
                        avContextTab[AVIdx]->pb->seek = ffmpeg_seek;
                        ffmpeg_buf_read = ffmpeg_buf;
                        ffmpeg_buf_write = ffmpeg_buf;

                        //fill buffer
                        ffmpeg_filler(context, -1, NULL, 0);
                        ffmpeg_start_fillerTHREAD(context);
                    }
                }
            }
        }
        else if (progressive_playback)
        {
            avContextTab[AVIdx]->pb->read_packet = ffmpeg_read_wrapper;
        }
    }
//for buffered io (end)

    return 0;
}

/* --cover <path>: the cover embedded in the file (ID3 APIC, FLAC/Ogg picture,
 * MP4 covr, Matroska cover attachment) is written to path as it is, never
 * decoded and never sent to the video device. One {"cover":{...}} message
 * after the open, {"cover":{}} when the file has none. */
#define COVER_MAX_SIZE (8 * 1024 * 1024)
static char *g_cover_path;

void cover_path_set(const char *path)
{
    av_freep(&g_cover_path);
    if (!path || !path[0])
        return;
    g_cover_path = av_strdup(path);
    if (!g_cover_path)
        ffmpeg_err("cannot allocate the cover path\n");
}

static const char *cover_type(const uint8_t *data, int size)
{
    if (size >= 3 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF)
        return "jpeg";
    if (size >= 8 && !memcmp(data, "\x89PNG\r\n\x1a\n", 8))
        return "png";
    return "bin";
}

/* the front cover: ID3v2 / FLAC picture type 3, Matroska cover.jpg / cover.png */
static int cover_front(AVStream *stream)
{
    AVDictionaryEntry *tag = av_dict_get(stream->metadata, "comment", NULL, 0);
    if (tag && !av_strcasecmp(tag->value, "Cover (front)"))
        return 1;
    tag = av_dict_get(stream->metadata, "filename", NULL, 0);
    return tag && !av_strncasecmp(tag->value, "cover", 5);
}

/* to path.tmp, then renamed: a reader never sees a part of the picture */
static int cover_write(const char *path, const uint8_t *data, int size)
{
    char *tmp = av_asprintf("%s.tmp", path);
    const uint8_t *p = data;
    size_t left = size;
    int fd, err = 0;
    if (!tmp)
        return AVERROR(ENOMEM);
    /* readable by the owner (the front end runs as the same user) and its
     * group, not by others */
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0640);
    if (fd < 0)
        err = errno;
    while (fd >= 0 && left)
    {
        ssize_t n = write(fd, p, left);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
        {
            err = n < 0 ? errno : EIO;
            break;
        }
        p += n;
        left -= n;
    }
    if (fd >= 0 && close(fd) && !err)
        err = errno;
    if (fd >= 0 && !err && rename(tmp, path))
        err = errno;
    if (fd >= 0 && err)
        unlink(tmp);
    if (err)
        ffmpeg_err("cannot write the cover to %s: %s\n", path, strerror(err));
    av_free(tmp);
    return err ? AVERROR(err) : 0;
}

static void cover_export(void)
{
    const uint8_t *data = NULL;
    int size = 0, width = 0, height = 0, best = 0;
    char *file;
    uint32_t c;
    unsigned int i;
    if (!g_cover_path)
        return;
    for (c = 0; c < IPTV_AV_CONTEXT_MAX_NUM && avContextTab[c]; c++)
    {
        AVFormatContext *av = avContextTab[c];
        for (i = 0; i < av->nb_streams; i++)
        {
            AVStream *stream = av->streams[i];
            AVCodecParameters *par = get_codecpar(stream);
            const uint8_t *d;
            int s, score;
            if (stream->disposition & AV_DISPOSITION_ATTACHED_PIC)
            {
                d = stream->attached_pic.data;
                s = stream->attached_pic.size;
                score = 2 + cover_front(stream);
            }
            else if (par->codec_type == AVMEDIA_TYPE_ATTACHMENT && cover_front(stream))
            {
                /* a cover attachment whose mimetype is no image type, which
                 * the demuxer does not make an attached picture */
                d = par->extradata;
                s = par->extradata_size;
                if (!d || !strcmp(cover_type(d, s), "bin"))
                    continue;
                score = 1;
            }
            else
                continue;
            if (!d || s <= 0 || score <= best)
                continue;
            if (s > COVER_MAX_SIZE)
            {
                ffmpeg_err("cover of stream %u: %d bytes, more than %d, not written\n", i, s, COVER_MAX_SIZE);
                continue;
            }
            best = score;
            data = d;
            size = s;
            width = par->codec_type == AVMEDIA_TYPE_VIDEO && par->width > 0 ? par->width : 0;
            height = par->codec_type == AVMEDIA_TYPE_VIDEO && par->height > 0 ? par->height : 0;
        }
    }
    file = data && cover_write(g_cover_path, data, size) == 0 ? json_escape_metadata(g_cover_path) : NULL;
    if (file)
    {
        E2iSendMsg("{\"cover\":{\"file\":\"%s\",\"type\":\"%s\",\"w\":%d,\"h\":%d,\"size\":%d}}\n",
                   file, cover_type(data, size), width, height, size);
        av_free(file);
        return;
    }
    /* no cover: the file of an earlier one is not this file's cover */
    if (unlink(g_cover_path) && errno != ENOENT)
        ffmpeg_err("cannot remove the old cover %s: %s\n", g_cover_path, strerror(errno));
    E2iSendMsg("{\"cover\":{}}\n");
}

/* The chapters of the main input (avContextTab[0]) for c_l, taken at the
 * open. The command loop reads them under their own lock: the container lock
 * is held by the play thread while a read waits for the network. */
static pthread_mutex_t chapters_mutex = PTHREAD_MUTEX_INITIALIZER;
static ContainerChapter_t *chapters = NULL;
static int32_t chaptersCount = 0;

static int compare_chapters(const void *a, const void *b)
{
    const ContainerChapter_t *x = a;
    const ContainerChapter_t *y = b;

    if (x->start_ms != y->start_ms)
        return x->start_ms < y->start_ms ? -1 : 1;
    return x->index < y->index ? -1 : (x->index > y->index);
}

static void chapters_free(void)
{
    int32_t i;

    pthread_mutex_lock(&chapters_mutex);
    for (i = 0; i < chaptersCount; ++i)
        free(chapters[i].title);
    free(chapters);
    chapters = NULL;
    chaptersCount = 0;
    pthread_mutex_unlock(&chapters_mutex);
}

/* A time of a chapter in ms from origin_us, the start of the input: the base
 * of the positions (J) and of the absolute seeks (gf, ga), which add it to
 * their target. Rounded down, so that ga<ms/1000> does not pass a keyframe
 * at the start of the chapter; 0 for a time before the origin. */
static int64_t chapter_ms(int64_t time, AVRational time_base, int64_t origin_us)
{
    int64_t us = av_rescale_q_rnd(time, time_base, AV_TIME_BASE_Q, AV_ROUND_DOWN);

    us = av_sat_sub64(us, origin_us);
    return us > 0 ? us / 1000 : 0;
}

/* Sorted by the start; the end of a chapter without one is its start. */
static void chapters_take(const AVFormatContext *avContext)
{
    ContainerChapter_t *list = NULL;
    int32_t count = 0;
    unsigned int i;
    int64_t origin_us;

    chapters_free();
    if (!avContext || !avContext->nb_chapters || !avContext->chapters)
        return;
    origin_us = avContext->start_time != AV_NOPTS_VALUE ? avContext->start_time : 0;
    if (avContext->nb_chapters > INT32_MAX / sizeof(*list))
        return;
    list = calloc(avContext->nb_chapters, sizeof(*list));
    if (!list)
    {
        ffmpeg_err("out of memory for %u chapters\n", avContext->nb_chapters);
        return;
    }
    for (i = 0; i < avContext->nb_chapters; ++i)
    {
        const AVChapter *ch = avContext->chapters[i];
        const AVDictionaryEntry *title;

        if (!ch || ch->start == AV_NOPTS_VALUE || ch->time_base.num <= 0 || ch->time_base.den <= 0)
            continue;
        title = av_dict_get(ch->metadata, "title", NULL, 0);
        list[count].title = strdup(title && title->value ? title->value : "");
        if (!list[count].title)
            break;
        list[count].start_ms = chapter_ms(ch->start, ch->time_base, origin_us);
        if (ch->end == AV_NOPTS_VALUE || ch->end < ch->start)
            list[count].end_ms = list[count].start_ms;
        else
            list[count].end_ms = chapter_ms(ch->end, ch->time_base, origin_us);
        list[count].index = (int32_t)i;
        count += 1;
    }
    qsort(list, count, sizeof(*list), compare_chapters);
    ffmpeg_printf(10, "%d chapters\n", count);

    pthread_mutex_lock(&chapters_mutex);
    chapters = list;
    chaptersCount = count;
    pthread_mutex_unlock(&chapters_mutex);
}

/* Calls fn for every chapter in the order of their start, under the lock of
 * the chapters: fn must not take the container lock. Returns their number. */
int32_t container_ffmpeg_chapters(void (*fn)(void *opaque, int32_t id, const ContainerChapter_t *chapter), void *opaque)
{
    int32_t i;
    int32_t count;

    pthread_mutex_lock(&chapters_mutex);
    count = chaptersCount;
    for (i = 0; fn && i < count; ++i)
        fn(opaque, i, &chapters[i]);
    pthread_mutex_unlock(&chapters_mutex);
    return count;
}

int32_t container_ffmpeg_init(Context_t *context, PlayFiles_t *playFilesNames)
{
    ffmpeg_printf(10, ">\n");

    if (playFilesNames == NULL)
    {
        ffmpeg_err("playFilesNames NULL\n");
        return cERR_CONTAINER_FFMPEG_NULL;
    }

    if (playFilesNames->szFirstFile == NULL)
    {
        ffmpeg_err("playFilesNames->szFirstFile NULL\n");
        return cERR_CONTAINER_FFMPEG_NULL;
    }

    if (context == NULL)
    {
        ffmpeg_err("context NULL\n");
        return cERR_CONTAINER_FFMPEG_NULL;
    }

    ffmpeg_printf(10, "filename %s\n", playFilesNames->szFirstFile);
    if(playFilesNames->szSecondFile)
    {
        ffmpeg_printf(10, "second filename %s\n", playFilesNames->szSecondFile);
    }

    if (isContainerRunning)
    {
        ffmpeg_err("ups already running?\n");
        return cERR_CONTAINER_FFMPEG_RUNNING;
    }

    if (pcm_audio_export_enabled && pcm_export_init(&pcmExport, PCM_EXPORT_PATH) < 0)
    {
        ffmpeg_err("cannot initialize PCM export: %s\n", strerror(errno));
        return cERR_CONTAINER_FFMPEG_INIT;
    }
    /* initialize ffmpeg */
    wrapped_register_all();
    avformat_network_init();

    if(AV_DEBUG_LEVEL > 0)
    {
        av_log_set_level( AV_DEBUG_LEVEL );
    }
    /* without AV_DEBUG_LEVEL nothing of FFmpeg is printed, as before, apart
     * from the {"log":...} lines of ffmpeg_log_note() */
    av_log_set_callback(ffmpeg_log_callback);

    __atomic_store_n(&context->playback->abortRequested, 0, __ATOMIC_RELEASE);
    int32_t res = container_ffmpeg_init_av_context(context, playFilesNames->szFirstFile, playFilesNames->iFirstFileSize, \
                                                   playFilesNames->szFirstMoovAtomFile, playFilesNames->iFirstMoovAtomOffset, 0);

    if(0 == res && playFilesNames->szSecondFile && playFilesNames->szSecondFile[0] != '\0')
    {
        res = container_ffmpeg_init_av_context(context, playFilesNames->szSecondFile, playFilesNames->iSecondFileSize, \
                                               playFilesNames->szSecondMoovAtomFile, playFilesNames->iSecondMoovAtomOffset, 1);
    }

    if(0 != res)
    {
        /* the PCM export and the network layer are set up, the first input
         * may be open, and container_ffmpeg_stop() works on a running
         * container only: let it release what init has set up */
        isContainerRunning = 1;
        container_ffmpeg_stop(context);
        return res;
    }

    terminating = 0;
    latestPts = 0;
    latest_pts_publish();
    isContainerRunning = 1;
    /* with a separate audio input (-x) the first one is the video */
    chapters_take(avContextTab[0]);
    res = container_ffmpeg_update_tracks(context, playFilesNames->szFirstFile, 1);
    if (res == cERR_CONTAINER_FFMPEG_NO_ERROR)
    {
        cover_export();
    }
    return res;
}

/* The track lists of the commands (MANAGER_LIST) refresh the tracks. The play
 * thread holds the lock while a read waits for the network, and the command
 * loop must not wait for that: after UPDATE_TRACKS_WAIT_MS the list is the one
 * of the last update, and the play thread does the update before its next
 * read. */
#define UPDATE_TRACKS_WAIT_MS 200

static int32_t update_tracks(Context_t *context, char *filename, int32_t initial, int32_t wait);

int32_t container_ffmpeg_update_tracks(Context_t *context, char *filename, int32_t initial)
{
    int32_t ret = update_tracks(context, filename, initial, initial);
    if (initial)
        dashTracksUpdate = !ret && context->playback->isDash ? update_tracks : NULL;
    if (initial)
        lateAudioUpdate = !ret && avContextTab[0] && is_hls_input(avContextTab[0]) &&
                          !context->playback->isAudio ? update_tracks : NULL;
    return ret;
}

static int32_t update_tracks(Context_t *context, char *filename, int32_t initial, int32_t wait)
{
    Track_t *currAudioTrack = NULL;
    Track_t *currSubtitleTrack = NULL;
    uint32_t addedVideoTracksCount = 0;

    if (terminating)
    {
        return cERR_CONTAINER_FFMPEG_NO_ERROR;
    }

    if (wait)
    {
        getMutex_wr(__FILE__, __FUNCTION__,__LINE__);
    }
    else
    {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += UPDATE_TRACKS_WAIT_MS * 1000000L;
        if (ts.tv_nsec >= 1000000000L)
        {
            ts.tv_sec += 1;
            ts.tv_nsec -= 1000000000L;
        }
        if (0 != pthread_rwlock_timedwrlock(&mutex, &ts))
        {
            ffmpeg_printf(10, "tracks busy, listed as they are, updated by the play thread\n");
            __atomic_store_n(&tracksUpdatePending, update_tracks, __ATOMIC_RELEASE);
            return cERR_CONTAINER_FFMPEG_NO_ERROR;
        }
    }

    if (context->manager->subtitle)
    {
        context->manager->subtitle->Command(context, MANAGER_GET_TRACK, &currSubtitleTrack);
    }

    if (context->manager->audio)
    {
        context->manager->audio->Command(context, MANAGER_GET_TRACK, &currAudioTrack);
    }

    if (context->manager->video)
    {
        context->manager->video->Command(context, MANAGER_INIT_UPDATE, NULL);
    }

    if (context->manager->audio)
    {
        context->manager->audio->Command(context, MANAGER_INIT_UPDATE, NULL);
    }

    if (context->manager->subtitle)
    {
        context->manager->subtitle->Command(context, MANAGER_INIT_UPDATE, NULL);
    }

    ffmpeg_printf(20, "dump format\n");
    av_dump_format(avContextTab[0], 0, filename, 0);


    uint32_t cAVIdx = 0;
    for(cAVIdx=0; cAVIdx<IPTV_AV_CONTEXT_MAX_NUM; cAVIdx+=1)
    {
        if(NULL == avContextTab[cAVIdx])
        {
            break;
        }
        AVFormatContext *avContext = avContextTab[cAVIdx];
        select_subtitle_stream(avContext, currSubtitleTrack && currSubtitleTrack->AVIdx == cAVIdx ?
                               currSubtitleTrack->Id : -1);
        uint32_t *stream_index = NULL;
        uint32_t nb_stream_indexes = 0;

        ffmpeg_printf(1, "cAVIdx[%u]: number of streams: %u\n", cAVIdx, avContext->nb_streams);

        if (avContext->nb_programs > 0)
        {
            ffmpeg_printf(1, "cAVIdx[%u]: stream with multi programs: num of programs %u\n", cAVIdx, avContext->nb_programs);
            AVProgram *selected = select_program(avContext);
            if (!selected)
            {
                ffmpeg_err("no playable program matches the selection and video limits\n");
                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                return cERR_CONTAINER_FFMPEG_STREAM;
            }
            stream_index = selected->stream_index;
            nb_stream_indexes = selected->nb_stream_indexes;
        }
        int dash_video = -1;
        int auto_dash = g_sel_program_id <= 0 && avContext->iformat &&
                        !strcmp(avContext->iformat->name, "dash");
        if (auto_dash)
            dash_video = select_dash_video(avContext);

        int32_t n = 0;
        for (n = 0; n < avContext->nb_streams; n++)
        {
            Track_t track;
            AVStream *stream = avContext->streams[n];
            int previous_id = stream->id;
            int32_t version = 0;
            char *encoding = NULL;
            if (get_codecpar(stream)->codec_type == AVMEDIA_TYPE_VIDEO &&
                ((auto_dash && n != dash_video) ||
                 (g_sel_program_id <= 0 && !video_allowed(stream))))
            {
                stream->discard = AVDISCARD_ALL;
                continue;
            }

            if (nb_stream_indexes > 0 && stream_index != NULL)
            {
                uint32_t isStreamFromSelProg = 0;
                uint32_t m = 0;
                for (m = 0; m < nb_stream_indexes; m++)
                {
                    if (n == stream_index[m])
                    {
                        isStreamFromSelProg = 1;
                        break;
                    }
                }

                if (!isStreamFromSelProg) {
                    stream->discard = AVDISCARD_ALL;
                    ffmpeg_printf(1, "cAVIdx[%u]: add DISCARD flag to  stream index[%d]\n", cAVIdx, stream->index);
                    continue; // skip this stream
                }
            }

            encoding = Codec2Encoding((int32_t)get_codecpar(stream)->codec_id, (int32_t)get_codecpar(stream)->codec_type, \
                                      (uint8_t *)get_codecpar(stream)->extradata, \
                                      (int)get_codecpar(stream)->extradata_size, \
                                      (int)get_codecpar(stream)->profile, &version);

            /* the HDMI output runs at 192 kHz for it: not for 44.1, 88.2 and 176.4 kHz */
            if (encoding != NULL && !strcmp(encoding, BCM_AO_TRUEHD) && get_codecpar(stream)->sample_rate % 48000)
            {
                encoding = "A_IPCM";
            }

            /* DVD LPCM knows no more than 96 kHz (Blu-ray has 192 kHz too) */
            if (encoding != NULL && !strcmp(encoding, "A_LPCM") && get_codecpar(stream)->sample_rate != 48000 &&
                get_codecpar(stream)->sample_rate != 96000)
            {
                encoding = "A_IPCM";
            }

            if(encoding != NULL && !strncmp(encoding, "A_IPCM", 6) && insert_pcm_as_lpcm)
            {
                encoding = "A_LPCM";
            }

            if (encoding != NULL)
            {
               ffmpeg_printf(1, "%d. encoding = %s - version %d\n", n, encoding, version);
            }

            ffmpeg_printf(10, "track identity: context=%u format=%s index=%d previous_id=%d id=%d type=%d\n",
                          cAVIdx, avContext->iformat ? avContext->iformat->name : "unknown",
                          stream->index, previous_id, stream_track_id(avContext, stream),
                          get_codecpar(stream)->codec_type);

            /* some values in track are unset and therefore copyTrack segfaults.
             * so set it by default to NULL!
             */
            memset(&track, 0, sizeof(track));
            track.AVIdx = cAVIdx;

            switch (get_codecpar(stream)->codec_type)
            {
            case AVMEDIA_TYPE_VIDEO:
                ffmpeg_printf(10, "CODEC_TYPE_VIDEO %d\n", get_codecpar(stream)->codec_type);
                // do not discard any stream from second context
                stream->discard = 0 == cAVIdx ? AVDISCARD_ALL : AVDISCARD_DEFAULT; /* by default we discard all video streams */
                if (encoding != NULL)
                {
                    track.type           = eTypeES;
                    track.version        = version;

                    track.width          = get_codecpar(stream)->width;
                    track.height         = get_codecpar(stream)->height;

                    /* We will return here PAR (Pixel Aspect Ratio) client need to calculate DAR(Display Aspect Ratio)
                     * example: PAR 64:45 DAR 16:9
                     *          Resolution 720x576
                     * Display aspect ratio = (720*64)/(576*45) = 16/9
                     * 0:1 is the value for invalid/unset aspect ratio -> https://trac.ffmpeg.org/ticket/3798
                     */
                    track.aspect_ratio_num = stream->sample_aspect_ratio.num;
                    track.aspect_ratio_den = stream->sample_aspect_ratio.den;
                    if (0 == track.aspect_ratio_num  || 0 == track.aspect_ratio_den)
                    {
                        track.aspect_ratio_num = get_codecpar(stream)->sample_aspect_ratio.num;
                        track.aspect_ratio_den = get_codecpar(stream)->sample_aspect_ratio.den;
                    }

                    track.extraData      = get_codecpar(stream)->extradata;
                    track.extraSize      = get_codecpar(stream)->extradata_size;

                    track.aacbuf         = 0;
                    track.have_aacheader = -1;

                    AVRational rateRational = get_frame_rate(stream);
                    if (rateRational.den!=0)
                    {
                        track.frame_rate = (uint32_t)(1000 * (int64_t)(rateRational.num) / (int64_t)(rateRational.den));
                    }
                    /* a guess from the time base (DASH WebM 1/1000 gives 1000 fps):
                     * the real frame rate when FFmpeg has one */
                    if (track.frame_rate > 120000 && stream->r_frame_rate.den > 0 && stream->r_frame_rate.num > 0 &&
                        1000 * (int64_t)stream->r_frame_rate.num / stream->r_frame_rate.den <= 120000)
                    {
                        track.frame_rate = (uint32_t)(1000 * (int64_t)stream->r_frame_rate.num / stream->r_frame_rate.den);
                    }

                    /* always logged: the display mode follows this rate */
                    ffmpeg_err("video frame rate %u (average %d/%d, stream %d/%d)\n", (unsigned)track.frame_rate,
                               stream->avg_frame_rate.num, stream->avg_frame_rate.den,
                               stream->r_frame_rate.num, stream->r_frame_rate.den);

                    /* fixme: revise this */
                    if (track.frame_rate < 23970)
                    {
                        track.TimeScale = 1001;
                    }
                    else
                    {
                        track.TimeScale = 1000;
                    }

                    ffmpeg_printf(10, "bit_rate       [%"PRId64"]\n", get_codecpar(stream)->bit_rate);
                    ffmpeg_printf(10, "time_base.den  [%d]\n", stream->time_base.den);
                    ffmpeg_printf(10, "time_base.num  [%d]\n", stream->time_base.num);
                    ffmpeg_printf(10, "width          [%d]\n", get_codecpar(stream)->width);
                    ffmpeg_printf(10, "height         [%d]\n", get_codecpar(stream)->height);
                    ffmpeg_printf(10, "frame_rate num [%d]\n", rateRational.num);
                    ffmpeg_printf(10, "frame_rate den [%d]\n", rateRational.den);

                    ffmpeg_printf(10, "frame_rate     [%u]\n", track.frame_rate);
                    ffmpeg_printf(10, "TimeScale      [%u]\n", track.TimeScale);

                    track.Name      = "und";
                    track.Encoding  = encoding;
                    track.stream    = stream;
                    video_stream_info(stream, &track.video_info);
                    track.Id        = stream_track_id(avContext, stream);
                    if (0 == addedVideoTracksCount && AV_CODEC_ID_HEVC == get_codecpar(stream)->codec_id)
                    {
                        uint8_t sei[96];
                        size_t sei_len = video_hdr_sei(stream, sei, sizeof(sei));

                        ffmpeg_printf(1, "HDR10 metadata of the container: %u bytes of SEI\n", (unsigned int)sei_len);
                        E2iSendMsg("{\"hdr_sei\":{\"len\":%u}}\n", (unsigned int)sei_len);
                        WriterH265SetHdrSei(sei, (unsigned int)sei_len);
                    }

                    track.duration = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);
                    if(stream->duration == AV_NOPTS_VALUE || 0 == strncmp(avContext->iformat->name, "dash", 4))
                    {
                        ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
                        track.duration = context_duration_ms(avContext);
                    }

                    if (context->manager->video)
                    {
                        if (get_codecpar(stream)->codec_id == AV_CODEC_ID_MPEG4)
                        {
                            track.avCodecCtx = wrapped_avcodec_get_context(cAVIdx, stream);
                        }
                        ffmpeg_printf(1, "cAVIdx[%u]: MANAGER_ADD track VIDEO\n", cAVIdx);
                        if( context->manager->video->Command(context, MANAGER_ADD, &track) < 0)
                        {
                            /* konfetti: fixme: is this a reason to return with error? */
                            ffmpeg_err("failed to add track %d\n", n);
                        }
                        else
                        {
                            if (addedVideoTracksCount == 0) /* at now we can handle only first video track */
                            {
                                stream->discard = AVDISCARD_DEFAULT;
                            }
                            addedVideoTracksCount += 1;
                        }
                    }
                }
                else
                {
                    ffmpeg_err("codec type video but codec unknown %d\n", get_codecpar(stream)->codec_id);
                }
                break;
            case AVMEDIA_TYPE_AUDIO:
                ffmpeg_printf(10, "CODEC_TYPE_AUDIO %d\n",get_codecpar(stream)->codec_type);
                // do not discard any stream from second context
                stream->discard = 0 == cAVIdx ? AVDISCARD_ALL : AVDISCARD_DEFAULT;
                /* picture in picture: video only, the audio device belongs to the main picture */
                if (pip_decoder > 0)
                {
                    stream->discard = AVDISCARD_ALL;
                    break;
                }
                if (encoding != NULL)
                {
                    AVDictionaryEntry *lang;
                    track.type = eTypeES;

                    lang = av_dict_get(stream->metadata, "language", NULL, 0);

                    track.Name = lang ? lang->value : "und";

                    ffmpeg_printf(10, "Language %s\n", track.Name);
                    track.Title = stream_title(avContext, stream);

                    track.Encoding       = encoding;
                    track.Description    = Codec2AudioDescription((int32_t)get_codecpar(stream)->codec_id, (int)get_codecpar(stream)->profile);
#if HAVE_CH_LAYOUT
                    track.channels       = get_codecpar(stream)->ch_layout.nb_channels;
#else
                    track.channels       = get_codecpar(stream)->channels;
#endif
                    audio_stream_info(stream, &track.audio_info);
                    track.stream         = stream;
                    track.Id             = stream_track_id(avContext, stream);
                    track.aacbuf         = 0;
                    track.have_aacheader = -1;
                    /* set up with its first packet, see dash_track_opened() */
                    track.manifest_only  = dash_not_opened(stream);

                    track.duration       = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);
                    if(stream->duration == AV_NOPTS_VALUE)
                    {
                        ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
                        track.duration = context_duration_ms(avContext);
                    }

                    if (track.manifest_only)
                    {
                        ffmpeg_printf(10, "track %d is listed, not opened\n", track.Id);
                    }
                    else if (AudioTranscoderSetupTrack(&track, cAVIdx, stream, encoding))
                    {
                        ffmpeg_printf(10, " Handle transcode = %d\n", track.transcode);
                    }
                    else if(pcm_audio_export_enabled || !strncmp(encoding, "A_IPCM", 6) || !strncmp(encoding, "A_LPCM", 6))
                    {
                        track.inject_as_pcm = 1;
                        track.avCodecCtx = wrapped_avcodec_get_context(cAVIdx, stream);
                        if (!track.avCodecCtx && pcm_audio_export_enabled)
                        {
                            ffmpeg_err("cannot allocate software audio decoder for PCM export\n");
                            releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                            return cERR_CONTAINER_FFMPEG_NOMEM;
                        }
                        if (track.avCodecCtx)
                        {
                            ffmpeg_printf(10, " Handle inject_as_pcm = %d\n", track.inject_as_pcm);

                            const AVCodec *codec = avcodec_find_decoder(get_codecpar(stream)->codec_id);

                            int errorCode = codec ?
                                (avcodec_is_open(track.avCodecCtx) ? 0 : avcodec_open2(track.avCodecCtx, codec, NULL)) :
                                AVERROR_DECODER_NOT_FOUND;
                            if(codec != NULL && !errorCode)
                            {
                               ffmpeg_printf(10, "AVCODEC__INIT__SUCCESS\n");
                            }
                            else
                            {
                               ffmpeg_err("AVCODEC__INIT__FAILED error[%d]\n", errorCode);
                               if (pcm_audio_export_enabled)
                               {
                                   releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                                   return cERR_CONTAINER_FFMPEG_INIT;
                               }
                            }
                        }
                    }
                    else if(!strncmp(encoding, "A_PCM", 5))
                    {
                        track.inject_raw_pcm = 1;
                    }
                    else if (get_codecpar(stream)->codec_id == AV_CODEC_ID_AAC_LATM)
                    {
                        const char marker[] = "LATM";
                        track.aacbuflen = sizeof(marker)/sizeof(char);
                        track.aacbuf = malloc(track.aacbuflen);
                        if (!track.aacbuf)
                        {
                            ffmpeg_err("cannot allocate the AAC header\n");
                            releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                            return cERR_CONTAINER_FFMPEG_NOMEM;
                        }
                        memcpy(track.aacbuf, marker, track.aacbuflen);

                        ffmpeg_printf(10, "AV_CODEC_ID_AAC_LATM no extradata ACC header should be available in each frame\n");
                        track.have_aacheader = 1;
                    }
                    else if(!strncmp(encoding, "A_AAC_LATM", 10))
                    {
                        ffmpeg_printf(10, "AV_CODEC_ID_AAC_LATM extradata will be used in aac writer\n");
                    }
                    else if (get_codecpar(stream)->codec_id == AV_CODEC_ID_AAC)
                    {
                        /* HLS can carry raw AAC in fMP4; its writer detects ADTS per packet. */
                        if( 0 == strncmp(avContext->iformat->name, "mpegts", 6) )
                        {
                            const char marker[] = "ADTS";
                            track.aacbuflen = sizeof(marker)/sizeof(char);
                            track.aacbuf = malloc(track.aacbuflen);
                            if (!track.aacbuf)
                            {
                                ffmpeg_err("cannot allocate the AAC header\n");
                                releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                                return cERR_CONTAINER_FFMPEG_NOMEM;
                            }
                            memcpy(track.aacbuf, marker, track.aacbuflen);

                            ffmpeg_printf(10, "AV_CODEC_ID_AAC no extradata ACC header should be available in each frame\n");
                            track.have_aacheader = 1;
                        }
                        else
                        {
                            ffmpeg_printf(10, "Create AAC ExtraData\n");
                            ffmpeg_printf(10, "get_codecpar(stream)->extradata_size %d\n", get_codecpar(stream)->extradata_size);
                            //Hexdump(get_codecpar(stream)->extradata, get_codecpar(stream)->extradata_size);

                            /*  extradata:
                                13 10 56 e5 9d 48 00 (anderen cops)
                                object_type: 00010 2 = LC
                                sample_rate: 011 0 6 = 24000
                                chan_config: 0010 2 = Stereo
                                000 0
                                1010110 111 = 0x2b7
                                00101 = SBR
                                1
                                0011 = 48000
                                101 01001000 = 0x548
                                ps = 0
                                0000000
                            */

                            int32_t object_type = 2; // LC
                            int32_t sample_index = aac_get_sample_rate_index(get_codecpar(stream)->sample_rate);
#if HAVE_CH_LAYOUT
                            int32_t chan_config = get_chan_config(get_codecpar(stream)->ch_layout.nb_channels);
#else
                            int32_t chan_config = get_chan_config(get_codecpar(stream)->channels);
#endif
                            ffmpeg_printf(1,"aac object_type %d\n", object_type);
                            ffmpeg_printf(1,"aac sample_index %d\n", sample_index);
                            ffmpeg_printf(1,"aac chan_config %d\n", chan_config);

                            int off = -1;
                            if (get_codecpar(stream)->extradata_size >= 2)
                            {
                                MPEG4AudioConfig m4ac;
                                off = avpriv_mpeg4audio_get_config(&m4ac, get_codecpar(stream)->extradata, get_codecpar(stream)->extradata_size * 8, 1);
                                if (off >= 0)
                                {
                                    object_type  = m4ac.object_type;
                                    sample_index = m4ac.sampling_index;
                                    if (sample_index == 0x0f)
                                    {
                                        sample_index = aac_get_sample_rate_index(m4ac.sample_rate);
                                    }
                                    chan_config  = m4ac.chan_config;
                                }
                            }

                            ffmpeg_printf(1,"aac object_type %d\n", object_type);
                            ffmpeg_printf(1,"aac sample_index %d\n", sample_index);
                            ffmpeg_printf(1,"aac chan_config %d\n", chan_config);

                            if (off >= 0 && chan_config == 0) { // channel config must be send in the inband PCE
                                track.aacbuf = malloc(AAC_HEADER_LENGTH + MAX_PCE_SIZE);
                                if (!track.aacbuf)
                                {
                                    ffmpeg_err("cannot allocate the AAC header\n");
                                    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                                    return cERR_CONTAINER_FFMPEG_NOMEM;
                                }

                                GetBitContext gb;
                                PutBitContext pb;
                                init_put_bits(&pb, track.aacbuf + AAC_HEADER_LENGTH, MAX_PCE_SIZE);
                                init_get_bits8(&gb, get_codecpar(stream)->extradata, get_codecpar(stream)->extradata_size);
                                skip_bits_long(&gb, off + 3);

                                put_bits(&pb, 3, 5); //ID_PCE
                                track.aacbuflen = AAC_HEADER_LENGTH + (avpriv_copy_pce_data(&pb, &gb) + 3) / 8;
                                flush_put_bits(&pb);
                            }
                            else {
                                track.aacbuflen = AAC_HEADER_LENGTH;
                                track.aacbuf = malloc(AAC_HEADER_LENGTH+1);
                                if (!track.aacbuf)
                                {
                                    ffmpeg_err("cannot allocate the AAC header\n");
                                    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                                    return cERR_CONTAINER_FFMPEG_NOMEM;
                                }
                            }

                            // https://wiki.multimedia.cx/index.php/ADTS
                            object_type -= 1; //ADTS - profile, the MPEG-4 Audio Object Type minus 1

                            track.aacbuf[0] = 0xFF;
                            track.aacbuf[1] = 0xF1;
                            //track.aacbuf[1] |=0x8;
                            track.aacbuf[2] = ((object_type & 0x03) << 6)  | (sample_index << 2) | ((chan_config >> 2) & 0x01);
                            track.aacbuf[3] = (chan_config & 0x03) << 6;
                            //track.aacbuf[3]|= 0x10;
                            track.aacbuf[4] = 0x00;
                            track.aacbuf[5] = 0x1F;
                            track.aacbuf[6] = 0xFC;

                            //printf("AAC_HEADER -> ");
                            //Hexdump(track.aacbuf,7);
                            track.have_aacheader = 1;
                        }
                        /*
                        else
                        {
                            ffmpeg_err("AV_CODEC_ID_AAC extradata not available\n");
                        }
                        */

                    }
#ifdef __sh__
                    else if(get_codecpar(stream)->codec_id == AV_CODEC_ID_WMAV1
                        || get_codecpar(stream)->codec_id == AV_CODEC_ID_WMAV2
                        || get_codecpar(stream)->codec_id == AV_CODEC_ID_WMAPRO
                        || get_codecpar(stream)->codec_id == AV_CODEC_ID_WMALOSSLESS) //if (get_codecpar(stream)->extradata_size > 0)
                    {
                        ffmpeg_printf(10,"Create WMA ExtraData\n");

                        // type_specific_data
                        uint16_t codec_id = 0;
                        switch(get_codecpar(stream)->codec_id)
                        {
                            //TODO: What code for lossless ?
                            case AV_CODEC_ID_WMALOSSLESS:
                                codec_id = 0x163; // WMA_LOSSLESS
                                break;
                            case AV_CODEC_ID_WMAPRO:
                                codec_id = 0x162; // WMA_VERSION_9_PRO
                                break;
                            case AV_CODEC_ID_WMAV2:
                                codec_id = 0x161; // WMA_VERSION_2_9
                                break;
                            case AV_CODEC_ID_WMAV1:
                            default:
                                codec_id = 0x160; // WMA_VERSION_1
                                break;
                        }

                        track.aacbuflen = 104 + get_codecpar(stream)->extradata_size;
                        track.aacbuf = malloc(track.aacbuflen);
                        if (!track.aacbuf)
                        {
                            ffmpeg_err("cannot allocate the AAC header\n");
                            releaseMutex(__FILE__, __FUNCTION__,__LINE__);
                            return cERR_CONTAINER_FFMPEG_NOMEM;
                        }
                        memset (track.aacbuf, 0, track.aacbuflen);

                        uint8_t ASF_Stream_Properties_Object[16] =
                        {0x91,0x07,0xDC,0xB7,0xB7,0xA9,0xCF,0x11,0x8E,0xE6,0x00,0xC0,0x0C,0x20,0x53,0x65};

                        memcpy(track.aacbuf + 0, ASF_Stream_Properties_Object, 16); // ASF_Stream_Properties_Object
                        memcpy(track.aacbuf + 16, &track.aacbuflen, 4); //FrameDateLength

                        uint32_t sizehi = 0;
                        memcpy(track.aacbuf + 20, &sizehi, 4); // sizehi (not used)

                        uint8_t ASF_Audio_Media[16] =
                        {0x40,0x9E,0x69,0xF8,0x4D,0x5B,0xCF,0x11,0xA8,0xFD,0x00,0x80,0x5F,0x5C,0x44,0x2B};

                        memcpy(track.aacbuf + 24, ASF_Audio_Media, 16); //ASF_Audio_Media

                        uint8_t ASF_Audio_Spread[16] =
                        {0x50,0xCD,0xC3,0xBF,0x8F,0x61,0xCF,0x11,0x8B,0xB2,0x00,0xAA,0x00,0xB4,0xE2,0x20};

                        memcpy(track.aacbuf + 40, ASF_Audio_Spread, 16); //ASF_Audio_Spread

                        memset(track.aacbuf + 56, 0, 4); // time_offset (not used)
                        memset(track.aacbuf + 60, 0, 4); // time_offset_hi (not used)

                        uint8_t type_specific_data_length = 18 + get_codecpar(stream)->extradata_size;
                        memcpy(track.aacbuf + 64, &type_specific_data_length, 4); //type_specific_data_length

                        uint8_t error_correction_data_length = 8;
                        memcpy(track.aacbuf + 68, &error_correction_data_length, 4); //error_correction_data_length

                        uint16_t flags = 1; // stream_number
                        memcpy(track.aacbuf + 72, &flags, 2); //flags

                        uint32_t reserved = 0;
                        memcpy(track.aacbuf + 74, &reserved, 4); // reserved

                        memcpy(track.aacbuf + 78, &codec_id, 2); //codec_id

                        uint16_t number_of_channels = get_codecpar(stream)->channels;
                        memcpy(track.aacbuf + 80, &number_of_channels, 2); //number_of_channels

                        uint32_t samples_per_second = get_codecpar(stream)->sample_rate;
                        ffmpeg_printf(1, "samples_per_second = %d\n", samples_per_second);
                        memcpy(track.aacbuf + 82, &samples_per_second, 4); //samples_per_second

                        uint32_t average_number_of_bytes_per_second = get_codecpar(stream)->bit_rate / 8;
                        ffmpeg_printf(1, "average_number_of_bytes_per_second = %d\n", average_number_of_bytes_per_second);
                        memcpy(track.aacbuf + 86, &average_number_of_bytes_per_second, 4); //average_number_of_bytes_per_second

                        uint16_t block_alignment = get_codecpar(stream)->block_align;
                        ffmpeg_printf(1, "block_alignment = %d\n", block_alignment);
                        memcpy(track.aacbuf + 90, &block_alignment, 2); //block_alignment

#if (LIBAVFORMAT_VERSION_MAJOR > 57) || ((LIBAVFORMAT_VERSION_MAJOR == 57) && (LIBAVFORMAT_VERSION_MINOR > 32))
                        enum AVSampleFormat sample_fmt = get_codecpar(stream)->format;
#else
                        enum AVSampleFormat sample_fmt = get_codecpar(stream)->sample_fmt;
#endif
                        uint16_t bits_per_sample = sample_fmt>=0 ? (sample_fmt+1)*8 : 8;
                        ffmpeg_printf(1, "bits_per_sample = %d (%d)\n", bits_per_sample, sample_fmt);
                        memcpy(track.aacbuf + 92, &bits_per_sample, 2); //bits_per_sample

                        memcpy(track.aacbuf + 94, &get_codecpar(stream)->extradata_size, 2); //bits_per_sample

                        memcpy(track.aacbuf + 96, get_codecpar(stream)->extradata, get_codecpar(stream)->extradata_size);

                        ffmpeg_printf(1, "aacbuf:\n");
                        track.have_aacheader = 1;
                    }
#endif
                    if (context->manager->audio)
                    {
                        ffmpeg_printf(1, "cAVIdx[%u]: MANAGER_ADD track AUDIO\n", cAVIdx);
                        if (context->manager->audio->Command(context, MANAGER_ADD, &track) < 0)
                        {
                            /* konfetti: fixme: is this a reason to return with error? */
                            ffmpeg_err("failed to add track %d\n", n);
                            /* the manager has not taken the codec header (more
                             * than TRACKWRAP tracks, or no memory for its list) */
                            free(track.aacbuf);
                            track.aacbuf = NULL;
                        }
                    }
                }
                else //encoding != NULL
                {
                    ffmpeg_err("codec type audio but codec unknown %d\n", get_codecpar(stream)->codec_id);
                }
                break;
            case AVMEDIA_TYPE_SUBTITLE:
            {
                if (get_codecpar(stream)->codec_id != AV_CODEC_ID_SSA &&
#if LIBAVCODEC_VERSION_INT >= AV_VERSION_INT(55, 3, 100)
                    get_codecpar(stream)->codec_id != AV_CODEC_ID_ASS &&
#endif
                    get_codecpar(stream)->codec_id != AV_CODEC_ID_SUBRIP &&
                    get_codecpar(stream)->codec_id != AV_CODEC_ID_TEXT &&
                    get_codecpar(stream)->codec_id != AV_CODEC_ID_SRT &&
                    get_codecpar(stream)->codec_id != AV_CODEC_ID_WEBVTT &&
                    get_codecpar(stream)->codec_id != AV_CODEC_ID_MOV_TEXT &&
#ifdef HAVE_CLOSED_CAPTIONS
                    (get_codecpar(stream)->codec_id != AV_CODEC_ID_EIA_608 || !cc_decoder_available()) &&
#endif
                    ((get_codecpar(stream)->codec_id != AV_CODEC_ID_HDMV_PGS_SUBTITLE &&
                      get_codecpar(stream)->codec_id != AV_CODEC_ID_DVB_SUBTITLE &&
                      get_codecpar(stream)->codec_id != AV_CODEC_ID_XSUB) ||
                     !GetGraphicSubPath() || !GetGraphicSubPath()[0]))
                {
                    ffmpeg_printf(10, "subtitle with not supported codec codec_id[%u]\n", (uint32_t)get_codecpar(stream)->codec_id);
                }
                else if (context->manager->subtitle)
                {
                    AVDictionaryEntry *lang = NULL;
                    memset(&track, 0, sizeof(track));
                    track.AVIdx = cAVIdx;
                    track.is_forced = subtitle_is_forced(stream);

                    ffmpeg_printf(10, "CODEC_TYPE_SUBTITLE %d\n", get_codecpar(stream)->codec_type);

                    lang = av_dict_get(stream->metadata, "language", NULL, 0);
                    track.Name = lang ? lang->value : "und";
                    ffmpeg_printf(10, "Language %s\n", track.Name);
                    track.Title = stream_title(avContext, stream);

                    track.Encoding       = encoding;
                    track.stream         = stream;
                    track.Id             = stream_track_id(avContext, stream);
                    track.duration       = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);

                    if(stream->duration == AV_NOPTS_VALUE)
                    {
                        ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
                        track.duration = context_duration_ms(avContext);
                    }

                    ffmpeg_printf(1, "subtitle codec %d\n", get_codecpar(stream)->codec_id);
                    ffmpeg_printf(1, "subtitle width %d\n", get_codecpar(stream)->width);
                    ffmpeg_printf(1, "subtitle height %d\n", get_codecpar(stream)->height);
                    ffmpeg_printf(1, "subtitle stream %p\n", stream);

                    ffmpeg_printf(10, "FOUND SUBTITLE %s\n", track.Name);

                    if (context->manager->subtitle->Command(context, MANAGER_ADD, &track) < 0)
                    {
                        ffmpeg_err("failed to add subtitle track %d\n", n);
                    }
                }
                break;
            }
            case AVMEDIA_TYPE_UNKNOWN:
            case AVMEDIA_TYPE_DATA:
            case AVMEDIA_TYPE_ATTACHMENT:
            case AVMEDIA_TYPE_NB:
            default:
                /* not discarded while FFmpeg may still find its codec, see
                 * unprobed_stream_ended() */
                if (get_codecpar(stream)->codec_id == AV_CODEC_ID_NONE)
                {
                    ffmpeg_printf(10, "stream %d: codec not known yet, left open for probing\n", stream->index);
                    break;
                }
                stream->discard = AVDISCARD_ALL;
                ffmpeg_err("not handled or unknown codec_type %d\n", get_codecpar(stream)->codec_type);
             break;
            }
        } /* for */

    }
#ifdef HAVE_CLOSED_CAPTIONS
    cc_add_track(context);
#endif

    if (context->manager->audio)
    {
        Track_t *Tracks = NULL;
        int32_t TrackCount = 0;
        int32_t selTrackIdx = -1;

        context->manager->audio->Command(context, MANAGER_REF_LIST, &Tracks);
        context->manager->audio->Command(context, MANAGER_REF_LIST_SIZE, &TrackCount);
        if (Tracks && TrackCount)
        {
            int32_t i;
            for (i=0; i < TrackCount; ++i)
            {
                if (Tracks[i].pending || Tracks[i].Id < 0)
                    continue;

                if (selTrackIdx == -1 ||
                    (is_hls_input(avContextTab[Tracks[i].AVIdx]) &&
                     is_description_track((AVStream *)Tracks[selTrackIdx].stream) &&
                     !is_description_track((AVStream *)Tracks[i].stream)))
                    selTrackIdx = i;

                /* The HLS demuxer adds the streams of renditions with a URI
                 * before those of the variant, so a DEFAULT=YES rendition
                 * muxed into the variant is never the first track. */
                if (!currAudioTrack && is_hls_input(avContextTab[Tracks[i].AVIdx]) &&
                    (((AVStream *)Tracks[i].stream)->disposition & AV_DISPOSITION_DEFAULT) &&
                    !is_description_track((AVStream *)Tracks[i].stream))
                {
                    selTrackIdx = i;
                    break;
                }

                if (currAudioTrack && currAudioTrack->Id == Tracks[i].Id)
                {
                    selTrackIdx = i;
                    break;
                }
            }

            if (!currAudioTrack)
            {
                selTrackIdx = select_dash_audio(Tracks, TrackCount, selTrackIdx);
                /* the one that is open already */
                for (i = 0; dashStartAudio && i < TrackCount; ++i)
                    if (!Tracks[i].pending && Tracks[i].Id >= 0 && Tracks[i].stream == dashStartAudio)
                        selTrackIdx = i;
            }

            if (selTrackIdx > -1)
            {
                ((AVStream*)Tracks[selTrackIdx].stream)->discard = AVDISCARD_DEFAULT;
                if (!currAudioTrack || currAudioTrack->Id != Tracks[selTrackIdx].Id )
                {
                    context->manager->audio->Command(context, MANAGER_SET, &Tracks[selTrackIdx].Id);
                }
            }
        }
    }

    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_play(Context_t *context)
{
    int32_t error = 0;
    int32_t ret = 0;
    pthread_attr_t attr;

    ffmpeg_printf(10, "\n");

    if ( context && context->playback && context->playback->isPlaying )
    {
        ffmpeg_printf(10, "is Playing\n");
    }
    else
    {
        ffmpeg_printf(10, "is NOT Playing\n");
    }

    if (PlayThreadRunning() == 0)
    {
        pthread_attr_init(&attr);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

        /* before the thread exists: it clears the flag when it ends */
        PlayThreadSetRunning(1);
        if((error = Ext3ThreadCreate(&PlayThread, &attr, (void *)&FFMPEGThread, context)) != 0)
        {
            ffmpeg_printf(10, "Error creating thread, error:%d:%s\n", error,strerror(error));

            PlayThreadSetRunning(0);
            ret = cERR_CONTAINER_FFMPEG_ERR;
        }
        else
        {
            ffmpeg_printf(10, "Created thread\n");
        }
    }
    else
    {
        ffmpeg_printf(10, "A thread already exists!\n");
        ret = cERR_CONTAINER_FFMPEG_ERR;
    }

    ffmpeg_printf(10, "exiting with value %d\n", ret);
    return ret;
}

static int32_t container_ffmpeg_stop(Context_t *context)
{
    int32_t ret = cERR_CONTAINER_FFMPEG_NO_ERROR;
    int32_t wait_time = 200; // Allow up to one second for the worker to stop.

    ffmpeg_printf(10, "\n");

    if (!isContainerRunning)
    {
        ffmpeg_err("Container not running\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }

    if (context->playback)
    {
        context->playback->isPlaying = 0;
    }

    while (PlayThreadRunning() != 0)
    {
        --wait_time;
        if (wait_time <= 0)
        {
            break;
        }
        ffmpeg_printf(10, "Waiting for ffmpeg thread to terminate itself, will try another %d times\n", wait_time);
        usleep(5000);
    }

    Ext3StopLog("play thread wait over");
    if (wait_time == 0)
    {
        /* force close */
        ffmpeg_err( "Timeout waiting for thread!\n");
        ret = cERR_CONTAINER_FFMPEG_ERR;
        /* to speed up close - we are in separate process for the moment this process will
         * be closed and whole resources will be free by the system
         */
        return ret;
    }

    PlayThreadSetRunning(0);
    terminating = 1;

    getMutex_wr(__FILE__, __FUNCTION__,__LINE__);

    pcm_export_close(&pcmExport);
    free_all_stored_avcodec_context();

    uint32_t i = 0;
    for(i=0; i<IPTV_AV_CONTEXT_MAX_NUM; i+=1)
    {
        if(NULL != avContextTab[i])
        {
            if(0 != use_custom_io[i])
            {
                /*
                 * Free custom IO independently to avoid segfault/bus error
                 * avformat_close_input do not expect custom io, so it try
                 * to release incorrectly
                 */
                container_ffmpeg_free_custom_io(i, &(avContextTab[i]->pb));
            }
            avformat_close_input(&avContextTab[i]);
            avContextTab[i] = NULL;
        }
        else
        {
            break;
        }
    }

    Ext3StopLog("avformat closed");
    if(g_avio_opts != NULL)
    {
        av_dict_free(&g_avio_opts);
    }

    isContainerRunning = 0;
    chapters_free();
    context->playback->isDash = 0;
    dashAudioResetPending = 0;
    avformat_network_deinit();
    ffmpeg_buf_free();

    releaseMutex(__FILE__, __FUNCTION__,__LINE__);

    ffmpeg_printf(10, "ret %d\n", ret);
    return ret;
}

static int32_t container_ffmpeg_seek_bytes(off_t pos)
{
    int32_t flag = AVSEEK_FLAG_BYTE;
    off_t current_pos = avio_tell(avContextTab[0]->pb);

    ffmpeg_printf(20, "seeking to position %"PRId64" (bytes)\n", pos);

    if (current_pos > pos)
    {
        flag |= AVSEEK_FLAG_BACKWARD;
    }

    if (avformat_seek_file(avContextTab[0], -1, INT64_MIN, pos, INT64_MAX, flag) < 0)
    {
        ffmpeg_err( "Error seeking\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }

    ffmpeg_printf(30, "current_pos after seek %"PRId64"\n", avio_tell(avContextTab[0]->pb));

    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

#ifdef HAVE_KEYFRAME_TRICK
/* Start, change or end the trick play: *arg is the speed, 0 ends it and
 * returns the stream PTS of the last keyframe to go on from. */
static int32_t container_ffmpeg_trick(Context_t *context, int64_t *arg)
{
    int32_t speed = (int32_t)*arg;
    unsigned long long screen = 0;
    Track_t *videoTrack = NULL;
    struct timespec ts;

    if (speed)
    {
        context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack);
        /* the MPEG-4 part 2 and FLV converters write frames of their own */
        if (!videoTrack || videoTrack->AVIdx != 0 || !videoTrack->stream ||
            get_codecpar(videoTrack->stream)->codec_id == AV_CODEC_ID_MPEG4 ||
            get_codecpar(videoTrack->stream)->codec_id == AV_CODEC_ID_FLV1)
        {
            ffmpeg_err("trick: no video track it can wind\n");
            return cERR_CONTAINER_FFMPEG_ERR;
        }
        /* a live input has no keyframes ahead or behind to seek to */
        if (!trickSpeed && (context->playback->isTSLiveMode || !avContextTab[0] ||
                            avContextTab[0]->duration == AV_NOPTS_VALUE || avContextTab[0]->duration <= 0))
        {
            ffmpeg_err("trick: an input without a length is not wound\n");
            return cERR_CONTAINER_FFMPEG_ERR;
        }
        /* a server that sends data from before the range: see trick_landing() */
        if (trickUnwindable)
        {
            ffmpeg_err("trick: the server of this input does not send the ranges asked for, it is not wound\n");
            return cERR_CONTAINER_FFMPEG_ERR;
        }
        if (context->output->Command(context, OUTPUT_PTS, &screen) < 0 || !screen)
        {
            if (!trickSpeed)
            {
                ffmpeg_err("trick: no picture on screen yet\n");
                return cERR_CONTAINER_FFMPEG_ERR;
            }
            screen = (unsigned long long)trickOutPts;
        }
    }
    else if (trickSpeed)
    {
        /* the end: the keyframe on screen, which can be a step behind the
         * last one read */
        context->output->Command(context, OUTPUT_PTS, &screen);
    }

    __atomic_add_fetch(&trickCmdWaiting, 1, __ATOMIC_SEQ_CST);
    getMutex_wr(__FILE__, __FUNCTION__,__LINE__);
    __atomic_sub_fetch(&trickCmdWaiting, 1, __ATOMIC_SEQ_CST);
    clock_gettime(CLOCK_MONOTONIC, &ts);
    if (speed)
    {
        int64_t out = (int64_t)(screen & 0x1FFFFFFFFULL);
        int64_t pos = -1;

        if (trickSpeed)
        {
            /* a new speed goes on from the keyframe on screen, not from the
             * ones written after it for the old speed: they are cleared */
            trickAnchorPts = trickKeyPts = trick_shown_key(out, &pos, &trickKeyPosPts);
        }
        else
        {
            trickAnchorPts = trickKeyPts = out;
            /* the bytes go from the keyframe read before the picture */
            trickKeyPosPts = INVALID_PTS_VALUE;
            pos = read_key_find(out, &trickKeyPosPts);
            trickHttp = trick_http_input(avContextTab[0]);
            /* MPEG-TS/PS over http by bytes from the first step on */
            trickUseBytes = trickHttp && trick_bytes_ok(avContextTab[0]);
        }
        trickBasePts = trickOutPts = out;
        trickKeyPos = pos;
        trick_shown_reset(trickAnchorPts, pos, trickKeyPosPts);
        /* what is queued plays in real time, or at the old speed */
        context->output->Command(context, OUTPUT_CLEAR, NULL);
        trickSpeed = speed;
        trickStartNs = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
        trickDueNs = 0;
        trickMiss = 0;
        trickMissRun = 0;
        trickFirst = true;
        trickStep = true;
        trickSought = false;
        trickCheckUs = AV_NOPTS_VALUE;
        trickHold = false;
    }
    else
    {
        *arg = trickSpeed ? trick_shown_key((int64_t)(screen & 0x1FFFFFFFFULL), NULL, NULL) : INVALID_PTS_VALUE;
        trickSpeed = 0;
        trickStep = false;
        trickSought = false;
        trickCheckUs = AV_NOPTS_VALUE;
        /* the seek to the picture on screen comes next */
        trickHold = *arg != INVALID_PTS_VALUE;
        trickHoldNs = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec + 2000000000LL;
    }
    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    ffmpeg_printf(10, "trick: speed %d from %"PRId64" (screen %llu)\n", speed,
                  speed ? trickAnchorPts : *arg, screen);
    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

/* The stream PTS of the picture of the trick play on screen: the keyframe
 * written last before the output PTS *pts, the last one written once the
 * winding stands (the end or the start). */
static int32_t container_ffmpeg_trick_pts(int64_t *pts)
{
    if (!trickSpeed)
    {
        return cERR_CONTAINER_FFMPEG_ERR;
    }
    int64_t key = trick_shown_key(*pts & 0x1FFFFFFFFLL, NULL, NULL);
    *pts = key < 0 ? 0 : key;
    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}
#endif

static int32_t container_ffmpeg_seek_us(Context_t *context, int64_t offset_us, uint8_t absolute, bool after);

static int32_t container_ffmpeg_seek(Context_t *context, int64_t sec, uint8_t absolute)
{
    if (sec > INT64_MAX / AV_TIME_BASE || sec < INT64_MIN / AV_TIME_BASE)
    {
        ffmpeg_err("seek target is out of range\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }
    return container_ffmpeg_seek_us(context, sec * AV_TIME_BASE, absolute, false);
}

/* An absolute seek to a target in ms (gf123.456). after: on the first
 * keyframe at or after the target instead of the one before it (ga). */
static int32_t container_ffmpeg_seek_ms(Context_t *context, int64_t ms, bool after)
{
    if (ms > INT64_MAX / 1000 || ms < INT64_MIN / 1000)
    {
        ffmpeg_err("seek target is out of range\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }
    return container_ffmpeg_seek_us(context, ms * 1000, 1, after);
}

static int32_t container_ffmpeg_seek_us(Context_t *context, int64_t offset_us, uint8_t absolute, bool after)
{
    int zero_seek = !absolute && offset_us == 0;
    int64_t target_us;
    Track_t *videoTrack = NULL;
    Track_t *audioTrack = NULL;
    int64_t from_pts = INVALID_PTS_VALUE;
    int64_t read_us = -1;

    target_us = offset_us;
    /* The playback layer holds isSeeking until the output has been reset. */
#ifdef HAVE_KEYFRAME_TRICK
    __atomic_add_fetch(&trickCmdWaiting, 1, __ATOMIC_SEQ_CST);
#endif
    getMutex_wr(__FILE__, __FUNCTION__,__LINE__);
#ifdef HAVE_KEYFRAME_TRICK
    __atomic_sub_fetch(&trickCmdWaiting, 1, __ATOMIC_SEQ_CST);
#endif
    /* An input that cannot seek (http without ranges, a pipe) only goes
     * forward, by reading: the seek of the play thread fails for a target
     * before the read position, after the output has been cleared, and the
     * playback jumps ahead. Such a seek is refused here. The 0 s seek of a
     * track switch stays as it is. */
    if (!zero_seek && avContextTab[0] && avContextTab[0]->pb && !use_custom_io[0] &&
        !(avContextTab[0]->pb->seekable & AVIO_SEEKABLE_NORMAL) &&
        !is_hls_input(avContextTab[0]) && !context->playback->isDash)
    {
        read_us = av_rescale(latest_pts_read(), AV_TIME_BASE, 90000);
    }
    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    if (!absolute)
    {
        ffmpeg_printf(10, "seeking %"PRId64" us\n", offset_us);

        int64_t length = 0;

        context->playback->Command(context, PLAYBACK_LENGTH, (void*)&length);

        int64_t currPts = -1;
        int ret = context->playback->Command(context, PLAYBACK_PTS, &currPts);
        if (ret != 0 || currPts < 0 || currPts == INVALID_PTS_VALUE)
        {
            ffmpeg_err("fail to get current PTS\n");
            return cERR_CONTAINER_FFMPEG_ERR;
        }
        int64_t cur_sec = currPts / 90000;

//        ffmpeg_err("cur_sec = %lld\n", (long long) cur_sec);
//        ffmpeg_err("length = %lld\n", (long long) length);

        /*
         * - 0s relative seek is used when switching subtitle or audio tracks to properly flush/reload queues
         * - in some types of live streams this can result in hang or seek behind the end of the stream
         * - try to detect such streams - mostly they have incorrect (negative) length or current position is behind the end
         * - in these cases just ignore seek command
         */

        if (zero_seek && cur_sec > length)
        {
            ffmpeg_err("sec = 0 ignoring\n");
            return cERR_CONTAINER_FFMPEG_ERR;
        }

        target_us = av_sat_add64(target_us,
            av_rescale_q(currPts, (AVRational){1, 90000}, AV_TIME_BASE_Q));
        from_pts = currPts;
    }

    ffmpeg_printf(10, "goto %"PRId64" us\n", target_us);
    if (target_us < 0)
        target_us = 0;
    if (read_us >= 0 && target_us < read_us)
    {
        ffmpeg_err("the input cannot seek back to %"PRId64" us, read up to %"PRId64" us\n", target_us, read_us);
        return cERR_CONTAINER_FFMPEG_ERR;
    }

    context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack);
    context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack);

    if (videoTrack == NULL && audioTrack == NULL)
    {
        ffmpeg_err( "no track available to seek\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }

    if (!context->playback || !context->playback->isPlaying)
    {
        return cERR_CONTAINER_FFMPEG_NO_ERROR;
    }

    getSeekMutex();
    g_zero_seek = zero_seek;
    g_seek_target_seconds = target_us;
    g_seek_from_pts = from_pts;
    g_seek_offset_us = offset_us;
    g_seek_after = after;
    g_do_seek_target_seconds = true;
    g_stamp = context->playback->stamp;
    releaseSeekMutex();

    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_get_length(Context_t *context, int64_t *length)
{
    ffmpeg_printf(50, "\n");
    Track_t * videoTrack = NULL;
    Track_t * audioTrack = NULL;
    Track_t * current = NULL;

    if (length == NULL)
    {
        ffmpeg_err( "null pointer passed\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }

    context->container->selectedContainer->Command(context, CONTAINER_UPDATE_DURATION, NULL);
    context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack);
    context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack);

    if (videoTrack != NULL)
    {
        current = videoTrack;
    }
    else if (audioTrack != NULL)
    {
        current = audioTrack;
    }

    *length = 0;

    if (current != NULL)
    {
        if (current->duration <= 0)
        {
            return cERR_CONTAINER_FFMPEG_NO_ERROR;
        }
        else
        {
            *length = current->duration / 1000;
        }
    }
    else
    {
        if (avContextTab[0] != NULL)
        {
            *length = context_duration_ms(avContextTab[0]) / 1000;
        }
        else
        {
           ffmpeg_err( "no Track not context ->no problem :D\n");
           return cERR_CONTAINER_FFMPEG_ERR;
        }
    }

    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

/* 1: a file or VOD stream can switch to the track without a seek */
static int audio_switch_by_replay(Context_t *context, int32_t id)
{
    unsigned long long int position = 0;
    int covered = 0;
    /* with the read at its end nothing would take the backlog */
    if (!context->manager->audio || !audio_backlog_usable(context) ||
        container_ffmpeg_read_at_end() ||
        access("/tmp/ffplayer_no_audio_replay", F_OK) == 0)
        return 0;
    if (context->output->Command(context, OUTPUT_PTS, &position) < 0)
        position = 0;
    getMutex_wr(__FILE__, __FUNCTION__,__LINE__);
    if (!position)
        position = audio_position_estimate();
    if (position)
    {
        Track_t *Tracks = NULL;
        int32_t TrackCount = 0, i;
        context->manager->audio->Command(context, MANAGER_REF_LIST, &Tracks);
        context->manager->audio->Command(context, MANAGER_REF_LIST_SIZE, &TrackCount);
        for (i = 0; Tracks && i < TrackCount; ++i)
        {
            if (Tracks[i].Id == id && Tracks[i].AVIdx == 0)
                covered = audio_backlog_covers(((AVStream*)Tracks[i].stream)->index, (int64_t)position);
        }
    }
    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    return covered;
}

static int32_t container_ffmpeg_switch_audio(Context_t *context, int32_t *arg)
{
    int64_t sec = 0;
    int32_t ret;
    bool seeked = false;
    ffmpeg_printf(10, "track %d\n", *arg);
    if (context->manager->audio)
    {
        /* a track whose KID has no key (dropped) is not switched to */
        Track_t *Tracks = NULL;
        int32_t TrackCount = 0, i, dropped = 0;
        getMutex_wr(__FILE__, __FUNCTION__,__LINE__);
        context->manager->audio->Command(context, MANAGER_REF_LIST, &Tracks);
        context->manager->audio->Command(context, MANAGER_REF_LIST_SIZE, &TrackCount);
        for (i = 0; Tracks && i < TrackCount; ++i)
        {
            if (Tracks[i].Id == *arg && drm_audio_stream_dropped((const AVStream *)Tracks[i].stream))
            {
                dropped = 1;
            }
        }
        releaseMutex(__FILE__, __FUNCTION__,__LINE__);
        if (dropped)
        {
            ffmpeg_err("audio track %d has no key, not switched to\n", *arg);
            return cERR_CONTAINER_FFMPEG_ERR;
        }
    }
    /* PLAYBACK_SEEK is refused while paused or in trick play. The switch then
     * takes effect at the read position, as it does on streams without duration.
     * Static DASH seeks as well: the demuxer starts the new representation at
     * its read position, ahead of the playback by all that has been read ahead,
     * and without the seek the reset of the A/V buffers jumps there. */
    if ((!avContextTab[0] || use_custom_io[0] || avContextTab[0]->duration > 0) &&
        !context->playback->isPaused && !context->playback->isForwarding &&
        !context->playback->BackWard && !context->playback->SlowMotion &&
        !audio_switch_by_replay(context, *arg))
    {
        ret = context->playback->Command(context, PLAYBACK_SEEK, &sec);
        /* DASH switched without a seek before: it still can */
        if (ret != 0 && !context->playback->isDash)
            return ret;
        seeked = ret == 0;
    }
    /* asked before the output switch, which stops the audio decoder */
    unsigned long long int position = 0;
    int estimated = 0;
    /* on the box: this file turns the replay off, to compare */
    const int replayWanted = !seeked && !context->playback->isPaused && audio_backlog_usable(context) &&
        !context->playback->isForwarding && !context->playback->BackWard &&
        !context->playback->SlowMotion &&
        access("/tmp/ffplayer_no_audio_replay", F_OK) != 0;
    if (replayWanted && context->output->Command(context, OUTPUT_PTS, &position) < 0)
        position = 0;
    getMutex_wr(__FILE__, __FUNCTION__,__LINE__);
    if (replayWanted && !position)
    {
        position = audio_position_estimate();
        estimated = position != 0;
    }
    /* diagnostics: what the switch has to replay from */
    audioBacklogNext = audioBacklogEnd = audioBacklogHead;
    if (context->manager->audio)
    {
        Track_t *Tracks = NULL;
        int32_t TrackCount = 0;

        context->manager->audio->Command(context, MANAGER_REF_LIST, &Tracks);
        context->manager->audio->Command(context, MANAGER_REF_LIST_SIZE, &TrackCount);
        if (Tracks && TrackCount)
        {
            int32_t i;
            for (i=0; i < TrackCount; ++i)
            {
                // do not discard any stream from second context
                if (Tracks[i].AVIdx == 0) {
                    ((AVStream*)Tracks[i].stream)->discard = Tracks[i].Id == *arg ? AVDISCARD_DEFAULT : AVDISCARD_ALL;
                    if (position && Tracks[i].Id == *arg)
                        audio_backlog_replay(((AVStream*)Tracks[i].stream)->index, (int64_t)position);
                }
            }
        }
    }
    {
        uint32_t i = audioBacklogHead > AUDIO_BACKLOG_PACKETS ? audioBacklogHead - AUDIO_BACKLOG_PACKETS : 0;
        uint32_t stored = 0;
        int64_t first = INVALID_PTS_VALUE, last = INVALID_PTS_VALUE;
        for (; position && i != audioBacklogHead; i++)
        {
            const AudioBacklog_t *entry = &audioBacklog[i % AUDIO_BACKLOG_PACKETS];
            if (entry->packet && entry->packet->stream_index == audioBacklogStream &&
                entry->pts != INVALID_PTS_VALUE)
            {
                if (first == INVALID_PTS_VALUE)
                    first = entry->pts;
                last = entry->pts;
                stored++;
            }
        }
        ffmpeg_err("audio switch: usable %d seeked %d duration %"PRId64" position %llu%s, stored %u (from %"PRId64" to %"PRId64" ms), replay %u\n",
            audio_backlog_usable(context), seeked,
            avContextTab[0] ? avContextTab[0]->duration : 0, position,
            estimated ? " (estimated)" : "", stored,
            stored ? pts_clock_difference(first, position) / 90 : 0,
            stored ? pts_clock_difference(last, position) / 90 : 0,
            audioBacklogEnd - audioBacklogNext);
    }
    audioCheckUntilUs = audioBacklogNext != audioBacklogEnd ? av_gettime_relative() + AUDIO_CHECK_US : 0;
    {
        /* TrueHD through bcm_ao.c: the DVB audio decoder, whose clock is watched,
         * does not play it */
        Track_t *selected = NULL;
        if (context->manager->audio)
            context->manager->audio->Command(context, MANAGER_GET_TRACK, &selected);
        if (selected && selected->Encoding && !strcmp(selected->Encoding, BCM_AO_TRUEHD))
            audioCheckUntilUs = 0;
    }
    audioCheckAheadUs = 0;
    audioCheckTries = 0;
    /* the seek resets all of this and more */
    if (context->playback->isDash && !seeked)
        dashAudioResetPending = 1;
    releaseMutex(__FILE__, __FUNCTION__,__LINE__);

    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t container_ffmpeg_switch_subtitle(Context_t *context, int32_t *arg)
{
    ffmpeg_printf(10, "track %d\n", *arg);
    getMutex_wr(__FILE__, __FUNCTION__,__LINE__);
    if (context->manager->subtitle)
    {
        Track_t *selected = NULL;
        int i;
        context->manager->subtitle->Command(context, MANAGER_GET_TRACK, &selected);
        for (i = 0; i < IPTV_AV_CONTEXT_MAX_NUM; i++)
            if (avContextTab[i])
                select_subtitle_stream(avContextTab[i],
                    selected && selected->AVIdx == i ? selected->Id : -1);
    }
    releaseMutex(__FILE__, __FUNCTION__,__LINE__);

    /* subtitles off: nothing has to be read again, a seek would only
     * clear the audio and video buffers */
    if (*arg < 0)
        return cERR_CONTAINER_FFMPEG_NO_ERROR;

    /* This is made to flush inside the buffer because
     * subtitles frame was already read and ignored
     * we seek to force ffmpeg to read once again the same data
     * but now we will not ignore subtitle frame
     */
    int64_t sec = 0;
    context->playback->Command(context, PLAYBACK_SEEK, (void*)&sec);
    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

/* konfetti comment: I dont like the mechanism of overwriting
 * the pointer in infostring. This lead in most cases to
 * user errors, like it is in the current version (libeplayer2 <-->e2->servicemp3.cpp)
 * From e2 there is passed a tag=strdup here and we overwrite this
 * strdupped tag. This lead to dangling pointers which are never freed!
 * I do not free the string here because this is the wrong way. The mechanism
 * should be changed, or e2 should pass it in a different way...
 */
static int32_t container_ffmpeg_get_info(Context_t* context, char ** infoString)
{
    Track_t *videoTrack = NULL;
    Track_t *audioTrack = NULL;
    char     *meta = NULL;

    ffmpeg_printf(20, ">\n");

    if (avContextTab[0] != NULL)
    {
        if ((infoString == NULL) || (*infoString == NULL))
        {
            ffmpeg_err("infostring NULL\n");
            return cERR_CONTAINER_FFMPEG_ERR;
        }

        ffmpeg_printf(20, "%s\n", *infoString);

        context->manager->video->Command(context, MANAGER_GET_TRACK, &videoTrack);
        context->manager->audio->Command(context, MANAGER_GET_TRACK, &audioTrack);

        if ((meta = searchMeta(avContextTab[0]->metadata, *infoString)) == NULL)
        {
            if (audioTrack != NULL)
            {
                AVStream* stream = audioTrack->stream;
                meta = searchMeta(stream->metadata, *infoString);
            }

            if ((meta == NULL) && (videoTrack != NULL))
            {
                AVStream* stream = videoTrack->stream;
                meta = searchMeta(stream->metadata, *infoString);
            }
        }

        if (meta != NULL)
        {
            *infoString = strdup(meta);
        }
        else
        {
            ffmpeg_printf(1, "no metadata found for \"%s\"\n", *infoString);
            *infoString = strdup("not found");
        }
    }
    else
    {
        ffmpeg_err("avContext NULL\n");
        return cERR_CONTAINER_FFMPEG_ERR;
    }

    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}


static int32_t container_ffmpeg_update_duration(Context_t *context)
{
    if (terminating)
    {
        return cERR_CONTAINER_FFMPEG_NO_ERROR;
    }

    getMutex(__FILE__, __FUNCTION__,__LINE__);
    ffmpeg_printf(10, "Updating durations\n");

    uint32_t cAVIdx = 0;
    for(cAVIdx=0; cAVIdx<IPTV_AV_CONTEXT_MAX_NUM; cAVIdx+=1)
    {
        if(NULL == avContextTab[cAVIdx])
        {
            break;
        }

        ffmpeg_printf(10, "Updating duration for context #%u\n", cAVIdx);
        AVFormatContext *avContext = avContextTab[cAVIdx];

        int32_t n;

        for (n = 0; n < avContext->nb_streams; n++)
        {
            ffmpeg_printf(10, "Updating duration for stream #%d\n", n);
            Track_t *track = NULL;
            AVStream *stream = avContext->streams[n];

            /* some values in track are unset and therefore copyTrack segfaults.
             * so set it by default to NULL!
             */

            switch (get_codecpar(stream)->codec_type)
            {
                case AVMEDIA_TYPE_VIDEO:
                {
                    ffmpeg_printf(10, "Requesting video track\n");
                    context->manager->video->Command(context, MANAGER_GET_TRACK, &track);

                    if( track && track->stream == stream )
                    {
                        ffmpeg_printf(10, "Old duration: %"PRId64"\n", track->duration);

                        track->duration = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);
                        if(stream->duration == AV_NOPTS_VALUE || 0 == strncmp(avContext->iformat->name, "dash", 4))
                        {
                            ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
                            track->duration = context_duration_ms(avContext);
                        }

                        ffmpeg_printf(10, "New duration: %"PRId64"\n", track->duration);
                    }
                    else
                    {
                        ffmpeg_printf(10, "Video track not found\n");
                    }
                }
                break;

                case AVMEDIA_TYPE_AUDIO:
                {
                    context->manager->audio->Command(context, MANAGER_GET_TRACK, &track);

                    if( track && track->stream == stream )
                    {
                        ffmpeg_printf(10, "Old duration: %"PRId64"\n", track->duration);

                        track->duration = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);

                        if(stream->duration == AV_NOPTS_VALUE)
                        {
                            ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
                            track->duration = context_duration_ms(avContext);
                        }

                        ffmpeg_printf(10, "New duration: %"PRId64"\n", track->duration);
                    }
                    else
                    {
                        ffmpeg_printf(10, "Audio track not found\n");
                    }
                }
                break;

                case AVMEDIA_TYPE_SUBTITLE:
                {
                    context->manager->subtitle->Command(context, MANAGER_GET_TRACK, &track);
                    if( track && track->stream == stream )
                    {
                        ffmpeg_printf(10, "Old duration: %"PRId64"\n", track->duration);

                        track->duration = (int64_t)av_rescale(stream->duration, (int64_t)stream->time_base.num * 1000, stream->time_base.den);

                        if(stream->duration == AV_NOPTS_VALUE)
                        {
                            ffmpeg_printf(10, "Stream has no duration so we take the duration from context\n");
                            track->duration = context_duration_ms(avContext);
                        }

                        ffmpeg_printf(10, "New duration: %"PRId64"\n", track->duration);
                    }
                    else
                    {
                        ffmpeg_printf(10, "Subtitle track not found\n");
                    }

                    break;
                }
            }
        } /* for */
    }

    releaseMutex(__FILE__, __FUNCTION__,__LINE__);
    return cERR_CONTAINER_FFMPEG_NO_ERROR;
}

static int32_t Command(void  *_context, ContainerCmd_t command, void *argument)
{
    Context_t  *context = (Context_t*) _context;
    int ret = cERR_CONTAINER_FFMPEG_NO_ERROR;

    ffmpeg_printf(50, "Command %d\n", command);

    if(command != CONTAINER_SET_BUFFER_SEEK_TIME &&
       command != CONTAINER_SET_BUFFER_SIZE &&
       command != CONTAINER_GET_BUFFER_SIZE &&
       command != CONTAINER_GET_BUFFER_STATUS &&
       command != CONTAINER_STOP_BUFFER &&
       command != CONTAINER_INIT && !avContextTab[0])
    {
        return cERR_CONTAINER_FFMPEG_ERR;
    }


    switch(command)
    {
    case CONTAINER_INIT:
    {
        PlayFiles_t *playFilesNames = (PlayFiles_t *)argument;
        ret = container_ffmpeg_init(context, playFilesNames);
        break;
    }
    case CONTAINER_PLAY:
    {
        ret = container_ffmpeg_play(context);
        break;
    }
    case CONTAINER_STOP:
    {
        ret = container_ffmpeg_stop(context);
        break;
    }
    case CONTAINER_SEEK:
    {
        ret = container_ffmpeg_seek(context, (int64_t)*((int64_t*)argument), 0);
        break;
    }
    case CONTAINER_SEEK_ABS:
    {
        ret = container_ffmpeg_seek(context, (int64_t)*((int64_t*)argument), -1);
        break;
    }
    case CONTAINER_SEEK_ABS_MS:
    {
        ret = container_ffmpeg_seek_ms(context, *((int64_t*)argument), false);
        break;
    }
    case CONTAINER_SEEK_ABS_MS_AFTER:
    {
        ret = container_ffmpeg_seek_ms(context, *((int64_t*)argument), true);
        break;
    }
    case CONTAINER_LENGTH:
    {
        int64_t length = 0;
        ret = container_ffmpeg_get_length(context, &length);
        *((int64_t*)argument) = (int64_t)length;
        break;
    }
    case CONTAINER_SWITCH_AUDIO:
    {
        ret = container_ffmpeg_switch_audio(context, (int32_t*) argument);
        break;
    }
    case CONTAINER_SWITCH_SUBTITLE:
    {
        ret = container_ffmpeg_switch_subtitle(context, (int32_t*) argument);
        break;
    }
    case CONTAINER_INFO:
    {
        ret = container_ffmpeg_get_info(context, (char **)argument);
        break;
    }
    case CONTAINER_STATUS:
    {
        *((int32_t*)argument) = PlayThreadRunning();
        break;
    }
    case CONTAINER_LAST_PTS:
    {
        *((int64_t*)argument) = latest_pts_read();
        break;
    }
    case CONTAINER_SET_BUFFER_SIZE:
    {
        ret = container_set_ffmpeg_buf_size((int32_t *) argument);
        break;
    }
    case CONTAINER_GET_BUFFER_SIZE:
    {
        int32_t size = 0;
        ret = container_get_ffmpeg_buf_size(&size);
        *((int32_t*)argument) = size;
        break;
    }
#ifdef HAVE_KEYFRAME_TRICK
    case CONTAINER_TRICK:
    {
        ret = container_ffmpeg_trick(context, (int64_t *)argument);
        break;
    }
    case CONTAINER_TRICK_PTS:
    {
        ret = container_ffmpeg_trick_pts((int64_t *)argument);
        break;
    }
#endif
    case CONTAINER_UPDATE_DURATION:
    {
        ret = container_ffmpeg_update_duration(context);
        break;
    }
    default:
        ffmpeg_err("ContainerCmd %d not supported!\n", command);
        ret = cERR_CONTAINER_FFMPEG_ERR;
        break;
    }

    ffmpeg_printf(50, "exiting with value %d\n", ret);
    return ret;
}

static char *FFMPEG_Capabilities[] = {"aac", "avi", "mkv", "mp4", "ts", "mov", "flv", "flac", "mp3", "mpg", "m2ts", "vob", "evo", "wmv","wma", "asf", "mp2", "m4v", "m4a", "fla", "divx", "dat", "mpeg", "trp", "mts", "vdr", "ogg", "wav", "wtv", "asx", "mvi", "png", "jpg", "jpeg", "ra", "ram", "rm", "3gp", "amr", "rmvb", "rm", "webm", "opus", "m3u8", "mpd", "ac4",
                                     "ac3", "eac3", "ec3", "dts", "dtshd", "thd", "mlp", "mka", "m4b", "aif", "aiff", "ape", NULL };

Container_t FFMPEGContainer = {
    "FFMPEG",
    &Command,
    FFMPEG_Capabilities
};