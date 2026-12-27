/*
 * TrueHD and DTS(-HD) passthrough on HiSilicon receivers, the way hiplayer
 * does it: not through the DVB audio device but as an audio track of the SoC
 * (/dev/hi_ao, through libhi_msp.so). The IEC 61937 bursts come from the
 * passthrough codecs of the receiver (libHA.AUDIO.*PASSTHROUGH).
 *
 * There are no HiSilicon SDK headers here: the structures and numbers below
 * were read from the disassembly of the vendor libraries (3798mv200).
 *
 * The Dolby Digital (Plus) of the transcoder goes the same way; its IEC 61937
 * bursts are built here, no codec of the receiver is involved.
 *
 * The writer thread only queues the elementary stream. The output thread packs
 * it and sends each burst when the video clock reaches its time.
 *
 * The PCM that goes along with a burst is silence: outputs that cannot take
 * the bitstream (analogue, TV speakers) play nothing for these tracks.
 *
 * /tmp/ffplayer_no_hiao: this output is not used.
 * /tmp/ffplayer_hiao_delay: lip sync in milliseconds, positive is later.
 *
 * Creating a master track takes that role from the track which has it (the one
 * of the DVB audio decoder), and destroying ours does not give it back: the
 * DVB audio device then plays stereo PCM only, until a reboot. So the former
 * master is noted and made master again, see restore_master().
 */
#include <dlfcn.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/dvb/audio.h>

#include "bcm_ioctls.h"
#include "common.h"
#include "debug.h"
#include "misc.h"
#include "writer.h"
#include "hisi_ao.h"
#include "writer/mipsel/dts_frame.h"

#define HISI_LIBDIR       "/usr/lib/hisilicon/"
#define QUEUE_MAX_BYTES   (16 * 1024 * 1024)
#define INPUT_SIZE        (256 * 1024)
#define BITS_SIZE         (128 * 1024)
#define PCM_SAMPLES_MAX   8192
#define TRUEHD_SAMPLES    960             /* one MAT frame: 24 x 40 */
#define DOLBY_SAMPLES     1536            /* one frame of the AC-3 / E-AC-3 encoder */
#define AC3_BURST         6144            /* IEC 61937: 1536 x 4 */
#define EAC3_BURST        24576           /* four times the rate of AC-3 */
#define AO_BUFFER_FULL    0x80130046u
#define TRACK_MASTER      0               /* only the master track passes bitstreams */
#define TRACK_SLAVE       1
#define TRACK_HANDLE      0x00110000u     /* HI_ID_AO, the track number in the low bits */
#define TRACK_COUNT       32
#define NO_TRACK          0xffffffffu
#define PORT_SPDIF        3               /* HI_UNF_SND_OUTPUTPORT_E */
#define PORT_HDMI         4
#define PORT_MODE_RAW     1               /* a bitstream goes out as it is, 0: PCM */
#define NO_MODE           (-1)
#define LEAD_MS           200             /* how far audio is sent ahead of the video */
#define NO_PTS            ((int64_t)-1)

/* HI_UNF_AO_FRAMEINFO_S */
typedef struct {
    int32_t   bit_depth;
    int32_t   interleaved;
    uint32_t  sample_rate;
    uint32_t  channels;
    uint32_t  pts_ms;
    void     *pcm;
    void     *bits;
    uint32_t  pcm_samples;
    uint32_t  bits_bytes;     /* DTS: core | HD << 16 */
    uint32_t  index;
    uint32_t  data_type;      /* 0: taken from the burst header */
} hisi_frame_t;

/* in and out structures of the HA codecs: only these words are used */
typedef struct {
    uint32_t  unused;
    uint8_t  *data;
    int32_t   size;
    uint32_t  pad[13];
} ha_stream_t;

typedef struct {
    uint32_t  word[16];       /* [0] PCM buffer, [2] burst buffer, [7] burst bytes */
} ha_output_t;

typedef int32_t (*ha_init_t)(void **decoder, const uint32_t *param);
typedef int32_t (*ha_deinit_t)(void *decoder);
typedef int32_t (*ha_decode_t)(void *decoder, ha_stream_t *in, ha_output_t *out);

typedef struct {
    ha_init_t    init;
    ha_deinit_t  deinit;
    ha_decode_t  decode;
} ha_codec_t;

enum { KIND_DTS, KIND_TRUEHD, KIND_AC3, KIND_EAC3 };

typedef struct packet_s {
    struct packet_s *next;
    int64_t          pts;
    uint32_t         len;
    int              kind;
    uint8_t          data[];
} packet_t;

static int32_t (*sys_init)(void);
static int32_t (*snd_init)(void);
static int32_t (*snd_get_open_attr)(int, void *);
static int32_t (*snd_open)(int, void *);
static int32_t (*snd_get_track_attr)(int, void *);
static int32_t (*snd_create_track)(int, void *, uint32_t *);
static int32_t (*snd_destroy_track)(uint32_t);
static int32_t (*snd_send)(uint32_t, hisi_frame_t *);
static int32_t (*snd_get_attr)(uint32_t, void *);
static int32_t (*snd_set_attr)(uint32_t, void *);
/* (sound device, port, mode), for HDMI and for S/PDIF */
static int32_t (*snd_get_hdmi_mode)(int, int, int *);
static int32_t (*snd_set_hdmi_mode)(int, int, int);
static int32_t (*snd_get_spdif_mode)(int, int, int *);
static int32_t (*snd_set_spdif_mode)(int, int, int);
static int former_hdmi_mode = NO_MODE, former_spdif_mode = NO_MODE;
static ha_codec_t codec_truehd, codec_dts;
static uint32_t former_master = NO_TRACK;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t       thread;
static int             running;
static volatile int    quit;
static volatile unsigned generation;      /* a flush: what is queued or waiting is dropped */
static packet_t       *head, *tail;
static size_t          queued;

/* into the ring of the last lines and the --log file */
#define ao_log(fmt, x...) log_write(0, "[hi_ao] " fmt "\n", ## x)

/* ************************************************************ libraries */

static int load_codec(const char *name, ha_codec_t *codec)
{
    void *lib = dlopen(name, RTLD_NOW);
    void **entry = lib ? (void **)dlsym(lib, "ha_audio_decode_entry") : NULL;

    if (!entry)
        return 0;
    /* HI_HA_DECODE_S: words 6, 7 and 11 */
    codec->init = (ha_init_t)entry[6];
    codec->deinit = (ha_deinit_t)entry[7];
    codec->decode = (ha_decode_t)entry[11];
    return 1;
}

static int load_libraries(void)
{
    /* the vendor libraries name no dependencies: what they use is loaded first */
    static const char *deps[] = { "librt.so.1", "libm.so.6", HISI_LIBDIR "libjpeg.so.62" };
    void *common, *msp;
    size_t i;

    for (i = 0; i < sizeof(deps) / sizeof(deps[0]); i++)
        dlopen(deps[i], RTLD_LAZY | RTLD_GLOBAL);
    common = dlopen(HISI_LIBDIR "libhi_common.so", RTLD_LAZY | RTLD_GLOBAL);
    msp = common ? dlopen(HISI_LIBDIR "libhi_msp.so", RTLD_LAZY | RTLD_GLOBAL) : NULL;
    if (!msp)
    {
        const char *err = dlerror();
        ao_log("cannot load the HiSilicon libraries: %s", err ? err : "?");
        return 0;
    }

    sys_init = dlsym(common, "HI_SYS_Init");
    snd_init = dlsym(msp, "HI_UNF_SND_Init");
    snd_get_open_attr = dlsym(msp, "HI_UNF_SND_GetDefaultOpenAttr");
    snd_open = dlsym(msp, "HI_UNF_SND_Open");
    snd_get_track_attr = dlsym(msp, "HI_UNF_SND_GetDefaultTrackAttr");
    snd_create_track = dlsym(msp, "HI_UNF_SND_CreateTrack");
    snd_destroy_track = dlsym(msp, "HI_UNF_SND_DestroyTrack");
    snd_send = dlsym(msp, "HI_UNF_SND_SendTrackData");
    snd_get_attr = dlsym(msp, "HI_UNF_SND_GetTrackAttr");
    snd_set_attr = dlsym(msp, "HI_UNF_SND_SetTrackAttr");
    snd_get_hdmi_mode = dlsym(msp, "HI_UNF_SND_GetHdmiMode");
    snd_set_hdmi_mode = dlsym(msp, "HI_UNF_SND_SetHdmiMode");
    snd_get_spdif_mode = dlsym(msp, "HI_UNF_SND_GetSpdifMode");
    snd_set_spdif_mode = dlsym(msp, "HI_UNF_SND_SetSpdifMode");

    return sys_init && snd_init && snd_get_open_attr && snd_open && snd_get_track_attr &&
           snd_create_track && snd_destroy_track && snd_send &&
           load_codec(HISI_LIBDIR "libHA.AUDIO.TRUEHDPASSTHROUGH.decode.so", &codec_truehd) &&
           load_codec(HISI_LIBDIR "libHA.AUDIO.DTSPASSTHROUGH.decode.so", &codec_dts);
}

int HisiAoAvailable(void)
{
    static int usable = -1;

    if (usable < 0)
    {
        char mode[32] = "";
        FILE *file;

        usable = 0;
        if (STB_HISILICON != GetSTBType())
        {
            ao_log("not used: the box is not seen as HiSilicon");
            return 0;
        }
        if (0 == access("/tmp/ffplayer_no_hiao", F_OK))
        {
            ao_log("not used: /tmp/ffplayer_no_hiao exists");
            return 0;
        }
        file = fopen("/proc/stb/audio/ac3", "r");
        if (file)
        {
            if (!fgets(mode, sizeof(mode), file))
                mode[0] = 0;
            fclose(file);
        }
        if (strncmp(mode, "passthrough", 11))
        {
            ao_log("not used: /proc/stb/audio/ac3 is '%.*s'", (int)strcspn(mode, "\r\n"), mode);
            return 0;
        }
        usable = load_libraries();
        ao_log("%s", usable ? "used" : "not used: a library, codec or function is missing");
    }
    return usable;
}

/* ************************************************************** output */

/* HI_UNF_AUDIOTRACK_ATTR_S, the track type is the first word */
static uint32_t attr_of_track[64];

/* logs the tracks there are, returns the master one */
static uint32_t find_master(const char *when)
{
    uint32_t i, master = NO_TRACK;

    if (!snd_get_attr)
        return NO_TRACK;
    for (i = 0; i < TRACK_COUNT; i++)
    {
        if (snd_get_attr(TRACK_HANDLE | i, attr_of_track) != 0)
            continue;
        ao_log("%s: track 0x%x type %u", when, (unsigned)(TRACK_HANDLE | i), (unsigned)attr_of_track[0]);
        if (attr_of_track[0] == TRACK_MASTER)
            master = TRACK_HANDLE | i;
    }
    return master;
}

static int32_t set_track_type(uint32_t track, uint32_t type)
{
    int32_t ret = snd_get_attr(track, attr_of_track);

    if (ret == 0)
    {
        attr_of_track[0] = type;
        ret = snd_set_attr(track, attr_of_track);
    }
    return ret;
}

/* after our track is gone */
static void restore_master(void)
{
    int32_t ret;

    if (former_master == NO_TRACK || !snd_set_attr)
    {
        ao_log("no former master to restore");
        return;
    }
    ret = set_track_type(former_master, TRACK_MASTER);
    ao_log("track 0x%x master again: 0x%x", (unsigned)former_master, (unsigned)ret);
    find_master("after");
}

/* The HDMI and S/PDIF outputs take the bitstream only in raw mode. The player
 * daemon of the receiver (libreader) sets that for its own passthrough and PCM
 * otherwise, so it cannot be relied on for this track. */
static void set_raw_output(void)
{
    int32_t hdmi = -1, spdif = -1;
    int mode = 0;

    if (snd_set_hdmi_mode)
    {
        if (former_hdmi_mode == NO_MODE && snd_get_hdmi_mode && snd_get_hdmi_mode(0, PORT_HDMI, &mode) == 0)
            former_hdmi_mode = mode;
        hdmi = snd_set_hdmi_mode(0, PORT_HDMI, PORT_MODE_RAW);
    }
    if (snd_set_spdif_mode)
    {
        if (former_spdif_mode == NO_MODE && snd_get_spdif_mode && snd_get_spdif_mode(0, PORT_SPDIF, &mode) == 0)
            former_spdif_mode = mode;
        spdif = snd_set_spdif_mode(0, PORT_SPDIF, PORT_MODE_RAW);
    }
    ao_log("raw output: hdmi 0x%x (was %d), spdif 0x%x (was %d)", (unsigned)hdmi, former_hdmi_mode,
           (unsigned)spdif, former_spdif_mode);
}

static void restore_output(void)
{
    if (former_hdmi_mode != NO_MODE && snd_set_hdmi_mode)
        snd_set_hdmi_mode(0, PORT_HDMI, former_hdmi_mode);
    if (former_spdif_mode != NO_MODE && snd_set_spdif_mode)
        snd_set_spdif_mode(0, PORT_SPDIF, former_spdif_mode);
    former_hdmi_mode = former_spdif_mode = NO_MODE;
}

static int open_track(uint32_t *track)
{
    static int opened, holds;
    /* larger than the structures of the library (0x250 and 24 bytes) */
    static uint32_t open_attr[512], track_attr[64];
    int32_t ret;

    if (!opened)
    {
        sys_init();
        snd_init();
        /* the sound device is normally open already: a failure is not final */
        ret = snd_get_open_attr(0, open_attr);
        if (ret == 0)
            ret = snd_open(0, open_attr);
        ao_log("sound open 0x%x", (unsigned)ret);
        opened = 1;
    }
    former_master = find_master("before");
    ret = snd_get_track_attr(TRACK_MASTER, track_attr);
    if (ret == 0)
        ret = snd_create_track(0, track_attr, track);
    /* refused while the other track is the master, not every time: take the
     * role from that one first */
    if (ret != 0 && former_master != NO_TRACK && snd_set_attr)
    {
        const int32_t demoted = set_track_type(former_master, TRACK_SLAVE);

        ao_log("no master track: 0x%x, track 0x%x set to slave: 0x%x", (unsigned)ret,
               (unsigned)former_master, (unsigned)demoted);
        ret = snd_get_track_attr(TRACK_MASTER, track_attr);
        if (ret == 0)
            ret = snd_create_track(0, track_attr, track);
        if (ret != 0 && demoted == 0)
            set_track_type(former_master, TRACK_MASTER);
    }
    /* The master is the track of the receiver player daemon, in use as long as
     * the DVB audio decoder runs: stop that one while ours is created. It is
     * started again, the drivers switch the display mode with it. */
    if (ret != 0 && holds < 3 && LinuxDvbAudioHold(1) == 0)
    {
        holds++;
        usleep(100000);
        ret = snd_get_track_attr(TRACK_MASTER, track_attr);
        if (ret == 0)
            ret = snd_create_track(0, track_attr, track);
        ao_log("with the DVB audio decoder stopped: 0x%x, started again: %d", (unsigned)ret,
               LinuxDvbAudioHold(0));
    }
    if (ret != 0)
    {
        ao_log("no master track: 0x%x", (unsigned)ret);
        return 0;
    }
    holds = 0;
    ao_log("track 0x%x", (unsigned)*track);
    find_master("with ours");
    set_raw_output();
    return 1;
}

static int read_delay(void)
{
    char text[16] = "";
    FILE *file = fopen("/tmp/ffplayer_hiao_delay", "r");

    if (!file)
        return 0;
    if (!fgets(text, sizeof(text), file))
        text[0] = 0;
    fclose(file);
    return atoi(text);
}

/* Waits until a burst is due. 0: drop it (late, or flushed meanwhile). */
static int wait_for_video(int64_t pts, unsigned gen, int delay_ms)
{
    int waited = 0;

    while (!quit && gen == generation)
    {
        unsigned long long video = 0;
        int64_t diff;

        if (pts == NO_PTS)
            return 1;
        if (LinuxDvbVideoPts(&video) != 0 || video == 0)
        {
            /* no picture yet: give it a moment; audio only: the full
             * buffer of the track paces */
            if (waited >= 1000)
                return 1;
        }
        else
        {
            diff = (pts - (int64_t)video) & 0x1FFFFFFFFLL;
            if (diff >= 0x100000000LL)
                diff -= 0x200000000LL;
            diff = diff / 90 + delay_ms;
            if (diff > 30000 || diff < -30000)
                return 1; /* clocks that do not belong together */
            if (diff < -300)
                return 0;
            if (diff <= LEAD_MS)
                return 1;
        }
        usleep(10000);
        waited += 10;
    }
    return 0;
}

/* one frame of the encoder as an IEC 61937 burst, 0: it does not fit */
static uint32_t pack_dolby(const uint8_t *data, uint32_t len, int eac3, uint8_t *burst)
{
    const uint32_t size = eac3 ? EAC3_BURST : AC3_BURST;
    uint16_t header[4];
    uint32_t i;

    if (len < 6 || len + sizeof(header) + 1 > size)
        return 0;
    header[0] = 0xF872;
    header[1] = 0x4E1F;
    /* data type (AC-3 with its bsmod), length in bytes for E-AC-3, in bits for AC-3 */
    header[2] = eac3 ? 0x15 : (uint16_t)(0x01 | ((data[5] & 7) << 8));
    header[3] = (uint16_t)(eac3 ? len : len * 8);
    memset(burst, 0, size);
    memcpy(burst, header, sizeof(header));
    /* the stream is big endian, the output takes little endian words */
    for (i = 0; i < len; i++)
        burst[sizeof(header) + (i ^ 1)] = data[i];
    return size;
}

/* sends a burst when the video is there */
static void send_burst(uint32_t track, void *silence, void *bits, uint32_t samples, uint32_t bytes,
                       int64_t pts, unsigned gen, int delay_ms)
{
    static uint32_t index, dropped;
    hisi_frame_t frame;
    int32_t sent;

    if (!wait_for_video(pts, gen, delay_ms))
    {
        if (dropped++ % 500 == 0)
            ao_log("burst dropped, late or flushed (%u so far)", (unsigned)dropped);
        return;
    }
    memset(&frame, 0, sizeof(frame));
    frame.bit_depth = 16;
    frame.interleaved = 1;
    frame.sample_rate = 48000;
    frame.channels = 2;
    frame.pts_ms = pts == NO_PTS ? 0xffffffffu : (uint32_t)(pts / 90);
    frame.pcm = silence;
    frame.bits = bits;
    frame.pcm_samples = samples;
    frame.bits_bytes = bytes;
    frame.index = index++;

    /* a paused output keeps the buffer full: stay here */
    do
    {
        sent = snd_send(track, &frame);
        if ((uint32_t)sent != AO_BUFFER_FULL)
            break;
        usleep(5000);
    } while (!quit && gen == generation);
    /* the first ones and then now and again: what goes out and what the output says */
    if (index <= 3 || index % 500 == 0)
    {
        const uint16_t *head_words = (const uint16_t *)bits;

        ao_log("burst %u: %u samples, %u bytes, header %04x %04x %04x %04x, send 0x%x", (unsigned)index,
               (unsigned)samples, (unsigned)bytes, head_words[0], head_words[1], head_words[2], head_words[3], (unsigned)sent);
    }
}

static void *output_thread(void *arg)
{
    static uint8_t  input[INPUT_SIZE + 64];
    static uint8_t  bits[BITS_SIZE];
    static int16_t  silence[PCM_SAMPLES_MAX * 2];
    /* HI_HADECODE_OPENPARAM_S as hiplayer sets it: decode mode 1, 2 channels,
     * interleaved, 16 bit, 48 kHz */
    static const uint32_t param[16] = { 1, 2, 1, 16, 48000 };
    const ha_codec_t *codec = NULL;
    void *decoder = NULL;
    uint32_t track = 0;
    int have_track = 0, delay_ms = read_delay();
    unsigned tries = 0;
    size_t filled = 0;
    int64_t burst_pts = NO_PTS;
    unsigned gen = generation;

    (void)arg;
    while (!quit)
    {
        packet_t *packet;

        pthread_mutex_lock(&lock);
        packet = head;
        if (packet)
        {
            head = packet->next;
            if (!head)
                tail = NULL;
            queued -= packet->len;
        }
        pthread_mutex_unlock(&lock);

        if (gen != generation)
        {
            /* flushed: the codec keeps half built bursts, start it anew */
            gen = generation;
            filled = 0;
            burst_pts = NO_PTS;
            if (decoder)
                codec->deinit(decoder);
            decoder = NULL;
            delay_ms = read_delay();
        }
        if (!packet)
        {
            usleep(5000);
            continue;
        }

        /* not at every packet: a failure repeats for a while */
        if (!have_track && tries++ % 200 == 0)
            have_track = open_track(&track);

        if (packet->kind == KIND_AC3 || packet->kind == KIND_EAC3)
        {
            const uint32_t bytes = pack_dolby(packet->data, packet->len, packet->kind == KIND_EAC3, bits);

            if (have_track && bytes)
                send_burst(track, silence, bits, DOLBY_SAMPLES, bytes, packet->pts, gen, delay_ms);
            free(packet);
            continue;
        }

        if (codec != (packet->kind == KIND_TRUEHD ? &codec_truehd : &codec_dts))
        {
            if (decoder)
                codec->deinit(decoder);
            decoder = NULL;
            codec = packet->kind == KIND_TRUEHD ? &codec_truehd : &codec_dts;
            filled = 0;
            burst_pts = NO_PTS;
        }
        if (!decoder && codec->init(&decoder, param) != 0)
        {
            ao_log("codec init failed");
            decoder = NULL;
            free(packet);
            continue;
        }
        if (filled + packet->len > INPUT_SIZE)
            filled = 0;
        if (packet->len <= INPUT_SIZE)
        {
            memcpy(input + filled, packet->data, packet->len);
            filled += packet->len;
        }
        if (burst_pts == NO_PTS)
            burst_pts = packet->pts;
        free(packet);

        while (!quit && filled > 0 && gen == generation)
        {
            ha_stream_t in;
            ha_output_t out;
            uint32_t bytes, samples;
            size_t used;
            int32_t ret;

            memset(&in, 0, sizeof(in));
            in.data = input;
            in.size = (int32_t)filled;
            memset(&out, 0, sizeof(out));
            out.word[0] = (uint32_t)(uintptr_t)silence;
            out.word[2] = (uint32_t)(uintptr_t)bits;

            ret = codec->decode(decoder, &in, &out);
            used = (in.size >= 0 && (size_t)in.size <= filled) ? filled - in.size : filled;
            filled -= used;
            memmove(input, input + used, filled);
            bytes = out.word[7];
            if (ret != 0 || bytes == 0)
            {
                if (used == 0 || ret != 0)
                    break; /* more data is needed */
                continue;
            }

            samples = codec == &codec_truehd ? TRUEHD_SAMPLES : (bytes & 0xffff) / 4;
            if (samples > PCM_SAMPLES_MAX)
                samples = PCM_SAMPLES_MAX;

            if (have_track)
                send_burst(track, silence, bits, samples, bytes, burst_pts, gen, delay_ms);
            burst_pts = NO_PTS;
        }
    }

    if (decoder)
        codec->deinit(decoder);
    if (have_track)
    {
        const int32_t ret = snd_destroy_track(track);
        ao_log("track released: 0x%x", (unsigned)ret);
        restore_master();
        restore_output();
    }
    return NULL;
}

/* ************************************************************** writer */

static void flush_queue(void)
{
    pthread_mutex_lock(&lock);
    while (head)
    {
        packet_t *next = head->next;
        free(head);
        head = next;
    }
    tail = NULL;
    queued = 0;
    generation++;
    pthread_mutex_unlock(&lock);
}

void HisiAoRelease(void)
{
    if (!running)
        return;
    quit = 1;
    pthread_join(thread, NULL);
    running = 0;
    quit = 0;
    flush_queue();
}

static int reset(void)
{
    flush_queue();
    return 0;
}

static int write_data(void *_call, int kind)
{
    WriterAVCallData_t *call = (WriterAVCallData_t *)_call;
    packet_t *packet;
    int waited = 0;
    size_t padded;

    if (!call || !call->data || !call->len)
        return 0;

    /* The DVB audio decoder gets no data but stays running: the drivers switch
     * the display mode with it, stopped the box stayed at its GUI mode */
    if (!running)
    {
        if (pthread_create(&thread, NULL, output_thread, NULL) != 0)
            return -1;
        running = 1;
    }

    /* a lone DTS core frame of odd size (2013 bytes) is padded, as for the
     * DVB audio device: see dts_frame.h */
    padded = kind == KIND_DTS ? dts_core_aligned_size(call->data, call->len) : 0;

    packet = malloc(sizeof(*packet) + (padded ? padded : call->len));
    if (!packet)
        return -1;
    packet->next = NULL;
    packet->pts = call->Pts == INVALID_PTS_VALUE ? NO_PTS : (int64_t)call->Pts;
    packet->len = padded ? padded : call->len;
    packet->kind = kind;
    if (padded)
        dts_core_align(packet->data, padded, call->data, call->len);
    else
        memcpy(packet->data, call->data, call->len);

    /* far ahead of the video: hold the reader back, but never for good */
    while (queued > QUEUE_MAX_BYTES && waited < 1000)
    {
        usleep(10000);
        waited += 10;
    }

    pthread_mutex_lock(&lock);
    if (queued > QUEUE_MAX_BYTES)
    {
        pthread_mutex_unlock(&lock);
        free(packet);
        return (int)call->len;
    }
    if (tail)
        tail->next = packet;
    else
        head = packet;
    tail = packet;
    queued += packet->len;
    pthread_mutex_unlock(&lock);
    return (int)call->len;
}

static int write_truehd(void *call)
{
    return write_data(call, KIND_TRUEHD);
}

static int write_dts(void *call)
{
    return write_data(call, KIND_DTS);
}

static int write_ac3(void *call)
{
    return write_data(call, KIND_AC3);
}

static int write_eac3(void *call)
{
    return write_data(call, KIND_EAC3);
}

/* the bypass mode is only what the unused DVB audio decoder is set to */
static WriterCaps_t caps_truehd = { "hiao_truehd", eAudio, HISI_AO_TRUEHD, -1, AUDIOTYPE_AC3, -1 };
static WriterCaps_t caps_dts = { "hiao_dts", eAudio, HISI_AO_DTS, -1, AUDIOTYPE_AC3, -1 };

static WriterCaps_t caps_ac3 = { "hiao_ac3", eAudio, HISI_AO_AC3, -1, AUDIOTYPE_AC3, -1 };
static WriterCaps_t caps_eac3 = { "hiao_eac3", eAudio, HISI_AO_EAC3, -1, AUDIOTYPE_AC3, -1 };

struct Writer_s WriterAudioHisiAoAC3 = { &reset, &write_ac3, NULL, &caps_ac3 };
struct Writer_s WriterAudioHisiAoEAC3 = { &reset, &write_eac3, NULL, &caps_eac3 };
struct Writer_s WriterAudioHisiAoTrueHD = { &reset, &write_truehd, NULL, &caps_truehd };
struct Writer_s WriterAudioHisiAoDTS = { &reset, &write_dts, NULL, &caps_dts };
