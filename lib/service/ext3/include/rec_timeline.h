#ifndef EXT3_REC_TIMELINE_H
#define EXT3_REC_TIMELINE_H

#include <stdint.h>
#include <string.h>

/* The time line of a recording. An ad break (#EXT-X-DISCONTINUITY) or a new
 * connection starts another origin of the time stamps: the file goes on where
 * it ended, with one offset for all streams so audio stays with the video.
 * All values are in 90 kHz units. */

#define REC_TL_STREAMS 64
#define REC_TL_BACK    INT64_C(90000)     /* 1 s back: another origin */
#define REC_TL_AHEAD   INT64_C(450000)    /* 5 s ahead, away from all other streams */
#define REC_TL_NEAR    INT64_C(450000)

typedef struct
{
    int seen, force;
    unsigned int epoch;
    int64_t last, end, offset;
} RecTlStream;

typedef struct
{
    RecTlStream s[REC_TL_STREAMS];
    unsigned int epoch; /* of join, 0: no jump yet */
    int64_t join;       /* the offset of the last jump */
} RecTimeline;

static inline void rec_timeline_init(RecTimeline *t)
{
    memset(t, 0, sizeof(*t));
}

/* a new connection: every stream is put behind what has been written */
static inline void rec_timeline_reconnect(RecTimeline *t)
{
    int i;
    for (i = 0; i < REC_TL_STREAMS; i++)
    {
        t->s[i].force = t->s[i].seen;
        t->s[i].epoch = t->epoch;
    }
}

static inline int rec_timeline_near(int64_t a, int64_t b)
{
    return a - b <= REC_TL_NEAR && b - a <= REC_TL_NEAR;
}

/* the offset to add to the time stamps of a packet of output stream idx;
 * sparse streams (subtitles) only follow the others */
static inline int64_t rec_timeline_offset(RecTimeline *t, int idx, int64_t dts, int64_t duration, int sparse)
{
    RecTlStream *s = &t->s[idx];
    if (sparse)
        return t->join;
    if (!s->seen)
    {
        s->offset = t->join;
        s->epoch = t->epoch;
    }
    else
    {
        int64_t mapped = dts + s->offset;
        int back = mapped < s->last - REC_TL_BACK;
        int ahead = mapped > s->end + REC_TL_AHEAD;
        int i;
        /* a gap in this stream only, the others went on: keep it */
        for (i = 0; ahead && !s->force && i < REC_TL_STREAMS; i++)
            if (i != idx && t->s[i].seen && rec_timeline_near(mapped, t->s[i].last))
                ahead = 0;
        if (s->force || back || ahead)
        {
            /* the jump another stream has made already, if it fits */
            if (t->epoch == s->epoch || !rec_timeline_near(dts + t->join, s->end))
            {
                t->join = s->end - dts;
                t->epoch++;
            }
            s->offset = t->join;
            s->epoch = t->epoch;
        }
    }
    s->seen = 1;
    s->force = 0;
    s->last = dts + s->offset;
    s->end = s->last + (duration > 0 ? duration : 1);
    return s->offset;
}

/* A server sometimes sends the last seconds once more. Such a packet has the
 * time stamp and the bytes of one written shortly before. */
#define REC_REPEAT_SLOTS  16384
#define REC_REPEAT_WINDOW 4000 /* packets, some 40 s: a reconnect starts that far back */

typedef struct
{
    struct { uint64_t key; unsigned int at; } slot[REC_REPEAT_SLOTS];
    unsigned int count;
} RecRepeat;

/* 1: this packet was there already. dts is the one of the source, before the offset. */
static inline int rec_repeat(RecRepeat *r, int stream, int64_t dts, const uint8_t *data, int size)
{
    uint64_t key = UINT64_C(14695981039346656037);
    unsigned int i;
    int k;

    for (k = 0; k < size; k++)
        key = (key ^ data[k]) * UINT64_C(1099511628211);
    key = (key ^ (uint64_t)dts) * UINT64_C(1099511628211);
    key = (key ^ (uint64_t)stream) * UINT64_C(1099511628211);
    key |= 1; /* 0: an empty slot */
    i = (unsigned int)(key >> 32) % REC_REPEAT_SLOTS;
    r->count++;
    if (r->slot[i].key == key && r->count - r->slot[i].at < REC_REPEAT_WINDOW)
        return 1;
    r->slot[i].key = key;
    r->slot[i].at = r->count;
    return 0;
}

#endif
