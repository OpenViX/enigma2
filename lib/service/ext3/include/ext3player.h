#ifndef __EXT3PLAYER_H__
#define __EXT3PLAYER_H__

/*
 * The player of exteplayer3 (ffmpeg demuxing, output to the hardware decoders) as a module of enigma2.
 *
 * It is built as libenigma2_ext3player.so and loaded with dlopen() for every playback: the player keeps its state in
 * static variables and is made to run once per process, so every playback gets a fresh copy of it.
 *
 * Ext3PlayerRun() takes the command line of exteplayer3, the commands of its stdin go to Ext3PlayerCommand() and
 * what it printed as json lines to stderr comes to the message callback, from any thread. Graphic subtitles
 * (DVB, PGS) come to the graphic callback as bitmaps instead of png files.
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*Ext3MessageCallback)(const char *line, size_t len, void *context);

typedef struct
{
    int32_t x, y, w, h; /* in the window of the size window_width x window_height */
    const uint8_t *rgba; /* w * h * 4 bytes, R G B A, not premultiplied */
} Ext3GraphicRect;

/* end_ms is -1 when the cue stays until the next one (DVB and PGS replace the screen), rect_count 0 clears the screen */
typedef void (*Ext3GraphicCallback)(uint32_t track_id, int64_t start_ms, int64_t end_ms, uint32_t rect_count,
                                    const Ext3GraphicRect *rects, int32_t window_width, int32_t window_height, void *context);

/* Recording of a stream with ffmpeg (ext3_record.c): everything of the audio, video and subtitle tracks is copied to an
 * MPEG-TS file as it is. Events of the callback, from the recording thread: */
enum
{
    EXT3_REC_RUNNING = 0, /* the first packet is written */
    EXT3_REC_RECONNECT = 1, /* the source ended or failed, a new connection is made, value: attempt */
    EXT3_REC_FAILED = 2, /* ended without a way to go on, value: ffmpeg error */
    EXT3_REC_WRITE_ERROR = 3, /* the file cannot be written */
    EXT3_REC_ENDED = 4 /* the source ended for good (a file, a playlist) */
};
typedef void (*Ext3RecordCallback)(int event, int value, void *context);
/* every byte read from the source, as it comes (any thread of the recording); for sharing the connection */
typedef void (*Ext3RecordFeed)(const uint8_t *data, size_t size, void *context);

typedef struct
{
    int (*run)(int argc, char *argv[]);
    void (*command)(const char *line);
    void (*set_message_callback)(Ext3MessageCallback cb, void *context);
    void (*set_graphic_callback)(Ext3GraphicCallback cb, void *context);
    /* blocks until *stop is set or the recording ends; headers as "Name: value\r\n" lines; options: input options of
     * ffmpeg as "name=value\n" lines (DASH keys as cenc_decryption_key, any form of drm_key16.h, and the
     * representations as video_rep_index / audio_rep_index), NULL or empty for none */
    int (*record)(const char *url, const char *user_agent, const char *headers, const char *options, const char *filename,
                  volatile int *stop, Ext3RecordCallback cb, void *context,
                  Ext3RecordFeed feed, void *feed_context);
    /* from another thread, for a player that does not end after its stop: the decoders are stopped and their devices
     * released (what the end of the process did for the standalone player), without waiting for its threads */
    void (*force_stop)(void);
    /* a player that does not end after force_stop: every thread of the module is cancelled (not the caller's); the
     * count of the threads that are still there is polled with threads_alive */
    void (*kill_threads)(void);
    int (*threads_alive)(void);
    /* called by the player thread right before it opens the decoders: the front end holds it there while an earlier
     * playback still has them, so the open of the source of a zap goes on beside the end of the old one */
    void (*set_gate_callback)(void (*cb)(void *), void *context);
} Ext3PlayerApi;

#define EXT3_API_SYMBOL "Ext3PlayerGetApi"
typedef const Ext3PlayerApi *(*Ext3PlayerGetApiFn)(void);

#ifdef EXT3_BUILDING_PLAYER
#define EXT3_EXPORT __attribute__((visibility("default")))
int Ext3PlayerRun(int argc, char *argv[]);
void Ext3PlayerCommand(const char *line);
void Ext3PlayerSetMessageCallback(Ext3MessageCallback cb, void *context);
void Ext3PlayerSetGraphicCallback(Ext3GraphicCallback cb, void *context);
void Ext3PlayerCleanup(void);
void Ext3PlayerForceStop(void);
void Ext3PlayerKillThreads(void);
void Ext3PlayerSetGateCallback(void (*cb)(void *), void *context);
int Ext3PlayerThreadsAlive(void);
int Ext3RecordRun(const char *url, const char *user_agent, const char *headers, const char *options, const char *filename,
                  volatile int *stop, Ext3RecordCallback cb, void *context,
                  Ext3RecordFeed feed, void *feed_context);
extern Ext3GraphicCallback g_ext3GraphicCallback;
extern void *g_ext3GraphicContext;
#endif

#ifdef __cplusplus
}
#endif

#endif
