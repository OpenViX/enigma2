#ifndef __serviceext3_h
#define __serviceext3_h

/*
 * Built in handler for 5001 and 5002 (ffmpeg) services.
 *
 * The player is the one of exteplayer3 (lib/service/ext3): ffmpeg demuxes, the audio and video go to the hardware
 * decoders. It is built as a module (libenigma2_ext3player.so) that is loaded for every playback and runs in a thread
 * of enigma2; its messages (what exteplayer3 printed as json lines) and its graphic subtitles come back as callbacks.
 * On top of it this handler provides
 *  - audio track listing and selection, seeking, pause,
 *  - text subtitles, external .srt files, and bitmap (DVB, PGS) subtitles decoded by ffmpeg, through iSubtitleOutput,
 *  - recording of streams with ffmpeg (eServiceExt3Record), any source ffmpeg can read, copied to an MPEG-TS file.
 */

#include <lib/base/console.h>
#include <lib/base/ebase.h>
#include <lib/base/message.h>
#include <lib/service/iservice.h>
#include <lib/dvb/subtitle.h>
#include <lib/gui/esubtitle.h>
#include <lib/service/ext3/include/ext3player.h>
#include <lib/service/sharedstream.h>
#include <glib.h>
#include <errno.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

/* A loaded copy of the module. The player keeps its state in static variables and runs once per process, so every
 * user gets a file of its own to load (and unload when it is done). */
class eExt3Module
{
public:
	static std::shared_ptr<eExt3Module> load();
	~eExt3Module();
	const Ext3PlayerApi *api() const { return m_api; }
private:
	eExt3Module(): m_handle(NULL), m_api(NULL) {}
	void *m_handle;
	const Ext3PlayerApi *m_api;
};

/* shared by a thread of the module and the service that started it: the service may be gone before the thread is */
struct eExt3ThreadState
{
	volatile gint done;
	volatile int stop;
	GMutex lock;
	pid_t pid; /* playbacks: the process of the player (enigma2_ext3host), 0 before it is started and after it ended */
	int cmd_fd; /* its stdin, -1 none */
	eExt3ThreadState(): done(0), stop(0), pid(0), cmd_fd(-1) { g_mutex_init(&lock); }
	~eExt3ThreadState() { g_mutex_clear(&lock); }
	void setProcess(pid_t p, int fd)
	{
		g_mutex_lock(&lock);
		pid = p;
		cmd_fd = fd;
		g_mutex_unlock(&lock);
	}
	pid_t getPid()
	{
		g_mutex_lock(&lock);
		pid_t p = pid;
		g_mutex_unlock(&lock);
		return p;
	}
	void clearProcess()
	{
		g_mutex_lock(&lock);
		pid = 0;
		if (cmd_fd >= 0)
			close(cmd_fd);
		cmd_fd = -1;
		g_mutex_unlock(&lock);
	}
	/* a command line for the player, if its process is there */
	void command(const char *cmd)
	{
		g_mutex_lock(&lock);
		if (cmd_fd >= 0)
		{
			size_t n = strlen(cmd);
			if (write(cmd_fd, cmd, n) < 0 && errno != EAGAIN && errno != EINTR)
				;
		}
		g_mutex_unlock(&lock);
	}
};

/* what the threads of the module hand over to the main thread */
struct eExt3Msg
{
	enum { msgLine, msgGraphic, msgEnded, msgRecord };
	struct Rect { int x, y, w, h; std::string rgba; };
	int type;
	std::string text; /* msgLine */
	uint32_t track; /* msgGraphic */
	int64_t start_ms, end_ms; /* -1: until the next one */
	int window_w, window_h;
	std::vector<Rect> rects;
	int value; /* msgEnded: result of the run; msgRecord: the event */
	int value2;
	eExt3Msg(): type(msgLine), track(0), start_ms(0), end_ms(-1), window_w(0), window_h(0), value(0), value2(0) {}
};

/* The module calls from its threads: this keeps a destroyed service from being called. */
struct eExt3Link
{
	GMutex lock;
	eFixedMessagePump<eExt3Msg> *pump;
	eExt3Link(eFixedMessagePump<eExt3Msg> *p): pump(p) { g_mutex_init(&lock); }
	~eExt3Link() { g_mutex_clear(&lock); }
	void send(const eExt3Msg &m)
	{
		g_mutex_lock(&lock);
		if (pump)
			pump->send(m);
		g_mutex_unlock(&lock);
	}
	void detach()
	{
		g_mutex_lock(&lock);
		pump = NULL;
		g_mutex_unlock(&lock);
	}
};

/* Ends a playback or a recording without the main thread waiting for it: the player is told to stop, and a thread of
 * its own waits for it, joins it and unloads the module. A new playback waits (in its own thread) for the ones that are
 * still ending, so the decoders are free for it. Nothing here blocks the caller. */
void eExt3Teardown(GThread *thread, std::shared_ptr<eExt3ThreadState> state, std::shared_ptr<eExt3Module> module,
	eExt3Link *link, std::shared_ptr<eSharedStream> stream, bool player);

class eStaticServiceExt3Info: public iStaticServiceInformation
{
	DECLARE_REF(eStaticServiceExt3Info);
public:
	RESULT getName(const eServiceReference &ref, std::string &name);
	int getLength(const eServiceReference &ref) { return -1; }
	int getInfo(const eServiceReference &ref, int w) { return 0; }
	int isPlayable(const eServiceReference &ref, const eServiceReference &ignore, bool simulate) { return 1; }
	long long getFileSize(const eServiceReference &ref);
	RESULT getEvent(const eServiceReference &ref, ePtr<eServiceEvent> &ptr, time_t start_time);
};

class eServiceFactoryExt3: public iServiceHandler
{
	DECLARE_REF(eServiceFactoryExt3);
public:
	eServiceFactoryExt3();
	virtual ~eServiceFactoryExt3();
	enum { id = 0x138A }; /* 5002 */
	enum { idGst = 0x1389 }; /* 5001, played by this player too */

	RESULT play(const eServiceReference &, ePtr<iPlayableService> &ptr);
	RESULT record(const eServiceReference &, ePtr<iRecordableService> &ptr);
	RESULT list(const eServiceReference &, ePtr<iListableService> &ptr) { ptr = 0; return -1; }
	RESULT info(const eServiceReference &, ePtr<iStaticServiceInformation> &ptr);
	RESULT offlineOperations(const eServiceReference &, ePtr<iServiceOfflineOperations> &ptr) { ptr = 0; return -1; }
private:
	ePtr<eStaticServiceExt3Info> m_service_info;
};

/* resolve://<arguments>: /etc/enigma2/script is started with the arguments (separated by '|', no shell in between),
 * the last line it prints is the real address. The main loop goes on meanwhile. The script has 30 s. */
class eExt3Resolver: public sigc::trackable
{
public:
	/* path: the whole path of the reference; done gets the address, empty when there is none */
	eExt3Resolver(const std::string &path, const sigc::slot<void(const std::string&)> &done);
	~eExt3Resolver();
	static bool wanted(const std::string &path);

private:
	void gotOutput(std::pair<const char*, int> data);
	void scriptClosed(int retval);
	void timeout();
	void deliver();
	void killScript();

	std::string m_path, m_output, m_result;
	sigc::slot<void(const std::string&)> m_done;
	ePtr<eConsoleAppContainer> m_console;
	ePtr<eTimer> m_timeout, m_deliver;
};

class eServiceExt3: public iPlayableService, public iPauseableService, public iSeekableService,
	public iServiceInformation, public iAudioTrackSelection, public iAudioChannelSelection,
	public iSubtitleOutput, public iAudioDelay, public iCueSheet, public sigc::trackable
{
	DECLARE_REF(eServiceExt3);
public:
	virtual ~eServiceExt3();

		// iPlayableService
	RESULT connectEvent(const sigc::slot<void(iPlayableService*,int)> &event, ePtr<eConnection> &connection);
	RESULT start();
	RESULT stop();
	RESULT setTarget(int target, bool noaudio = false);
	RESULT seek(ePtr<iSeekableService> &ptr) { ptr = this; return 0; }
	RESULT pause(ePtr<iPauseableService> &ptr) { ptr = this; return 0; }
	RESULT info(ePtr<iServiceInformation> &ptr) { ptr = this; return 0; }
	RESULT audioTracks(ePtr<iAudioTrackSelection> &ptr) { ptr = this; return 0; }
	RESULT audioChannel(ePtr<iAudioChannelSelection> &ptr) { ptr = this; return 0; }
	RESULT subServices(ePtr<iSubserviceList> &ptr) { ptr = 0; return -1; }
	RESULT frontendInfo(ePtr<iFrontendInformation> &ptr) { ptr = 0; return -1; }
	RESULT timeshift(ePtr<iTimeshiftService> &ptr) { ptr = 0; return -1; }
	RESULT tap(ePtr<iTapService> &ptr) { ptr = nullptr; return -1; }
	RESULT cueSheet(ePtr<iCueSheet> &ptr) { ptr = this; return 0; }
	RESULT subtitle(ePtr<iSubtitleOutput> &ptr) { ptr = this; return 0; }
	RESULT audioDelay(ePtr<iAudioDelay> &ptr) { ptr = this; return 0; }
	RESULT rdsDecoder(ePtr<iRdsDecoder> &ptr) { ptr = 0; return -1; }
	RESULT stream(ePtr<iStreamableService> &ptr) { ptr = 0; return -1; }
	RESULT streamed(ePtr<iStreamedService> &ptr) { ptr = 0; return -1; }
	RESULT keys(ePtr<iServiceKeys> &ptr) { ptr = 0; return -1; }
	void setQpipMode(bool value, bool audio) { }

		// iPauseableService
	RESULT pause();
	RESULT unpause();
	RESULT setSlowMotion(int ratio);
	RESULT setFastForward(int ratio);

		// iSeekableService
	RESULT getLength(pts_t &SWIG_OUTPUT);
	RESULT seekTo(pts_t to);
	RESULT seekRelative(int direction, pts_t to);
	RESULT getPlayPosition(pts_t &SWIG_OUTPUT);
	RESULT setTrickmode(int trick);
	RESULT isCurrentlySeekable();

		// iServiceInformation
	RESULT getName(std::string &name);
	int getInfo(int w);
	std::string getInfoString(int w);
	ePtr<iServiceInfoContainer> getInfoObject(int w);

		// iAudioTrackSelection
	int getNumberOfTracks();
	RESULT selectTrack(unsigned int i);
	RESULT getTrackInfo(struct iAudioTrackInfo &, unsigned int n);
	int getCurrentTrack();

		// iAudioChannelSelection
	int getCurrentChannel() { return m_audio_channel; }
	RESULT selectChannel(int i);

		// iSubtitleOutput
	RESULT enableSubtitles(iSubtitleUser *user, SubtitleTrack &track);
	RESULT disableSubtitles();
	RESULT getCachedSubtitle(SubtitleTrack &track);
	RESULT getSubtitleList(std::vector<SubtitleTrack> &subtitlelist);

		// iAudioDelay (ms)
	int getAC3Delay() { return m_ac3_delay; }
	int getPCMDelay() { return m_pcm_delay; }
	void setAC3Delay(int delay);
	void setPCMDelay(int delay);

		// iCueSheet
	PyObject *getCutList();
	void setCutList(SWIG_PYOBJECT(ePyObject) list);
	void setCutListEnable(int enable) { } /* the cuts are not skipped here, as in eServiceMP3 */

private:
	friend class eServiceFactoryExt3; 
	eServiceExt3(const eServiceReference &ref);

	struct AudioStream
{
		int id;
		std::string description, language;
		std::string codec_name; /* "Dolby Atmos", "DTS-HD MA", "HE-AAC v2", live from the player */
		int channels; /* 0 unknown */
		int sample_rate; /* Hz, 0 unknown */
		int bitrate; /* bit/s, 0 unknown */
		AudioStream(): id(-1), channels(0), sample_rate(0), bitrate(0) {}
	};
	struct VideoInfo
	{
		std::string description, profile; /* "V_HEVC", "Main 10@5.1" */
		int bit_depth, bitrate, dolby_vision, sar_num, sar_den;
		VideoInfo(): bit_depth(0), bitrate(0), dolby_vision(0), sar_num(0), sar_den(0) {}
	};
	struct SubStream
	{
		int id; /* track id of the player */
		std::string description, language;
		std::string path; /* external subtitle file */
		SubStream(): id(-1) {}
	};
	struct TextPage { int start_ms, end_ms; std::string text; };
	struct GraphicCue
	{
		int64_t start_ms, end_ms;
		int window_w, window_h;
		std::vector<eExt3Msg::Rect> rects;
	};

	void setPath(const std::string &path);
	void resolve();
	void resolved(const std::string &path);
	void launch();
	void restartLive();
	bool isNetworkStream() const;
	void startBuffering();
	void endBuffering();
	void updateBuffer(int pos_ms, int ahead_ms);
	void reportBuffer(int percent);
	static gpointer playerThread(gpointer data);
	static void messageCallback(const char *line, size_t len, void *context);
	static void graphicCallback(uint32_t track, int64_t start_ms, int64_t end_ms, uint32_t count, const Ext3GraphicRect *rects, int32_t window_w, int32_t window_h, void *context);
	void gotMessage(const eExt3Msg &m);
	void handleLine(const std::string &line);
	void send(const std::string &cmd);
	void poll();
	void rebuildSubtitleList();
	void findExternalSubtitles();
	void pushTextSubtitles();
	void pushGraphicSubtitles();
	void showGraphicCue(const GraphicCue &cue);
	void clearSubtitles();
	int positionMs();
	void startTrick(int ratio);
	void startJumps(int ratio);
	void jump();
	void endWinding();
	void emit(int event);
	void setCacheEntry(bool isAudio, int index);
	std::string cutsFile() const; /* empty: not a local file, the cuts are kept in memory only */
	void loadCuesheet();
	void saveCuesheet();
	static std::string cleanCodec(const std::string &e);
	static std::string audioDescription(const AudioStream &a);
	void setGamma(int gamma);
	void passthroughFix();
	void schedulePassthroughFix();
	void updateLiveAudio(const AudioStream &live);

	eServiceReference m_ref;
	std::string m_path; /* the path that is played: the one of m_ref, or what the script of resolve:// gave for it */
	std::unique_ptr<eExt3Resolver> m_resolver;
	std::string m_url, m_useragent, m_headers;
	std::vector<std::string> m_player_args; /* player options taken from the url (DASH keys, representations) */
	std::string m_suburi;
	sigc::signal<void(iPlayableService*,int)> m_event;

	eFixedMessagePump<eExt3Msg> m_pump;
	eExt3Link *m_link;
	GThread *m_thread;
	std::shared_ptr<eExt3ThreadState> m_state;
	bool m_started, m_playing, m_paused, m_stopped, m_eof_sent;
	/* fast winding: by the player on keyframes, or by jumps where it cannot (audio only ...) */
	int m_wind; /* speed, < 0 backwards, 0 off */
	bool m_wind_jumps; /* m_wind is done by m_wind_timer */
	bool m_trick_ok; /* the player has said it can wind */
	bool m_avplay; /* the player uses the HiSilicon AVPLAY output: it has slow motion */
	int m_slow; /* slow motion, 1/m_slow of the normal speed, 0 off */
	ePtr<eTimer> m_wind_timer;
	ePtr<eTimer> m_poll_timer, m_sub_timer, m_gfx_timer, m_gfx_hide_timer, m_passthrough_fix_timer, m_restart_timer;
	int64_t m_launch_us; /* when the player was started */

	int m_width, m_height, m_framerate, m_progressive, m_gamma;
	bool m_osd_gamma_set;
	int m_pip_decoder; /* picture in picture: video only on this decoder (see setTarget), -1 for the main picture */
	VideoInfo m_video;
	int m_length_ms;
	int m_pos_ms;
	gint64 m_pos_stamp_us;
	bool m_pos_valid;
	unsigned int m_tick;

	std::vector<AudioStream> m_audio;
	std::map<int, AudioStream> m_live_audio; /* channels and codec name the player reported for the track that plays, by id */
	int m_audio_current_id;
	int m_audio_pending_id; /* a switch the user asked for that the player has not confirmed yet, -1 none */
	gint64 m_audio_pending_until_us;
	/* live bitrate from the byte counters of the player (BR), kbit/s, -1 unknown */
	gint64 m_br_v_prev, m_br_a_prev, m_br_prev_us;
	int m_br_video_kbps, m_br_audio_kbps;
	int m_stored_audio; /* index of the audio track remembered for this service, -1 auto */
	bool m_audio_restored, m_subs_ready; /* the remembered audio track was applied; the list of the player is known */
	std::vector<SubStream> m_subs;
	std::vector<SubStream> m_player_subs; /* as listed by the player */
	std::vector<SubStream> m_external_subs;
	int m_sub_current; /* index in m_subs, -1 off */
	int m_sub_cached;
	iSubtitleUser *m_subtitle_widget;
	std::multimap<int, TextPage> m_text_pages; /* by end_ms */
	int m_text_shown_start;
	std::deque<GraphicCue> m_gfx_cues;
	std::string m_tag_title, m_tag_artist, m_tag_comment; /* stream metadata the player reports (radio text, ICY) */
	std::map<std::string, std::string> m_file_tags; /* file tags of the container, by the keys of the player ("album", "track" ...) */
	std::string m_error_message; /* the last error line of ffmpeg */
	int m_ac3_delay, m_pcm_delay; /* of this service, on top of the general delays of the settings */
	std::multimap<pts_t, unsigned int> m_cue_entries; /* position -> iCueSheet type, or 3: last position */
	bool m_cuesheet_changed;
	std::set<pts_t> m_chapter_marks; /* the chapters of the file: marks in m_cue_entries that do not go into the .cuts file */
	int m_audio_channel; /* left, stereo or right of dual mono audio */
	int m_buffer_percent; /* sBuffer of a stream, -1 unknown */
	bool m_buffering; /* a stream is starting or has run dry */
	bool m_play_started; /* evGstreamerPlayStarted has been sent */
	int m_buffer_pos_ms; /* position when the buffering began, -1 not seen yet */
	gint64 m_buffer_since_us;
	gint64 m_buffer_event_us;
	std::string fileTag(const char *key) const;
	int fileTagNumber(const char *key, int part) const;
};

/* Records a stream with ffmpeg: the tracks of the source are copied to an MPEG-TS file as they are. */
class eServiceExt3Record: public iRecordableService, public sigc::trackable
{
	DECLARE_REF(eServiceExt3Record);
public:
	RESULT connectEvent(const sigc::slot<void(iRecordableService*,int)> &event, ePtr<eConnection> &connection);
	RESULT prepare(const char *filename, time_t begTime, time_t endTime, int eit_event_id, const char *name, const char *descr, const char *tags, bool descramble, bool recordecm, int packetsize);
	RESULT prepareStreaming(bool descramble, bool includeecm) { return -1; }
	RESULT start(bool simulate = false);
	RESULT stop();
	RESULT stream(ePtr<iStreamableService> &ptr) { ptr = 0; return -1; }
	RESULT getError(int &error) { error = m_error; return 0; }
	RESULT frontendInfo(ePtr<iFrontendInformation> &ptr) { ptr = 0; return -1; }
	RESULT subServices(ePtr<iSubserviceList> &ptr) { ptr = 0; return -1; }
	RESULT getFilenameExtension(std::string &ext) { ext = ".ts"; return 0; }

private:
	friend class eServiceFactoryExt3;
	eServiceExt3Record(const eServiceReference &ref);
	~eServiceExt3Record();
	static gpointer recordThread(gpointer data);
	static void recordCallback(int event, int value, void *context);
	void gotMessage(const eExt3Msg &m);
	void setPath(const std::string &path);
	void resolved(const std::string &path);
	void startThread();

	enum { stateIdle, statePrepared, stateRecording };
	eServiceReference m_ref;
	std::string m_path; /* as in eServiceExt3 */
	std::unique_ptr<eExt3Resolver> m_resolver;
	std::string m_filename;
	int m_state, m_error;
	bool m_simulate;
	eFixedMessagePump<eExt3Msg> m_pump;
	eExt3Link *m_link;
	GThread *m_thread;
	std::shared_ptr<eExt3Module> m_module;
	std::shared_ptr<eExt3ThreadState> m_tstate;
	std::shared_ptr<eSharedStream> m_stream; /* the connection of this recording is served to playback */
	std::string m_url, m_useragent, m_headers, m_options; /* m_options: input options of the recorder (DASH keys) */
	sigc::signal<void(iRecordableService*,int)> m_event;
};

#endif
