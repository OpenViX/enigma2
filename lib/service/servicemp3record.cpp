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
#include <cstdio>
#include <cstring>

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

/* ---- ClearKey recordings: decrypted, remuxed to MPEG-TS ----
 * What uridecodebin hands out once the streams are demuxed and decrypted (it stops at these caps, nothing is decoded),
 * and the parser of each in front of mpegtsmux (it wants H.264/H.265 as byte-stream, the parsers convert). */
const char *const DECRYPT_CAPS =
	"video/x-h264;video/x-h265;video/mpeg, mpegversion=(int){1,2};audio/mpeg;audio/x-ac3;audio/x-eac3;audio/x-dts;"
	"text/x-raw;text/x-pango-markup;application/x-subtitle-vtt;application/ttml+xml;subpicture/x-dvb";

const char *recordParserFor(GstCaps *caps)
{
	if (!caps || gst_caps_is_empty(caps))
		return NULL;
	const GstStructure *st = gst_caps_get_structure(caps, 0);
	const char *name = gst_structure_get_name(st);
	if (!strcmp(name, "video/x-h264"))
		return "h264parse";
	if (!strcmp(name, "video/x-h265"))
		return "h265parse";
	if (!strcmp(name, "video/mpeg"))
		return "mpegvideoparse";
	if (!strcmp(name, "audio/mpeg"))
	{
		int version = 1;
		gst_structure_get_int(st, "mpegversion", &version);
		return version == 1 ? "mpegaudioparse" : "aacparse";
	}
	if (!strcmp(name, "audio/x-ac3") || !strcmp(name, "audio/x-eac3"))
		return "ac3parse";
	if (!strcmp(name, "audio/x-dts"))
		return "dcaparse";
	return NULL; /* subtitles and anything else: not recorded */
}

/* The muxer and its way to the file sink (the queue gives the disk its own thread, as without keys). The mux src pad
 * is where the recorded bytes are seen. NULL if an element is missing. */
GstElement *buildDecryptMux(GstElement *pipeline, GstElement *sink, GstPad **mux_src)
{
	GstElement *mux = gst_element_factory_make("mpegtsmux", "recmux");
	GstElement *queue = gst_element_factory_make("queue", "recmuxqueue");
	*mux_src = NULL;
	if (!mux || !queue)
	{
		if (mux)
			gst_object_unref(mux);
		if (queue)
			gst_object_unref(queue);
		return NULL;
	}
	g_object_set(G_OBJECT(queue), "max-size-buffers", 0, "max-size-time", (guint64)0, "max-size-bytes", (guint)(64 * 1024 * 1024), NULL);
	gst_bin_add_many(GST_BIN(pipeline), mux, queue, NULL);
	if (!gst_element_link_many(mux, queue, sink, NULL))
		return NULL;
	*mux_src = gst_element_get_static_pad(mux, "src");
	gst_object_unref(*mux_src); /* the pad lives as long as the muxer, which the pipeline owns */
	return mux;
}

/* mpegtsmux has no E-AC-3 (not even upstream): it gets it as AC-3, the frames are left as they are, and the AC-3
 * descriptor its PMT has for that pid is turned into the E-AC-3 one by fixEac3Pmt() - the same length, so only the tag
 * and the CRC change. Without it a box would decode DD+ as AC-3, i.e. not at all. */
GstPadProbeReturn eac3AsAc3Probe(GstPad *pad, GstPadProbeInfo *info, gpointer)
{
	if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM)
	{
			/* the muxer would say no to E-AC-3, and the parser and the queue in front pass that up to the demuxer */
		GstQuery *query = GST_PAD_PROBE_INFO_QUERY(info);
		if (GST_QUERY_TYPE(query) == GST_QUERY_ACCEPT_CAPS)
		{
			gst_query_set_accept_caps_result(query, TRUE);
			return GST_PAD_PROBE_HANDLED;
		}
		if (GST_QUERY_TYPE(query) == GST_QUERY_CAPS)
		{
			GstCaps *filter = NULL, *caps = gst_caps_from_string("audio/x-eac3, framed=(boolean)true; audio/x-ac3, framed=(boolean)true");
			gst_query_parse_caps(query, &filter);
			if (filter)
			{
				GstCaps *res = gst_caps_intersect_full(filter, caps, GST_CAPS_INTERSECT_FIRST);
				gst_caps_unref(caps);
				caps = res;
			}
			gst_query_set_caps_result(query, caps);
			gst_caps_unref(caps);
			return GST_PAD_PROBE_HANDLED;
		}
		return GST_PAD_PROBE_OK;
	}
	GstEvent *event = GST_PAD_PROBE_INFO_EVENT(info);
	if (!event || GST_EVENT_TYPE(event) != GST_EVENT_CAPS)
		return GST_PAD_PROBE_OK;
	GstCaps *caps = NULL;
	gst_event_parse_caps(event, &caps);
	if (!caps || gst_caps_is_empty(caps) || !gst_structure_has_name(gst_caps_get_structure(caps, 0), "audio/x-eac3"))
		return GST_PAD_PROBE_OK;
	GstCaps *ac3 = gst_caps_copy(caps);
	GstStructure *st = gst_caps_get_structure(ac3, 0);
	gst_structure_set_name(st, "audio/x-ac3");
	gst_structure_remove_field(st, "alignment");
	gst_structure_set(st, "framed", G_TYPE_BOOLEAN, TRUE, NULL);
	GST_PAD_PROBE_INFO_DATA(info) = gst_event_new_caps(ac3);
	gst_caps_unref(ac3);
	gst_event_unref(event);
	return GST_PAD_PROBE_OK;
}

guint32 mpegCrc32(const unsigned char *data, size_t len)
{
	guint32 crc = 0xffffffff;
	for (size_t i = 0; i < len; ++i)
	{
		crc ^= (guint32)data[i] << 24;
		for (int b = 0; b < 8; ++b)
			crc = (crc & 0x80000000) ? (crc << 1) ^ 0x04c11db7 : crc << 1;
	}
	return crc;
}

/* In the TS packets of buf: a PMT section that starts in its packet and ends there (mpegtsmux: a handful of streams),
 * the entries of the pids in eac3 from AC-3 to E-AC-3: stream type 0x81 to 0x06, AC-3 descriptor (0x6a) to the E-AC-3
 * one (0x7a), registration "AC-3" to "EAC3". True if changed; without write nothing is changed, true if it would be. */
bool fixEac3Pmt(unsigned char *data, size_t size, const std::vector<int> &eac3, bool write)
{
	bool changed = false;
	for (size_t off = 0; off + 188 <= size; off += 188)
	{
		unsigned char *p = data + off;
		if (p[0] != 0x47 || !(p[1] & 0x40) || !(p[3] & 0x10))
			continue;
		size_t pos = 4;
		if (p[3] & 0x20)
			pos += 1 + p[4];
		if (pos >= 188)
			continue;
		pos += 1 + p[pos]; /* pointer field */
		if (pos + 12 > 188 || p[pos] != 0x02)
			continue;
		unsigned char *sec = p + pos;
		size_t seclen = ((sec[1] & 0x0f) << 8) | sec[2];
		if (pos + 3 + seclen > 188 || seclen < 13)
			continue;
		size_t end = 3 + seclen - 4; /* the CRC */
		size_t i = 12 + (((sec[10] & 0x0f) << 8) | sec[11]);
		bool section_changed = false;
		while (i + 5 <= end)
		{
			int pid = ((sec[i + 1] & 0x1f) << 8) | sec[i + 2];
			size_t esl = ((sec[i + 3] & 0x0f) << 8) | sec[i + 4];
			bool is_eac3 = false;
			for (size_t k = 0; k < eac3.size(); ++k)
				is_eac3 |= eac3[k] == pid;
			if (is_eac3 && sec[i] == 0x81)
			{
					/* the ATSC AC-3 stream type: private data, as DVB has E-AC-3 */
				if (!write)
					return true;
				sec[i] = 0x06;
				section_changed = true;
			}
			for (size_t d = i + 5; is_eac3 && d + 2 <= i + 5 + esl && d + 2 <= end; d += 2 + sec[d + 1])
			{
				if (sec[d] == 0x6a)
				{
					if (!write)
						return true;
					sec[d] = 0x7a;
					section_changed = true;
				}
				else if (sec[d] == 0x05 && sec[d + 1] >= 4 && !memcmp(sec + d + 2, "AC-3", 4))
				{
						/* the registration descriptor: "EAC3" */
					if (!write)
						return true;
					memcpy(sec + d + 2, "EAC3", 4);
					section_changed = true;
				}
			}
			i += 5 + esl;
		}
		if (section_changed)
		{
			guint32 crc = mpegCrc32(sec, end);
			sec[end] = crc >> 24;
			sec[end + 1] = crc >> 16;
			sec[end + 2] = crc >> 8;
			sec[end + 3] = crc;
			changed = true;
		}
	}
	return changed;
}

/* fixEac3Pmt() on a buffer, which must be writable with write */
bool fixEac3PmtIn(GstBuffer *buffer, const std::vector<int> &eac3, bool write)
{
	GstMapInfo map;
	bool changed = false;
	if (gst_buffer_map(buffer, &map, write ? GST_MAP_WRITE : GST_MAP_READ))
	{
		changed = fixEac3Pmt(map.data, map.size, eac3, write);
		gst_buffer_unmap(buffer, &map);
	}
	return changed;
}

/* A demuxed (and decrypted) stream of uridecodebin: to the branch of its kind that has no source pad (after a source
 * restart), else to a new queue + parser on a new pad of the muxer. A stream that is not recorded goes to a fakesink,
 * so that the demuxer is not stopped by a pad that is not linked. E-AC-3 goes to the muxer as AC-3 and its pid to eac3_pids
 * (see eac3AsAc3Probe()). With the branch lock held. */
void linkDecryptPad(GstElement *pipeline, GstElement *mux, std::vector<eMP3RecBranch> &branches, std::vector<int> &eac3_pids,
	GstPad *pad, GstPadProbeCallback eos_probe, gpointer data)
{
	GstCaps *caps = gst_pad_get_current_caps(pad);
	if (!caps)
		caps = gst_pad_query_caps(pad, NULL);
	gchar *capsstr = caps ? gst_caps_to_string(caps) : g_strdup("(none)");
	const char *parser = recordParserFor(caps);
	bool eac3 = caps && !gst_caps_is_empty(caps) && gst_structure_has_name(gst_caps_get_structure(caps, 0), "audio/x-eac3");
	if (caps)
		gst_caps_unref(caps);

	if (parser)
	{
		for (size_t i = 0; i < branches.size(); ++i)
		{
			if (branches[i].parser != parser || branches[i].eac3 != eac3)
				continue;
			GstPad *sinkpad = gst_element_get_static_pad(branches[i].queue, "sink");
			bool done = !gst_pad_is_linked(sinkpad) && gst_pad_link(pad, sinkpad) == GST_PAD_LINK_OK;
			gst_object_unref(sinkpad);
			if (done)
			{
				eDebug("[eServiceMP3Record] decrypted %s relinked to stream %u, recording goes on", capsstr, (unsigned)i);
				g_free(capsstr);
				return;
			}
		}
		GstElement *queue = gst_element_factory_make("queue", NULL);
		GstElement *parse = gst_element_factory_make(parser, NULL);
		if (queue && parse)
		{
			g_object_set(G_OBJECT(queue), "max-size-buffers", 0, "max-size-time", (guint64)0, "max-size-bytes", (guint)(16 * 1024 * 1024), NULL);
			gst_bin_add_many(GST_BIN(pipeline), queue, parse, NULL);
			GstPad *parse_src = gst_element_get_static_pad(parse, "src");
			if (eac3)
				gst_pad_add_probe(parse_src, (GstPadProbeType)(GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM | GST_PAD_PROBE_TYPE_QUERY_DOWNSTREAM), eac3AsAc3Probe, NULL, NULL);
			bool ok = gst_element_link(queue, parse) && gst_element_link(parse, mux);
			if (ok && eac3)
			{
					/* the muxer names its pads after their pid */
				GstPad *muxpad = gst_pad_get_peer(parse_src);
				int pid = -1;
				if (muxpad && sscanf(GST_PAD_NAME(muxpad), "sink_%d", &pid) == 1)
					eac3_pids.push_back(pid);
				if (muxpad)
					gst_object_unref(muxpad);
			}
			gst_object_unref(parse_src);
			if (ok)
			{
				gst_element_sync_state_with_parent(parse);
				gst_element_sync_state_with_parent(queue);
				GstPad *sinkpad = gst_element_get_static_pad(queue, "sink");
				eMP3RecBranch b;
				b.queue = queue;
				b.parser = parser;
				b.eac3 = eac3;
				b.vres = 0;
				b.eos_probe = gst_pad_add_probe(sinkpad, GST_PAD_PROBE_TYPE_EVENT_DOWNSTREAM, eos_probe, data, NULL);
				bool linked = gst_pad_link(pad, sinkpad) == GST_PAD_LINK_OK;
				gst_object_unref(sinkpad);
				branches.push_back(b);
				eDebug("[eServiceMP3Record] decrypted %s -> %s -> mpegtsmux%s%s", capsstr, parser, eac3 ? " as AC-3, PMT E-AC-3" : "", linked ? "" : ": cannot link the pad");
				g_free(capsstr);
				return;
			}
			eDebug("[eServiceMP3Record] cannot link %s for %s", parser, capsstr);
			gst_element_set_state(parse, GST_STATE_NULL);
			gst_element_set_state(queue, GST_STATE_NULL);
			gst_bin_remove_many(GST_BIN(pipeline), queue, parse, NULL);
		}
		else
		{
			eDebug("[eServiceMP3Record] no %s for %s", parser, capsstr);
			if (queue)
				gst_object_unref(queue);
			if (parse)
				gst_object_unref(parse);
		}
	}
	GstElement *fake = gst_element_factory_make("fakesink", NULL);
	if (fake)
	{
		g_object_set(G_OBJECT(fake), "sync", FALSE, "async", FALSE, NULL);
		gst_bin_add(GST_BIN(pipeline), fake);
		gst_element_sync_state_with_parent(fake);
		GstPad *sinkpad = gst_element_get_static_pad(fake, "sink");
		gst_pad_link(pad, sinkpad);
		gst_object_unref(sinkpad);
	}
	eDebug("[eServiceMP3Record] %s not recorded", capsstr);
	g_free(capsstr);
}

/* the width*height a pad's caps carry, 0 if none/unknown */
int padResolution(GstPad *pad)
{
	GstCaps *caps = gst_pad_get_current_caps(pad);
	if (!caps)
		caps = gst_pad_query_caps(pad, NULL);
	int w = 0, h = 0;
	if (caps && !gst_caps_is_empty(caps))
	{
		const GstStructure *st = gst_caps_get_structure(caps, 0);
		gst_structure_get_int(st, "width", &w);
		gst_structure_get_int(st, "height", &h);
	}
	if (caps)
		gst_caps_unref(caps);
	return w * h;
}

bool padIsVideo(GstPad *pad)
{
	GstCaps *caps = gst_pad_get_current_caps(pad);
	if (!caps)
		caps = gst_pad_query_caps(pad, NULL);
	bool v = caps && !gst_caps_is_empty(caps) && g_str_has_prefix(gst_structure_get_name(gst_caps_get_structure(caps, 0)), "video/");
	if (caps)
		gst_caps_unref(caps);
	return v;
}

	/* a video stream we are not recording: to a fakesink, so its demuxer is not stalled by an unlinked pad */
void fakesinkPad(GstElement *pipeline, GstPad *pad)
{
	GstElement *fake = gst_element_factory_make("fakesink", NULL);
	if (!fake)
		return;
	g_object_set(G_OBJECT(fake), "sync", FALSE, "async", FALSE, NULL);
	gst_bin_add(GST_BIN(pipeline), fake);
	gst_element_sync_state_with_parent(fake);
	GstPad *sinkpad = gst_element_get_static_pad(fake, "sink");
	gst_pad_link(pad, sinkpad);
	gst_object_unref(sinkpad);
}

	/* holds a video pad blocked (the probe stays installed) until selectBestVideo() links or drops it */
GstPadProbeReturn videoHoldProbe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
	return GST_PAD_PROBE_OK;
}

}  // namespace

eServiceMP3Record::eServiceMP3Record(const eServiceReference &ref):
	m_ref(ref),
	m_pump(eApp, 1, "servicemp3record")
{
	m_path = m_ref.path;
	if (takeClearkeys(m_path, m_clearkeys))
		eDebug("[eServiceMP3Record] ClearKey keys in the path: the streams are decrypted and remuxed to MPEG-TS");
	m_mux = NULL;
	m_pmt_probe_id = 0;
	m_video_chosen = false;
	g_mutex_init(&m_branch_lock);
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

	g_mutex_clear(&m_branch_lock);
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
			/* with keys the pads come after the demuxer and cencdec, well after the start */
		if (m_mux)
			g_signal_handlers_disconnect_by_func(m_source, (gpointer)handlePadAdded, this);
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
	g_signal_handlers_disconnect_by_func(m_recording_pipeline, (gpointer)handleDeepElementAdded, this);
	if (m_source)
		g_signal_handlers_disconnect_by_func(m_source, (gpointer)handleNoMorePads, this);
	if (m_mux)
	{
		g_mutex_lock(&m_branch_lock);
		for (size_t i = 0; i < m_pending_video.size(); ++i)
			gst_pad_remove_probe(m_pending_video[i], m_pending_block[i]);
		m_pending_video.clear();
		m_pending_block.clear();
		g_mutex_unlock(&m_branch_lock);
		if (m_pmt_probe_id)
		{
			GstPad *mux_src = gst_element_get_static_pad(m_mux, "src");
			gst_pad_remove_probe(mux_src, m_pmt_probe_id);
			gst_object_unref(mux_src);
			m_pmt_probe_id = 0;
		}
		g_mutex_lock(&m_branch_lock);
		for (size_t i = 0; i < m_branches.size(); ++i)
		{
			GstPad *sinkpad = gst_element_get_static_pad(m_branches[i].queue, "sink");
			if (sinkpad && m_branches[i].eos_probe)
				gst_pad_remove_probe(sinkpad, m_branches[i].eos_probe);
			if (sinkpad)
				gst_object_unref(sinkpad);
			m_branches[i].eos_probe = 0;
		}
		g_mutex_unlock(&m_branch_lock);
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
		GThread *worker = g_thread_new("mp3recstop", recordStopWorker, new RecordStopWorkerArgs{m_recording_pipeline, watchdog, shared ? m_path : std::string()});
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
		size_t pos = m_path.find('#');
		std::string stream_uri;
		if (pos != std::string::npos && (m_path.compare(0, 4, "http") == 0 || m_path.compare(0, 4, "rtsp") == 0))
		{
			stream_uri = m_path.substr(0, pos);
			m_extra_headers = m_path.substr(pos + 1);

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
			stream_uri = m_path;
		}

		eDebug("[eMP3ServiceRecord] doPrepare uri=%s", stream_uri.c_str());
		m_rec_queue = NULL;
		m_eos_probe_id = 0;
		uri = g_strdup_printf ("%s", stream_uri.c_str());

		m_recording_pipeline = gst_pipeline_new ("recording-pipeline");
		m_source = gst_element_factory_make("uridecodebin", "uridec");
		GstElement* sink = gst_element_factory_make("filesink", "fsink");
		m_mux = NULL;
		m_branches.clear();
		m_eac3_pids.clear();
		m_pmt_probe_id = 0;
		m_video_chosen = false;
		m_pending_video.clear();
		m_pending_block.clear();

		// set uridecodebin properties and notify
		g_object_set(m_source, "uri", uri, NULL);
			/* record the highest representation of an adaptive stream (DASH/HLS), not the lowest: without a bandwidth
			 * hint the demuxer picks the lowest. The same value playback puts on playbin (kbps, "as fast as it gets"). */
		g_object_set(m_source, "connection-speed", (guint64)4495000, NULL);
		if (!m_clearkeys.empty())
		{
				/* demuxed and decrypted streams, remuxed (see linkDecryptPad()) */
			GstCaps *caps = gst_caps_from_string(DECRYPT_CAPS);
			g_object_set(m_source, "caps", caps, NULL);
			gst_caps_unref(caps);
		}
		else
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
			if (!m_clearkeys.empty())
			{
				GstPad *mux_src = NULL;
				m_mux = buildDecryptMux(m_recording_pipeline, sink, &mux_src);
				if (!m_mux)
				{
					eDebug("[eServiceMP3Record] doPrepare cannot record the ClearKey stream: no mpegtsmux");
					gst_object_unref(GST_OBJECT(m_recording_pipeline));
					m_recording_pipeline = 0;
					m_source = 0;
					return -1;
				}
					/* E-AC-3 in the PMT (see eac3AsAc3Probe()), ahead of the probe below, which then sees the right PMT */
				m_pmt_probe_id = gst_pad_add_probe(mux_src, (GstPadProbeType)(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST), handlePmtProbe, this, NULL);
					/* the recorded bytes: .ap/.sc and the shared stream, as from the source pad without keys */
				m_record_probe_pad = mux_src;
				m_record_probe_id = gst_pad_add_probe(mux_src, (GstPadProbeType)(GST_PAD_PROBE_TYPE_BUFFER | GST_PAD_PROBE_TYPE_BUFFER_LIST), handleRecordProbe, this, NULL);
			}
			g_signal_connect(m_recording_pipeline, "deep-element-added", G_CALLBACK(handleDeepElementAdded), this);
				/* keep only the highest video representation, see selectBestVideo() */
			g_signal_connect(m_source, "no-more-pads", G_CALLBACK(handleNoMorePads), this);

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

	bool share = m_path.find("://") != std::string::npos && eConfigManager::getConfigBoolValue("config.recording.iptv_single_connection", false);
	if (share)
	{
			/* playback of this url may just have stopped to leave the connection to us */
		eServiceMP3::waitForHardwareRelease(500);
		m_stream = eSharedStream::create(m_path);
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
		s_stopping_urls.insert(m_path);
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
		/* the old pad goes away with the old connection; with keys the probe is on the muxer, which stays */
	if (!m_mux)
	{
		if (m_record_probe_pad && m_record_probe_id)
		{
			gst_pad_remove_probe(m_record_probe_pad, m_record_probe_id);
			if (m_eos_probe_id)
				gst_pad_remove_probe(m_record_probe_pad, m_eos_probe_id);
		}
		m_record_probe_pad = NULL;
		m_record_probe_id = 0;
		m_eos_probe_id = 0;
	}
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
		watchManifestCookies(source);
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
	if (_this->m_mux)
	{
		g_mutex_lock(&_this->m_branch_lock);
		if (padIsVideo(pad))
		{
			if (_this->m_video_chosen)
			{
					/* a reconnect, or an extra video stream: relink to the chosen video branch (same resolution) if its
					 * pad is free, else drop it - only one video is recorded */
				bool done = false;
				int res = padResolution(pad);
				for (size_t i = 0; i < _this->m_branches.size() && !done; ++i)
				{
					if (_this->m_branches[i].vres <= 0)
						continue;
					GstPad *sinkpad = gst_element_get_static_pad(_this->m_branches[i].queue, "sink");
					if (sinkpad && !gst_pad_is_linked(sinkpad) && (res <= 0 || res == _this->m_branches[i].vres)
						&& gst_pad_link(pad, sinkpad) == GST_PAD_LINK_OK)
					{
						eDebug("[eServiceMP3Record] video relinked, recording goes on");
						done = true;
					}
					if (sinkpad)
						gst_object_unref(sinkpad);
				}
				if (!done)
					fakesinkPad(_this->m_recording_pipeline, pad);
			}
			else
			{
					/* hold it: selectBestVideo() keeps only the highest resolution once all pads are known */
				_this->m_pending_block.push_back(gst_pad_add_probe(pad, GST_PAD_PROBE_TYPE_BLOCK_DOWNSTREAM, videoHoldProbe, _this, NULL));
				_this->m_pending_video.push_back(pad);
			}
		}
		else
			linkDecryptPad(_this->m_recording_pipeline, _this->m_mux, _this->m_branches, _this->m_eac3_pids, pad, handleEventProbe, _this);
		g_mutex_unlock(&_this->m_branch_lock);
		return;
	}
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

	/* as eServiceMP3::handleDeepElementAdded(): User-Agent and cookies of the manifest request for the fragment
	 * sources of the adaptive demuxers (else 403 from CDNs that tie them to the manifest), the keys for cencdec */
void eServiceMP3Record::handleDeepElementAdded(GstBin *bin, GstBin *sub_bin, GstElement *element, gpointer user_data)
{
	eServiceMP3Record *_this = (eServiceMP3Record*)user_data;
	GstElementFactory *factory = gst_element_get_factory(element);
	if (!_this || !factory)
		return;
	setupFragmentSource(_this->m_source, element, _this->m_useragent);
	setupCencdec(element, _this->m_clearkeys, "eServiceMP3Record");
}

GstPadProbeReturn eServiceMP3Record::handlePmtProbe(GstPad *pad, GstPadProbeInfo *info, gpointer user_data)
{
	eServiceMP3Record *_this = (eServiceMP3Record*)user_data;
	if (!_this)
		return GST_PAD_PROBE_OK;
	g_mutex_lock(&_this->m_branch_lock);
	std::vector<int> eac3 = _this->m_eac3_pids;
	g_mutex_unlock(&_this->m_branch_lock);
	if (eac3.empty())
		return GST_PAD_PROBE_OK;
	if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER_LIST)
	{
			/* mpegtsmux pushes lists */
		GstBufferList *list = GST_PAD_PROBE_INFO_BUFFER_LIST(info);
		guint n = list ? gst_buffer_list_length(list) : 0;
		for (guint i = 0; i < n; ++i)
		{
			if (!fixEac3PmtIn(gst_buffer_list_get(list, i), eac3, false))
				continue;
			list = gst_buffer_list_make_writable(list);
			GST_PAD_PROBE_INFO_DATA(info) = list;
			GstBuffer *buffer = gst_buffer_copy_deep(gst_buffer_list_get(list, i));
			fixEac3PmtIn(buffer, eac3, true);
			gst_buffer_list_remove(list, i, 1);
			gst_buffer_list_insert(list, i, buffer);
		}
	}
	else
	{
		GstBuffer *buffer = GST_PAD_PROBE_INFO_BUFFER(info);
		if (buffer && fixEac3PmtIn(buffer, eac3, false))
		{
			buffer = gst_buffer_make_writable(buffer);
			GST_PAD_PROBE_INFO_DATA(info) = buffer;
			fixEac3PmtIn(buffer, eac3, true);
		}
	}
	return GST_PAD_PROBE_OK;
}

	/* with the branch lock held by handleNoMorePads(): of the held video pads keep the highest resolution, the rest
	 * go to a fakesink. One video stream is recorded, the best one, not the first (lowest) the demuxer happens to add. */
void eServiceMP3Record::selectBestVideo()
{
	g_mutex_lock(&m_branch_lock);
	if (!m_video_chosen && !m_pending_video.empty())
	{
		size_t best = 0;
		int bres = -1;
		for (size_t i = 0; i < m_pending_video.size(); ++i)
		{
			int r = padResolution(m_pending_video[i]);
			if (r > bres)
			{
				bres = r;
				best = i;
			}
		}
		size_t nb = m_branches.size();
		linkDecryptPad(m_recording_pipeline, m_mux, m_branches, m_eac3_pids, m_pending_video[best], handleEventProbe, this);
		for (size_t i = nb; i < m_branches.size(); ++i)
			m_branches[i].vres = bres > 0 ? bres : 1;
		gst_pad_remove_probe(m_pending_video[best], m_pending_block[best]);
		for (size_t i = 0; i < m_pending_video.size(); ++i)
			if (i != best)
			{
				gst_pad_remove_probe(m_pending_video[i], m_pending_block[i]);
				fakesinkPad(m_recording_pipeline, m_pending_video[i]);
			}
		eDebug("[eServiceMP3Record] recording the highest video representation (%d px) of %zu offered", bres, m_pending_video.size());
		m_video_chosen = true;
		m_pending_video.clear();
		m_pending_block.clear();
	}
	g_mutex_unlock(&m_branch_lock);
}

void eServiceMP3Record::handleNoMorePads(GstElement *element, gpointer user_data)
{
	eServiceMP3Record *_this = (eServiceMP3Record*)user_data;
	if (_this && _this->m_mux)
		_this->selectBestVideo();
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
	if (GST_PAD_PROBE_INFO_TYPE(info) & GST_PAD_PROBE_TYPE_BUFFER_LIST)
	{
			/* mpegtsmux (ClearKey recordings) pushes lists */
		GstBufferList *list = GST_PAD_PROBE_INFO_BUFFER_LIST(info);
		guint n = list ? gst_buffer_list_length(list) : 0;
		for (guint i = 0; i < n; ++i)
			_this->recordBuffer(gst_buffer_list_get(list, i));
	}
	else
		_this->recordBuffer(GST_PAD_PROBE_INFO_BUFFER(info));
	return GST_PAD_PROBE_OK;  /* never drop/modify - this is observation only */
}

void eServiceMP3Record::recordBuffer(GstBuffer *buffer)
{
	if (buffer)
	{
		g_atomic_int_set(&m_last_data_ms, (gint)(g_get_monotonic_time() / 1000));
		m_restart_failures = 0;
		GstMapInfo map;
		if (gst_buffer_map(buffer, &map, GST_MAP_READ))
		{
			processApScData(map.data, map.size);
			gst_buffer_unmap(buffer, &map);
		}
			/* playback plays this recording's stream, see eSharedStream */
		if (m_stream && gst_buffer_map(buffer, &map, GST_MAP_READ))
		{
			m_stream->feed(map.data, map.size);
			gst_buffer_unmap(buffer, &map);
		}
	}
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
