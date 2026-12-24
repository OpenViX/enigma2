/*
 * Recording of a stream with ffmpeg, for the 5002 services of enigma2.
 *
 * Audio, video and subtitle tracks (DVB subtitles and teletext too) are copied to an MPEG-TS file without being
 * decoded. A live source that ends or fails is opened again and goes on in the same file, its time stamps carried on
 * from where the file ended.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>

#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#include <libavutil/avutil.h>
#include <libavutil/dict.h>
#include <libavutil/mathematics.h>

#include "ext3player.h"
#include "ca_bundle.h"
#include "drm_key16.h"

#define REC_MAX_STREAMS 64
#define REC_MAX_ATTEMPTS 12

typedef struct
{
    volatile int *stop;
    int64_t last_data_us;
    Ext3RecordFeed feed;
    void *feed_ctx;
    AVIOContext *feed_src; /* the source, when feed is set */
    AVIOContext *feed_pb; /* what the demuxer reads from, reads feed_src */
} RecCtx;

static int64_t NowUs(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static int InterruptCb(void *opaque)
{
    RecCtx *ctx = opaque;
    return __atomic_load_n(ctx->stop, __ATOMIC_ACQUIRE) ? 1 : 0;
}

static int IsDash(AVFormatContext *ic)
{
    return ic->iformat && ic->iformat->name && strstr(ic->iformat->name, "dash");
}

static int64_t VariantBitrate(AVStream *st)
{
    AVDictionaryEntry *tag = av_dict_get(st->metadata, "variant_bitrate", NULL, 0);
    return tag ? strtoll(tag->value, NULL, 10) : 0;
}

/* "name=value\n" lines to the options of the demuxer; the key options take every form of a key (UUID, base64..) */
static void ApplyOptions(AVDictionary **opts, const char *lines)
{
    const char *p = lines;
    while (p && *p)
    {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        const char *eq = memchr(p, '=', len);
        if (eq && eq > p && len < 512)
        {
            char name[128], value[512], key[33];
            size_t nlen = (size_t)(eq - p), vlen = len - nlen - 1;
            if (nlen < sizeof(name))
            {
                memcpy(name, p, nlen);
                name[nlen] = 0;
                memcpy(value, eq + 1, vlen);
                value[vlen] = 0;
                if (strstr(name, "decryption_") && drm_key16(key, value, vlen))
                    av_dict_set(opts, name, key, 0);
                else
                    av_dict_set(opts, name, value, 0);
            }
        }
        p = nl ? nl + 1 : p + len;
    }
}

/* the representations of a DASH manifest are all streams of the demuxer: the best video and audio one is recorded and
 * the others are not even downloaded (the demuxer reads only the streams that are not discarded) */
static void SelectDashStreams(AVFormatContext *ic)
{
    int best[AVMEDIA_TYPE_NB];
    int64_t score[AVMEDIA_TYPE_NB];
    unsigned int i;
    int t;

    for (t = 0; t < AVMEDIA_TYPE_NB; t++)
    {
        best[t] = -1;
        score[t] = -1;
    }
    for (i = 0; i < ic->nb_streams; i++)
    {
        AVStream *st = ic->streams[i];
        enum AVMediaType type = st->codecpar->codec_type;
        int64_t s;
        if (type != AVMEDIA_TYPE_VIDEO && type != AVMEDIA_TYPE_AUDIO)
            continue;
        s = VariantBitrate(st) * 4096 + (type == AVMEDIA_TYPE_VIDEO ? (int64_t)st->codecpar->width * st->codecpar->height / 1024 : 0);
        if (s > score[type])
        {
            score[type] = s;
            best[type] = (int)i;
        }
    }
    for (i = 0; i < ic->nb_streams; i++)
    {
        enum AVMediaType type = ic->streams[i]->codecpar->codec_type;
        if ((type == AVMEDIA_TYPE_VIDEO || type == AVMEDIA_TYPE_AUDIO) && best[type] >= 0 && best[type] != (int)i)
            ic->streams[i]->discard = AVDISCARD_ALL;
    }
}

static int KeepType(enum AVMediaType type)
{
    return type == AVMEDIA_TYPE_VIDEO || type == AVMEDIA_TYPE_AUDIO || type == AVMEDIA_TYPE_SUBTITLE;
}

/* the source read by hand, so that everything read can also be handed to Ext3RecordFeed */
static int FeedRead(void *opaque, uint8_t *buf, int size)
{
    RecCtx *ctx = opaque;
    int r = avio_read_partial(ctx->feed_src, buf, size);
    if (r > 0 && ctx->feed)
        ctx->feed(buf, (size_t)r, ctx->feed_ctx);
    return r;
}

static void CloseInput(RecCtx *ctx, AVFormatContext **ic)
{
    if (*ic)
        avformat_close_input(ic);
    if (ctx->feed_pb)
    {
        av_freep(&ctx->feed_pb->buffer);
        avio_context_free(&ctx->feed_pb);
    }
    if (ctx->feed_src)
        avio_closep(&ctx->feed_src);
}

static int OpenInput(RecCtx *ctx, const char *url, const char *ua, const char *headers, const char *options, AVFormatContext **out)
{
    AVDictionary *opts = NULL;
    AVFormatContext *ic = avformat_alloc_context();
    int ret;

    if (!ic)
        return AVERROR(ENOMEM);
    ic->interrupt_callback.callback = InterruptCb;
    ic->interrupt_callback.opaque = ctx;
    if (ua && ua[0])
        av_dict_set(&opts, "user_agent", ua, 0);
    if (headers && headers[0])
        av_dict_set(&opts, "headers", headers, 0);
    /* a connection that breaks is picked up by ffmpeg itself first */
    av_dict_set(&opts, "reconnect", "1", 0);
    av_dict_set(&opts, "reconnect_streamed", "1", 0);
    av_dict_set(&opts, "reconnect_on_network_error", "1", 0);
    av_dict_set(&opts, "reconnect_delay_max", "4", 0);
    av_dict_set(&opts, "rw_timeout", "15000000", 0);
    /* the audio, video and subtitle tracks of a broadcast stream are found within the first seconds */
    av_dict_set(&opts, "analyzeduration", "5000000", 0);
    av_dict_set(&opts, "probesize", "5000000", 0);
    ApplyOptions(&opts, options);
    if (ctx->feed)
    {
        AVIOInterruptCB icb;
        uint8_t *iobuf;

        icb.callback = InterruptCb;
        icb.opaque = ctx;
        ret = avio_open2(&ctx->feed_src, url, AVIO_FLAG_READ, &icb, &opts);
        iobuf = ret < 0 ? NULL : av_malloc(32768);
        if (iobuf)
            ctx->feed_pb = avio_alloc_context(iobuf, 32768, 0, ctx, FeedRead, NULL, NULL);
        if (ret >= 0 && !ctx->feed_pb)
        {
            av_free(iobuf);
            ret = AVERROR(ENOMEM);
        }
        if (ret < 0)
        {
            av_dict_free(&opts);
            avformat_free_context(ic);
            ic = NULL;
            CloseInput(ctx, &ic);
            return ret;
        }
        ic->pb = ctx->feed_pb;
        ic->flags |= AVFMT_FLAG_CUSTOM_IO;
    }
    ret = avformat_open_input(&ic, url, NULL, &opts);
    av_dict_free(&opts);
    if (ret < 0)
    {
        CloseInput(ctx, &ic); /* ic itself is freed by avformat_open_input */
        return ret;
    }
    ret = avformat_find_stream_info(ic, NULL);
    if (ret < 0)
    {
        CloseInput(ctx, &ic);
        return ret;
    }
    if (IsDash(ic))
        SelectDashStreams(ic);
    *out = ic;
    return 0;
}

/* the output stream of an input stream: the n-th of its media type on both sides, as the layout of a live
 * stream is the same when it comes back */
static void MapStreams(AVFormatContext *ic, AVFormatContext *oc, int *map, int create)
{
    int counts[AVMEDIA_TYPE_NB] = {0};
    unsigned int i;

    for (i = 0; i < ic->nb_streams && i < REC_MAX_STREAMS; i++)
    {
        AVStream *in = ic->streams[i];
        enum AVMediaType type = in->codecpar->codec_type;
        int n;

        map[i] = -1;
        if (!KeepType(type) || in->discard == AVDISCARD_ALL)
            continue;
        n = counts[type]++;
        if (create)
        {
            AVStream *out = avformat_new_stream(oc, NULL);
            if (!out)
                continue;
            if (avcodec_parameters_copy(out->codecpar, in->codecpar) < 0)
                continue;
            out->codecpar->codec_tag = 0;
            out->time_base = in->time_base;
            av_dict_copy(&out->metadata, in->metadata, 0);
            map[i] = out->index;
        }
        else
        {
            unsigned int k;
            int seen = 0;
            for (k = 0; k < oc->nb_streams; k++)
            {
                if (oc->streams[k]->codecpar->codec_type == type)
                {
                    if (seen == n)
                    {
                        map[i] = (int)k;
                        break;
                    }
                    seen++;
                }
            }
        }
    }
    for (; i < ic->nb_streams && i < REC_MAX_STREAMS; i++)
        map[i] = -1;
}

int Ext3RecordRun(const char *url, const char *user_agent, const char *headers, const char *options, const char *filename,
                  volatile int *stop, Ext3RecordCallback cb, void *context,
                  Ext3RecordFeed feed, void *feed_context)
{
    RecCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.feed = feed;
    ctx.feed_ctx = feed_context;
    AVFormatContext *ic = NULL, *oc = NULL;
    AVPacket *pkt = NULL;
    int map[REC_MAX_STREAMS];
    int64_t last_dts[REC_MAX_STREAMS]; /* in the time base of the output stream, AV_NOPTS_VALUE: none yet */
    int64_t offset[REC_MAX_STREAMS];
    int need_off[REC_MAX_STREAMS] = {0}; /* per output stream: the first packet of a new connection comes */
    int attempts = 0;
    int first_written = 0;
    int ret = 0;
    int result = 0;
    int vod = 0;
    unsigned int i;

    ctx.stop = stop;
    ctx.last_data_us = NowUs();
    avformat_network_init();
    ca_bundle_setup(NULL);

    ret = OpenInput(&ctx, url, user_agent, headers, options, &ic);
    if (ret < 0)
    {
        cb(EXT3_REC_FAILED, ret, context);
        return ret;
    }
    vod = ic->duration != AV_NOPTS_VALUE && ic->duration > 0 && ic->pb && (ic->pb->seekable & AVIO_SEEKABLE_NORMAL);

    ret = avformat_alloc_output_context2(&oc, NULL, "mpegts", filename);
    if (ret < 0 || !oc)
    {
        cb(EXT3_REC_FAILED, ret < 0 ? ret : AVERROR(ENOMEM), context);
        CloseInput(&ctx, &ic);
        return ret < 0 ? ret : AVERROR(ENOMEM);
    }
    MapStreams(ic, oc, map, 1);
    if (!oc->nb_streams)
    {
        cb(EXT3_REC_FAILED, AVERROR_STREAM_NOT_FOUND, context);
        avformat_free_context(oc);
        CloseInput(&ctx, &ic);
        return AVERROR_STREAM_NOT_FOUND;
    }
    ret = avio_open(&oc->pb, filename, AVIO_FLAG_WRITE);
    if (ret < 0)
    {
        cb(EXT3_REC_WRITE_ERROR, ret, context);
        avformat_free_context(oc);
        CloseInput(&ctx, &ic);
        return ret;
    }
    oc->flags |= AVFMT_FLAG_FLUSH_PACKETS;
    {
        AVDictionary *opts = NULL;
        av_dict_set(&opts, "mpegts_flags", "resend_headers", 0);
        ret = avformat_write_header(oc, &opts);
        av_dict_free(&opts);
    }
    if (ret < 0)
    {
        cb(EXT3_REC_FAILED, ret, context);
        avio_closep(&oc->pb);
        avformat_free_context(oc);
        CloseInput(&ctx, &ic);
        return ret;
    }
    for (i = 0; i < REC_MAX_STREAMS; i++)
    {
        last_dts[i] = AV_NOPTS_VALUE;
        offset[i] = 0;
    }

    pkt = av_packet_alloc();
    if (!pkt)
    {
        result = AVERROR(ENOMEM);
        goto trailer;
    }

    while (!__atomic_load_n(stop, __ATOMIC_ACQUIRE))
    {
        int out_idx;
        AVStream *in, *out;

        ret = av_read_frame(ic, pkt);
        if (ret < 0)
        {
            if (__atomic_load_n(stop, __ATOMIC_ACQUIRE))
                break;
            if (vod && ret == AVERROR_EOF)
            {
                cb(EXT3_REC_ENDED, 0, context);
                goto trailer;
            }
            /* a live source: a new connection, the file goes on */
            CloseInput(&ctx, &ic);
            ic = NULL;
            ret = AVERROR(EIO);
            while (!__atomic_load_n(stop, __ATOMIC_ACQUIRE) && attempts < REC_MAX_ATTEMPTS)
            {
                int w;
                attempts++;
                cb(EXT3_REC_RECONNECT, attempts, context);
                for (w = 0; w < 10 && !__atomic_load_n(stop, __ATOMIC_ACQUIRE); w++)
                    usleep(100000 * (attempts > 3 ? 5 : 1));
                if (__atomic_load_n(stop, __ATOMIC_ACQUIRE))
                    break;
                ret = OpenInput(&ctx, url, user_agent, headers, options, &ic);
                if (ret >= 0)
                    break;
            }
            if (!ic)
            {
                if (!__atomic_load_n(stop, __ATOMIC_ACQUIRE))
                {
                    cb(EXT3_REC_FAILED, ret, context);
                    result = ret;
                }
                goto trailer;
            }
            MapStreams(ic, oc, map, 0);
            for (i = 0; i < REC_MAX_STREAMS; i++)
                need_off[i] = 1;
            continue;
        }

        if (pkt->stream_index < 0 || pkt->stream_index >= REC_MAX_STREAMS || map[pkt->stream_index] < 0)
        {
            av_packet_unref(pkt);
            continue;
        }
        in = ic->streams[pkt->stream_index];
        out_idx = map[pkt->stream_index];
        out = oc->streams[out_idx];

        av_packet_rescale_ts(pkt, in->time_base, out->time_base);
        if (pkt->dts == AV_NOPTS_VALUE && pkt->pts != AV_NOPTS_VALUE)
            pkt->dts = pkt->pts;
        if (need_off[out_idx] && pkt->dts != AV_NOPTS_VALUE)
        {
            need_off[out_idx] = 0;
            if (last_dts[out_idx] != AV_NOPTS_VALUE)
            {
            /* the new connection counts from somewhere else: put it right behind the end of the file */
            int64_t dur = pkt->duration > 0 ? pkt->duration : 1;
            offset[out_idx] = last_dts[out_idx] + dur - pkt->dts;
            }
        }
        if (offset[out_idx])
        {
            if (pkt->dts != AV_NOPTS_VALUE)
                pkt->dts += offset[out_idx];
            if (pkt->pts != AV_NOPTS_VALUE)
                pkt->pts += offset[out_idx];
        }
        if (pkt->dts != AV_NOPTS_VALUE)
        {
            /* the muxer wants the time stamps to rise */
            if (last_dts[out_idx] != AV_NOPTS_VALUE && pkt->dts <= last_dts[out_idx] && out->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE)
            {
                int64_t fix = last_dts[out_idx] + 1;
                if (pkt->pts != AV_NOPTS_VALUE && pkt->pts >= pkt->dts)
                    pkt->pts += fix - pkt->dts;
                pkt->dts = fix;
            }
            last_dts[out_idx] = pkt->dts;
        }
        pkt->stream_index = out_idx;
        pkt->pos = -1;
        ctx.last_data_us = NowUs();
        attempts = 0; /* data came, the failures start from zero */

        ret = av_interleaved_write_frame(oc, pkt);
        if (ret < 0)
        {
            cb(EXT3_REC_WRITE_ERROR, ret, context);
            result = ret;
            goto trailer;
        }
        if (!first_written)
        {
            first_written = 1;
            cb(EXT3_REC_RUNNING, 0, context);
        }
    }

trailer:
    if (pkt)
        av_packet_free(&pkt);
    av_write_trailer(oc);
    avio_closep(&oc->pb);
    avformat_free_context(oc);
    CloseInput(&ctx, &ic);
    return result;
}
