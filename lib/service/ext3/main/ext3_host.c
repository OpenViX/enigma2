/*
 * The process that runs one 5002 playback: enigma2_ext3host <module.so> exteplayer3 <the command line of the player>
 *
 * The player (libenigma2_ext3player.so) was a thread of enigma2. A thread that sits in the driver of the decoders
 * cannot be ended from outside, and enigma2 had to wait for it: zapping stalled and the next playback found the
 * decoders busy. In a process of its own the end is what it always was for exteplayer3: a stop that takes too long
 * is a signal, the decoders are stopped and released, and the end of the process frees everything else.
 *
 * Channels to enigma2:
 *   stdin   commands, one per line, as they were typed to exteplayer3; the end of stdin is a stop
 *   fd 3    the json lines of the player, one per line
 *   fd 4    graphic subtitles: ext3_gfx_header, then per rectangle ext3_gfx_rect and w * h * 4 bytes (RGBA)
 *   stdout and stderr stay the ones of enigma2: the log of the player is in the log of enigma2
 * SIGTERM, SIGINT, SIGHUP: the decoders are stopped and released at once and the process ends (no waiting for the
 * threads of the player). The exit code is the one of the player.
 */

#define _GNU_SOURCE
#include <dirent.h> 
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

#include "ext3player.h"
#include "ext3_host_wire.h"

#define MSG_FD 3
#define GFX_FD 4

static const Ext3PlayerApi *g_api;
static pthread_mutex_t g_outMtx = PTHREAD_MUTEX_INITIALIZER;
static volatile int g_outBroken = 0; /* the reader in enigma2 is gone */

static int writeAll(int fd, const void *data, size_t size)
{
    const char *p = data;

    while (size)
    {
        ssize_t n = write(fd, p, size);
        if (n < 0)
        {
            if (EINTR == errno)
                continue;
            return -1;
        }
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

static void MessageCallback(const char *line, size_t len, void *context)
{
    (void)context;
    pthread_mutex_lock(&g_outMtx);
    if (!g_outBroken)
    {
        while (len && ('\n' == line[len - 1] || '\r' == line[len - 1]))
            len--;
        if (writeAll(MSG_FD, line, len) || writeAll(MSG_FD, "\n", 1))
            g_outBroken = 1;
    }
    pthread_mutex_unlock(&g_outMtx);
}

static void GraphicCallback(uint32_t track, int64_t start_ms, int64_t end_ms, uint32_t count, const Ext3GraphicRect *rects,
                            int32_t window_w, int32_t window_h, void *context)
{
    ext3_gfx_header h;
    uint32_t i;

    (void)context;
    memset(&h, 0, sizeof(h));
    h.magic = EXT3_GFX_MAGIC;
    h.track = track;
    h.start_ms = start_ms;
    h.end_ms = end_ms;
    h.count = count;
    h.window_w = window_w;
    h.window_h = window_h;
    pthread_mutex_lock(&g_outMtx);
    if (!g_outBroken && writeAll(GFX_FD, &h, sizeof(h)))
        g_outBroken = 1;
    for (i = 0; i < count && !g_outBroken; i++)
    {
        ext3_gfx_rect r;

        memset(&r, 0, sizeof(r));
        r.x = rects[i].x;
        r.y = rects[i].y;
        r.w = rects[i].w;
        r.h = rects[i].h;
        if (writeAll(GFX_FD, &r, sizeof(r)) || writeAll(GFX_FD, rects[i].rgba, (size_t)rects[i].w * rects[i].h * 4))
            g_outBroken = 1;
    }
    pthread_mutex_unlock(&g_outMtx);
}

/* the commands of enigma2 */
static void *StdinThread(void *arg)
{
    char line[16384 + 2];
    size_t len = 0;
    char chunk[512];

    (void)arg;
    for (;;)
    {
        ssize_t n = read(0, chunk, sizeof(chunk));
        ssize_t i;

        if (n < 0 && EINTR == errno)
            continue;
        if (n <= 0)
            break;
        for (i = 0; i < n; i++)
        {
            if (len < sizeof(line) - 2)
                line[len++] = chunk[i];
            if ('\n' == chunk[i])
            {
                line[len] = '\0';
                g_api->command(line);
                len = 0;
            }
        }
    }
    /* enigma2 is gone, or let go of us: the same as a stop */
    g_api->command("q\n");
    return NULL;
}

/* SIGTERM: what the standalone player did when a stop took too long: the decoders are stopped and released first, so
 * that the end of the process does not release a running decoder in the driver, then the process ends */
static void *SignalThread(void *arg)
{
    sigset_t set;
    int sig = 0;

    (void)arg;
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGHUP);
    if (0 == sigwait(&set, &sig))
    {
        if (g_api->force_stop)
            g_api->force_stop();
        /* no fflush(NULL): it takes the lock of every stream, and a thread of the player that is stuck may hold one */
        _exit(128 + sig);
    }
    return NULL;
}

/* ---- a crash of the player: where it was, into the log of enigma2 ---- */

#define CRASH_MAPS_SIZE 65536
#define CRASH_MAX_RANGES 96

/* nothing here may allocate or take a lock: the crash can be inside malloc or printf */
static char g_maps[CRASH_MAPS_SIZE];
static struct
{
    uintptr_t start, end;
} g_code[CRASH_MAX_RANGES];

static void CrashText(const char *s)
{
    ssize_t unused = write(2, s, strlen(s));
    (void)unused;
}

static void CrashHex(const char *name, uintptr_t value)
{
    char buf[2 * sizeof(value) + 4];
    char *p = buf + sizeof(buf) - 1;

    *p = '\0';
    do
    {
        *--p = "0123456789abcdef"[value & 15];
        value >>= 4;
    }
    while (value);
    *--p = 'x';
    *--p = '0';
    CrashText(name);
    CrashText(p);
}

static uintptr_t CrashParseHex(const char **s)
{
    uintptr_t value = 0;

    for (;; (*s)++)
    {
        char c = **s;

        if (c >= '0' && c <= '9')
            value = (value << 4) | (uintptr_t)(c - '0');
        else if (c >= 'a' && c <= 'f')
            value = (value << 4) | (uintptr_t)(c - 'a' + 10);
        else
            return value;
    }
}

/* the mappings with code: printed ("start-end r-xp offset ... file"), their ranges kept; returns how many */
static int CrashCodeMaps(void)
{
    int fd = open("/proc/self/maps", O_RDONLY);
    size_t have = 0;
    int ranges = 0;
    char *line, *end;

    if (fd < 0)
        return 0;
    while (have < sizeof(g_maps) - 1)
    {
        ssize_t n = read(fd, g_maps + have, sizeof(g_maps) - 1 - have);
        if (n <= 0)
            break;
        have += (size_t)n;
    }
    close(fd);
    g_maps[have] = '\0';
    for (line = g_maps; (end = strchr(line, '\n')) != NULL; line = end + 1)
    {
        const char *s = line;
        uintptr_t from, to;

        *end = '\0';
        from = CrashParseHex(&s);
        if (*s++ != '-')
            continue;
        to = CrashParseHex(&s);
        if (strncmp(s, " r-x", 4) != 0)
            continue;
        CrashText("[ffplayer crash] ");
        CrashText(line);
        CrashText("\n");
        if (ranges < CRASH_MAX_RANGES)
        {
            g_code[ranges].start = from;
            g_code[ranges].end = to;
            ranges++;
        }
    }
    return ranges;
}

static void CrashHandler(int sig, siginfo_t *info, void *context)
{
    uintptr_t pc = 0, lr = 0, sp = 0;
    char name[17] = "";
    ucontext_t *uc = context;
    int ranges, i, found = 0;

#if defined(__arm__)
    pc = uc->uc_mcontext.arm_pc;
    lr = uc->uc_mcontext.arm_lr;
    sp = uc->uc_mcontext.arm_sp;
#elif defined(__aarch64__)
    pc = uc->uc_mcontext.pc;
    lr = uc->uc_mcontext.regs[30];
    sp = uc->uc_mcontext.sp;
#elif defined(__mips__)
    pc = (uintptr_t)uc->uc_mcontext.pc;
    lr = (uintptr_t)uc->uc_mcontext.gregs[31];
    sp = (uintptr_t)uc->uc_mcontext.gregs[29];
#else
    (void)uc;
#endif
    prctl(PR_GET_NAME, name, 0, 0, 0);
    CrashHex("[ffplayer crash] signal ", (uintptr_t)sig);
    CrashHex(" address ", (uintptr_t)info->si_addr);
    CrashHex(" pc ", pc);
    CrashHex(" lr ", lr);
    CrashHex(" thread ", (uintptr_t)syscall(SYS_gettid));
    CrashText(" (");
    CrashText(name);
    CrashText(")\n");
    ranges = CrashCodeMaps();
    /* the words of the stack that point into code: the callers are among them. Should the stack be unreadable, the
     * second fault ends the process (SA_RESETHAND), with the lines above written */
    if (sp)
    {
        const uintptr_t *word = (const uintptr_t *)(sp & ~(uintptr_t)(sizeof(uintptr_t) - 1));
        const uintptr_t *last = word + 2048;

        CrashText("[ffplayer crash] stack:");
        for (; word < last && found < 32; word++)
        {
            for (i = 0; i < ranges; i++)
            {
                if (*word >= g_code[i].start && *word < g_code[i].end)
                {
                    CrashHex(" ", *word);
                    found++;
                    break;
                }
            }
        }
        CrashText("\n");
    }
    /* the default action ends the process with this signal, so enigma2 still sees how it ended */
    raise(sig);
}

static void InstallCrashHandler(void)
{
    static const int signals[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT };
    struct sigaction sa;
    size_t i;

    memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = CrashHandler;
    sa.sa_flags = SA_SIGINFO | SA_RESETHAND;
    sigemptyset(&sa.sa_mask);
    for (i = 0; i < sizeof(signals) / sizeof(signals[0]); i++)
        sigaction(signals[i], &sa, NULL);
}

/* nothing of enigma2 may stay open here: a decoder or a frontend that a descriptor of this process keeps open is busy
 * for enigma2 for as long as this process lives */
static void CloseOtherDescriptors(void)
{
    DIR *d = opendir("/proc/self/fd");
    int dfd = d ? dirfd(d) : -1;
    struct dirent *e;

    if (!d)
        return;
    while ((e = readdir(d)))
    {
        int fd = atoi(e->d_name);

        if (e->d_name[0] != '.' && fd > GFX_FD && fd != dfd)
            close(fd);
    }
    closedir(d);
}

int main(int argc, char *argv[])
{
    sigset_t set;
    pthread_t tid;
    void *handle;
    Ext3PlayerGetApiFn fn;
    int ret;

    if (argc < 3)
    {
        fprintf(stderr, "usage: %s module.so exteplayer3 [player arguments]\n", argv[0]);
        return 2;
    }
    CloseOtherDescriptors();
    /* ignored signals stay ignored through exec, and an ignored signal is discarded before sigwait() could take it */
    signal(SIGTERM, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGHUP, SIG_DFL);
    signal(SIGPIPE, SIG_IGN);
    InstallCrashHandler();
    /* the signals are for SignalThread only, every thread made from here on has them blocked */
    sigemptyset(&set);
    sigaddset(&set, SIGTERM);
    sigaddset(&set, SIGINT);
    sigaddset(&set, SIGHUP);
    pthread_sigmask(SIG_BLOCK, &set, NULL);

    handle = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
    if (!handle)
    {
        fprintf(stderr, "[ffplayer-host] cannot load %s: %s\n", argv[1], dlerror());
        return 3;
    }
    fn = (Ext3PlayerGetApiFn)dlsym(handle, EXT3_API_SYMBOL);
    if (!fn)
    {
        fprintf(stderr, "[ffplayer-host] %s has no player api\n", argv[1]);
        return 3;
    }
    g_api = fn();
    g_api->set_message_callback(MessageCallback, NULL);
    g_api->set_graphic_callback(GraphicCallback, NULL);
    if (pthread_create(&tid, NULL, SignalThread, NULL) || pthread_create(&tid, NULL, StdinThread, NULL))
    {
        fprintf(stderr, "[ffplayer-host] cannot start threads\n");
        return 3;
    }
    ret = g_api->run(argc - 2, argv + 2);
    fflush(NULL);
    /* no dlclose and no exit handlers: threads of the player may still be somewhere */
    _exit(ret < 0 || ret > 255 ? 255 : ret);
}
