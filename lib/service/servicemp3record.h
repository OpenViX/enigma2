#ifndef __servicemp3record_h
#define __servicemp3record_h

#include <lib/service/iservice.h>
#include <lib/service/servicemp3.h>
#include <lib/dvb/idvb.h>
#include <lib/dvb/pvrparse.h>
#include <gst/gst.h>
#include <vector>
#include <memory>
#include <string>
#include <lib/service/sharedstream.h>

/* one stream of a decrypted ClearKey recording: queue and parser in front of the MPEG-TS muxer */
struct eMP3RecBranch
{
	GstElement *queue;
	std::string parser; /* factory name of its parser, the kind of stream it takes again after a source restart */
	bool eac3;          /* E-AC-3, muxed as AC-3 (ac3parse takes both) */
	int vres;           /* video: width*height of the chosen representation; 0 for audio/text */
	gulong eos_probe;   /* on the sink pad of the queue */
};

class eServiceMP3Record:
	public iRecordableService,
	public sigc::trackable
{
	DECLARE_REF(eServiceMP3Record);
public:
	RESULT connectEvent(const sigc::slot<void(iRecordableService*,int)> &event, ePtr<eConnection> &connection);
	RESULT prepare(const char *filename, time_t begTime, time_t endTime, int eit_event_id, const char *name, const char *descr, const char *tags, bool descramble, bool recordecm, int packetsize);
	RESULT prepareStreaming(bool descramble, bool includeecm);
	RESULT start(bool simulate=false);
	RESULT stop();
	RESULT stream(ePtr<iStreamableService> &ptr);
	RESULT getError(int &error) { error = m_error; return 0; };
	RESULT frontendInfo(ePtr<iFrontendInformation> &ptr);
	RESULT subServices(ePtr<iSubserviceList> &ptr);
	RESULT getFilenameExtension(std::string &ext) { ext = ".ts"; return 0; };

		/* waits for a stopped recording of this url to close its connection */
	static void waitForStop(const std::string &url, unsigned int timeout_ms);

private:
	enum { stateIdle, statePrepared, stateRecording };
	GstElement* m_recording_pipeline;
	GstElement* m_source;
	bool m_simulate;
	int m_state;
	int m_error;
	std::string m_filename;
	eServiceReference m_ref;
	ePtr<eConnection> m_con_record_event;
	std::string m_useragent;
	std::string m_extra_headers;
	eFixedMessagePump<ePtr<GstMessageContainer> > m_pump;

	friend class eServiceFactoryMP3;
	eServiceMP3Record(const eServiceReference &ref);
	~eServiceMP3Record();

	int doRecord();
	int doPrepare();
	void gstPoll(ePtr<GstMessageContainer> const &);
	void sourceTimeout();
	void restartSource();
	void scheduleRestart(unsigned int delay_ms);
	void watchTick();
	void disconnectAsyncSignalHandlers();
	bool unshare(bool stopping);
	void gstBusCall(GstMessage *msg);
	void handleMessage(GstMessage *msg);
	static GstBusSyncReply gstBusSyncHandler(GstBus *bus, GstMessage *message, gpointer user_data);
	static void handleUridecNotifySource(GObject *object, GParamSpec *unused, gpointer user_data);
	static void handlePadAdded(GstElement *element, GstPad *pad, gpointer user_data);
	static gboolean handleAutoPlugCont(GstElement *bin, GstPad *pad, GstCaps *caps, gpointer user_data);
	static GstPadProbeReturn handleRecordProbe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data);
	static GstPadProbeReturn handleEventProbe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data);
	static void handleDeepElementAdded(GstBin *bin, GstBin *sub_bin, GstElement *element, gpointer user_data);
	static GstPadProbeReturn handlePmtProbe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data);
	static void handleNoMorePads(GstElement *element, gpointer user_data);
	void selectBestVideo();
	void recordBuffer(GstBuffer *buffer);

	/* .ap/.sc generation. eServiceMP3Record's pipeline is a raw GStreamer
	 * passthrough (uridecodebin -> filesink, see doPrepare()) with no PMT
	 * handler of its own, unlike native DVB recording - the video PID has to
	 * be discovered by scanning the stream's own PAT/PMT before
	 * eMPEGStreamParserTS (the same class native recording uses, see
	 * lib/dvb/demux.cpp's eDVBRecordFileThread) can be told what to track.
	 * Once found, all recorded bytes are handed to it via parseData(), which
	 * does its own internal partial-packet buffering - m_apsc_buf below is
	 * only needed for the PAT/PMT discovery phase, not after. */
	void processApScData(const unsigned char *data, unsigned int len);
	void findVideoPid();
	std::vector<unsigned char> m_apsc_buf;  /* discovery-phase only, freed once m_apsc_video_pid_found */
	off_t m_apsc_base_pos;    /* absolute file offset of m_apsc_buf[0] */
	unsigned int m_apsc_next_pkt;  /* packets already checked for PAT/PMT, in m_apsc_buf */
	int m_apsc_pmt_pid;
	bool m_apsc_video_pid_found;
	bool m_apsc_sync_checked;  /* true once the early "does this even look like TS" check has run */
	bool m_apsc_disabled;   /* not MPEG-TS at all, PAT with no program, or PMT with no supported video stream */
	off_t m_record_offset;  /* running byte offset of everything written to m_filename so far */
	/* Pointer, not a plain member: a recording reuses this same
	 * eServiceMP3Record for a new segment file, and eMPEGStreamParserTS's own
	 * internal state (locked pid/streamtype, partial-packet buffer, PTS
	 * tracking) needs a genuinely clean instance per recording, not just the
	 * m_apsc_* bookkeeping above reset in place - see doPrepare(). */
	eMPEGStreamParserTS *m_ts_parser;
	/* Pad/probe-id of the handleRecordProbe() buffer probe added in
	 * handlePadAdded() - kept so disconnectAsyncSignalHandlers() can
	 * synchronously detach it in stop(), see that method's comment. */
	GstPad *m_record_probe_pad;
	gulong m_record_probe_id;
		/* config.recording.iptv_single_connection: this recording holds the connection and serves its stream to playback */
	std::shared_ptr<eSharedStream> m_stream;

		/* A lost connection, an error or a stalled stream restarts the source and goes on writing into the same file
		 * (restartSource()). The queue and the file sink stay as they are; the end of stream the source sends on the
		 * way is dropped (handleEventProbe()), so the file sink never ends. */
	GstElement *m_rec_queue; /* between the source and the file sink, owned by the pipeline */

		/* ClearKey keys in the path ("&keys=" / "&e2clearkeys=", see takeClearkeys()): the streams are not written as
		 * they come but demuxed, decrypted by cencdec (it gets the keys in handleDeepElementAdded()) and remuxed to
		 * MPEG-TS by m_mux, one eMP3RecBranch per stream. The branches, the muxer and the file sink stay across a
		 * source restart; the new pads go to the branches of their kind again. */
	std::string m_path;      /* m_ref.path without the keys: the url, and the url of the shared stream */
	std::string m_clearkeys; /* see takeClearkeys(), empty: the recording is written as it comes */
	GstElement *m_mux;       /* mpegtsmux, owned by the pipeline; NULL without keys */
	std::vector<eMP3RecBranch> m_branches;
	std::vector<int> m_eac3_pids; /* E-AC-3 streams, their PMT entries are fixed by handlePmtProbe() */
	gulong m_pmt_probe_id;
		/* a DASH/HLS stream can expose several video streams (bitrate alternatives in their own AdaptationSets, a
		 * trick-play i-frame track): they are held blocked until no-more-pads, then only the highest resolution is
		 * recorded (selectBestVideo()), the rest go to a fakesink. Without this every video stream is muxed and the
		 * box plays the first, i.e. the lowest. */
	std::vector<GstPad*> m_pending_video;
	std::vector<gulong> m_pending_block;
	bool m_video_chosen;
	GMutex m_branch_lock;    /* the pads come from the streaming threads */
	gulong m_eos_probe_id;
	gint m_last_data_ms; /* atomic: time of the last buffer from the source, in ms (wraps) */
	gint m_restart_pending; /* atomic: a restart is scheduled or the old source is still being stopped */
	unsigned int m_restart_failures; /* in a row: restarts without data in between */
	ePtr<eTimer> m_retry_timer;
	ePtr<eTimer> m_watch_timer;

			/* events */
	sigc::signal<void(iRecordableService*,int)> m_event;
};

#endif
