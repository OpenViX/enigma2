#include <lib/service/servicemp3record.h>
#include <lib/base/eerror.h>
#include <lib/dvb/epgcache.h>
#include <lib/dvb/metaparser.h>
#include <lib/base/httpstream.h>
#include <lib/base/nconfig.h>
#include <lib/dvb/decoder.h>
#include <lib/nav/core.h>

#include <gst/gst.h>
#include <gst/pbutils/missing-plugins.h>

#include <algorithm>
#include <fstream>
#include <list>
#include <set>
#include <lib/service/sharedstream.h>

#define HTTP_TIMEOUT 120

DEFINE_REF(eServiceMP3Record);

namespace {

	/* recordings whose connection playback can use, and urls of stopped recordings still closing their connection.
	 * The lock only guards s_stopping_urls. */
GMutex s_shared_lock;
std::multiset<std::string> s_stopping_urls;
const int STREAM_TYPE_MPEG2 = 0x02;
const int STREAM_TYPE_H264 = 0x1B;
const int STREAM_TYPE_H265 = 0x24;

/* Sentinel: PAT/PMT section not fully captured in this one 188-byte packet
 * yet - caller should keep scanning, not treat this as "no program"/"no
 * video stream". Real values are >= 0 (a PID) or -1 for "no program"/"no
 * supported video stream" (a definite negative result, not "try again"). */
const int PARSE_RETRY = -2;
const int PARSE_NONE = -1;

/* Return the PMT PID from the PAT
 * packet at *pkt* (a 188-byte TS packet, sync byte already verified by the
 * caller), PARSE_RETRY if the section isn't fully captured here, or
 * PARSE_NONE if a complete PAT was parsed but held no program (shouldn't
 * happen for a valid mux). */
int parsePatPacket(const unsigned char *pkt)
{
	if (!(pkt[1] & 0x40))  // PUSI must be set for a PAT to start here
		return PARSE_RETRY;
	int afc = (pkt[3] >> 4) & 0x03;
	if (!(afc & 0x01))
		return PARSE_RETRY;
	int pos = 4;
	if (afc & 0x02)
		pos += 1 + pkt[4];
	if (pos >= 188)
		return PARSE_RETRY;
	int pointer_field = pkt[pos];
	int sec_start = pos + 1 + pointer_field;
	if (sec_start + 8 > 188)
		return PARSE_RETRY;
	const unsigned char *sec = pkt + sec_start;
	int sec_len = 188 - sec_start;
	if (sec[0] != 0x00)  // table_id: program_association_section
		return PARSE_RETRY;
	int section_length = ((sec[1] & 0x0F) << 8) | sec[2];
	int end = 3 + section_length;
	if (sec_len < end)
		return PARSE_RETRY;
	int p = 8;
	int loop_end = end - 4;  // exclude trailing CRC32
	while (p + 4 <= loop_end)
	{
		int program_number = (sec[p] << 8) | sec[p + 1];
		int pid = ((sec[p + 2] & 0x1F) << 8) | sec[p + 3];
		if (program_number != 0)
			return pid;
		p += 4;
	}
	return PARSE_NONE;
}

/* Return the video PID from the PMT
 * packet at *pkt*, and its stream_type via *streamtype_out*. Same
 * PARSE_RETRY/PARSE_NONE convention as parsePatPacket(). */
int parsePmtPacket(const unsigned char *pkt, int &streamtype_out)
{
	if (!(pkt[1] & 0x40))
		return PARSE_RETRY;
	int afc = (pkt[3] >> 4) & 0x03;
	if (!(afc & 0x01))
		return PARSE_RETRY;
	int pos = 4;
	if (afc & 0x02)
		pos += 1 + pkt[4];
	if (pos >= 188)
		return PARSE_RETRY;
	int pointer_field = pkt[pos];
	int sec_start = pos + 1 + pointer_field;
	if (sec_start + 12 > 188)
		return PARSE_RETRY;
	const unsigned char *sec = pkt + sec_start;
	int sec_len = 188 - sec_start;
	if (sec[0] != 0x02)  // table_id: TS_program_map_section
		return PARSE_RETRY;
	int section_length = ((sec[1] & 0x0F) << 8) | sec[2];
	int end = 3 + section_length;
	if (sec_len < end)
		return PARSE_RETRY;
	int program_info_length = ((sec[10] & 0x0F) << 8) | sec[11];
	int p = 12 + program_info_length;
	int loop_end = end - 4;  // exclude trailing CRC32
	while (p + 5 <= loop_end)
	{
		int stream_type = sec[p];
		int pid = ((sec[p + 1] & 0x1F) << 8) | sec[p + 2];
		int es_info_length = ((sec[p + 3] & 0x0F) << 8) | sec[p + 4];
		if (stream_type == STREAM_TYPE_MPEG2 || stream_type == STREAM_TYPE_H264 || stream_type == STREAM_TYPE_H265)
		{
			streamtype_out = stream_type;
			return pid;
		}
		p += 5 + es_info_length;
	}
	return PARSE_NONE;
}

	/* Each new connection announces its data as beginning at byte 0, and the file sink seeks to the position it is told: after a
	 * restartSource() the recording would be overwritten from its start. The data is the continuation of what is in the file,
	 * so tell the file sink to go on where it is (it also counts what it has not written to the disk yet).
	 * No access to the recording object here, the pipeline can outlive it (see recordStopWorker()). */
GstPadProbeReturn appendSegmentProbe(GstPad *pad, GstPadProbeInfo *info, gpointer)
{
	GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
	if (!event || GST_EVENT_TYPE(event) != GST_EVENT_SEGMENT)
		return GST_PAD_PROBE_OK;
	const GstSegment *segment = NULL;
	gint64 written = 0;
	gst_event_parse_segment(event, &segment);
	if (segment->format != GST_FORMAT_BYTES || !gst_pad_query_position(pad, GST_FORMAT_BYTES, &written)
		|| written <= 0 || segment->start == (guint64)written)
		return GST_PAD_PROBE_OK;
	eDebug("[eServiceMP3Record] new source, going on at byte %lld of the file", (long long)written);
	GstSegment appended;
	gst_segment_init(&appended, GST_FORMAT_BYTES);
	appended.start = appended.time = appended.position = (guint64)written;
	GstEvent *replacement = gst_event_new_segment(&appended);
	gst_event_set_seqnum(replacement, gst_event_get_seqnum(event));
	gst_event_unref(event);
	GST_PAD_PROBE_INFO_DATA(info) = replacement;
	return GST_PAD_PROBE_OK;
}

}  // namespace

eServiceMP3Record::eServiceMP3Record(const eServiceReference &ref):
	m_ref(ref),
	m_pump(eApp, 1, "servicemp3record")
{
	m_state = stateIdle;
	m_error = 0;
	m_simulate = false;
	m_recording_pipeline = 0;
	m_useragent = "Enigma2 Mediaplayer";
	m_extra_headers = "";
	m_apsc_base_pos = 0;
	m_apsc_next_pkt = 0;
	m_apsc_pmt_pid = -1;
	m_apsc_video_pid_found = false;
	m_apsc_sync_checked = false;
	m_apsc_disabled = false;
	m_record_offset = 0;
	m_ts_parser = 0;
	m_record_probe_pad = 0;
	m_record_probe_id = 0;

	m_rec_queue = NULL;
	m_eos_probe_id = 0;
	m_last_data_ms = 0;
	m_restart_pending = 0;
	m_restart_failures = 0;
	m_retry_timer = eTimer::create(eApp);
	m_watch_timer = eTimer::create(eApp);
	CONNECT(m_retry_timer->timeout, eServiceMP3Record::restartSource);
	CONNECT(m_watch_timer->timeout, eServiceMP3Record::watchTick);

	CONNECT(m_pump.recv_msg, eServiceMP3Record::gstPoll);
	if (eConfigManager::getConfigBoolValue("config.mediaplayer.useAlternateUserAgent"))
		m_useragent = eConfigManager::getConfigValue("config.mediaplayer.alternateUserAgent");
	eDebug("[eMP3ServiceRecord] m_useragent=%s", m_useragent.c_str());
}

eServiceMP3Record::~eServiceMP3Record()
{
	if (m_recording_pipeline)
	{
		// disconnect sync handler callback
		GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(m_recording_pipeline));
		gst_bus_set_sync_handler(bus, NULL, NULL, NULL);
		gst_object_unref(bus);
	}

	if (m_state > stateIdle)
		stop();
		/* e.g. a failed start after being shared */
	unshare(false);

	if (m_recording_pipeline)
	{
		gst_object_unref(GST_OBJECT(m_recording_pipeline));
	}

	delete m_ts_parser;
}

RESULT eServiceMP3Record::prepare(const char *filename, time_t begTime, time_t endTime, int eit_event_id, const char *name, const char *descr, const char *tags, bool descramble, bool recordecm, int packetsize)
{
	eDebug("[eMP3ServiceRecord] prepare filename %s", filename);
	m_filename = filename;

	if (m_state == stateIdle)
	{
		int ret = doPrepare();
		if (!ret)
		{
			eDVBMetaParser meta;
			std::string service_data;

			meta.m_time_create = begTime;
			meta.m_ref = eServiceReferenceDVB(m_ref.toString());
			meta.m_data_ok = 1;
			meta.m_service_data = service_data;
			if (name)
				meta.m_name = name;
			if (descr)
				meta.m_description = descr;
			if (tags)
				meta.m_tags = tags;
			meta.m_scrambled = recordecm; /* assume we will record scrambled data, when ecm will be included in the recording */
			ret = meta.updateMeta(m_filename.c_str()) ? -255 : 0;
			if (!ret)
			{
				std::string fname = m_filename;
				fname.erase(fname.length()-2, 2);
				fname += "eit";
				eEPGCache::getInstance()->saveEventToFile(fname.c_str(), m_ref, eit_event_id, begTime, endTime);
			}
			m_state = statePrepared;
		}
		return ret;
	}
	return -1;
}

RESULT eServiceMP3Record::prepareStreaming(bool descramble, bool includeecm)
{
	return -1;
}

RESULT eServiceMP3Record::start(bool simulate)
{
	m_simulate = simulate;
	m_event((iRecordableService*)this, evStart);
	if (simulate)
		return 0;
	return doRecord();
}

namespace {

const guint RECORD_STOP_WATCHDOG_TIMEOUT_SECONDS = 10;

/* Same pattern as eServiceMP3::stop()'s stopWorker()/stopWatchdog() in
 * servicemp3.cpp - shared between recordStopWorker()/recordStopWatchdog()
 * only, never touches eServiceMP3Record/"this". refcount starts at 2 (one per
 * thread below); whichever finishes second frees it. */
struct RecordStopWatchdog
{
	gint done;      // atomic bool, set by recordStopWorker() once GST_STATE_NULL actually returns
	gint refcount;  // atomic
};

void recordStopWatchdogRelease(RecordStopWatchdog *watchdog)
{
	if (g_atomic_int_dec_and_test(&watchdog->refcount))
		delete watchdog;
}

struct RecordStopWorkerArgs
{
	GstElement *pipeline;
	RecordStopWatchdog *watchdog;
	std::string shared_url; /* in s_stopping_urls until the connection is closed */
};

/* gst_element_set_state(..., GST_STATE_NULL) can block the calling thread for
 * a long time if the pipeline's source is stuck - e.g. uridecodebin/
 * souphttpsrc wedged trying to reach an unavailable stream (a blocked DNS
 * lookup isn't even cancellable). stop() is reached directly from the Timer
 * screen/RecordTimer on the main thread, so blocking here freezes the whole
 * GUI - the same failure mode already fixed for eServiceMP3::stop(); this is
 * the same fix, ported to the recording pipeline. */
gpointer recordStopWorker(gpointer data)
{
	RecordStopWorkerArgs *args = static_cast<RecordStopWorkerArgs*>(data);
	GstElement *pipeline = args->pipeline;
	RecordStopWatchdog *watchdog = args->watchdog;
	std::string shared_url = args->shared_url;
	delete args;

	GstStateChangeReturn ret = gst_element_set_state(pipeline, GST_STATE_NULL);
	if (ret != GST_STATE_CHANGE_SUCCESS)
		eDebug("[eServiceMP3Record] stop GST_STATE_NULL failure");
	gst_object_unref(pipeline);

	if (!shared_url.empty())
	{
		g_mutex_lock(&s_shared_lock);
		s_stopping_urls.erase(s_stopping_urls.find(shared_url));
		g_mutex_unlock(&s_shared_lock);
	}

	g_atomic_int_set(&watchdog->done, 1);
	recordStopWatchdogRelease(watchdog);
	return NULL;
}

/* Detection only, not recovery - same reasoning as stopWatchdog() in
 * servicemp3.cpp. Runs as its own thread rather than an eTimer because it has
 * to outlive "this". */
gpointer recordStopWatchdog(gpointer data)
{
	RecordStopWatchdog *watchdog = static_cast<RecordStopWatchdog*>(data);
	g_usleep(RECORD_STOP_WATCHDOG_TIMEOUT_SECONDS * G_USEC_PER_SEC);
	if (!g_atomic_int_get(&watchdog->done))
		eDebug("[eServiceMP3Record] stop(): GST_STATE_NULL still hasn't completed after %u seconds - source likely stuck", RECORD_STOP_WATCHDOG_TIMEOUT_SECONDS);
	recordStopWatchdogRelease(watchdog);
	return NULL;
}

}  // namespace

void eServiceMP3Record::disconnectAsyncSignalHandlers()
{
	if (!m_recording_pipeline)
		return;

	/* Now that stop() moves GST_STATE_NULL off the main thread, the pipeline
	 * can keep running - and keep emitting these signals - for a while after
	 * "this" may already have been destroyed (e.g. RecordTimer dropping its
	 * last reference right after stop() returns). None of these matter once
	 * we're stopping regardless, so disconnect everything bound to "this"
	 * synchronously here, before handing teardown off to the worker thread. */
	GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(m_recording_pipeline));
	gst_bus_set_sync_handler(bus, NULL, NULL, NULL);
	gst_object_unref(bus);

	if (m_source)
	{
		g_signal_handlers_disconnect_by_func(m_source, (gpointer)handleUridecNotifySource, this);
		g_signal_handlers_disconnect_by_func(m_source, (gpointer)handleAutoPlugCont, this);
	}

	/* .ap/.sc: handleRecordProbe() also touches "this" (m_ts_parser,
	 * m_apsc_*, ...), from whatever thread is pushing buffers through the
	 * pipeline - same "can outlive this object" concern as the signal
	 * handlers above, and it's also what makes the stopSave() call in stop()
	 * safe to do synchronously right after this returns. Detaching a probe
	 * blocks until any in-flight invocation of it finishes (worst case one
	 * buffer's worth of TS parsing - low milliseconds, nowhere near the
	 * multi-second class of block the worker thread in stop() exists to
	 * avoid), which is the only way to guarantee it can never fire again -
	 * same reasoning as the HDR probe removal in eServiceMP3::stop(). */
	if (m_record_probe_pad && m_record_probe_id)
	{
		gst_pad_remove_probe(m_record_probe_pad, m_record_probe_id);
		if (m_eos_probe_id)
			gst_pad_remove_probe(m_record_probe_pad, m_eos_probe_id);
		m_record_probe_pad = NULL;
		m_record_probe_id = 0;
		m_eos_probe_id = 0;
	}
}

RESULT eServiceMP3Record::stop()
{
	if (!m_simulate)
		eDebug("[eMP3ServiceRecord] stop recording");
	m_watch_timer->stop();
	m_retry_timer->stop();
	if (m_state == stateRecording)
	{
		disconnectAsyncSignalHandlers();

		/* Safe here rather than after the async GST_STATE_NULL below:
		 * disconnectAsyncSignalHandlers() just synchronously detached the
		 * record probe, which is what guarantees no more parseData() calls
		 * can reach m_ts_parser from the streaming thread - the same
		 * property the original, fully-synchronous version of this code
		 * relied on gst_element_set_state(NULL) itself to provide. Writing
		 * the buffered .ap is a single local disk write, not the
		 * network-bound stall gst_element_set_state(NULL) can hit, so doing
		 * it here doesn't reintroduce the freeze the worker thread below
		 * exists to avoid. */
		if (m_ts_parser)
			m_ts_parser->stopSave();

		bool shared = unshare(true);

		/* See recordStopWorker()'s comment: hand the actual (potentially
		 * blocking) teardown off to a worker thread instead of doing it here,
		 * plus a watchdog thread that just logs if it's taking unexpectedly
		 * long - see recordStopWatchdog()'s comment for why that's a thread
		 * and not a timer. */
		gst_object_ref(m_recording_pipeline);
		RecordStopWatchdog *watchdog = new RecordStopWatchdog{0, 2};
		GThread *worker = g_thread_new("mp3recstop", recordStopWorker, new RecordStopWorkerArgs{m_recording_pipeline, watchdog, shared ? m_ref.path : std::string()});
		g_thread_unref(worker);
		GThread *watchdogThread = g_thread_new("mp3recstopwd", recordStopWatchdog, watchdog);
		g_thread_unref(watchdogThread);

		m_state = statePrepared;
	} else if (!m_simulate)
		eDebug("[eMP3ServiceRecord] stop was not recording");
	if (m_state == statePrepared)
	{
		m_state = stateIdle;
	}
	m_event((iRecordableService*)this, evRecordStopped);
	return 0;
}

int eServiceMP3Record::doPrepare()
{
	eDebug("[eMP3ServiceRecord] doPrepare");

	if (m_state == stateIdle)
	{
		eDebug("[eMP3ServiceRecord] stateIdle");

		/* Reset .ap/.sc discovery state for this recording - a restart of the
		 * reuses this same object for a new segment file, so this can't just be
		 * constructor-only. A fresh eMPEGStreamParserTS instance (not just resetting
		 * our own m_apsc_* bookkeeping) matters here too: its own internal state
		 * (locked pid/streamtype, partial-packet buffer, PTS tracking) must not
		 * carry over from a previous segment. */
		std::vector<unsigned char>().swap(m_apsc_buf);
		m_apsc_base_pos = 0;
		m_apsc_next_pkt = 0;
		m_apsc_pmt_pid = -1;
		m_apsc_video_pid_found = false;
		m_apsc_sync_checked = false;
		m_apsc_disabled = false;
		m_record_offset = 0;
		delete m_ts_parser;
		m_ts_parser = new eMPEGStreamParserTS(188);
		/* Stale otherwise: doPrepare() below builds a brand new pipeline/pad
		 * for this segment, so any probe id from a previous one no longer
		 * refers to anything live. */
		m_record_probe_pad = 0;
		m_record_probe_id = 0;

		gchar *uri;
		size_t pos = m_ref.path.find('#');
		std::string stream_uri;
		if (pos != std::string::npos && (m_ref.path.compare(0, 4, "http") == 0 || m_ref.path.compare(0, 4, "rtsp") == 0))
		{
			stream_uri = m_ref.path.substr(0, pos);
			m_extra_headers = m_ref.path.substr(pos + 1);

			pos = m_extra_headers.find("User-Agent=");
			if (pos != std::string::npos)
			{
				size_t hpos_start = pos + 11;
				size_t hpos_end = m_extra_headers.find('&', hpos_start);
				if (hpos_end != std::string::npos)
					m_useragent = m_extra_headers.substr(hpos_start, hpos_end - hpos_start);
				else
					m_useragent = m_extra_headers.substr(hpos_start);
			}
		}
		else
		{
			stream_uri = m_ref.path;
		}

		eDebug("[eMP3ServiceRecord] doPrepare uri=%s", stream_uri.c_str());
		m_rec_queue = NULL;
		m_eos_probe_id = 0;
		uri = g_strdup_printf ("%s", stream_uri.c_str());

		m_recording_pipeline = gst_pipeline_new ("recording-pipeline");
		m_source = gst_element_factory_make("uridecodebin", "uridec");
		GstElement* sink = gst_element_factory_make("filesink", "fsink");

		// set uridecodebin properties and notify
		g_object_set(m_source, "uri", uri, NULL);
		g_object_set(m_source, "caps", gst_caps_from_string("video/mpegts;video/x-flv;video/x-matroska;video/quicktime;video/x-msvideo;video/x-ms-asf;audio/mpeg;audio/x-flac;audio/x-ac3;text/x-raw;text/x-pango-markup"), NULL);
		g_signal_connect(m_source, "notify::source", G_CALLBACK(handleUridecNotifySource), this);
		g_signal_connect(m_source, "pad-added", G_CALLBACK(handlePadAdded), this);
		g_signal_connect(m_source, "autoplug-continue", G_CALLBACK(handleAutoPlugCont), this);

		// set sink properties
		g_object_set(sink, "location", m_filename.c_str(), NULL);

		g_free(uri);
		if (m_recording_pipeline && m_source && sink)
		{
			gst_bin_add_many(GST_BIN(m_recording_pipeline), m_source, sink, NULL);

			GstPad *sink_pad = gst_element_get_static_pad(sink, "sink");
			gst_pad_add_probe(sink_pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, appendSegmentProbe, NULL, NULL);
			gst_object_unref(sink_pad);

			GstBus *bus = gst_pipeline_get_bus(GST_PIPELINE(m_recording_pipeline));
			gst_bus_set_sync_handler(bus, gstBusSyncHandler, this, NULL);
			gst_object_unref(bus);
		}
		else
		{
			m_recording_pipeline = 0;
			eDebug("[eServiceMP3Record] doPrepare Sorry, cannot record: Failed to create GStreamer pipeline!");
			return -1;
		}
	}
	return 0;
}

int eServiceMP3Record::doRecord()
{
	int err = doPrepare();
	if (err)
	{
		eDebug("[eMP3ServiceRecord] err");
		m_error = errMisconfiguration;
		m_event((iRecordableService*)this, evRecordFailed);
		return err;
	}

	bool share = m_ref.path.find("://") != std::string::npos && eConfigManager::getConfigBoolValue("config.recording.iptv_single_connection", false);
	if (share)
	{
			/* playback of this url may just have stopped to leave the connection to us */
		eServiceMP3::waitForHardwareRelease(500);
		m_stream = eSharedStream::create(m_ref.path);
	}

	if (gst_element_set_state(m_recording_pipeline, GST_STATE_PLAYING) == GST_STATE_CHANGE_FAILURE)
	{
		eDebug("[eMP3ServiceRecord] doRecord error cannot set pipeline to state_playing");
		m_error = errMisconfiguration;
		m_event((iRecordableService*)this, evRecordFailed);
		return -1;
	}

	eDebug("[eMP3ServiceRecord] recording");
	m_state = stateRecording;
	m_error = 0;
	g_atomic_int_set(&m_last_data_ms, (gint)(g_get_monotonic_time() / 1000));
	m_restart_failures = 0;
	m_watch_timer->start(2000, false);
	m_event((iRecordableService*)this, evRecordRunning);
	return 0;
}

	/* stopping: the connection is being closed by recordStopWorker(), which then takes the url out of s_stopping_urls.
	 * True if this recording held the connection. */
bool eServiceMP3Record::unshare(bool stopping)
{
	if (!m_stream)
		return false;
	if (stopping)
	{
		g_mutex_lock(&s_shared_lock);
		s_stopping_urls.insert(m_ref.path);
		g_mutex_unlock(&s_shared_lock);
	}
	m_stream->close();
	m_stream.reset();
	return true;
}

void eServiceMP3Record::waitForStop(const std::string &url, unsigned int timeout_ms)
{
	unsigned int waited_ms = 0;
	while (true)
	{
		g_mutex_lock(&s_shared_lock);
		bool stopping = s_stopping_urls.count(url) > 0;
		g_mutex_unlock(&s_shared_lock);
		if (!stopping)
			return;
		if (waited_ms >= timeout_ms)
		{
			eDebug("[eServiceMP3Record] waitForStop: the recording of %s still has its connection after %ums", url.c_str(), waited_ms);
			return;
		}
		g_usleep(5000);
		waited_ms += 5;
	}
}

void eServiceMP3Record::gstPoll(ePtr<GstMessageContainer> const &msg)
{
	switch (msg->getType())
	{
		case 1:
		{
			GstMessage *gstmessage = *((GstMessageContainer*)msg);
			if (gstmessage)
			{
				gstBusCall(gstmessage);
			}
			break;
		}
		default:
			eDebug("[eMP3ServiceRecord] gstPoll error unknown message type");
	}
}

void eServiceMP3Record::sourceTimeout()
{
	eDebug("[eMP3ServiceRecord] sourceTimeout recording failed");
	m_event((iRecordableService*)this, evRecordFailed);
}

	/* A source that fails or stalls is restarted in place: playback of the shared stream and the file stay as they are, the
	 * recording just goes on from the new connection. */
namespace {

const unsigned int STALL_MS = 10000; /* no data from the source for this long: restart it */
const unsigned int RETRY_MS = 1500;

struct SourceStopArgs
{
	GstElement *source;
	GstElement *pipeline;
};

	/* GST_STATE_NULL of a source in trouble can block for seconds, so not on the main thread */
gpointer sourceStopWorker(gpointer data)
{
	SourceStopArgs *args = static_cast<SourceStopArgs*>(data);
	gst_element_set_state(args->source, GST_STATE_NULL);
	gst_element_post_message(args->pipeline, gst_message_new_application(GST_OBJECT_CAST(args->pipeline), gst_structure_new_empty("source-stopped")));
	gst_object_unref(args->source);
	gst_object_unref(args->pipeline);
	delete args;
	return NULL;
}

}

void eServiceMP3Record::scheduleRestart(unsigned int delay_ms)
{
	if (m_state != stateRecording || !g_atomic_int_compare_and_exchange(&m_restart_pending, 0, 1))
		return;
	if (m_restart_failures < 1000)
		++m_restart_failures;
		/* the longer it fails, the less often we try, up to every 10 s */
	unsigned int backoff = delay_ms * (m_restart_failures < 7 ? m_restart_failures : 7);
	eDebug("[eMP3ServiceRecord] source lost, restarting in %u ms (attempt %u)", backoff, m_restart_failures);
	m_retry_timer->start(backoff, true);
}

void eServiceMP3Record::restartSource()
{
	if (m_state != stateRecording || !m_source || !m_recording_pipeline)
	{
		g_atomic_int_set(&m_restart_pending, 0);
		return;
	}
		/* the old pad goes away with the old connection */
	if (m_record_probe_pad && m_record_probe_id)
	{
		gst_pad_remove_probe(m_record_probe_pad, m_record_probe_id);
		if (m_eos_probe_id)
			gst_pad_remove_probe(m_record_probe_pad, m_eos_probe_id);
	}
	m_record_probe_pad = NULL;
	m_record_probe_id = 0;
	m_eos_probe_id = 0;
	eDebug("[eMP3ServiceRecord] restarting the source, recording goes on in %s", m_filename.c_str());
	SourceStopArgs *args = new SourceStopArgs{GST_ELEMENT(gst_object_ref(m_source)), GST_ELEMENT(gst_object_ref(m_recording_pipeline))};
	GThread *worker = g_thread_new("mp3recsrc", sourceStopWorker, args);
	g_thread_unref(worker);
}

	/* every 2 s while recording: no data for STALL_MS means the connection is dead or stuck */
void eServiceMP3Record::watchTick()
{
	if (m_state != stateRecording || g_atomic_int_get(&m_restart_pending))
		return;
	guint now_ms = (guint)(g_get_monotonic_time() / 1000);
	guint idle = now_ms - (guint)g_atomic_int_get(&m_last_data_ms);
	if (idle >= STALL_MS)
	{
		eDebug("[eMP3ServiceRecord] no data from the source for %u ms", idle);
		scheduleRestart(RETRY_MS);
	}
}

void eServiceMP3Record::gstBusCall(GstMessage *msg)
{
	if (!msg)
		return;
	ePtr<iRecordableService> ptr = this;
	gchar *sourceName;
	GstObject *source;
	source = GST_MESSAGE_SRC(msg);
	if (!GST_IS_OBJECT(source))
		return;
	sourceName = gst_object_get_name(source);
	switch (GST_MESSAGE_TYPE (msg))
	{
		case GST_MESSAGE_EOS:
			eDebug("[eMP3ServiceRecord] gstBusCall eos event");
			scheduleRestart(RETRY_MS);
			break;
		case GST_MESSAGE_STATE_CHANGED:
		{
			if(GST_MESSAGE_SRC(msg) != GST_OBJECT(m_recording_pipeline))
				break;

			GstState old_state, new_state;
			gst_message_parse_state_changed(msg, &old_state, &new_state, NULL);

			if(old_state == new_state)
				break;

			GstStateChange transition = (GstStateChange)GST_STATE_TRANSITION(old_state, new_state);
			eDebug("[eMP3ServiceRecord] gstBusCall state transition %s -> %s", gst_element_state_get_name(old_state), gst_element_state_get_name(new_state));
			break;
		}
		case GST_MESSAGE_ERROR:
		{
			gchar *debug;
			GError *err;
			gst_message_parse_error(msg, &err, &debug);
			g_free(debug);
			if ( err->domain == GST_STREAM_ERROR )
			{
				if ( err->code == GST_STREAM_ERROR_CODEC_NOT_FOUND )
				{
					eWarning("[eServiceMP3Record] gstBusCall Gstreamer error: %s (%i) from %s", err->message, err->code, sourceName);
				}
			}
			else if (err->domain == GST_RESOURCE_ERROR && (err->code == GST_RESOURCE_ERROR_WRITE || err->code == GST_RESOURCE_ERROR_NO_SPACE_LEFT || err->code == GST_RESOURCE_ERROR_OPEN_WRITE))
			{
					/* the disk, not the stream: another connection would not help */
				eWarning("[eServiceMP3Record] gstBusCall write error: %s from %s", err->message, sourceName);
			}
			else
			{
					/* connection refused or lost, read error, ...: reconnect, into the same file */
				eWarning("[eServiceMP3Record] gstBusCall source error: %s (domain %s, code %i) from %s", err->message, g_quark_to_string(err->domain), err->code, sourceName);
				scheduleRestart(RETRY_MS);
			}
			g_error_free(err);
			break;
		}
		case GST_MESSAGE_APPLICATION:
			if (gst_message_has_name(msg, "source-ended"))
				scheduleRestart(RETRY_MS);
			else if (gst_message_has_name(msg, "source-stopped") && m_state == stateRecording && m_source)
			{
					/* the old connection is closed: open a new one, its pad is linked again by handlePadAdded() */
				g_atomic_int_set(&m_last_data_ms, (gint)(g_get_monotonic_time() / 1000));
				g_atomic_int_set(&m_restart_pending, 0);
				gst_element_sync_state_with_parent(m_source);
			}
			break;
		case GST_MESSAGE_ELEMENT:
		{
			const GstStructure *msgstruct = gst_message_get_structure(msg);
			if (msgstruct)
			{
				if (gst_is_missing_plugin_message(msg))
				{
					GstCaps *caps = NULL;
					gst_structure_get (msgstruct, "detail", GST_TYPE_CAPS, &caps, NULL);
					if (caps)
					{
						std::string codec = (const char*) gst_caps_to_string(caps);
						eDebug("[eServiceMP3Record] gstBusCall cannot record because of incompatible codecs %s", codec.c_str());
						gst_caps_unref(caps);
					}
				}
				else
				{
					const gchar *eventname = gst_structure_get_name(msgstruct);
					if (eventname)
					{
						if (!strcmp(eventname, "redirect"))
						{
							const char *uri = gst_structure_get_string(msgstruct, "new-location");
							eDebug("[eServiceMP3Record] gstBusCall redirect to %s", uri);
							gst_element_set_state (m_recording_pipeline, GST_STATE_NULL);
							g_object_set(G_OBJECT (m_source), "uri", uri, NULL);
							gst_element_set_state (m_recording_pipeline, GST_STATE_PLAYING);
						}
					}
				}
			}
			break;
		}
		default:
			break;
	}
	g_free(sourceName);
}

void eServiceMP3Record::handleMessage(GstMessage *msg)
{
	if (GST_MESSAGE_TYPE(msg) == GST_MESSAGE_STATE_CHANGED && GST_MESSAGE_SRC(msg) != GST_OBJECT(m_recording_pipeline))
	{
		/*
		 * ignore verbose state change messages for all active elements;
		 * we only need to handle state-change events for the recording pipeline
		 */
		gst_message_unref(msg);
		return;
	}
	m_pump.send(new GstMessageContainer(1, msg, NULL, NULL));
}

GstBusSyncReply eServiceMP3Record::gstBusSyncHandler(GstBus *bus, GstMessage *message, gpointer user_data)
{
	eServiceMP3Record *_this = (eServiceMP3Record*)user_data;
	if (_this) _this->handleMessage(message);
	return GST_BUS_DROP;
}

void eServiceMP3Record::handleUridecNotifySource(GObject *object, GParamSpec *unused, gpointer user_data)
{
	GstElement *source = NULL;
	eServiceMP3Record *_this = (eServiceMP3Record*)user_data;
	g_object_get(object, "source", &source, NULL);
	if (source)
	{
		if (g_object_class_find_property(G_OBJECT_GET_CLASS(source), "timeout") != 0)
		{
			GstElementFactory *factory = gst_element_get_factory(source);
			if (factory)
			{
				const gchar *sourcename = gst_plugin_feature_get_name(GST_PLUGIN_FEATURE(factory));
				if (!strcmp(sourcename, "souphttpsrc"))
				{
					g_object_set(G_OBJECT(source), "timeout", HTTP_TIMEOUT, NULL);
					g_object_set(G_OBJECT(source), "retries", 20, NULL);
				}
			}
		}
		if (g_object_class_find_property(G_OBJECT_GET_CLASS(source), "ssl-strict") != 0)
		{
			g_object_set(G_OBJECT(source), "ssl-strict", FALSE, NULL);
		}
		if (g_object_class_find_property(G_OBJECT_GET_CLASS(source), "user-agent") != 0 && !_this->m_useragent.empty())
		{
			g_object_set(G_OBJECT(source), "user-agent", _this->m_useragent.c_str(), NULL);
		}
		if (g_object_class_find_property(G_OBJECT_GET_CLASS(source), "extra-headers") != 0 && !_this->m_extra_headers.empty())
		{
			GstStructure *extras = gst_structure_new_empty("extras");
			size_t pos = 0;
			while (pos != std::string::npos)
			{
				std::string name, value;
				size_t start = pos;
				size_t len = std::string::npos;
				pos = _this->m_extra_headers.find('=', pos);
				if (pos != std::string::npos)
				{
					len = pos - start;
					pos++;
					name = _this->m_extra_headers.substr(start, len);
					start = pos;
					len = std::string::npos;
					pos = _this->m_extra_headers.find('&', pos);
					if (pos != std::string::npos)
					{
						len = pos - start;
						pos++;
					}
					value = _this->m_extra_headers.substr(start, len);
				}
				if (!name.empty() && !value.empty())
				{
					GValue header;
					eDebug("[eServiceMP3Record] handleUridecNotifySource setting extra-header '%s:%s'", name.c_str(), value.c_str());
					memset(&header, 0, sizeof(GValue));
					g_value_init(&header, G_TYPE_STRING);
					g_value_set_string(&header, value.c_str());
					gst_structure_set_value(extras, name.c_str(), &header);
				}
				else
				{
					eDebug("[eServiceMP3Record] handleUridecNotifySource invalid header format %s", _this->m_extra_headers.c_str());
					break;
				}
			}
			if (gst_structure_n_fields(extras) > 0)
			{
				g_object_set(G_OBJECT(source), "extra-headers", extras, NULL);
			}
			gst_structure_free(extras);
		}
		gst_object_unref(source);
	}
}

void eServiceMP3Record::handlePadAdded(GstElement *element, GstPad *pad, gpointer user_data)
{
	eServiceMP3Record *_this = (eServiceMP3Record*)user_data;
		/* a restarted source: the queue and the file sink are still there, the new pad goes to the queue */
	if (_this->m_rec_queue)
	{
		GstPad *queue_sink = gst_element_get_static_pad(_this->m_rec_queue, "sink");
		if (queue_sink && !gst_pad_is_linked(queue_sink) && gst_pad_link(pad, queue_sink) == GST_PAD_LINK_OK)
		{
			eDebug("[eServiceMP3Record] handlePadAdded source relinked, recording goes on");
			_this->m_record_probe_pad = pad;
			_this->m_record_probe_id = gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, handleRecordProbe, _this, NULL);
			_this->m_eos_probe_id = gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, handleEventProbe, _this, NULL);
		}
		if (queue_sink)
			gst_object_unref(queue_sink);
		return;
	}
	GstElement *sink = gst_bin_get_by_name(GST_BIN(_this->m_recording_pipeline), "fsink");
	if (!sink)
	{
		eDebug("[eServiceMP3Record] handlePadAdded cannot find filesink");
		return;
	}
	GstPad *filesink_pad = gst_element_get_static_pad(sink, "sink");
	if (gst_pad_is_linked(filesink_pad))
	{
		gst_object_unref(filesink_pad);
		gst_object_unref(sink);
		return;
	}

		/* The disk gets its own thread: the probe below feeds playback (see eSharedStream) from the
		 * source's streaming thread, which must never wait for a disk write (sync, spin-up, journal). */
	GstElement *queue = gst_element_factory_make("queue", "recqueue");
	GstPad *link_to = filesink_pad;
	GstPad *queue_sink = NULL;
	if (queue)
	{
		g_object_set(G_OBJECT(queue), "max-size-buffers", 0, "max-size-time", (guint64)0, "max-size-bytes", (guint)(64 * 1024 * 1024), NULL);
		gst_bin_add(GST_BIN(_this->m_recording_pipeline), queue);
		_this->m_rec_queue = queue;
		GstPad *queue_src = gst_element_get_static_pad(queue, "src");
		queue_sink = gst_element_get_static_pad(queue, "sink");
		if (gst_pad_link(queue_src, filesink_pad) == GST_PAD_LINK_OK)
		{
			gst_element_sync_state_with_parent(queue);
			link_to = queue_sink;
		}
		else
		{
			eDebug("[eServiceMP3Record] handlePadAdded cannot link queue with filesink");
			gst_element_set_state(queue, GST_STATE_NULL);
			gst_bin_remove(GST_BIN(_this->m_recording_pipeline), queue);
			_this->m_rec_queue = NULL;
		}
		gst_object_unref(queue_src);
	}

	GstPadLinkReturn linked = gst_pad_link(pad, link_to);
	if (queue_sink)
		gst_object_unref(queue_sink);
	if (linked != GST_PAD_LINK_OK)
	{
		eDebug("[eServiceMP3Record] handlePadAdded cannot link uridecodebin with filesink");
	}
	else
	{
		eDebug("[eServiceMP3Record] handlePadAdded pads linked -> recording starts");
		/* .ap/.sc generation - see the member declarations' comment. Probe on
		 * this same pad (uridecodebin's output, about to become filesink's
		 * input) so we see exactly the bytes landing in the recorded file,
		 * in order */
		_this->m_record_probe_pad = pad;
		_this->m_record_probe_id = gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BUFFER, handleRecordProbe, _this, NULL);
		_this->m_eos_probe_id = gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, handleEventProbe, _this, NULL);
	}
	gst_object_unref(filesink_pad);
	gst_object_unref(sink);
}

gboolean eServiceMP3Record::handleAutoPlugCont(GstElement *bin, GstPad *pad, GstCaps *caps, gpointer user_data)
{
	eDebug("[eMP3ServiceRecord] handleAutoPlugCont found caps %s", gst_caps_to_string(caps));
	return true;
}

	/* The source ending (connection closed) must not end the file: the end of stream is dropped here and the bus
	 * message the pipeline posts for it is not needed, restartSource() reconnects. */
GstPadProbeReturn eServiceMP3Record::handleEventProbe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
	eServiceMP3Record *_this = (eServiceMP3Record*)user_data;
	GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
	if (event && GST_EVENT_TYPE(event) == GST_EVENT_EOS)
	{
		gst_element_post_message(_this->m_recording_pipeline, gst_message_new_application(GST_OBJECT_CAST(_this->m_recording_pipeline), gst_structure_new_empty("source-ended")));
		return GST_PAD_PROBE_DROP;
	}
	return GST_PAD_PROBE_OK;
}

GstPadProbeReturn eServiceMP3Record::handleRecordProbe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
	eServiceMP3Record *_this = (eServiceMP3Record*)user_data;
	GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
	if (buffer)
	{
		g_atomic_int_set(&_this->m_last_data_ms, (gint)(g_get_monotonic_time() / 1000));
		_this->m_restart_failures = 0;
		GstMapInfo map;
		if (gst_buffer_map(buffer, &map, GST_MAP_READ))
		{
			_this->processApScData(map.data, map.size);
			gst_buffer_unmap(buffer, &map);
		}
			/* playback plays this recording's stream, see eSharedStream */
		if (_this->m_stream && gst_buffer_map(buffer, &map, GST_MAP_READ))
		{
			_this->m_stream->feed(map.data, map.size);
			gst_buffer_unmap(buffer, &map);
		}
	}
	return GST_PAD_PROBE_OK;  /* never drop/modify - this is observation only */
}

void eServiceMP3Record::findVideoPid()
{
	unsigned int npkts = m_apsc_buf.size() / 188;
	const unsigned char *buf = &m_apsc_buf[0];

	if (!m_apsc_sync_checked)
	{
		/* Cheap early-out: eServiceMP3Record's pipeline can also pass
		 * through non-TS containers unchanged (see doPrepare()'s uridecodebin
		 * "caps" whitelist - mp4/mkv/flv/asf sources end up written as-is,
		 * still under a .ts filename, see getFilenameExtension()). Without
		 * this, a non-TS recording would just spin this function over every
		 * incoming buffer for its entire duration, never finding a PAT, with
		 * nothing in the log to say why .ap/.sc never showed up. Checking a
		 * few consecutive 188-byte-aligned sync bytes up front is enough to
		 * rule out a lone coincidental 0x47 without waiting for a real
		 * PAT/PMT. */
		const unsigned int SYNC_CHECK_PACKETS = 3;
		if (npkts < SYNC_CHECK_PACKETS)
			return;
		m_apsc_sync_checked = true;
		for (unsigned int i = 0; i < SYNC_CHECK_PACKETS; ++i)
		{
			if (buf[i * 188] != 0x47)
			{
				eDebug("[eServiceMP3Record] findVideoPid: stream does not look like MPEG-TS; disabling AP/SC");
				m_apsc_disabled = true;
				return;
			}
		}
	}

	for (unsigned int idx = m_apsc_next_pkt; idx < npkts; ++idx)
	{
		const unsigned char *pkt = buf + idx * 188;
		if (pkt[0] != 0x47)
			continue;
		int pid = ((pkt[1] & 0x1F) << 8) | pkt[2];
		if (pid == 0 && m_apsc_pmt_pid < 0)
		{
			int result = parsePatPacket(pkt);
			if (result == PARSE_RETRY)
				continue;
			if (result == PARSE_NONE)
			{
				eDebug("[eServiceMP3Record] findVideoPid: PAT has no program; disabling AP/SC");
				m_apsc_disabled = true;
				return;
			}
			m_apsc_pmt_pid = result;
		}
		else if (m_apsc_pmt_pid >= 0 && pid == m_apsc_pmt_pid)
		{
			int streamtype = eDVBVideo::UNKNOWN;
			int result = parsePmtPacket(pkt, streamtype);
			if (result == PARSE_RETRY)
				continue;
			if (result == PARSE_NONE)
			{
				eDebug("[eServiceMP3Record] findVideoPid: no supported video stream in PMT; disabling AP/SC");
				m_apsc_disabled = true;
				return;
			}
			int pidtype;
			switch (streamtype)
			{
				case STREAM_TYPE_MPEG2: pidtype = eDVBVideo::MPEG2; break;
				case STREAM_TYPE_H264: pidtype = eDVBVideo::MPEG4_H264; break;
				case STREAM_TYPE_H265: pidtype = eDVBVideo::H265_HEVC; break;
				default: pidtype = eDVBVideo::UNKNOWN; break;  /* shouldn't happen, parsePmtPacket only returns these three */
			}
			eDebug("[eServiceMP3Record] findVideoPid: locked video pid=%#x stream_type=%#x", result, streamtype);
			m_apsc_video_pid_found = true;
			m_ts_parser->setPid(result, iDVBTSRecorder::video_pid, pidtype);
			m_ts_parser->startSave(m_filename);
			/* Catch up on everything buffered so far in one shot, so nothing
			 * received before the PID was found is lost. */
			m_ts_parser->parseData(m_apsc_base_pos, &m_apsc_buf[0], m_apsc_buf.size());
			std::vector<unsigned char>().swap(m_apsc_buf);  /* no longer needed, see header comment */
			return;
		}
	}
	m_apsc_next_pkt = npkts;

	/* Bound memory while still searching: without this, a stream whose
	 * PAT/PMT never resolves (or never repeats) would grow m_apsc_buf for the
	 * entire recording. */
	off_t drop = (off_t)m_apsc_next_pkt * 188;
	if (drop >= 4096)
	{
		m_apsc_buf.erase(m_apsc_buf.begin(), m_apsc_buf.begin() + drop);
		m_apsc_base_pos += drop;
		m_apsc_next_pkt = 0;
	}
}

void eServiceMP3Record::processApScData(const unsigned char *data, unsigned int len)
{
	if (m_apsc_disabled || len == 0)
	{
		m_record_offset += len;
		return;
	}
	if (m_apsc_video_pid_found)
	{
		/* Fast path: eMPEGStreamParserTS does its own internal partial-packet
		 * buffering, so once locked onto a PID there's no need to keep our
		 * own m_apsc_buf around - see the header comment. */
		m_ts_parser->parseData(m_record_offset, data, len);
	}
	else
	{
		m_apsc_buf.insert(m_apsc_buf.end(), data, data + len);
		findVideoPid();
	}
	m_record_offset += len;
}

RESULT eServiceMP3Record::frontendInfo(ePtr<iFrontendInformation> &ptr)
{
	ptr = 0;
	return -1;
}

RESULT eServiceMP3Record::connectEvent(const sigc::slot<void(iRecordableService*,int)> &event, ePtr<eConnection> &connection)
{
	connection = new eConnection((iRecordableService*)this, m_event.connect(event));
	return 0;
}

RESULT eServiceMP3Record::stream(ePtr<iStreamableService> &ptr)
{
	ptr = 0;
	return -1;
}

RESULT eServiceMP3Record::subServices(ePtr<iSubserviceList> &ptr)
{
	ptr = 0;
	return -1;
}
