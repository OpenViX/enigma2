/*
 * Playback on HiSilicon receivers through HI_UNF_AVPLAY (libhi_msp.so) instead
 * of the DVB audio and video devices.
 *
 * Video: the writers of the DVB output build the packets, the PES header is
 * taken off and the elementary stream goes into the AVPLAY buffer. Only codecs
 * whose writer puts nothing but the elementary stream behind that header.
 * Audio: decoded to stereo PCM by FFmpeg (container_ffmpeg.c).
 * It goes to the PCM decoder of the box if there is one. Some images ship
 * without it: then to the Blu-ray LPCM one (a header of 4 bytes, big endian
 * samples, 48 kHz only here). On a slave sound track, which needs no master role.
 *
 * With passthrough set (/proc/stb/audio/ac3) AC-3, E-AC-3, DTS and TrueHD go
 * as they are to the passthrough decoders of the box, on a master track, which
 * alone carries a bitstream (taken and given back as output/hisi_ao.c does).
 *
 * The structures and numbers are declared here as the public HiSTB SDK
 * (V100R005C00SPC050) has them; there are no SDK headers in the build.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include "common.h"
#include "debug.h"
#include "misc.h"
#include "output.h"
#include "pcm.h"
#include "pes.h"
#include "writer.h"
#include "hisi_avplay.h"
#include "hisi_ao.h"

#define HISI_LIBDIR          "/usr/lib/hisilicon/"

#define STREAM_TYPE_ES       1
#define CHAN_AUD             1
#define CHAN_VID             2
#define BUF_VID              0
#define BUF_AUD              1
#define ATTR_ADEC            1
#define ATTR_VDEC            2
#define ATTR_SYNC            6
#define SYNC_NONE            0
#define SYNC_AUDIO           1
#define STOP_STILL           0
#define STOP_BLACK           1
#define TRACK_SLAVE          1
#define DISPLAY1             1
#define ZORDER_MOVETOP       0             /* HI_LAYER_ZORDER_E */
#define CAP_LEVEL_FULLHD     4             /* HI_UNF_VCODEC_CAP_LEVEL_E */
#define PRTCL_LEVEL_H264     1             /* HI_UNF_VCODEC_PRTCL_LEVEL_E */
#define ASPECT_IGNORE        0             /* HI_UNF_VO_ASPECT_CVRS_E */
#define ASPECT_LETTERBOX     1             /* whole picture, black bars */
#define ASPECT_PAN_SCAN      2             /* screen filled, picture cut */
#define HA_AUDIO_ID_PCM      0x81000000u
#define HA_AUDIO_ID_LPCM_BD  0x81210021u
#define HA_AUDIO_ID_AC3_THRU 0x81f00055u
#define HA_AUDIO_ID_DTS_THRU 0x80041025u
#define HA_AUDIO_ID_THD_THRU 0x202f0008u
#define DEC_MODE_PCM         0             /* HI_HA_DECODEMODE_E */
#define DEC_MODE_THRU        1
#define PCM_DECODER          HISI_LIBDIR "libHA.AUDIO.PCM.decode.so"
#define SND_MODE_RAW         1   /* HI_UNF_SND_HDMI_MODE_RAW, HI_UNF_SND_SPDIF_MODE_RAW */
#define LPCM_DECODER         HISI_LIBDIR "libHA.AUDIO.BLURAYLPCM.decode.so"
#define VCODEC_MPEG2         0
#define VCODEC_MPEG4         1
#define VCODEC_H264          4
#define VCODEC_HEVC          36
#define NO_PTS_MS            0xffffffffu
#define ES_PIECE_MAX         (64 * 1024)   /* plain PCM */
#define LPCM_RATE            48000
#define LPCM_HEADER          4
#define LPCM_DATA            960           /* 5 ms: 240 samples, 16 bit stereo */
#define LPCM_BYTES_PER_MS    192

/* HI_UNF_STREAM_BUF_S */
typedef struct {
    uint8_t  *data;
    uint32_t  size;
} stream_buf_t;

/* HI_UNF_AVPLAY_STOP_OPT_S */
typedef struct {
    uint32_t  timeout_ms;
    int32_t   mode;
} stop_opt_t;

/* WAV_FORMAT_S */
typedef struct {
    uint16_t  format_tag;
    uint16_t  channels;
    uint32_t  sample_rate;
    uint32_t  byte_rate;
    uint16_t  block_align;
    uint16_t  bits;
    uint16_t  cb_size;
    uint16_t  ext[16];
} wav_format_t;

/* HA_BLURAYLPCM_DECODE_OPENCONFIG_S */
typedef struct {
    int32_t   downmix_to_stereo;
    int32_t   convert_to_16bit;
} lpcm_config_t;

/* HI_UNF_AVPLAY_TPLAY_OPT_S */
typedef struct {
    int32_t   direction;           /* 0: forward */
    uint32_t  speed;
    uint32_t  speed_thousandths;
} tplay_opt_t;

/* HI_UNF_ACODEC_ATTR_S: the codec, then HI_HADECODE_OPENPARAM_S */
typedef struct {
    uint32_t  type;
    int32_t   dec_mode;            /* 0: PCM */
    uint32_t  out_channels;
    int32_t   interleaved;
    uint32_t  out_bits;
    uint32_t  out_rate;
    int32_t   channel_map[8];
    void     *private_data;
    uint32_t  private_size;
} acodec_attr_t;

/* HI_UNF_WINDOW_ATTR_S, all zero but the display is the whole screen */
typedef struct {
    int32_t   disp;
    int32_t   is_virtual;
    int32_t   video_format;
    int32_t   aspect[4];
    int32_t   use_crop;
    int32_t   crop[4];
    int32_t   in_rect[4];
    int32_t   out_rect[4];
    int32_t   spare[32];
} window_attr_t;

static struct {
    int32_t (*sys_init)(void);
    int32_t (*init)(void);
    int32_t (*register_acodec)(const char *);
    int32_t (*get_default)(void *, int);
    int32_t (*create)(const void *, uint32_t *);
    int32_t (*destroy)(uint32_t);
    int32_t (*chn_open)(uint32_t, int, const void *);
    int32_t (*chn_close)(uint32_t, int);
    int32_t (*get_attr)(uint32_t, int, void *);
    int32_t (*set_attr)(uint32_t, int, void *);
    int32_t (*start)(uint32_t, int, const void *);
    int32_t (*stop)(uint32_t, int, const void *);
    int32_t (*pause)(uint32_t, const void *);
    int32_t (*resume)(uint32_t, const void *);
    int32_t (*get_buf)(uint32_t, int, uint32_t, stream_buf_t *, uint32_t);
    int32_t (*put_buf)(uint32_t, int, uint32_t, uint32_t);
    int32_t (*get_status)(uint32_t, void *);
    int32_t (*tplay)(uint32_t, const tplay_opt_t *);       /* optional */
    int32_t (*get_stream_info)(uint32_t, void *);          /* optional */
    int32_t (*set_window_attr)(uint32_t, const window_attr_t *);   /* optional */
    int32_t (*disp_init)(void);                                    /* optional */
    int32_t (*virtual_screen)(int, uint32_t *, uint32_t *);        /* optional */
    int32_t (*window_zorder)(uint32_t, int);                       /* optional */
    int32_t (*vo_init)(int);
    int32_t (*create_window)(const window_attr_t *, uint32_t *);
    int32_t (*destroy_window)(uint32_t);
    int32_t (*attach_window)(uint32_t, uint32_t);
    int32_t (*detach_window)(uint32_t, uint32_t);
    int32_t (*enable_window)(uint32_t, int);
    int32_t (*snd_init)(void);
    int32_t (*snd_get_open_attr)(int, void *);
    int32_t (*snd_open)(int, void *);
    int32_t (*snd_get_track_attr)(int, void *);
    int32_t (*snd_create_track)(int, void *, uint32_t *);
    int32_t (*snd_destroy_track)(uint32_t);
    int32_t (*snd_attach)(uint32_t, uint32_t);
    int32_t (*snd_detach)(uint32_t, uint32_t);
    int32_t (*snd_get_hdmi)(int, int, int *);              /* optional, as the next three */
    int32_t (*snd_set_hdmi)(int, int, int);
    int32_t (*snd_get_spdif)(int, int, int *);
    int32_t (*snd_set_spdif)(int, int, int);
} api;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static int requested;
static int pip;                /* 0: the main picture, else the decoder of enigma2's picture in picture */
static int have_player, have_video, have_audio, have_window, have_track;
static uint32_t player, window, track;
static window_attr_t window_attr;
static pthread_t window_thread;
static int window_shown;
static int window_thread_running;
static volatile int window_thread_quit;
static uint32_t screen_width, screen_height;   /* what the window positions are in */
static int video_running, audio_running, audio_configured, muted;
static volatile int paused;
static volatile int trick;                 /* the decoder is in its fast or slow mode */
static volatile unsigned generation;       /* stop or clear: what waits for room is dropped */
static int sync_ref = -1;
static int audio_failed;
static int audio_rate, audio_kind;
static int track_is_master;

/* what the audio decoder is fed with */
enum { AUDIO_PCM, AUDIO_AC3, AUDIO_DTS, AUDIO_TRUEHD };

static const struct {
    const char *name;
    uint32_t    id;
    const char *library;
} thru[] = {
    [AUDIO_AC3]    = { "AC-3", HA_AUDIO_ID_AC3_THRU, HISI_LIBDIR "libHA.AUDIO.AC3PASSTHROUGH.decode.so" },
    [AUDIO_DTS]    = { "DTS", HA_AUDIO_ID_DTS_THRU, HISI_LIBDIR "libHA.AUDIO.DTSPASSTHROUGH.decode.so" },
    [AUDIO_TRUEHD] = { "TrueHD", HA_AUDIO_ID_THD_THRU, HISI_LIBDIR "libHA.AUDIO.TRUEHDPASSTHROUGH.decode.so" },
};
static int plain_pcm;          /* the box has the PCM decoder, else Blu-ray LPCM */
static int null_fd = -1;

/* the Blu-ray LPCM frame being filled */
static uint8_t lpcm[LPCM_HEADER + LPCM_DATA];
static uint32_t lpcm_filled, lpcm_pts_ms;
static unsigned lpcm_generation;

/* one packet of a writer */
static uint8_t *packet;
static size_t packet_size, packet_room;

#define av_log_line(fmt, x...) log_write(0, "[avplay] " fmt "\n", ## x)

/* ************************************************************ libraries */

static int load_libraries(void)
{
    /* the vendor libraries name no dependencies: what they use is loaded first */
    static const char *deps[] = { "librt.so.1", "libm.so.6", HISI_LIBDIR "libjpeg.so.62" };
    void *common, *msp;
    size_t i;
    int missing = 0;

    for (i = 0; i < sizeof(deps) / sizeof(deps[0]); i++)
        dlopen(deps[i], RTLD_LAZY | RTLD_GLOBAL);
    common = dlopen(HISI_LIBDIR "libhi_common.so", RTLD_LAZY | RTLD_GLOBAL);
    msp = common ? dlopen(HISI_LIBDIR "libhi_msp.so", RTLD_LAZY | RTLD_GLOBAL) : NULL;
    if (!msp)
    {
        const char *err = dlerror();
        av_log_line("cannot load the HiSilicon libraries: %s", err ? err : "?");
        return 0;
    }

#define LOAD(field, lib, name) \
    do { *(void **)&api.field = dlsym(lib, name); if (!api.field) { av_log_line("missing %s", name); missing = 1; } } while (0)
    LOAD(sys_init, common, "HI_SYS_Init");
    LOAD(init, msp, "HI_UNF_AVPLAY_Init");
    LOAD(register_acodec, msp, "HI_UNF_AVPLAY_RegisterAcodecLib");
    LOAD(get_default, msp, "HI_UNF_AVPLAY_GetDefaultConfig");
    LOAD(create, msp, "HI_UNF_AVPLAY_Create");
    LOAD(destroy, msp, "HI_UNF_AVPLAY_Destroy");
    LOAD(chn_open, msp, "HI_UNF_AVPLAY_ChnOpen");
    LOAD(chn_close, msp, "HI_UNF_AVPLAY_ChnClose");
    LOAD(get_attr, msp, "HI_UNF_AVPLAY_GetAttr");
    LOAD(set_attr, msp, "HI_UNF_AVPLAY_SetAttr");
    LOAD(start, msp, "HI_UNF_AVPLAY_Start");
    LOAD(stop, msp, "HI_UNF_AVPLAY_Stop");
    LOAD(pause, msp, "HI_UNF_AVPLAY_Pause");
    LOAD(resume, msp, "HI_UNF_AVPLAY_Resume");
    LOAD(get_buf, msp, "HI_UNF_AVPLAY_GetBuf");
    LOAD(put_buf, msp, "HI_UNF_AVPLAY_PutBuf");
    LOAD(get_status, msp, "HI_UNF_AVPLAY_GetStatusInfo");
    LOAD(vo_init, msp, "HI_UNF_VO_Init");
    LOAD(create_window, msp, "HI_UNF_VO_CreateWindow");
    LOAD(destroy_window, msp, "HI_UNF_VO_DestroyWindow");
    LOAD(attach_window, msp, "HI_UNF_VO_AttachWindow");
    LOAD(detach_window, msp, "HI_UNF_VO_DetachWindow");
    LOAD(enable_window, msp, "HI_UNF_VO_SetWindowEnable");
    LOAD(snd_init, msp, "HI_UNF_SND_Init");
    LOAD(snd_get_open_attr, msp, "HI_UNF_SND_GetDefaultOpenAttr");
    LOAD(snd_open, msp, "HI_UNF_SND_Open");
    LOAD(snd_get_track_attr, msp, "HI_UNF_SND_GetDefaultTrackAttr");
    LOAD(snd_create_track, msp, "HI_UNF_SND_CreateTrack");
    LOAD(snd_destroy_track, msp, "HI_UNF_SND_DestroyTrack");
    LOAD(snd_attach, msp, "HI_UNF_SND_Attach");
    LOAD(snd_detach, msp, "HI_UNF_SND_Detach");
#undef LOAD
    *(void **)&api.snd_get_hdmi = dlsym(msp, "HI_UNF_SND_GetHdmiMode");
    *(void **)&api.snd_set_hdmi = dlsym(msp, "HI_UNF_SND_SetHdmiMode");
    *(void **)&api.snd_get_spdif = dlsym(msp, "HI_UNF_SND_GetSpdifMode");
    *(void **)&api.snd_set_spdif = dlsym(msp, "HI_UNF_SND_SetSpdifMode");
    *(void **)&api.tplay = dlsym(msp, "HI_UNF_AVPLAY_Tplay");
    *(void **)&api.get_stream_info = dlsym(msp, "HI_UNF_AVPLAY_GetStreamInfo");
    *(void **)&api.set_window_attr = dlsym(msp, "HI_UNF_VO_SetWindowAttr");
    *(void **)&api.disp_init = dlsym(msp, "HI_UNF_DISP_Init");
    *(void **)&api.virtual_screen = dlsym(msp, "HI_UNF_DISP_GetVirtualScreen");
    *(void **)&api.window_zorder = dlsym(msp, "HI_UNF_VO_SetWindowZorder");
    return !missing;
}

void HisiAvPlayRequest(int on)
{
    requested = on;
}

void HisiAvPlayPipSet(int decoder)
{
    pip = decoder;
}

static int passthrough_set(void)
{
    char mode[32] = "";
    FILE *file = fopen("/proc/stb/audio/ac3", "r");

    if (!file)
        return 0;
    if (!fgets(mode, sizeof(mode), file))
        mode[0] = 0;
    fclose(file);
    return 0 == strncmp(mode, "passthrough", 11);
}

int HisiAvPlayWanted(void)
{
    static int loaded = -1;

    if (!requested || STB_HISILICON != GetSTBType())
        return 0;
    if (loaded < 0)
    {
        loaded = load_libraries();
        av_log_line("%s", loaded ? "available" : "not available");
    }
    return loaded;
}

static int vcodec_of(const char *encoding)
{
    if (!encoding)
        return -1;
    if (!strcmp(encoding, "V_MPEG2") || !strcmp(encoding, "V_MPEG1"))
        return VCODEC_MPEG2;
    if (!strcmp(encoding, "V_MPEG4/ISO/AVC"))
        return VCODEC_H264;
    if (!strcmp(encoding, "V_HEVC"))
        return VCODEC_HEVC;
    if (!strcmp(encoding, "V_MPEG4"))
        return VCODEC_MPEG4;
    return -1;
}

int HisiAvPlayAnyRate(void)
{
    /* known once the audio output is open */
    return plain_pcm;
}

static int audio_kind_of(const char *encoding)
{
    if (!encoding)
        return AUDIO_PCM;
    if (!strcmp(encoding, "A_AC3") || !strcmp(encoding, "A_EAC3"))
        return AUDIO_AC3;
    if (!strcmp(encoding, "A_DTS"))
        return AUDIO_DTS;
    if (!strcmp(encoding, "A_TRUEHD"))
        return AUDIO_TRUEHD;
    return AUDIO_PCM;
}

int HisiAvPlayPassthrough(const char *encoding)
{
    const int kind = audio_kind_of(encoding);

    return AUDIO_PCM != kind && !pip && HisiAvPlayWanted() && passthrough_set() &&
           0 == access(thru[kind].library, R_OK) && HisiAoAvailable();
}

int HisiAvPlayTakesVideo(const char *encoding)
{
    return vcodec_of(encoding) >= 0;
}

/* ************************************************************ the player */

static void set_sync(int ref)
{
    uint32_t attr[64];

    if (ref == sync_ref || !have_player)
        return;
    memset(attr, 0, sizeof(attr));
    if (api.get_attr(player, ATTR_SYNC, attr) != 0)
        return;
    attr[0] = ref;
    if (api.set_attr(player, ATTR_SYNC, attr) == 0)
        sync_ref = ref;
}

static int create_player(void)
{
    static int initialised;
    static uint32_t open_attr[512];
    uint32_t attr[64];
    int32_t ret;

    if (have_player)
        return 0;
    if (!initialised)
    {
        const int32_t sys = api.sys_init();
        const int32_t av = api.init();
        const int32_t disp = api.disp_init ? api.disp_init() : 0;
        const int32_t vo = api.vo_init(0);

        av_log_line("init (step log 4): system 0x%x, avplay 0x%x, display 0x%x, video out 0x%x", (unsigned)sys, (unsigned)av,
                    (unsigned)disp, (unsigned)vo);
        if (!pip)
        {
            const int32_t snd = api.snd_init();
            int32_t opened = api.snd_get_open_attr(0, open_attr);
            int32_t codec;

            /* the sound device is normally open already: a failure is not final */
            if (opened == 0)
                opened = api.snd_open(0, open_attr);
            plain_pcm = 0 == access(PCM_DECODER, R_OK) && 0 == api.register_acodec(PCM_DECODER);
            codec = plain_pcm ? 0 : api.register_acodec(LPCM_DECODER);
            av_log_line("init: sound 0x%x, sound device 0x%x, %s decoder 0x%x", (unsigned)snd, (unsigned)opened,
                        plain_pcm ? "PCM" : "Blu-ray LPCM", (unsigned)codec);
        }
        initialised = 1;
    }
    av_log_line("step: player defaults");
    memset(attr, 0, sizeof(attr));
    ret = api.get_default(attr, STREAM_TYPE_ES);
    av_log_line("step: player create");
    if (ret == 0)
        ret = api.create(attr, &player);
    if (ret != 0)
    {
        av_log_line("create failed: 0x%x", (unsigned)ret);
        return -1;
    }
    have_player = 1;
    sync_ref = -1;
    paused = 0;
    muted = 0;
    return 0;
}

/* Where enigma2 wants the picture (eVideoWidget: previews in menus and skins, the screen
 * position setting): /proc/stb/vmpeg/0/dst_*, hex, on a grid of 720x576. All zero: the whole screen */
static int window_position(int32_t rect[4])
{
    static const char *names[4] = { "left", "top", "width", "height" };
    int value[4];
    int i;

    memset(rect, 0, 4 * sizeof(rect[0]));
    for (i = 0; i < 4; i++)
    {
        char path[64], text[32];
        FILE *file;

        snprintf(path, sizeof(path), "/proc/stb/vmpeg/%d/dst_%s", pip, names[i]);
        file = fopen(path, "r");
        if (!file)
            return 0;
        value[i] = fgets(text, sizeof(text), file) ? (int)strtoul(text, NULL, 16) : -1;
        fclose(file);
        if (value[i] < 0 || value[i] > 4096)
            return 0;
    }
    if (!value[2] || !value[3])
        return 0;
    if (!value[0] && !value[1] && 720 == value[2] && 576 == value[3])
        return 1;                       /* all zero in rect: the whole screen */
    /* even numbers, as the video layer wants them */
    rect[0] = (value[0] * screen_width / 720) & ~1;
    rect[1] = (value[1] * screen_height / 576) & ~1;
    rect[2] = (value[2] * screen_width / 720) & ~1;
    rect[3] = (value[3] * screen_height / 576) & ~1;
    return 1;
}

static int open_video(const char *encoding)
{
    static uint32_t codec_attr[256];
    const int codec = vcodec_of(encoding);
    int32_t ret;

    if (codec < 0 || create_player())
        return -1;
    av_log_line("step: video channel");
    ret = -1;
    if (pip)
    {
        /* HI_UNF_AVPLAY_OPEN_OPT_S: a second decoder is small, ask no more than it needs */
        static const uint32_t small[3] = { 0, CAP_LEVEL_FULLHD, PRTCL_LEVEL_H264 };

        ret = api.chn_open(player, CHAN_VID, small);
    }
    if (ret != 0)
        ret = api.chn_open(player, CHAN_VID, NULL);
    if (ret != 0)
    {
        av_log_line("video channel failed: 0x%x", (unsigned)ret);
        return -1;
    }
    have_video = 1;
    av_log_line("step: video codec");
    ret = api.get_attr(player, ATTR_VDEC, codec_attr);
    codec_attr[0] = codec;
    if (ret == 0)
        ret = api.set_attr(player, ATTR_VDEC, codec_attr);
    if (ret != 0)
    {
        av_log_line("video codec %d refused: 0x%x", codec, (unsigned)ret);
        return -1;
    }
    /* the shape of the picture is kept until the setting for it is known */
    memset(&window_attr, 0, sizeof(window_attr));
    window_attr.disp = DISPLAY1;
    window_attr.aspect[0] = ASPECT_LETTERBOX;
    screen_width = 1280;
    screen_height = 720;
    av_log_line("step: virtual screen");
    if (!api.virtual_screen || api.virtual_screen(DISPLAY1, &screen_width, &screen_height) != 0 ||
        !screen_width || !screen_height)
    {
        screen_width = 1280; 
        screen_height = 720;
        av_log_line("virtual screen unknown, taken as 1280x720");
    }
    /* before the window shows: it may be for a preview */
    const int placed = window_position(window_attr.out_rect);
    av_log_line("step: window create");
    ret = api.create_window(&window_attr, &window);
    if (ret == 0)
    {
        have_window = 1;
        av_log_line("step: window attach");
        ret = api.attach_window(window, player);
    }
    /* a PiP without a place yet must not cover the main picture: hidden until there is one */
    av_log_line("step: window enable");
    if (ret == 0)
        ret = api.enable_window(window, !pip || placed);
    window_shown = !pip || placed;
    if (ret != 0)
    { 
        av_log_line("window failed: 0x%x", (unsigned)ret);
        return -1; 
    } 
    av_log_line("video channel and window open, codec %d", codec);
    return 0;
}

/* the first packet of each is logged */
static int video_seen, audio_seen;

/* HDMI and SPDIF put out a bitstream only in raw mode. With the DVB devices the receiver's player daemon sets it,
 * with AVPLAY nothing does. A mode is changed only if it is another one, and put back with the track: setting and
 * restoring it without need left live TV with stereo PCM. */
static struct {
    const char *name;
    int port;       /* HI_UNF_SND_OUTPUTPORT_HDMI0, _SPDIF0 */
    int former;     /* mode to put back, -1: not changed */
} outputs[] = { { "HDMI", 4, -1 }, { "SPDIF", 3, -1 } };

static void output_raw(int on)
{
    unsigned i;

    for (i = 0; i < sizeof(outputs) / sizeof(outputs[0]); i++)
    {
        int32_t (*get)(int, int, int *) = i ? api.snd_get_spdif : api.snd_get_hdmi;
        int32_t (*set)(int, int, int) = i ? api.snd_set_spdif : api.snd_set_hdmi;
        int mode = -1;
        int32_t ret;

        if (!get || !set)
            continue;
        if (!on)
        {
            if (outputs[i].former >= 0)
            {
                ret = set(0, outputs[i].port, outputs[i].former);
                av_log_line("%s mode %d again: 0x%x", outputs[i].name, outputs[i].former, (unsigned)ret);
                outputs[i].former = -1;
            }
            continue;
        }
        ret = get(0, outputs[i].port, &mode);
        av_log_line("%s mode %d (0x%x)", outputs[i].name, mode, (unsigned)ret);
        if (ret == 0 && mode != SND_MODE_RAW)
        {
            ret = set(0, outputs[i].port, SND_MODE_RAW);
            av_log_line("%s mode raw: 0x%x", outputs[i].name, (unsigned)ret);
            if (ret == 0)
                outputs[i].former = mode;
        }
    }
}

static void destroy_track(void)
{
    if (!have_track)
        return;
    api.snd_detach(track, player);
    if (track_is_master)
    {
        output_raw(0);
        HisiAoMasterDestroy(track);
    }
    else
        api.snd_destroy_track(track);
    have_track = 0;
}

/* a master track for a bitstream, else a slave one */
static int set_track(int master)
{
    static uint32_t track_attr[64];
    int32_t ret = -1;

    if (have_track && track_is_master == master)
        return 0;
    destroy_track();
    if (master)
    {
        if (HisiAoMasterCreate(&track))
            ret = 0;
    }
    else
    {
        ret = api.snd_get_track_attr(TRACK_SLAVE, track_attr);
        if (ret == 0)
            ret = api.snd_create_track(0, track_attr, &track);
    }
    if (ret == 0)
    {
        have_track = 1;
        track_is_master = master;
        ret = api.snd_attach(track, player);
    }
    if (ret == 0 && master)
        output_raw(1);
    if (ret != 0)
    {
        av_log_line("%s sound track failed: 0x%x", master ? "master" : "slave", (unsigned)ret);
        destroy_track();
        return -1;
    }
    return 0;
}

static int open_audio(void)
{
    int32_t ret;

    if (create_player())
        return -1;
    av_log_line("step: audio channel");
    ret = api.chn_open(player, CHAN_AUD, NULL);
    if (ret != 0)
    {
        av_log_line("audio channel failed: 0x%x", (unsigned)ret);
        return -1;
    }
    have_audio = 1;
    audio_configured = 0;
    audio_failed = 0;
    av_log_line("audio channel open");
    return 0;
}

static void stop_channel(int chan, int mode)
{
    stop_opt_t opt = { 0, mode };
    int *running = CHAN_VID == chan ? &video_running : &audio_running;

    if (have_player && *running)
        api.stop(player, chan, &opt);
    *running = 0;
    if (CHAN_VID == chan)
        trick = 0;
}

static void start_channel(int chan)
{
    int *running = CHAN_VID == chan ? &video_running : &audio_running;
    int32_t ret;

    if (!have_player || *running)
        return;
    /* audio starts with its first packet, which gives the format */
    if (CHAN_AUD == chan && (!audio_configured || audio_failed))
        return;
    ret = api.start(player, chan, NULL);
    /* not again with every packet */
    if (ret != 0 && CHAN_AUD == chan)
        audio_failed = 1;
    if (ret != 0)
        av_log_line("start of channel %d failed: 0x%x", chan, (unsigned)ret);
    else
        *running = 1;
    if (paused)
        api.pause(player, NULL);
}

static int configure_audio(int kind, int rate)
{
    static lpcm_config_t config = { 1, 1 };
    static wav_format_t wav = { 1, 2, LPCM_RATE, LPCM_RATE * 4, 4, 16, 0, { 0 } };
    static uint32_t buffer[256];
    acodec_attr_t *attr = (acodec_attr_t *)buffer;
    int32_t ret;

    stop_channel(CHAN_AUD, STOP_BLACK);
    /* a failure is not tried again with every packet, only with another format */
    audio_kind = kind;
    audio_rate = rate;
    audio_configured = 1;
    audio_failed = 1;
    av_log_line("audio setup: kind %d, %d Hz", kind, rate);
    if (set_track(AUDIO_PCM != kind))
        return -1;
    av_log_line("sound track 0x%x (%s)", (unsigned)track, track_is_master ? "master" : "slave");
    ret = api.get_attr(player, ATTR_ADEC, buffer);
    if (ret != 0)
    {
        av_log_line("no audio attributes: 0x%x", (unsigned)ret);
        return -1;
    }
    wav.sample_rate = rate;
    wav.byte_rate = rate * 4;

    attr->type = plain_pcm ? HA_AUDIO_ID_PCM : HA_AUDIO_ID_LPCM_BD;
    attr->dec_mode = DEC_MODE_PCM;
    attr->out_channels = 2;
    attr->interleaved = 1;
    attr->out_bits = 16;
    attr->out_rate = LPCM_RATE;
    memset(attr->channel_map, 0, sizeof(attr->channel_map));
    attr->private_data = plain_pcm ? (void *)&wav : (void *)&config;
    attr->private_size = plain_pcm ? sizeof(wav) : sizeof(config);
    if (AUDIO_PCM != kind)
    {
        /* Registered when a track needs it, not with the player: with all of them registered from the start the
         * player ran into a damaged heap when it opened the audio channel */
        static int registered[sizeof(thru) / sizeof(thru[0])];

        if (!registered[kind])
        {
            ret = api.register_acodec(thru[kind].library);
            av_log_line("%s passthrough decoder 0x%x", thru[kind].name, (unsigned)ret);
            registered[kind] = 1;
        }
        attr->type = thru[kind].id;
        attr->dec_mode = DEC_MODE_THRU;
        attr->private_data = NULL;
        attr->private_size = 0;
    }
    ret = api.set_attr(player, ATTR_ADEC, buffer);
    if (ret != 0)
    {
        av_log_line("%s refused: 0x%x", AUDIO_PCM != kind ? thru[kind].name : "PCM", (unsigned)ret);
        return -1;
    }
    av_log_line("audio goes to the %s decoder", AUDIO_PCM != kind ? thru[kind].name :
                plain_pcm ? "PCM" : "Blu-ray LPCM");
    audio_failed = 0;
    start_channel(CHAN_AUD);
    return 0;
}

static void close_player(void)
{
    stop_channel(CHAN_AUD, STOP_BLACK);
    stop_channel(CHAN_VID, STOP_BLACK);
    if (have_window)
    {
        api.enable_window(window, 0);
        api.detach_window(window, player);
        api.destroy_window(window);
        have_window = 0;
    }
    destroy_track();
    video_seen = audio_seen = 0;
    if (have_audio)
    {
        api.chn_close(player, CHAN_AUD);
        have_audio = 0;
    }
    if (have_video)
    {
        api.chn_close(player, CHAN_VID);
        have_video = 0;
    }
    if (have_player)
    {
        api.destroy(player);
        have_player = 0;
    }
    audio_configured = 0;
}

/* Fast and slow forward of the decoder: speed in thousandths, without sound */
static int set_trick(uint32_t thousandths)
{
    const tplay_opt_t opt = { 0, thousandths / 1000, thousandths % 1000 };
    int32_t ret;

    if (!have_player || !video_running || !api.tplay)
        return -1;
    stop_channel(CHAN_AUD, STOP_STILL);
    ret = api.tplay(player, &opt);
    if (ret != 0)
    {
        av_log_line("trick mode %u/1000 refused: 0x%x", (unsigned)thousandths, (unsigned)ret);
        if (!trick)
            start_channel(CHAN_AUD);
        return -1;
    }
    trick = 1;
    paused = 0;
    return 0;
}

static void end_trick(void)
{
    if (!trick)
        return;
    api.resume(player, NULL);
    trick = 0;
    paused = 0;
    start_channel(CHAN_AUD);
}

/* The audio delay enigma2 has set (service and general one together):
 * ms, later is positive. The proc holds it in 90 kHz ticks, hex. */
static int audio_delay_ms(int bitstream)
{
    static time_t read_at;
    static int delay, read_bitstream;
    const time_t now = time(NULL);
    char text[32];
    FILE *file;

    if (now == read_at && bitstream == read_bitstream)
        return delay;
    read_at = now;
    read_bitstream = bitstream;
    file = fopen(bitstream ? "/proc/stb/audio/audio_delay_bitstream" : "/proc/stb/audio/audio_delay_pcm", "r");
    if (!file)
        return delay;
    if (fgets(text, sizeof(text), file))
    {
        const int value = (int32_t)strtoul(text, NULL, 16) / 90;

        /* more than enigma2 offers: not the number expected there */
        delay = value > -10000 && value < 10000 ? value : 0;
    }
    fclose(file);
    return delay;
}

/* ************************************************************** writing */

/* Waits for room without the lock. A pause waits here, as a write to the DVB
 * device does. 1: written, 0: dropped, -1: error */
static int push(Context_t *context, int buf_id, const uint8_t *data, uint32_t len, uint32_t pts_ms, int is_video)
{
    const unsigned entry = generation;
    unsigned waited = 0;

    while (!PlaybackDieNow(0) && entry == generation && !context->playback->isSeeking &&
           (is_video || !context->playback->isAudioSwitching))
    {
        stream_buf_t buf;
        int32_t ret = -1;

        pthread_mutex_lock(&lock);
        /* a decoder that did not start takes nothing: do not wait for it */
        if (!(is_video ? video_running : audio_running))
        {
            pthread_mutex_unlock(&lock);
            return -1;
        }
        if (entry == generation)
        {
            ret = api.get_buf(player, buf_id, len, &buf, 0);
            if (ret == 0)
            {
                memcpy(buf.data, data, len);
                ret = api.put_buf(player, buf_id, len, pts_ms);
                pthread_mutex_unlock(&lock);
                return ret == 0 ? 1 : -1;
            }
        }
        pthread_mutex_unlock(&lock);
        /* after 3 s: paused is the only good reason for a full buffer */
        if (++waited == 600 && !paused)
            av_log_line("%s decoder takes no data: 0x%x, %u bytes", is_video ? "video" : "audio",
                        (unsigned)ret, (unsigned)len);
        usleep(5000);
    }
    return 0;
}

/* WriteV of the video writers: one PES packet, gathered */
static ssize_t gather(int fd, const struct iovec *iov, int count)
{
    ssize_t total = 0;
    int i;

    for (i = 0; i < count; i++)
    {
        if (packet_size + iov[i].iov_len > packet_room)
        {
            const size_t room = (packet_size + iov[i].iov_len) * 2;
            uint8_t *grown = realloc(packet, room);

            if (!grown)
                return -1;
            packet = grown;
            packet_room = room;
        }
        memcpy(packet + packet_size, iov[i].iov_base, iov[i].iov_len);
        packet_size += iov[i].iov_len;
        total += iov[i].iov_len;
    }
    return total;
}

/* the elementary stream behind the PES header, if there is one: 00 00 01 Ex is
 * no start code of the streams taken here. The H.264 and HEVC writers put a
 * marker for the DVB driver behind the header (00 00 01 31 and a version). */
static const uint8_t *payload(const uint8_t *data, size_t *size, int marker)
{
    if (*size >= 9 && 0 == data[0] && 0 == data[1] && 1 == data[2] && 0xe0 == (data[3] & 0xf0))
    {
        const size_t header = 9 + data[8];

        if (header <= *size)
        {
            *size -= header;
            data += header;
            if (marker && *size >= 5 && 0 == data[0] && 0 == data[1] && 1 == data[2] &&
                PES_VERSION_FAKE_START_CODE == data[3])
            {
                *size -= 5;
                data += 5;
            }
        }
    }
    return data;
}

static int write_video(Context_t *context, AudioVideoOut_t *out)
{
    WriterAVCallData_t call;
    Writer_t *writer;
    char *encoding = NULL;
    const uint8_t *es;
    size_t size;
    uint32_t pts_ms;
    int codec;

    context->manager->video->Command(context, MANAGER_GETENCODING, &encoding);
    codec = vcodec_of(encoding);
    writer = codec >= 0 ? getWriter(encoding) : NULL;
    free(encoding);
    if (!writer || !writer->writeData)
        return -1;

    memset(&call, 0, sizeof(call));
    call.fd           = null_fd;   /* the writers want one; their ioctls fail on it */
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
    call.WriteV       = gather;

    packet_size = 0;
    if (!video_seen)
        av_log_line("first video packet, %u bytes", (unsigned)out->len);
    video_seen = 1;
    if (writer->writeData(&call) < 0)
        return -1;
    size = packet_size;
    if (!size)
        return 0;
    es = payload(packet, &size, VCODEC_H264 == codec || VCODEC_HEVC == codec);
    pts_ms = out->pts >= 0 && out->pts != INVALID_PTS_VALUE ? (uint32_t)(out->pts / 90) : NO_PTS_MS;

    pthread_mutex_lock(&lock);
    /* winding shows the pictures as they come */
    set_sync(context->playback->isForwarding || context->playback->BackWard || context->playback->SlowMotion ||
             !have_audio ? SYNC_NONE : SYNC_AUDIO);
    pthread_mutex_unlock(&lock);

    return push(context, BUF_VID, es, size, pts_ms, 1) < 0 ? -1 : 0;
}

/* the frames of a bitstream, as the demuxer gives them */
static int write_thru(Context_t *context, AudioVideoOut_t *out, int kind)
{
    uint32_t pts_ms = NO_PTS_MS;
    int ready;

    if (muted || trick || context->playback->isForwarding || context->playback->BackWard || context->playback->SlowMotion)
        return 0;

    pthread_mutex_lock(&lock);
    if (have_audio && (!audio_configured || kind != audio_kind))
        configure_audio(kind, LPCM_RATE);
    else
        start_channel(CHAN_AUD);
    ready = audio_running;
    pthread_mutex_unlock(&lock);
    if (!ready)
        return -1;

    if (out->pts >= 0 && out->pts != INVALID_PTS_VALUE)
    {
        int64_t ms = out->pts / 90;

        if (have_video)
            ms += audio_delay_ms(1);
        pts_ms = ms > 0 ? (uint32_t)ms : 0;
    }
    return push(context, BUF_AUD, out->data, out->len, pts_ms, 0) < 0 ? -1 : 0;
}

static int write_audio(Context_t *context, AudioVideoOut_t *out)
{
    const pcmPrivateData_t *pcm = (const pcmPrivateData_t *)out->extradata;
    const uint8_t *data = out->data;
    const uint32_t len = out->len & ~3u;
    uint32_t done = 0;
    int64_t start_ms = -1;
    int ready = 0;
    char *encoding = NULL;
    int kind;

    context->manager->audio->Command(context, MANAGER_GETENCODING, &encoding);
    kind = audio_kind_of(encoding);
    if (!audio_seen)
        av_log_line("first audio packet, %s, %u bytes", encoding ? encoding : "?", (unsigned)out->len);
    audio_seen = 1;
    free(encoding);
    if (AUDIO_PCM != kind)
        return write_thru(context, out, kind);

    /* else the decoded PCM of the container */
    if (!pcm || out->extralen < sizeof(*pcm) || pcm->sample_rate <= 0 || pcm->channels != 2 ||
        (!plain_pcm && pcm->sample_rate != LPCM_RATE))
        return -1;
    if (muted || trick || context->playback->isForwarding || context->playback->BackWard || context->playback->SlowMotion)
        return 0;

    pthread_mutex_lock(&lock);
    if (have_audio && (!audio_configured || AUDIO_PCM != audio_kind || pcm->sample_rate != audio_rate))
        configure_audio(AUDIO_PCM, pcm->sample_rate);
    else
        start_channel(CHAN_AUD);
    ready = audio_running;
    pthread_mutex_unlock(&lock);
    if (!ready)
        return -1;

    if (out->pts >= 0 && out->pts != INVALID_PTS_VALUE)
    {
        start_ms = out->pts / 90;
        /* the audio clock leads: a later time stamp makes the sound come later */
        if (have_video)
            start_ms += audio_delay_ms(0);
        if (start_ms < 0)
            start_ms = 0;
    }
    while (plain_pcm && done < len)
    {
        const uint32_t piece = len - done > ES_PIECE_MAX ? ES_PIECE_MAX : len - done;
        const int ret = push(context, BUF_AUD, data + done, piece,
                             start_ms < 0 ? NO_PTS_MS : (uint32_t)(start_ms + done * 1000ull / (pcm->sample_rate * 4)), 0);

        if (ret <= 0)
            return ret;
        done += piece;
    }

    /* what a stop or a seek left behind is not wanted */
    if (lpcm_generation != generation)
    {
        lpcm_generation = generation;
        lpcm_filled = 0;
    }

    while (done < len)
    {
        uint32_t i, piece = LPCM_DATA - lpcm_filled;
        uint8_t *to = lpcm + LPCM_HEADER + lpcm_filled;
        int ret;

        if (piece > len - done)
            piece = len - done;
        if (!lpcm_filled)
            lpcm_pts_ms = start_ms < 0 ? NO_PTS_MS : (uint32_t)(start_ms + done / LPCM_BYTES_PER_MS);
        /* the samples are big endian there */
        for (i = 0; i < piece; i += 2)
        {
            to[i] = data[done + i + 1];
            to[i + 1] = data[done + i];
        }
        done += piece;
        lpcm_filled += piece;
        if (lpcm_filled < LPCM_DATA)
            break;                      /* the rest comes with the next packet */

        /* size of the samples, stereo (3) at 48 kHz (1), 16 bit */
        lpcm[0] = LPCM_DATA >> 8;
        lpcm[1] = LPCM_DATA & 0xff;
        lpcm[2] = 0x31;
        lpcm[3] = 0x40;
        lpcm_filled = 0;
        ret = push(context, BUF_AUD, lpcm, sizeof(lpcm), lpcm_pts_ms, 0);
        if (ret <= 0)
            return ret;
    }
    return 0;
}

static int32_t Write(void *_context, void *_out)
{
    Context_t *context = (Context_t *)_context;
    AudioVideoOut_t *out = (AudioVideoOut_t *)_out;

    if (!out || !have_player)
        return -1;
    if (!strcmp("video", out->type))
        return write_video(context, out);
    if (!strcmp("audio", out->type))
        return write_audio(context, out);
    return -1;
}

/* ************************************************************* commands */

/* the writers send their headers again after a stop of the decoder */
static void reset_writer(Context_t *context)
{
    char *encoding = NULL;
    Writer_t *writer;

    context->manager->video->Command(context, MANAGER_GETENCODING, &encoding);
    writer = vcodec_of(encoding) >= 0 ? getWriter(encoding) : NULL;
    free(encoding);
    if (writer && writer->reset)
        writer->reset();
}

/* the PTS of what is on the screen, without video of what is heard */
static uint64_t current_pts(void)
{
    uint32_t status[256];
    uint32_t ms;

    if (!have_player)
        return 0;
    memset(status, 0, sizeof(status));
    if (api.get_status(player, status) != 0)
        return 0;
    /* HI_UNF_SYNC_STATUS_S: word 2 last audio PTS, word 3 last video PTS */
    ms = status[have_video ? 3 : 2];
    return NO_PTS_MS == ms ? 0 : (uint64_t)ms * 90;
}

/* the end of the file: until the clock stands still, 15 s at most */
static void drain(Context_t *context)
{
    uint64_t last = 0;
    int same = 0, i;

    for (i = 0; i < 150 && same < 5; i++)
    {
        uint64_t pts;

        if (PlaybackDieNow(0) || context->playback->isSeeking || paused)
            return;
        usleep(100000);
        pthread_mutex_lock(&lock);
        pts = current_pts();
        pthread_mutex_unlock(&lock);
        same = pts == last ? same + 1 : 0;
        last = pts;
    }
}

/* what the decoder says about the picture. 0: nothing decoded yet */
typedef struct {
    int width, height, frame_rate, progressive;
    int aspect_width, aspect_height;   /* of the picture on the screen, 0 unknown */
} video_info_t;

static int decoder_video_info(video_info_t *info)
{
    uint32_t data[256];
    int32_t ret = -1;

    memset(data, 0, sizeof(data));
    pthread_mutex_lock(&lock);
    if (have_video && api.get_stream_info)
        ret = api.get_stream_info(player, data);
    pthread_mutex_unlock(&lock);
    /* HI_UNF_VCODEC_STREAMINFO_S: progressive 6, aspect 7 and 8, frame rate 10 and 11, size 12 and 13 */
    if (ret != 0 || 0 == data[12] || data[12] > 8192 || 0 == data[13] || data[13] > 8192)
        return 0;
    info->progressive = data[6] ? 1 : 0;
    info->frame_rate = data[10] <= 300 && data[11] < 1000 ? (int)(data[10] * 1000 + data[11]) : 0;
    info->width = data[12];
    info->height = data[13];
    info->aspect_width = data[7] <= 8192 ? data[7] : 0;
    info->aspect_height = data[8] <= 8192 ? data[8] : 0;
    return 1;
}

/* a line of /proc/stb/video, empty when there is none */
static void video_setting(const char *name, char *value, size_t size)
{
    char path[64];
    FILE *file;

    value[0] = 0;
    snprintf(path, sizeof(path), "/proc/stb/video/%s", name);
    file = fopen(path, "r");
    if (!file)
        return;
    if (!fgets(value, size, file))
        value[0] = 0;
    fclose(file);
    value[strcspn(value, "\r\n")] = 0;
}

/* enigma2's "display 4:3 content as" (policy) and "display 16:9 content as" (policy2). The names of
 * policy are the driver's: there "panscan" is pillarbox and "letterbox" is pan&scan, see AVSwitch.py */
static int aspect_conversion(const video_info_t *info)
{
    double shape = (double)info->width / info->height;
    char policy[32];

    if (info->aspect_width > 0 && info->aspect_height > 0)
    {
        const double given = (double)info->aspect_width / info->aspect_height;

        if (given > 1.0 && given < 2.8)
            shape = given;
    }
    if (shape < 1.5)
    {
        video_setting("policy", policy, sizeof(policy));
        if (!strcmp(policy, "letterbox"))
            return ASPECT_PAN_SCAN;
        if (!strcmp(policy, "bestfit") || !strcmp(policy, "scale") || !strcmp(policy, "nonlinear"))
            return ASPECT_IGNORE;
        return ASPECT_LETTERBOX;
    }
    video_setting("policy2", policy, sizeof(policy));
    if (!strcmp(policy, "panscan"))
        return ASPECT_PAN_SCAN;
    if (!strcmp(policy, "scale") || !strcmp(policy, "bestfit"))
        return ASPECT_IGNORE;
    return ASPECT_LETTERBOX;
}

/* Follows the position (every 100 ms) and the aspect (every second): both change
 * while paused too, when nothing is written */
static void *window_follow(void *unused)
{
    unsigned tick = 0;

    (void)unused;
    while (!window_thread_quit)
    {
        int32_t rect[4];
        video_info_t info;
        int conversion = -1;
        const int second = 0 == tick++ % 10;
        int placed;

        if (second && decoder_video_info(&info))
            conversion = aspect_conversion(&info);
        placed = window_position(rect);

        pthread_mutex_lock(&lock);
        if (have_window && pip)
        {
            if (placed != window_shown && 0 == api.enable_window(window, placed))
                window_shown = placed;
            /* above the main picture, also when that one is started later */
            if (second && api.window_zorder)
                api.window_zorder(window, ZORDER_MOVETOP);
        }
        if (have_window && (!pip || placed))
        {
            window_attr_t wanted = window_attr;

            memcpy(wanted.out_rect, rect, sizeof(rect));
            if (conversion >= 0)
                wanted.aspect[0] = conversion;
            if (memcmp(&wanted, &window_attr, sizeof(wanted)))
            {
                const int32_t ret = api.set_window_attr(window, &wanted);

                av_log_line("window %d,%d %dx%d, aspect conversion %d: 0x%x", (int)rect[0], (int)rect[1],
                            (int)rect[2], (int)rect[3], (int)wanted.aspect[0], (unsigned)ret);
                if (0 == ret)
                    window_attr = wanted;
            }
        }
        pthread_mutex_unlock(&lock);
        usleep(100000);
    }
    return NULL;
}

static void start_window_thread(void)
{
    if (window_thread_running || !have_window || !api.set_window_attr)
        return;
    window_thread_quit = 0;
    window_thread_running = 0 == pthread_create(&window_thread, NULL, window_follow, NULL);
}

/* without the lock: the thread takes it */
static void stop_window_thread(void)
{
    if (!window_thread_running)
        return;
    window_thread_quit = 1;
    pthread_join(window_thread, NULL);
    window_thread_running = 0;
}

static int open_type(Context_t *context, const char *type)
{
    int ret;

    pthread_mutex_lock(&lock);
    if (null_fd < 0)
        null_fd = open("/dev/null", O_WRONLY | O_CLOEXEC);
    if (!strcmp(type, "video"))
    {
        char *encoding = NULL;

        context->manager->video->Command(context, MANAGER_GETENCODING, &encoding);
        ret = open_video(encoding);
        free(encoding);
        reset_writer(context);
    }
    else
        ret = open_audio();
    pthread_mutex_unlock(&lock);
    start_window_thread();
    return ret;
}

static int Command(void *_context, OutputCmd_t command, void *argument)
{
    Context_t *context = (Context_t *)_context;
    int video = 0;
    int ret = 0;

    /* only these come with "video" or "audio": others bring numbers */
    if (OUTPUT_OPEN == command || OUTPUT_CLOSE == command || OUTPUT_FLUSH == command ||
        OUTPUT_PLAY == command || OUTPUT_STOP == command || OUTPUT_CLEAR == command ||
        OUTPUT_SWITCH == command || OUTPUT_FASTFORWARD == command || OUTPUT_SLOWMOTION == command)
        video = argument && !strcmp("video", (const char *)argument);

    switch (command)
    {
    case OUTPUT_OPEN:
        return open_type(context, (const char *)argument);
    case OUTPUT_FLUSH:
        /* once, video and audio end together */
        if (video || !have_video)
            drain(context);
        return 0;
    case OUTPUT_GET_FRAME_COUNT:
    case OUTPUT_SET_BUFFER_SIZE:
        return -1;
    case OUTPUT_GET_PROGRESSIVE:
    {
        video_info_t info;

        *(int *)argument = decoder_video_info(&info) ? info.progressive : -1;
        return 0;
    }
    case OUTPUT_GET_VIDEO_INFO:
    {
        TrackDescription_t *description = (TrackDescription_t *)argument;
        video_info_t info;

        if (!decoder_video_info(&info))
            return 0;
        /* FFmpeg did not see a picture: its frame rate is a guess too */
        if (description->width <= 0 || description->height <= 0)
        {
            description->width = info.width;
            description->height = info.height;
            if (info.frame_rate > 0)
                description->frame_rate = info.frame_rate;
        }
        if (description->progressive == -1)
            description->progressive = info.progressive;
        return 0;
    }
    default:
        break;
    }

    /* what waits for room in push() is not wanted any more */
    if (OUTPUT_STOP == command || OUTPUT_CLOSE == command || OUTPUT_CLEAR == command || OUTPUT_SWITCH == command)
        generation++;
    if (OUTPUT_CLOSE == command)
        stop_window_thread();

    pthread_mutex_lock(&lock);
    switch (command)
    {
    case OUTPUT_PLAY:
        paused = 0;
        start_channel(video ? CHAN_VID : CHAN_AUD);
        break;
    case OUTPUT_STOP:
        stop_channel(video ? CHAN_VID : CHAN_AUD, STOP_BLACK);
        break;
    case OUTPUT_CLOSE:
        /* one player: closed with whichever comes last */
        if (video)
            stop_channel(CHAN_VID, STOP_BLACK);
        if (!video || !context->playback->isAudio)
            close_player();
        break;
    case OUTPUT_CLEAR:
    case OUTPUT_SWITCH:
        stop_channel(video ? CHAN_VID : CHAN_AUD, STOP_STILL);
        if (video)
        {
            reset_writer(context);
            start_channel(CHAN_VID);
        }
        else if (OUTPUT_SWITCH == command)
            audio_configured = 0;   /* the next packet starts it */
        else
            start_channel(CHAN_AUD);
        break;
    case OUTPUT_PAUSE:
        if (!paused && have_player)
            api.pause(player, NULL);
        paused = 1;
        break;
    case OUTPUT_CONTINUE:
        if (trick)
            end_trick();
        else if (have_player)
            api.resume(player, NULL);
        paused = 0;
        break;
    case OUTPUT_FASTFORWARD:
        if (!video)
            break;
        if (context->playback->isForwarding && context->playback->Speed > 1)
            ret = set_trick(context->playback->Speed * 1000);
        else
            end_trick();
        break;
    case OUTPUT_SLOWMOTION:
        /* 1/2, 1/4, 1/8 of the normal speed */
        if (video)
            ret = context->playback->SlowMotion > 1 ? set_trick(1000 / context->playback->SlowMotion) : -1;
        break;
    case OUTPUT_REVERSE:
        ret = -1;
        break;
    case OUTPUT_AUDIOMUTE:
        muted = argument && '1' == *(const char *)argument;
        break;
    case OUTPUT_PTS:
        *(unsigned long long *)argument = current_pts();
        ret = *(unsigned long long *)argument ? 0 : -1;
        break;
    case OUTPUT_GET_BUFFER_SIZE:
        *(uint32_t *)argument = 0;
        break;
    case OUTPUT_AVSYNC:
    case OUTPUT_AUDIO_CHANNEL:
    case OUTPUT_DISCONTINUITY_REVERSE:
        break;
    default:
        ret = -1;
        break;
    }
    pthread_mutex_unlock(&lock);
    return ret;
}

static char *Capabilities[] = { "audio", "video", NULL };

struct Output_s HisiAvPlayOutput = {
    "HisiAvPlay",
    &Command,
    &Write,
    Capabilities
};
