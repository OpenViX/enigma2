#include "debug.h"
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdlib.h>
#include <libavutil/log.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

int LOG_TIME = 0;
/* the console lines of the player that are not a module level (stop steps, parsing of -L): -L EXT3_VERBOSE:1 */
int EXT3_VERBOSE = 0;

const char *log_time_prefix(void)
{
	/* per thread: the demuxer, the writers and the command loop log at once */
	static __thread char prefix[32];
	struct timeval now;
	struct timespec up;
	struct tm local;

	if (LOG_TIME == 2)
	{
		/* the clock of the kernel log (dmesg): seconds since the start */
		clock_gettime(CLOCK_MONOTONIC, &up);
		snprintf(prefix, sizeof(prefix), "[%5ld.%06ld] ", (long)up.tv_sec, (long)(up.tv_nsec / 1000));
		return prefix;
	}
	if (!LOG_TIME)
		return "";
	gettimeofday(&now, NULL);
	localtime_r(&now.tv_sec, &local);
	snprintf(prefix, sizeof(prefix), "%02d:%02d:%02d.%03d ", local.tm_hour, local.tm_min, local.tm_sec,
	         (int)(now.tv_usec / 1000));
	return prefix;
}

/* The last lines, also of the debug levels that are off: every error line
 * (log_error, printed or silent), every printed debug line, the FFmpeg
 * warnings and errors and the status lines. Written to LOG_RING_PATH at the
 * end of the process and when it is ended by a crash signal. */
#define LOG_RING_LINES 200
#define LOG_RING_WIDTH 256
static char log_ring[LOG_RING_LINES][LOG_RING_WIDTH];
static unsigned int log_ring_count; /* lines added in all */
static pthread_mutex_t log_ring_lock = PTHREAD_MUTEX_INITIALIZER;
static const char *log_ring_path = "/var/run/exteplayer3_last.log";

void log_ring_set_path(const char *path)
{
	log_ring_path = path;
}

/* --log <file> / EP3_LOG: every line of the ring also goes to this file as
 * it comes, all of them and not only the last ones (the lines of the debug
 * levels that are on, every error line, the messages, the status lines) */
static int log_file_fd = -1;

int log_file_open(const char *path)
{
	char head[96];
	struct timespec up;
	struct tm local;
	ssize_t unused;
	time_t now;
	int fd, len;

	if (!path || !path[0])
		return -1;
	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd < 0)
		return -1;
	/* the lines have the local time only: the date, and the uptime to compare with dmesg */
	now = time(NULL);
	localtime_r(&now, &local);
	clock_gettime(CLOCK_MONOTONIC, &up);
	len = strftime(head, sizeof(head), "log started %Y-%m-%d %H:%M:%S %z", &local);
	len += snprintf(head + len, sizeof(head) - len, ", uptime %ld.%03ld s\n",
	                (long)up.tv_sec, (long)(up.tv_nsec / 1000000));
	unused = write(fd, head, len);
	(void)unused;
	pthread_mutex_lock(&log_ring_lock);
	if (log_file_fd >= 0)
		close(log_file_fd);
	log_file_fd = fd;
	pthread_mutex_unlock(&log_ring_lock);
	return 0;
}

int log_file_is_open(void)
{
	return log_file_fd >= 0;
}

void log_ring_addv(const char *fmt, va_list vl)
{
	char line[LOG_RING_WIDTH];
	struct timeval now;
	struct tm local;
	int len;
	size_t n;

	/* local time, as in the log of enigma2 */
	gettimeofday(&now, NULL);
	localtime_r(&now.tv_sec, &local);
	len = snprintf(line, sizeof(line), "[%02d:%02d:%02d.%03d] ", local.tm_hour, local.tm_min, local.tm_sec,
	               (int)(now.tv_usec / 1000));
	if (len < 0 || len >= (int)sizeof(line))
		len = 0;
	vsnprintf(line + len, sizeof(line) - len, fmt, vl);
	n = strlen(line);
	while (n > (size_t)len && (line[n - 1] == '\n' || line[n - 1] == '\r'))
		line[--n] = '\0';
	if (n == (size_t)len)
		return;
	pthread_mutex_lock(&log_ring_lock);
	memcpy(log_ring[log_ring_count % LOG_RING_LINES], line, n + 1);
	log_ring_count++;
	if (log_file_fd >= 0)
	{
		ssize_t unused;

		line[n] = '\n';
		unused = write(log_file_fd, line, n + 1);
		(void)unused;
	}
	pthread_mutex_unlock(&log_ring_lock);
}

void log_ring_add(const char *fmt, ...)
{
	va_list vl;
	va_start(vl, fmt);
	log_ring_addv(fmt, vl);
	va_end(vl);
}

static const char *log_formatv(const char *fmt, va_list vl)
{
	/* per thread; a line longer than 4 kB (headers) ends with "...\n" */
	static __thread char buf[4096];
	int len = vsnprintf(buf, sizeof(buf), fmt, vl);

	if (len < 0)
		buf[0] = '\0';
	else if ((size_t)len >= sizeof(buf))
		memcpy(buf + sizeof(buf) - 5, "...\n", 5);
	log_ring_add("%s", buf);
	return buf;
}

const char *log_format(const char *fmt, ...)
{
	const char *line;
	va_list vl;

	va_start(vl, fmt);
	line = log_formatv(fmt, vl);
	va_end(vl);
	return line;
}

void log_write(int print, const char *fmt, ...)
{
	const char *line;
	va_list vl;

	va_start(vl, fmt);
	line = log_formatv(fmt, vl);
	va_end(vl);
	if (print)
		printf("%s%s", log_time_prefix(), line);
}

/* async-signal-safe: write() only, no lock (the crash handler) */
static void log_ring_write_lines(int fd)
{
	unsigned int count = log_ring_count;
	unsigned int i = count > LOG_RING_LINES ? count - LOG_RING_LINES : 0;
	ssize_t unused = 0;

	for (; i < count; i++)
	{
		const char *line = log_ring[i % LOG_RING_LINES];
		unused = write(fd, line, strlen(line));
		unused = write(fd, "\n", 1);
	}
	(void)unused;
}

void log_ring_dump(const char *reason)
{
	char head[160];
	int fd, len;
	ssize_t unused = 0;

	pthread_mutex_lock(&log_ring_lock);
	fd = open(log_ring_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	if (fd >= 0)
	{
		len = snprintf(head, sizeof(head), "exteplayer3: the last %u lines, %s\n",
		               log_ring_count > LOG_RING_LINES ? LOG_RING_LINES : log_ring_count, reason);
		if (len > 0)
			unused = write(fd, head, (size_t)len < sizeof(head) ? (size_t)len : sizeof(head) - 1);
		log_ring_write_lines(fd);
		close(fd);
	}
	pthread_mutex_unlock(&log_ring_lock);
	(void)unused;
}

static void log_ring_crash(int sig)
{
	static const char head[] = "exteplayer3: the last lines, ended by a crash signal (see the kernel log)\n";
	int fd = open(log_ring_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
	ssize_t unused = 0;

	if (fd >= 0)
	{
		unused = write(fd, head, sizeof(head) - 1);
		log_ring_write_lines(fd);
		close(fd);
	}
	(void)unused;
	(void)sig;
	/* SA_RESETHAND: the default action ends the process when the fault
	 * comes again (SIGSEGV, SIGBUS, SIGFPE, SIGILL) or abort() raises again */
}

void log_ring_install_crash_handler(void)
{
	static const int signals[] = { SIGSEGV, SIGBUS, SIGFPE, SIGILL, SIGABRT };
	struct sigaction sa;
	size_t i;

	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = log_ring_crash;
	sa.sa_flags = SA_RESETHAND;
	sigemptyset(&sa.sa_mask);
	for (i = 0; i < sizeof(signals) / sizeof(signals[0]); i++)
		sigaction(signals[i], &sa, NULL);
}

int AV_DEBUG_LEVEL = 0;
int FFMPEG_DEBUG_LEVEL = 0;
int FFMPEG_SILENT = 1;
int CONTAINER_DEBUG_LEVEL = 0;
int CONTAINER_SILENT = 1;
int LATMENC_DEBUG_LEVEL = 0;
int LATMENC_SILENT = 1;
int AUDIO_MGR_DEBUG_LEVEL = 0;
int AUDIO_MGR_SILENT = 1;
int SUBTITLE_MGR_DEBUG_LEVEL = 0;
int SUBTITLE_MGR_SILENT = 1;
int VIDEO_MGR_DEBUG_LEVEL = 0;
int VIDEO_MGR_SILENT = 1;
int LINUXDVB_DEBUG_LEVEL = 0;
int LINUXDVB_SILENT = 1;
int BUFF_DEBUG_LEVEL = 0;
int BUFF_SILENT = 1;
int OUTPUT_DEBUG_LEVEL = 0;
int OUTPUT_SILENT = 1;
int SUBTITLE_DEBUG_LEVEL = 0;
int SUBTITLE_SILENT = 1;
int WRITER_DEBUG_LEVEL = 0;
int WRITER_SILENT = 1;
int PLAYBACK_DEBUG_LEVEL = 0;
int PLAYBACK_SILENT = 1;
int AAC_DEBUG_LEVEL = 0;
int AAC_SILENT = 1;
int AC3_DEBUG_LEVEL = 0;
int AC3_SILENT = 1;
int AMR_DEBUG_LEVEL = 0;
int AMR_SILENT = 1;
int DIVX_DEBUG_LEVEL = 0;
int DIVX_SILENT = 1;
int DTS_DEBUG_LEVEL = 0;
int DTS_SILENT = 1;
int H263_DEBUG_LEVEL = 0;
int H263_SILENT = 1;
int H264_DEBUG_LEVEL = 0;
int H264_SILENT = 1;
int H265_DEBUG_LEVEL = 0;
int H265_SILENT = 1;
int LPCM_DEBUG_LEVEL = 0;
int LPCM_SILENT = 1;
int MP3_DEBUG_LEVEL = 0;
int MP3_SILENT = 1;
int MPEG2_DEBUG_LEVEL = 0;
int MPEG2_SILENT = 1;
int MPEG4_DEBUG_LEVEL = 0;
int MPEG4_SILENT = 1;
int PCM_DEBUG_LEVEL = 0;
int PCM_SILENT = 1;
int VC1_DEBUG_LEVEL = 0;
int VC1_SILENT = 1;
int VP_DEBUG_LEVEL = 0;
int VP_SILENT = 1;
int WMA_DEBUG_LEVEL = 0;
int WMA_SILENT = 1;
int WMV_DEBUG_LEVEL = 0;
int WMV_SILENT = 1;
int MJPEG_DEBUG_LEVEL = 0;
int MJPEG_SILENT = 1;
int BCMA_DEBUG_LEVEL = 0;
int BCMA_SILENT = 1;
int PLUGIN_DEBUG_LEVEL = 0;
int PLUGIN_SILENT = 1;

struct log_map
{
	const char *name;
	int *level;
} log_mapping[] =
{
	{ "LOG_TIME", &LOG_TIME },
	{ "AV_DEBUG_LEVEL", &AV_DEBUG_LEVEL },
	{ "FFMPEG_DEBUG_LEVEL", &FFMPEG_DEBUG_LEVEL },
	{ "FFMPEG_SILENT", &FFMPEG_SILENT },
	{ "CONTAINER_DEBUG_LEVEL", &CONTAINER_DEBUG_LEVEL },
	{ "CONTAINER_SILENT", &CONTAINER_SILENT },
	{ "LATMENC_DEBUG_LEVEL", &LATMENC_DEBUG_LEVEL },
	{ "LATMENC_SILENT", &LATMENC_SILENT },
	{ "AUDIO_MGR_DEBUG_LEVEL", &AUDIO_MGR_DEBUG_LEVEL },
	{ "AUDIO_MGR_SILENT", &AUDIO_MGR_SILENT },
	{ "SUBTITLE_MGR_DEBUG_LEVEL", &SUBTITLE_MGR_DEBUG_LEVEL },
	{ "SUBTITLE_MGR_SILENT", &SUBTITLE_MGR_SILENT },
	{ "VIDEO_MGR_DEBUG_LEVEL", &VIDEO_MGR_DEBUG_LEVEL },
	{ "VIDEO_MGR_SILENT", &VIDEO_MGR_SILENT },
	{ "LINUXDVB_DEBUG_LEVEL", &LINUXDVB_DEBUG_LEVEL },
	{ "LINUXDVB_SILENT", &LINUXDVB_SILENT },
	{ "BUFF_DEBUG_LEVEL", &BUFF_DEBUG_LEVEL },
	{ "BUFF_SILENT", &BUFF_SILENT },
	{ "OUTPUT_DEBUG_LEVEL", &OUTPUT_DEBUG_LEVEL },
	{ "OUTPUT_SILENT", &OUTPUT_SILENT },
	{ "SUBTITLE_DEBUG_LEVEL", &SUBTITLE_DEBUG_LEVEL },
	{ "SUBTITLE_SILENT", &SUBTITLE_SILENT },
	{ "WRITER_DEBUG_LEVEL", &WRITER_DEBUG_LEVEL },
	{ "WRITER_SILENT", &WRITER_SILENT },
	{ "PLAYBACK_DEBUG_LEVEL", &PLAYBACK_DEBUG_LEVEL },
	{ "PLAYBACK_SILENT", &PLAYBACK_SILENT },
	{ "AAC_DEBUG_LEVEL", &AAC_DEBUG_LEVEL },
	{ "AAC_SILENT", &AAC_SILENT },
	{ "AC3_DEBUG_LEVEL", &AC3_DEBUG_LEVEL },
	{ "AC3_SILENT", &AC3_SILENT },
	{ "AMR_DEBUG_LEVEL", &AMR_DEBUG_LEVEL },
	{ "AMR_SILENT", &AMR_SILENT },
	{ "DIVX_DEBUG_LEVEL", &DIVX_DEBUG_LEVEL },
	{ "DIVX_SILENT", &DIVX_SILENT },
	{ "DTS_DEBUG_LEVEL", &DTS_DEBUG_LEVEL },
	{ "DTS_SILENT", &DTS_SILENT },
	{ "H263_DEBUG_LEVEL", &H263_DEBUG_LEVEL },
	{ "H263_SILENT", &H263_SILENT },
	{ "H264_DEBUG_LEVEL", &H264_DEBUG_LEVEL },
	{ "H264_SILENT", &H264_SILENT },
	{ "H265_DEBUG_LEVEL", &H265_DEBUG_LEVEL },
	{ "H265_SILENT", &H265_SILENT },
	{ "LPCM_DEBUG_LEVEL", &LPCM_DEBUG_LEVEL },
	{ "LPCM_SILENT", &LPCM_SILENT },
	{ "MP3_DEBUG_LEVEL", &MP3_DEBUG_LEVEL },
	{ "MP3_SILENT", &MP3_SILENT },
	{ "MPEG2_DEBUG_LEVEL", &MPEG2_DEBUG_LEVEL },
	{ "MPEG2_SILENT", &MPEG2_SILENT },
	{ "MPEG4_DEBUG_LEVEL", &MPEG4_DEBUG_LEVEL },
	{ "MPEG4_SILENT", &MPEG4_SILENT },
	{ "PCM_DEBUG_LEVEL", &PCM_DEBUG_LEVEL },
	{ "PCM_SILENT", &PCM_SILENT },
	{ "VC1_DEBUG_LEVEL", &VC1_DEBUG_LEVEL },
	{ "VC1_SILENT", &VC1_SILENT },
	{ "VP_DEBUG_LEVEL", &VP_DEBUG_LEVEL },
	{ "VP_SILENT", &VP_SILENT },
	{ "WMA_DEBUG_LEVEL", &WMA_DEBUG_LEVEL },
	{ "WMA_SILENT", &WMA_SILENT },
	{ "WMV_DEBUG_LEVEL", &WMV_DEBUG_LEVEL },
	{ "WMV_SILENT", &WMV_SILENT },
	{ "MJPEG_DEBUG_LEVEL", &MJPEG_DEBUG_LEVEL },
	{ "MJPEG_SILENT", &MJPEG_SILENT },
	{ "BCMA_DEBUG_LEVEL", &BCMA_DEBUG_LEVEL },
	{ "BCMA_SILENT", &BCMA_SILENT },
	{ "EXT3_VERBOSE", &EXT3_VERBOSE },
	{ "PLUGIN_DEBUG_LEVEL", &PLUGIN_DEBUG_LEVEL },
	{ "PLUGIN_SILENT", &PLUGIN_SILENT },
	{ NULL, NULL },
};

int set_log_level(const char *level_str)
{
	const char *p;


	if( (p = strchr(level_str, ':')) == NULL)
	{
		printf("separator not found\n");
		return -1;
	}

	size_t level_name_len = p - level_str;
	p++;
	int level = atoi(p);
	struct log_map *m;


	for( m = log_mapping; m->name; m++ )
	{
		if (strlen(m->name) == level_name_len && strncmp(m->name, level_str, level_name_len) == 0)
		{
			*m->level = level;
			break;
		}
	}

	// if (av_log_get_level() != AV_DEBUG_LEVEL)
	// {
	// 	printf("changing av debug level to %d\n", AV_DEBUG_LEVEL);
	// 	if (AV_DEBUG_LEVEL > 0)
	// 	{
	// 		av_log_set_callback( av_log_default_callback );
	// 	}
	// 	av_log_set_level(AV_DEBUG_LEVEL);
	// }

	return 0;
}
