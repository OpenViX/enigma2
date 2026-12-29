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
#include <libavutil/avstring.h>
#include <libavutil/mem.h>

#include "ext3player.h"
#include "ca_bundle.h"
#include "drm_key16.h"
#include "rec_timeline.h"
#include "rec_teletext.h"
#include "../container/cc_data.c"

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

/* a HLS master playlist: every variant is a program of the demuxer. The one with a picture and the highest bandwidth
 * is recorded, the playlists of the others are not downloaded */
static void SelectHlsProgram(AVFormatContext *ic)
{
    AVProgram *best = NULL;
    int64_t best_score = -1;
    unsigned int i, j, k;

    if (ic->nb_programs < 2)
        return;
    for (i = 0; i < ic->nb_programs; i++)
    {
        AVProgram *p = ic->programs[i];
        AVDictionaryEntry *tag = av_dict_get(p->metadata, "variant_bitrate", NULL, 0);
        int64_t score = tag ? strtoll(tag->value, NULL, 10) : 0;
        if (!p->nb_stream_indexes)
            continue;
        for (j = 0; j < p->nb_stream_indexes; j++)
        {
            if (ic->streams[p->stream_index[j]]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
            {
                score += INT64_C(1) << 48;
                break;
            }
        }
        if (score > best_score)
        {
            best_score = score;
            best = p;
        }
    }
    if (!best)
        return;
    for (k = 0; k < ic->nb_streams; k++)
    {
        int keep = 0;
        for (j = 0; j < best->nb_stream_indexes; j++)
            keep |= best->stream_index[j] == k;
        /* a subtitle rendition need not be listed in a program */
        keep |= ic->streams[k]->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE;
        if (!keep)
            ic->streams[k]->discard = AVDISCARD_ALL;
    }
}

/* the output of a HLS recording goes to the file and, as it is written, to the feed */
typedef struct
{
    AVIOContext *file;
    RecCtx *ctx;
} RecTee;

#if LIBAVFORMAT_VERSION_MAJOR >= 61
static int TeeWrite(void *opaque, const uint8_t *buf, int size)
#else
static int TeeWrite(void *opaque, uint8_t *buf, int size)
#endif
{
    RecTee *tee = opaque;
    avio_write(tee->file, buf, size);
    avio_flush(tee->file);
    if (tee->file->error)
        return tee->file->error;
    tee->ctx->feed(buf, (size_t)size, tee->ctx->feed_ctx);
    return size;
}

static void CloseOutput(AVFormatContext *oc, RecTee *tee)
{
    if (tee->file)
    {
        if (oc->pb)
        {
            avio_flush(oc->pb);
            av_freep(&oc->pb->buffer);
            avio_context_free(&oc->pb);
        }
        avio_closep(&tee->file);
    }
    else
        avio_closep(&oc->pb);
}

static int OpenOutput(RecCtx *ctx, AVFormatContext *oc, const char *filename, int tee_feed, RecTee *tee)
{
    uint8_t *buf;
    int ret;

    if (!tee_feed)
        return avio_open(&oc->pb, filename, AVIO_FLAG_WRITE);
    ret = avio_open(&tee->file, filename, AVIO_FLAG_WRITE);
    if (ret < 0)
        return ret;
    tee->ctx = ctx;
    buf = av_malloc(32768);
    if (buf)
        oc->pb = avio_alloc_context(buf, 32768, 1, tee, NULL, TeeWrite, NULL);
    if (!oc->pb)
    {
        av_free(buf);
        avio_closep(&tee->file);
        return AVERROR(ENOMEM);
    }
    return 0;
}

/* of the subtitles only those MPEG-TS has a form for: WebVTT (HLS) and the like could not be played from the file */
static int KeepStream(const AVCodecParameters *par);

/* Closed captions and text subtitles of a HLS source, written as a teletext subtitle track: the recording is played by
 * the DVB player of the box, which shows neither of them. */
#define REC_CUES 64

#define REC_SUB_TRACKS 8 /* teletext pages 888 to 895 */

/* one subtitle track: a teletext page of its own */
typedef struct
{
    int source; /* the input stream of the cues, -1: the captions of the video */
    int page;   /* of magazine 8, as in the descriptor */
    int logged; /* the first cue has been */
    struct
    {
        int64_t start, end;
        char text[256];
    } cue[REC_CUES]; /* waiting for the video */
    int cues, shown;
    int64_t shown_end;
    uint8_t last[REC_TT_SIZE]; /* the page written last */
    int has_last;
} RecSubTrack;

typedef struct
{
    AVFormatContext *oc;
    int stream; /* the teletext stream of the output, -1: none */
    RecSubTrack track[REC_SUB_TRACKS];
    int tracks;
    unsigned int written; /* pages with text */
    int64_t last_pts;
    AVCodecContext *decoder; /* CEA-608 of the video, field 1 */
    CcReorder reorder;
    char caption[2048];
} RecSubs;

static int IsTextSubtitle(enum AVCodecID id)
{
    return id == AV_CODEC_ID_WEBVTT || id == AV_CODEC_ID_SUBRIP || id == AV_CODEC_ID_SRT || id == AV_CODEC_ID_TEXT;
}

/* the ISO 639-2 code a teletext descriptor has, of the language tag of a rendition ("en", "es-419", "eng") */
static void SubsLanguage(const AVStream *st, char out[4])
{
    static const char codes[] = "en eng es spa fr fre de ger it ita pt por nl dut sv swe no nor nb nob da dan fi fin "
                                "is ice pl pol cs cze sk slo hu hun ro rum bg bul el gre tr tur ru rus uk ukr hr hrv "
                                "sr srp sl slv et est lv lav lt lit ar ara he heb fa per hi hin zh chi ja jpn ko kor "
                                "th tha vi vie id ind ms may ";
    AVDictionaryEntry *tag = av_dict_get(st->metadata, "language", NULL, 0);
    const char *v = tag ? tag->value : "", *p;
    size_t n = strcspn(v, "-_,");

    memcpy(out, "und", 4);
    if (n == 3)
        memcpy(out, v, 3);
    else if (n == 2)
        for (p = codes; *p; p += 7)
            if (!av_strncasecmp(p, v, 2))
            {
                memcpy(out, p + 3, 3);
                break;
            }
}

/* before the header of the output is written. A track for every text subtitle stream; without one, a track for the
 * captions the video may have */
static void SubsOpen(RecSubs *subs, AVFormatContext *ic, AVFormatContext *oc)
{
    char languages[REC_SUB_TRACKS * 4 + 1] = "";
    uint8_t *extradata;
    AVStream *st;
    unsigned int i;
    int t;

    for (i = 0; i < oc->nb_streams; i++)
        if (oc->streams[i]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
            break;
    if (i == oc->nb_streams)
        return;
    for (i = 0; i < ic->nb_streams && subs->tracks < REC_SUB_TRACKS; i++)
    {
        char lang[4];
        if (!IsTextSubtitle(ic->streams[i]->codecpar->codec_id) || ic->streams[i]->discard == AVDISCARD_ALL)
            continue;
        SubsLanguage(ic->streams[i], lang);
        subs->track[subs->tracks].source = (int)i;
        av_strlcatf(languages, sizeof(languages), "%s%s", subs->tracks ? "," : "", lang);
        subs->tracks++;
    }
    if (!subs->tracks)
    {
        subs->track[0].source = -1;
        strcpy(languages, "eng");
        subs->tracks = 1;
    }
    extradata = av_mallocz((size_t)subs->tracks * 2 + AV_INPUT_BUFFER_PADDING_SIZE);
    st = extradata ? avformat_new_stream(oc, NULL) : NULL;
    if (!st)
    {
        av_free(extradata);
        subs->tracks = 0;
        return;
    }
    for (t = 0; t < subs->tracks; t++)
    {
        /* 88, 89, 90, ...: page numbers are decimal digits */
        subs->track[t].page = t < 2 ? 0x88 + t : 0x90 + t - 2;
        extradata[2 * t] = 0x10; /* subtitle page, magazine 8 */
        extradata[2 * t + 1] = (uint8_t)subs->track[t].page;
        fprintf(stderr, "[ext3 record] subtitle track: page 8%02x, %.3s\n", subs->track[t].page, languages + 4 * t);
    }
    st->codecpar->codec_type = AVMEDIA_TYPE_SUBTITLE;
    st->codecpar->codec_id = AV_CODEC_ID_DVB_TELETEXT;
    st->codecpar->extradata = extradata;
    st->codecpar->extradata_size = subs->tracks * 2;
    st->time_base = (AVRational){1, 90000};
    av_dict_set(&st->metadata, "language", languages, 0);
    /* a track with little in it must not hold back the others */
    oc->max_interleave_delta = 1000000;
    subs->oc = oc;
    subs->stream = st->index;
}

/* the screen of one track from pts on, "" empty */
static void SubsWrite(RecSubs *subs, RecSubTrack *track, int64_t pts, const char *text)
{
    uint8_t page[REC_TT_SIZE];
    AVPacket *pkt;

    if (rec_tt_page(page, track->page, text, strlen(text)) && !subs->written++)
        fprintf(stderr, "[ext3 record] first subtitle written\n");
    if (track->has_last && !memcmp(page, track->last, sizeof(page)))
        return;
    pkt = av_packet_alloc();
    if (!pkt || av_new_packet(pkt, sizeof(page)) < 0)
    {
        av_packet_free(&pkt);
        return;
    }
    memcpy(track->last, page, sizeof(page));
    track->has_last = 1;
    memcpy(pkt->data, page, sizeof(page));
    if (subs->last_pts != AV_NOPTS_VALUE && pts <= subs->last_pts)
        pts = subs->last_pts + 1;
    subs->last_pts = pts;
    pkt->pts = pkt->dts = av_rescale_q(pts, (AVRational){1, 90000}, subs->oc->streams[subs->stream]->time_base);
    pkt->stream_index = subs->stream;
    pkt->flags |= AV_PKT_FLAG_KEY;
    /* a failing file shows at the next video packet */
    av_interleaved_write_frame(subs->oc, pkt);
    av_packet_free(&pkt);
}

/* the text of an ASS event of the caption decoder: ReadOrder,Layer,Style,Name,MarginL,MarginR,MarginV,Effect,Text */
static void SubsAssText(const char *ass, char *out, size_t cap)
{
    size_t n = 0;
    int commas = 0;

    while (*ass && commas < 8)
        if (*ass++ == ',')
            commas++;
    while (*ass && n + 1 < cap)
    {
        if (*ass == '{' && strchr(ass, '}'))
            ass = strchr(ass, '}') + 1;
        else if (ass[0] == '\\' && (ass[1] == 'N' || ass[1] == 'n' || ass[1] == 'h'))
        {
            out[n++] = ass[1] == 'h' ? ' ' : '\n';
            ass += 2;
        }
        else
            out[n++] = *ass++;
    }
    out[n] = 0;
}

static void SubsCaption(RecSubs *subs, CcEntry *entry)
{
    AVSubtitle sub;
    AVPacket *pkt;
    char text[sizeof(subs->caption)] = {0};
    int got = 0;

    if (!subs->decoder || !entry->cc.size || !(pkt = av_packet_alloc()))
        return;
    memset(&sub, 0, sizeof(sub));
    pkt->data = entry->cc.data;
    pkt->size = (int)entry->cc.size;
    pkt->pts = pkt->dts = entry->pts;
    if (avcodec_decode_subtitle2(subs->decoder, &sub, &got, pkt) >= 0 && got)
    {
        if (sub.num_rects > 0 && sub.rects[sub.num_rects - 1]->ass)
            SubsAssText(sub.rects[sub.num_rects - 1]->ass, text, sizeof(text));
        avsubtitle_free(&sub);
        if (strcmp(text, subs->caption))
        {
            strcpy(subs->caption, text);
            SubsWrite(subs, &subs->track[0], entry->pts, text);
        }
    }
    pkt->data = NULL;
    pkt->size = 0;
    av_packet_free(&pkt);
}

static void SubsCaptionOpen(RecSubs *subs)
{
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_EIA_608);
    AVDictionary *opts = NULL;

    subs->decoder = codec ? avcodec_alloc_context3(codec) : NULL;
    if (!subs->decoder)
        return;
    subs->decoder->pkt_timebase = (AVRational){1, 90000};
    av_dict_set(&opts, "real_time", "1", 0);
    av_dict_set(&opts, "data_field", "0", 0);
    if (avcodec_open2(subs->decoder, codec, &opts) < 0)
        avcodec_free_context(&subs->decoder);
    av_dict_free(&opts);
}

/* a packet of a text subtitle stream, pts and duration in 90 kHz on the time line of the file */
static void SubsCue(RecSubTrack *track, int64_t pts, int64_t duration, const uint8_t *data, int size)
{
    int i = track->cues;

    if (i == REC_CUES || duration <= 0 || size <= 0)
        return;
    if (size >= (int)sizeof(track->cue[0].text))
        size = sizeof(track->cue[0].text) - 1;
    while (i > 0 && track->cue[i - 1].start > pts)
    {
        track->cue[i] = track->cue[i - 1];
        i--;
    }
    track->cue[i].start = pts;
    track->cue[i].end = pts + duration;
    memcpy(track->cue[i].text, data, (size_t)size);
    track->cue[i].text[size] = 0;
    track->cues++;
}

/* the cues of all tracks whose time has come and the ends of those on screen, in the order of their times */
static void SubsDue(RecSubs *subs, int64_t dts)
{
    for (;;)
    {
        RecSubTrack *next = NULL;
        int64_t when = 0;
        int ends = 0, t;

        for (t = 0; t < subs->tracks; t++)
        {
            RecSubTrack *track = &subs->track[t];
            int end = track->shown && (!track->cues || track->shown_end < track->cue[0].start);
            int64_t at;
            if (!end && !track->cues)
                continue;
            at = end ? track->shown_end : track->cue[0].start;
            if (at <= dts && (!next || at < when))
            {
                next = track;
                when = at;
                ends = end;
            }
        }
        if (!next)
            return;
        if (ends)
        {
            SubsWrite(subs, next, when, "");
            next->shown = 0;
        }
        else
        {
            SubsWrite(subs, next, when, next->cue[0].text);
            next->shown = 1;
            next->shown_end = next->cue[0].end;
            memmove(next->cue, next->cue + 1, (size_t)--next->cues * sizeof(next->cue[0]));
        }
    }
}

/* a video packet that is about to be written, its time stamps in 90 kHz */
static void SubsVideo(RecSubs *subs, const AVCodecParameters *par, const AVPacket *pkt, int64_t pts, int64_t dts)
{
    int codec = par->codec_id == AV_CODEC_ID_H264 ? CC_CODEC_H264 : par->codec_id == AV_CODEC_ID_HEVC ? CC_CODEC_HEVC :
                par->codec_id == AV_CODEC_ID_MPEG2VIDEO ? CC_CODEC_MPEG2 : CC_CODEC_NONE;
    CcData data;
    CcEntry entry;

    if (subs->stream < 0 || pts == AV_NOPTS_VALUE)
        return;
    if (subs->track[0].source >= 0) /* text subtitle streams */
    {
        SubsDue(subs, dts);
        return;
    }
    cc_data_extract(codec, cc_length_size(codec, par->extradata, (size_t)par->extradata_size),
                    pkt->data, (size_t)pkt->size, &data);
    if (data.text && !subs->decoder)
        SubsCaptionOpen(subs);
    if (subs->decoder)
    {
        if (data.size > 0)
        {
            if (subs->reorder.count == CC_REORDER_MAX && cc_reorder_pop(&subs->reorder, &entry))
                SubsCaption(subs, &entry);
            cc_reorder_insert(&subs->reorder, pts, &data);
        }
        while (cc_reorder_due(&subs->reorder, dts, CC_REORDER_MAX - 1) && cc_reorder_pop(&subs->reorder, &entry))
            SubsCaption(subs, &entry);
    }
}

static int KeepStream(const AVCodecParameters *par)
{
    if (par->codec_type == AVMEDIA_TYPE_SUBTITLE)
        return par->codec_id == AV_CODEC_ID_DVB_SUBTITLE || par->codec_id == AV_CODEC_ID_DVB_TELETEXT;
    return par->codec_type == AVMEDIA_TYPE_VIDEO || par->codec_type == AVMEDIA_TYPE_AUDIO;
}

/* HLS: the demuxer has every subtitle rendition switched off (discard) until it is asked for. All are read, each
 * becomes a track of the teletext stream. */
static void SelectHlsSubtitles(AVFormatContext *ic)
{
    unsigned int i;

    for (i = 0; i < ic->nb_streams; i++)
        if (IsTextSubtitle(ic->streams[i]->codecpar->codec_id))
            ic->streams[i]->discard = AVDISCARD_DEFAULT;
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
    /* the source of a HLS stream is its playlist, of no use for the feed: that gets the output (see OpenOutput) */
    if (ctx->feed && !strstr(url, ".m3u"))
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
    else if (ic->iformat && strstr(ic->iformat->name, "hls"))
    {
        SelectHlsProgram(ic);
        SelectHlsSubtitles(ic);
    }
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
        if (!KeepStream(in->codecpar) || in->discard == AVDISCARD_ALL)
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
    for (; i < REC_MAX_STREAMS; i++)
        map[i] = -1;
}

/* HLS: a part of the playlist with other PIDs (an ad) comes as new streams. One goes on in the output stream of the
 * stream of the same playlist (the stream id), type and codec, when there is exactly one such. */
static int MapNewStream(AVFormatContext *ic, const int *map, int known, int idx)
{
    AVStream *st = ic->streams[idx];
    int i, out = -1;

    if (!ic->iformat || !strstr(ic->iformat->name, "hls"))
        return -1;
    for (i = 0; i < known; i++)
    {
        AVStream *old = ic->streams[i];
        if (map[i] < 0 || old->id != st->id || old->codecpar->codec_type != st->codecpar->codec_type ||
            old->codecpar->codec_id != st->codecpar->codec_id)
            continue;
        if (out >= 0)
            return -1;
        out = map[i];
    }
    return out;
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
    RecTee tee = {NULL, NULL};
    RecRepeat *repeat = NULL;
    RecSubs *subs = NULL;
    int64_t video_offset = 0; /* 90 kHz */
    int64_t video_raw_ms = -1; /* of the source, for the log */
    int map[REC_MAX_STREAMS];
    int64_t last_dts[REC_MAX_STREAMS]; /* in the time base of the output stream, AV_NOPTS_VALUE: none yet */
    RecTimeline timeline;
    int known, mapped; /* input streams at the open, and those that have their map entry */
    int attempts = 0;
    int rejected = 0; /* packets in a row the muxer did not take */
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
    for (i = 0; i < ic->nb_streams; i++)
    {
        const AVCodecParameters *par = ic->streams[i]->codecpar;
        const char *type = av_get_media_type_string(par->codec_type);
        fprintf(stderr, "[ext3 record] input stream %u: %s %s%s\n", i, type ? type : "?", avcodec_get_name(par->codec_id),
                ic->streams[i]->discard == AVDISCARD_ALL ? " (not taken)" : "");
    }
    known = mapped = (int)(ic->nb_streams < REC_MAX_STREAMS ? ic->nb_streams : REC_MAX_STREAMS);
    rec_timeline_init(&timeline);
    if (!oc->nb_streams)
    {
        cb(EXT3_REC_FAILED, AVERROR_STREAM_NOT_FOUND, context);
        avformat_free_context(oc);
        CloseInput(&ctx, &ic);
        return AVERROR_STREAM_NOT_FOUND;
    }
    subs = av_mallocz(sizeof(*subs));
    if (subs)
    {
        subs->stream = -1;
        subs->last_pts = AV_NOPTS_VALUE;
        if (ic->iformat && strstr(ic->iformat->name, "hls"))
            SubsOpen(subs, ic, oc);
    }

    ret = OpenOutput(&ctx, oc, filename, ctx.feed && strstr(url, ".m3u"), &tee);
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
        CloseOutput(oc, &tee);
        avformat_free_context(oc);
        CloseInput(&ctx, &ic);
        return ret;
    }
    for (i = 0; i < REC_MAX_STREAMS; i++)
    {
        last_dts[i] = AV_NOPTS_VALUE;
    }

    /* HLS only; without it (no memory) a repeat is recorded */
    if (ic->iformat && strstr(ic->iformat->name, "hls"))
        repeat = av_mallocz(sizeof(*repeat));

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
            known = mapped = (int)(ic->nb_streams < REC_MAX_STREAMS ? ic->nb_streams : REC_MAX_STREAMS);
            rec_timeline_reconnect(&timeline);
            continue;
        }

        for (; mapped <= pkt->stream_index && mapped < REC_MAX_STREAMS; mapped++)
            map[mapped] = MapNewStream(ic, map, known, mapped);
        /* a text subtitle stream goes into its page of the teletext track */
        if (subs && subs->stream >= 0 && pkt->pts != AV_NOPTS_VALUE)
        {
            RecSubTrack *track = NULL;
            int t;
            for (t = 0; t < subs->tracks && !track; t++)
                if (subs->track[t].source == pkt->stream_index)
                    track = &subs->track[t];
            if (track)
            {
                const AVRational tb = ic->streams[pkt->stream_index]->time_base;
                if (!track->logged++)
                    fprintf(stderr, "[ext3 record] page 8%02x: first cue at %lld ms, video at %lld ms\n", track->page,
                            (long long)av_rescale_q(pkt->pts, tb, (AVRational){1, 1000}), (long long)video_raw_ms);
                SubsCue(track, av_rescale_q(pkt->pts, tb, (AVRational){1, 90000}) + video_offset,
                        av_rescale_q(pkt->duration, tb, (AVRational){1, 90000}), pkt->data, pkt->size);
                av_packet_unref(pkt);
                continue;
            }
        }

        if (pkt->stream_index < 0 || pkt->stream_index >= REC_MAX_STREAMS || map[pkt->stream_index] < 0)
        {
            av_packet_unref(pkt);
            continue;
        }
        in = ic->streams[pkt->stream_index];
        out_idx = map[pkt->stream_index];
        out = oc->streams[out_idx];

        if (repeat && pkt->dts != AV_NOPTS_VALUE && out->codecpar->codec_type != AVMEDIA_TYPE_SUBTITLE &&
            rec_repeat(repeat, out_idx, pkt->dts, pkt->data, pkt->size))
        {
            ctx.last_data_us = NowUs();
            av_packet_unref(pkt);
            continue;
        }

        if (out->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && pkt->pts != AV_NOPTS_VALUE)
            video_raw_ms = av_rescale_q(pkt->pts, in->time_base, (AVRational){1, 1000});
        av_packet_rescale_ts(pkt, in->time_base, out->time_base);
        if (pkt->dts == AV_NOPTS_VALUE && pkt->pts != AV_NOPTS_VALUE)
            pkt->dts = pkt->pts;
        /* a packet without any time stamp (a broken one at an ad): the muxer would make one up, behind the last */
        if (pkt->dts == AV_NOPTS_VALUE)
        {
            if (last_dts[out_idx] == AV_NOPTS_VALUE)
            {
                av_packet_unref(pkt);
                continue;
            }
            pkt->dts = pkt->pts = last_dts[out_idx] + 1;
        }
        else
        {
            const AVRational clock90 = {1, 90000};
            int64_t off = av_rescale_q(
                rec_timeline_offset(&timeline, out_idx, av_rescale_q(pkt->dts, out->time_base, clock90),
                                    av_rescale_q(pkt->duration, out->time_base, clock90),
                                    out->codecpar->codec_type == AVMEDIA_TYPE_SUBTITLE),
                clock90, out->time_base);
            pkt->dts += off;
            if (pkt->pts != AV_NOPTS_VALUE)
                pkt->pts += off;
            if (out->codecpar->codec_type == AVMEDIA_TYPE_VIDEO)
                video_offset = av_rescale_q(off, out->time_base, clock90);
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
            if (pkt->pts != AV_NOPTS_VALUE && pkt->pts < pkt->dts)
                pkt->pts = pkt->dts;
        }
        pkt->stream_index = out_idx;
        pkt->pos = -1;
        ctx.last_data_us = NowUs();
        attempts = 0; /* data came, the failures start from zero */

        if (subs && out->codecpar->codec_type == AVMEDIA_TYPE_VIDEO && pkt->pts != AV_NOPTS_VALUE)
            SubsVideo(subs, in->codecpar, pkt, av_rescale_q(pkt->pts, out->time_base, (AVRational){1, 90000}),
                      av_rescale_q(pkt->dts, out->time_base, (AVRational){1, 90000}));

        ret = av_interleaved_write_frame(oc, pkt);
        /* a packet the muxer does not take (a broken one at an ad) is left out; only the file failing ends it */
        if (ret < 0 && !(oc->pb && oc->pb->error) && ret != AVERROR(ENOMEM) && ++rejected < 500)
        {
            char err[AV_ERROR_MAX_STRING_SIZE] = {0};
            av_strerror(ret, err, sizeof(err));
            fprintf(stderr, "[ext3 record] packet of stream %d left out: %s\n", out_idx, err);
            continue;
        }
        if (ret >= 0)
            rejected = 0;
        if (oc->pb && oc->pb->error)
            ret = oc->pb->error;
        if (ret < 0)
        {
            char err[AV_ERROR_MAX_STRING_SIZE] = {0};
            av_strerror(ret, err, sizeof(err));
            fprintf(stderr, "[ext3 record] writing stream %d failed: %s\n", out_idx, err);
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
    CloseOutput(oc, &tee);
    av_free(repeat);
    if (subs)
    {
        avcodec_free_context(&subs->decoder);
        av_free(subs);
    }
    avformat_free_context(oc);
    CloseInput(&ctx, &ic);
    return result;
}
