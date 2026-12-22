/*
 * Start buffer of a live http(s) MPEG-TS, included by container_ffmpeg.c.
 *
 * A live TS server usually sends a few seconds at once when a channel is
 * opened, then the stream in real time. Some send no such burst: the data
 * comes in real time from the first byte, in lumps of 0.5-1 s that are up to
 * 1.5 s behind. The decoder starts with the first picture it gets and runs
 * dry in the first seconds; the box then corrects its clock, and the
 * picture jumps back by a few tenths of a second, several times.
 *
 * Here the first packets are held back until they span LIVE_PREROLL_MS of
 * media (video, or audio without video), at most LIVE_PREROLL_WAIT_MS, and
 * then handed out at once: the same as a burst of the server. With a burst
 * the buffer is full at once and nothing is delayed.
 *
 * EP3_LIVE_PREROLL_MS=<ms> in the environment sets the length; 0 turns it
 * off. Packets are read one per call, so the read loop releases its lock
 * (stop, seek) between them.
 */
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include <libavformat/avformat.h>

#include "debug.h"

#define LIVE_PREROLL_MS       2000
#define LIVE_PREROLL_WAIT_MS   5000
#define LIVE_PREROLL_MAX_BYTES (32 * 1024 * 1024)
#define LIVE_PREROLL_MAX_PKTS  8192
/* a timestamp step larger than this ends the buffer: a new clock */
#define LIVE_PREROLL_JUMP_US   (10 * 1000000LL)
/* returned by live_preroll_read(): no packet yet, read again */
#define LIVE_PREROLL_PENDING   1

enum { LIVE_PREROLL_OFF = 0, LIVE_PREROLL_FILL, LIVE_PREROLL_DRAIN };

/* the url starts with the scheme http or https and "://" */
static int url_is_http(const char *url)
{
    if (!url || strncmp(url, "http", 4))
        return 0;
    url += 4;
    if (*url == 's')
        url++;
    return !strncmp(url, "://", 3);
}

typedef int (*LivePrerollReadFn)(AVFormatContext *, AVPacket *);

typedef struct
{
    int state;
    AVPacket *queue[LIVE_PREROLL_MAX_PKTS];
    int head;
    int count;
    size_t bytes;
    int stream;          /* the stream whose timestamps are counted */
    int64_t targetUs;    /* span of media to collect */
    int64_t firstUs;
    int64_t lastUs;
    int64_t startMs;
    int endStatus;       /* read error that ended the filling, 0 none */
} LivePreroll_t;

static int32_t live_preroll_length_ms(void)
{
    const char *env = getenv("EP3_LIVE_PREROLL_MS");
    if (env && env[0])
    {
        int v = atoi(env);
        return v > 0 ? (v > 20000 ? 20000 : v) : 0;
    }
    return LIVE_PREROLL_MS;
}

/* A live stream of an http(s) server in MPEG-TS: no duration or not
 * seekable, or played in the live TS mode (-v). */
static int live_preroll_wanted(const AVFormatContext *av, int tsLiveMode, int customIo)
{
    if (!av || customIo || !av->iformat || strcmp(av->iformat->name, "mpegts") ||
        !url_is_http(av->url))
        return 0;
    return tsLiveMode || av->duration == AV_NOPTS_VALUE || av->duration <= 0 ||
           !av->pb || !(av->pb->seekable & AVIO_SEEKABLE_NORMAL);
}

static void live_preroll_drop(LivePreroll_t *p)
{
    while (p->count > 0)
    {
        av_packet_free(&p->queue[p->head]);
        p->head = (p->head + 1) % LIVE_PREROLL_MAX_PKTS;
        p->count--;
    }
    p->head = 0;
    p->bytes = 0;
    p->endStatus = 0;
    p->state = LIVE_PREROLL_OFF;
}

static void live_preroll_start(LivePreroll_t *p, const AVFormatContext *av, int64_t nowMs)
{
    unsigned int i;
    int32_t ms = live_preroll_length_ms();

    memset(p, 0, sizeof(*p));
    p->stream = -1;
    if (ms <= 0 || !av)
        return;
    for (i = 0; i < av->nb_streams && p->stream < 0; i++)
    {
        const AVStream *st = av->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_VIDEO &&
            !(st->disposition & AV_DISPOSITION_ATTACHED_PIC) && st->discard != AVDISCARD_ALL)
            p->stream = i;
    }
    for (i = 0; i < av->nb_streams && p->stream < 0; i++)
    {
        const AVStream *st = av->streams[i];
        if (st->codecpar->codec_type == AVMEDIA_TYPE_AUDIO && st->discard != AVDISCARD_ALL)
            p->stream = i;
    }
    if (p->stream < 0)
        return;
    p->targetUs = (int64_t)ms * 1000;
    p->firstUs = AV_NOPTS_VALUE;
    p->lastUs = AV_NOPTS_VALUE;
    p->startMs = nowMs;
    p->state = LIVE_PREROLL_FILL;
}

static void live_preroll_to_drain(LivePreroll_t *p, int64_t nowMs, const char *why)
{
    int64_t span = p->firstUs == AV_NOPTS_VALUE ? 0 : p->lastUs - p->firstUs;
    ffmpeg_err("live start buffer: %"PRId64" ms of media in %"PRId64" ms, %d packets (%s)\n",
               span / 1000, nowMs - p->startMs, p->count, why);
    p->state = LIVE_PREROLL_DRAIN;
}

/* Reads like av_read_frame(): 0 and a packet, an error (after the packets
 * that were held), or LIVE_PREROLL_PENDING while the buffer fills. */
static int live_preroll_read(LivePreroll_t *p, AVFormatContext *av, AVPacket *pkt,
                             int64_t nowMs, LivePrerollReadFn readFn)
{
    if (p->state == LIVE_PREROLL_FILL)
    {
        int ret = readFn(av, pkt);
        if (ret < 0)
        {
            p->endStatus = ret;
            live_preroll_to_drain(p, nowMs, "read ended");
        }
        else
        {
            AVPacket *held = av_packet_alloc();
            if (!held)
            {
                /* hand this one out after the held ones */
                live_preroll_to_drain(p, nowMs, "no memory");
                if (p->count == 0)
                {
                    p->state = LIVE_PREROLL_OFF;
                    return 0;
                }
                av_packet_unref(pkt);
                p->endStatus = AVERROR(ENOMEM);
            }
            else
            {
                const char *why = NULL;
                int64_t ts = pkt->pts != AV_NOPTS_VALUE ? pkt->pts : pkt->dts;
                if (pkt->stream_index == p->stream && ts != AV_NOPTS_VALUE)
                {
                    int64_t us = av_rescale_q(ts, av->streams[pkt->stream_index]->time_base, AV_TIME_BASE_Q);
                    if (p->firstUs == AV_NOPTS_VALUE)
                    {
                        p->firstUs = p->lastUs = us;
                    }
                    else if (us - p->lastUs > LIVE_PREROLL_JUMP_US || p->firstUs - us > LIVE_PREROLL_JUMP_US)
                    {
                        why = "timestamp jump";
                    }
                    else if (us > p->lastUs)
                    {
                        p->lastUs = us;
                    }
                }
                av_packet_move_ref(held, pkt);
                p->queue[(p->head + p->count) % LIVE_PREROLL_MAX_PKTS] = held;
                p->count++;
                p->bytes += held->size;
                if (!why && p->firstUs != AV_NOPTS_VALUE && p->lastUs - p->firstUs >= p->targetUs)
                    why = "full";
                if (!why && nowMs - p->startMs >= LIVE_PREROLL_WAIT_MS)
                    why = "time limit";
                if (!why && (p->count >= LIVE_PREROLL_MAX_PKTS || p->bytes >= LIVE_PREROLL_MAX_BYTES))
                    why = "size limit";
                if (!why)
                    return LIVE_PREROLL_PENDING;
                live_preroll_to_drain(p, nowMs, why);
            }
        }
    }
    if (p->state == LIVE_PREROLL_DRAIN)
    {
        if (p->count > 0)
        {
            AVPacket *held = p->queue[p->head];
            p->queue[p->head] = NULL;
            p->head = (p->head + 1) % LIVE_PREROLL_MAX_PKTS;
            p->count--;
            p->bytes -= held->size;
            av_packet_move_ref(pkt, held);
            av_packet_free(&held);
            return 0;
        }
        {
            int ret = p->endStatus;
            live_preroll_drop(p);
            if (ret < 0)
                return ret;
        }
    }
    return readFn(av, pkt);
}
