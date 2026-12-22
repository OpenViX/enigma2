#include <lib/service/serviceext3.h>
#include <lib/base/eerror.h>
#include <lib/base/eenv.h>
#include <lib/base/init.h>
#include <lib/base/init_num.h>
#include <lib/base/nconfig.h>
#include <lib/dvb/db.h>
#include <lib/dvb/epgcache.h>
#include <lib/dvb/metaparser.h>
#include <lib/gdi/gpixmap.h>
#include <lib/service/service.h>

#include <algorithm>
#include <fstream>
#include <sstream>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

#define EXT3_TAG "[eServiceExt3] "

DEFINE_REF(eStaticServiceExt3Info)
DEFINE_REF(eServiceFactoryExt3)
DEFINE_REF(eServiceExt3)
DEFINE_REF(eServiceExt3Record)

namespace {

/* ------------------------------------------------------------------ minimal json (the output of the player) */

struct Json
{
	enum Type { tNull, tNum, tStr, tArr, tObj } type;
	double num;
	std::string str;
	std::vector<Json> arr;
	std::vector<std::pair<std::string, Json> > obj;
	Json(): type(tNull), num(0) {}

	const Json *get(const char *key) const
	{
		for (size_t i = 0; i < obj.size(); ++i)
			if (obj[i].first == key)
				return &obj[i].second;
		return NULL;
	}
	int getInt(const char *key, int def = 0) const
	{
		const Json *j = get(key);
		return (j && j->type == tNum) ? (int)j->num : def;
	}
	double getNum(const char *key, double def = 0) const
	{
		const Json *j = get(key);
		return (j && j->type == tNum) ? j->num : def;
	}
	std::string getStr(const char *key) const
	{
		const Json *j = get(key);
		return (j && j->type == tStr) ? j->str : std::string();
	}
};

struct JsonParser
{
	const char *p, *end;
	bool ok;
	JsonParser(const std::string &s): p(s.data()), end(s.data() + s.size()), ok(true) {}

	void ws() { while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p; }

	std::string parseString()
	{
		std::string r;
		if (p >= end || *p != '"') { ok = false; return r; }
		++p;
		while (p < end && *p != '"')
		{
			if (*p == '\\' && p + 1 < end)
			{
				++p;
				switch (*p)
				{
				case 'n': r += '\n'; break;
				case 't': r += '\t'; break;
				case 'r': r += '\r'; break;
				case 'b': r += '\b'; break;
				case 'f': r += '\f'; break;
				case 'u':
				{
					if (p + 4 < end)
					{
						unsigned cp = strtoul(std::string(p + 1, 4).c_str(), NULL, 16);
						p += 4;
						if (cp < 0x80) r += (char)cp;
						else if (cp < 0x800) { r += (char)(0xC0 | (cp >> 6)); r += (char)(0x80 | (cp & 0x3F)); }
						else { r += (char)(0xE0 | (cp >> 12)); r += (char)(0x80 | ((cp >> 6) & 0x3F)); r += (char)(0x80 | (cp & 0x3F)); }
					}
					break;
				}
				default: r += *p; break;
				}
				++p;
			}
			else
				r += *p++;
		}
		if (p >= end) ok = false; else ++p;
		return r;
	}

	Json parseValue(int depth = 0)
	{
		Json j;
		ws();
		if (p >= end || depth > 16) { ok = false; return j; }
		if (*p == '{')
		{
			j.type = Json::tObj;
			++p; ws();
			while (ok && p < end && *p != '}')
			{
				ws();
				std::string k = parseString();
				ws();
				if (p >= end || *p != ':') { ok = false; break; }
				++p;
				Json v = parseValue(depth + 1);
				j.obj.push_back(std::make_pair(k, v));
				ws();
				if (p < end && *p == ',') ++p;
			}
			if (p < end && *p == '}') ++p; else ok = false;
		}
		else if (*p == '[')
		{
			j.type = Json::tArr;
			++p; ws();
			while (ok && p < end && *p != ']')
			{
				j.arr.push_back(parseValue(depth + 1));
				ws();
				if (p < end && *p == ',') ++p;
			}
			if (p < end && *p == ']') ++p; else ok = false;
		}
		else if (*p == '"')
		{
			j.type = Json::tStr;
			j.str = parseString();
		}
		else if (*p == '-' || (*p >= '0' && *p <= '9'))
		{
			char *e = NULL;
			j.type = Json::tNum;
			j.num = strtod(p, &e);
			if (e == p) { ok = false; ++p; } else p = e;
		}
		else if (!strncmp(p, "true", 4)) { j.type = Json::tNum; j.num = 1; p += 4; }
		else if (!strncmp(p, "false", 5)) { j.type = Json::tNum; j.num = 0; p += 5; }
		else if (!strncmp(p, "null", 4)) { p += 4; }
		else ok = false;
		return j;
	}
};

/* ------------------------------------------------------------------ small helpers */

bool startsWith(const std::string &s, const char *prefix)
{
	return s.compare(0, strlen(prefix), prefix) == 0;
}

bool isHttp(const std::string &p)
{
	return startsWith(p, "http://") || startsWith(p, "https://");
}

std::string lower(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(), ::tolower);
	return s;
}

std::string extensionOf(const std::string &path)
{
	std::string p = path.substr(0, path.find_first_of("?#"));
	size_t slash = p.rfind('/');
	size_t dot = p.rfind('.');
	if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
		return std::string();
	return lower(p.substr(dot + 1));
}

std::string fileDirName(const std::string &p) { size_t s = p.rfind('/'); return s == std::string::npos ? "." : p.substr(0, s); }
std::string fileBaseName(const std::string &p) { size_t s = p.rfind('/'); return s == std::string::npos ? p : p.substr(s + 1); }

/* path of a 5002 reference: the url, an optional "#User-Agent=..&Name=Value" of request headers, "&suburi=" */
void parsePath(const std::string &path, std::string &url, std::string &useragent, std::string &headers)
{
	useragent = "Enigma2 Mediaplayer";
	if (eConfigManager::getConfigBoolValue("config.mediaplayer.useAlternateUserAgent"))
		useragent = eConfigManager::getConfigValue("config.mediaplayer.alternateUserAgent");
	headers.clear();
	size_t pos = path.find("&suburi=");
	std::string p = pos == std::string::npos ? path : path.substr(0, pos);
	pos = p.find('#');
	if (pos == std::string::npos || !isHttp(p))
	{
		url = p;
		return;
	}
	url = p.substr(0, pos);
	std::string extra = p.substr(pos + 1);
	size_t i = 0;
	while (i < extra.size())
	{
		size_t amp = extra.find('&', i);
		std::string item = extra.substr(i, amp == std::string::npos ? std::string::npos : amp - i);
		i = amp == std::string::npos ? extra.size() : amp + 1;
		size_t eq = item.find('=');
		if (eq == std::string::npos || eq == 0)
			continue;
		std::string name = item.substr(0, eq), value = item.substr(eq + 1);
		if (name == "User-Agent")
			useragent = value;
		else
			headers += name + ": " + value + "\r\n"; /* the form ffmpeg and exteplayer3 take */
	}
}

bool validUtf8(const std::string &s)
{
	size_t i = 0, n = s.size();
	while (i < n)
	{
		unsigned char c = s[i];
		int extra = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
		if (extra < 0 || i + extra >= n + (extra == 0 ? 1 : 0))
			return false;
		for (int k = 1; k <= extra; ++k)
			if (((unsigned char)s[i + k] >> 6) != 2)
				return false;
		i += 1 + extra;
	}
	return true;
}

std::string toUtf8(const std::string &s)
{
	if (validUtf8(s))
		return s;
	std::string r;
	for (size_t i = 0; i < s.size(); ++i)
	{
		unsigned char c = s[i];
		if (c < 0x80) r += (char)c;
		else { r += (char)(0xC0 | (c >> 6)); r += (char)(0x80 | (c & 0x3F)); }
	}
	return r;
}

/* drops <i> style tags and {\an8} style override blocks, \N is a line break */
std::string cleanSubtitleText(const std::string &in)
{
	std::string out;
	for (size_t i = 0; i < in.size(); ++i)
	{
		char c = in[i];
		if (c == '<')
		{
			size_t e = in.find('>', i);
			if (e != std::string::npos && e - i < 16) { i = e; continue; }
		}
		else if (c == '{')
		{
			size_t e = in.find('}', i);
			if (e != std::string::npos && in.compare(i, 2, "{\\") == 0) { i = e; continue; }
		}
		else if (c == '\\' && i + 1 < in.size() && (in[i + 1] == 'N' || in[i + 1] == 'n'))
		{
			out += '\n';
			++i;
			continue;
		}
		else if (c == '\r')
			continue;
		out += c;
	}
	while (!out.empty() && (out[out.size() - 1] == '\n' || out[out.size() - 1] == ' '))
		out.erase(out.size() - 1);
	return out;
}

bool parseSrtTime(const std::string &s, int &ms)
{
	int h, m, sec, milli;
	if (sscanf(s.c_str(), " %d:%d:%d%*[,.]%d", &h, &m, &sec, &milli) != 4)
		return false;
	ms = ((h * 60 + m) * 60 + sec) * 1000 + milli;
	return true;
}

/* a url of a source the recorder can open */
bool recordable(const std::string &path)
{
	return path.find("://") != std::string::npos && !startsWith(path, "file://");
}

/* a source that can be read as one byte stream, as the recording hands it to playback (not playlists) */
bool shareable(const std::string &path)
{
	if (!recordable(path) || !eConfigManager::getConfigBoolValue("config.recording.iptv_single_connection", false))
		return false;
	std::string ext = extensionOf(path.substr(0, path.find('#')));
	return ext != "m3u8" && ext != "m3u" && ext != "mpd";
}

void feedCallback(const uint8_t *data, size_t size, void *context)
{
	static_cast<eSharedStream*>(context)->feed(data, size);
}

} // namespace

/* ------------------------------------------------------------------ eExt3Module */

std::shared_ptr<eExt3Module> eExt3Module::load()
{
	static unsigned int counter = 0;
	std::string src = eEnv::resolve("${libdir}/enigma2/libenigma2_ext3player.so");
	char tmp[128];
	snprintf(tmp, sizeof(tmp), "/tmp/.enigma2_ext3_%d_%u.so", (int)getpid(), ++counter);

	/* a file of its own for every load: dlopen() of a path that is loaded already gives the same copy, with the
	 * state of the player the one before left in it */
	void *handle = NULL;
	bool copied = false;
	int in = ::open(src.c_str(), O_RDONLY);
	if (in >= 0)
	{
		int out = ::open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0700);
		if (out >= 0)
		{
			char buf[65536];
			ssize_t n;
			copied = true;
			while ((n = ::read(in, buf, sizeof(buf))) > 0)
			{
				ssize_t off = 0;
				while (off < n)
				{
					ssize_t w = ::write(out, buf + off, n - off);
					if (w < 0)
					{
						if (errno == EINTR)
							continue;
						copied = false;
						break;
					}
					off += w;
				}
				if (!copied)
					break;
			}
			if (n < 0)
				copied = false;
			::close(out);
		}
		::close(in);
	}
	if (copied)
		handle = dlopen(tmp, RTLD_NOW | RTLD_LOCAL);
	if (copied)
		::unlink(tmp);
	if (!handle)
	{
		if (copied)
			eDebug(EXT3_TAG "cannot load the copy of %s: %s", src.c_str(), dlerror());
		/* no place for the copy: the module itself, which then keeps what a playback leaves in it */
		handle = dlopen(src.c_str(), RTLD_NOW | RTLD_LOCAL);
	}
	if (!handle)
	{
		eDebug(EXT3_TAG "cannot load %s: %s", src.c_str(), dlerror());
		return std::shared_ptr<eExt3Module>();
	}
	Ext3PlayerGetApiFn fn = (Ext3PlayerGetApiFn)dlsym(handle, EXT3_API_SYMBOL);
	if (!fn)
	{
		eDebug(EXT3_TAG "%s has no player api", src.c_str());
		dlclose(handle);
		return std::shared_ptr<eExt3Module>();
	}
	std::shared_ptr<eExt3Module> m(new eExt3Module());
	m->m_handle = handle;
	m->m_api = fn();
	return m;
}

eExt3Module::~eExt3Module()
{
	if (m_handle)
		dlclose(m_handle);
}

/* ------------------------------------------------------------------ teardown */

static GMutex g_td_lock;
static GCond g_td_cond;
static int g_td_players = 0; /* playbacks that are still ending */

namespace {

struct TeardownJob
{
	GThread *thread;
	std::shared_ptr<eExt3ThreadState> state;
	std::shared_ptr<eExt3Module> module;
	eExt3Link *link;
	std::shared_ptr<eSharedStream> stream;
	bool player;
};

gpointer teardownThread(gpointer data)
{
	TeardownJob *j = static_cast<TeardownJob*>(data);
	gint64 start = g_get_monotonic_time(), last = start;
	bool warned = false;
	while (!g_atomic_int_get(&j->state->done))
	{
		usleep(20000);
		gint64 now = g_get_monotonic_time();
		if (now - last >= 2000000)
		{
			/* told again: a player that was still opening its source takes the first one only when it has got that far */
			last = now;
			if (j->player)
				j->module->api()->command("q\n");
			else
				g_atomic_int_set(&j->state->stop, 1);
		}
		if (!warned && now - start > 20000000)
		{
			warned = true;
			eDebug(EXT3_TAG "a %s does not end, still waiting for it (its module stays loaded until it does)", j->player ? "playback" : "recording");
		}
	}
	g_thread_join(j->thread);
	usleep(20000); /* the last of the threads of the module itself */
	if (j->player)
	{
		j->module->api()->set_message_callback(NULL, NULL);
		j->module->api()->set_graphic_callback(NULL, NULL);
	}
	delete j->link;
	j->stream.reset();
	j->module.reset(); /* unloads it */
	if (j->player)
	{
		g_mutex_lock(&g_td_lock);
		--g_td_players;
		g_cond_broadcast(&g_td_cond);
		g_mutex_unlock(&g_td_lock);
	}
	delete j;
	return NULL;
}

}

void eExt3Teardown(GThread *thread, std::shared_ptr<eExt3ThreadState> state, std::shared_ptr<eExt3Module> module,
	eExt3Link *link, std::shared_ptr<eSharedStream> stream, bool player)
{
	TeardownJob *j = new TeardownJob();
	j->thread = thread;
	j->state = state;
	j->module = module;
	j->link = link;
	j->stream = stream;
	j->player = player;
	if (player)
	{
		g_mutex_lock(&g_td_lock);
		++g_td_players;
		g_cond_broadcast(&g_td_cond); /* a player waiting for the others to end, that is stopped itself, stops waiting */
		g_mutex_unlock(&g_td_lock);
	}
	GThread *t = g_thread_new("ext3teardown", teardownThread, j);
	g_thread_unref(t);
}

/* ------------------------------------------------------------------ factory */

eServiceFactoryExt3::eServiceFactoryExt3()
{
	ePtr<eServiceCenter> sc;
	eServiceCenter::getPrivInstance(sc);
	if (sc)
	{
		std::list<std::string> extensions; /* 5002 is only ever used by reference type */
		sc->addServiceFactory(eServiceFactoryExt3::id, this, extensions);
	}
	m_service_info = new eStaticServiceExt3Info();
}

eServiceFactoryExt3::~eServiceFactoryExt3()
{
	ePtr<eServiceCenter> sc;
	eServiceCenter::getPrivInstance(sc);
	if (sc)
		sc->removeServiceFactory(eServiceFactoryExt3::id);
}

RESULT eServiceFactoryExt3::play(const eServiceReference &ref, ePtr<iPlayableService> &ptr)
{
	ptr = new eServiceExt3(ref);
	return 0;
}

RESULT eServiceFactoryExt3::record(const eServiceReference &ref, ePtr<iRecordableService> &ptr)
{
	if (recordable(ref.path))
	{
		ptr = new eServiceExt3Record(ref);
		return 0;
	}
	ptr = 0;
	return -1;
}

RESULT eServiceFactoryExt3::info(const eServiceReference &, ePtr<iStaticServiceInformation> &ptr)
{
	ptr = m_service_info;
	return 0;
}

RESULT eStaticServiceExt3Info::getName(const eServiceReference &ref, std::string &name)
{
	if (!ref.name.empty())
	{
		name = ref.name;
		return 0;
	}
	std::string p = ref.path.substr(0, ref.path.find_first_of("#"));
	name = fileBaseName(p);
	return 0;
}

long long eStaticServiceExt3Info::getFileSize(const eServiceReference &ref)
{
	struct stat st;
	if (!isHttp(ref.path) && !stat(ref.path.c_str(), &st))
		return st.st_size;
	return 0;
}

eAutoInitPtr<eServiceFactoryExt3> init_eServiceFactoryExt3(eAutoInitNumbers::service + 1, "eServiceFactoryExt3");

/* ------------------------------------------------------------------ eServiceExt3 */

namespace {

/* what the thread of a playback needs, alive until it is done */
struct PlayerThreadArgs
{
	const Ext3PlayerApi *api;
	std::vector<std::string> args;
	eExt3Link *link;
	std::shared_ptr<eExt3ThreadState> state;
};

}

eServiceExt3::eServiceExt3(const eServiceReference &ref)
	: m_ref(ref), m_pump(eApp, 1, "ext3player"), m_link(NULL), m_thread(NULL), m_state(new eExt3ThreadState()),
	  m_started(false), m_playing(false), m_paused(false), m_stopped(false), m_eof_sent(false),
	  m_width(-1), m_height(-1), m_framerate(-1), m_progressive(-1), m_length_ms(0), m_pos_ms(0), m_pos_stamp_us(0), m_pos_valid(false), m_tick(0),
	  m_audio_current_id(-1), m_stored_audio(-1), m_audio_restored(false), m_subs_ready(false), m_sub_current(-1), m_sub_cached(-1), m_subtitle_widget(NULL), m_text_shown_start(-1)
{
	size_t pos = ref.path.find("&suburi=");
	if (pos != std::string::npos)
		m_suburi = ref.path.substr(pos + 8);
	parsePath(ref.path, m_url, m_useragent, m_headers);

	/* the tracks chosen for this stream the last time, kept with the other iptv services (as eServiceMP3 does) */
	{
		std::string sref = ref.toString();
		std::vector<eIPTVDBItem> &iptv = eDVBDB::getInstance()->iptv_services;
		for (std::vector<eIPTVDBItem>::iterator it = iptv.begin(); it != iptv.end(); ++it)
			if (!it->s_ref.empty() && sref.find(it->s_ref) != std::string::npos)
			{
				m_stored_audio = it->ampeg_pid;
				m_sub_cached = it->subtitle_pid;
				eDebug(EXT3_TAG "remembered tracks of this service: audio %d, subtitle %d", m_stored_audio, m_sub_cached);
				break;
			}
	}

	m_poll_timer = eTimer::create(eApp);
	m_sub_timer = eTimer::create(eApp);
	m_gfx_timer = eTimer::create(eApp);
	m_gfx_hide_timer = eTimer::create(eApp);
	CONNECT(m_poll_timer->timeout, eServiceExt3::poll);
	CONNECT(m_sub_timer->timeout, eServiceExt3::pushTextSubtitles);
	CONNECT(m_gfx_timer->timeout, eServiceExt3::pushGraphicSubtitles);
	CONNECT(m_gfx_hide_timer->timeout, eServiceExt3::clearSubtitles);
	CONNECT(m_pump.recv_msg, eServiceExt3::gotMessage);
}

eServiceExt3::~eServiceExt3()
{
	stop();
}

RESULT eServiceExt3::connectEvent(const sigc::slot<void(iPlayableService*,int)> &event, ePtr<eConnection> &connection)
{
	connection = new eConnection((iPlayableService*)this, m_event.connect(event));
	return 0;
}

/* index of the chosen audio / subtitle track (-1: the first audio track, no subtitles), kept as eServiceMP3 does it */
void eServiceExt3::setCacheEntry(bool isAudio, int index)
{
	if (isAudio && index == 0)
		index = -1;
	std::string sref = m_ref.toString();
	std::vector<eIPTVDBItem> &iptv = eDVBDB::getInstance()->iptv_services;
	for (std::vector<eIPTVDBItem>::iterator it = iptv.begin(); it != iptv.end(); ++it)
		if (!it->s_ref.empty() && sref.find(it->s_ref) != std::string::npos)
		{
			if (isAudio)
				it->ampeg_pid = index;
			else
				it->subtitle_pid = index;
			return;
		}
	if (index >= 0) /* an entry that only holds the defaults is not worth keeping */
	{
		eIPTVDBItem item(recordable(m_url) ? m_ref.toReferenceString() : sref, isAudio ? index : -1, -1, -1, -1, -1, -1, -1, isAudio ? -1 : index, -1);
		iptv.push_back(item);
	}
}

void eServiceExt3::emit(int event)
{
	m_event((iPlayableService*)this, event);
}

RESULT eServiceExt3::start()
{
	if (m_started || m_stopped)
		return -1;
	m_started = true;
	emit(evUpdatedEventInfo);
	emit(evStart);
	findExternalSubtitles();
	rebuildSubtitleList();
	launch();
	return 0;
}

void eServiceExt3::launch()
{
	m_module = eExt3Module::load();
	if (!m_module)
	{
		m_eof_sent = true;
		emit(evEOF);
		return;
	}

	/* the url a recording of it serves on a loopback port: one connection to the provider for both */
	std::string url = m_url;
	bool shared = false;
	if (shareable(m_ref.path))
	{
		std::string s = eSharedStream::urlFor(m_ref.path);
		if (!s.empty())
		{
			url = s;
			shared = true;
			eDebug(EXT3_TAG "%s is being recorded, playing through its connection", m_ref.path.c_str());
		}
	}

	std::vector<std::string> args;
	args.push_back("exteplayer3");
	args.push_back(url);
	if (isHttp(url) && !shared)
	{
		args.push_back("-u");
		args.push_back(m_useragent);
		if (!m_headers.empty())
		{
			args.push_back("-h");
			args.push_back(m_headers);
		}
	}
	if (!m_suburi.empty() && extensionOf(m_suburi) != "srt")
	{
		args.push_back("-x");
		args.push_back(m_suburi);
	}
	/* bitmap subtitles (DVB, PGS) are decoded by the player and come back as bitmaps, the directory only turns them on */
	args.push_back("-G");
	args.push_back("/tmp");
	args.push_back("-W");
	args.push_back("1920");
	args.push_back("-H");
	args.push_back("1080");
	static const struct { const char *key; const char *flag; bool integer; } options[] = {
		{ "config.misc.ext3_aac_swdec", "-a", true },
		{ "config.misc.ext3_ac3_swdec", "-3", false },
		{ "config.misc.ext3_eac3_swdec", "-e", false },
		{ "config.misc.ext3_dts_swdec", "-d", false },
		{ "config.misc.ext3_mp3_swdec", "-m", false },
		{ "config.misc.ext3_wma_swdec", "-w", false },
		{ "config.misc.ext3_downmix", "-s", false },
		{ "config.misc.ext3_lpcm_injection", "-l", false },
		{ "config.misc.ext3_no_pcm_resampling", "-r", false },
	};
	for (size_t i = 0; i < sizeof(options) / sizeof(options[0]); ++i)
	{
		if (options[i].integer)
		{
			int v = eConfigManager::getConfigIntValue(options[i].key, 0);
			if (v > 0)
			{
				args.push_back(options[i].flag);
				args.push_back(std::to_string(v));
			}
		}
		else if (eConfigManager::getConfigBoolValue(options[i].key, false))
			args.push_back(options[i].flag);
	}

	std::string cmdline;
	for (size_t i = 0; i < args.size(); ++i)
		cmdline += (i ? " \"" : "\"") + args[i] + "\"";
	eDebug(EXT3_TAG "starting %s", cmdline.c_str());

	m_link = new eExt3Link(&m_pump);
	m_module->api()->set_message_callback(messageCallback, m_link);
	m_module->api()->set_graphic_callback(graphicCallback, m_link);

	PlayerThreadArgs *ta = new PlayerThreadArgs();
	ta->api = m_module->api();
	ta->args = args;
	ta->link = m_link;
	ta->state = m_state;
	m_thread = g_thread_new("ext3player", playerThread, ta);
	m_poll_timer->start(200, false);
}

gpointer eServiceExt3::playerThread(gpointer data)
{
	PlayerThreadArgs *ta = static_cast<PlayerThreadArgs*>(data);
	/* the playbacks before this one are still letting go of the decoders: wait for them here, not in the main thread */
	g_mutex_lock(&g_td_lock);
	gint64 until = g_get_monotonic_time() + 10000000;
	while (g_td_players > 0 && !g_atomic_int_get(&ta->state->stop))
		if (!g_cond_wait_until(&g_td_cond, &g_td_lock, until))
			break;
	g_mutex_unlock(&g_td_lock);

	int ret = -1;
	if (!g_atomic_int_get(&ta->state->stop)) /* stopped before it began */
	{
		std::vector<char*> argv;
		for (size_t i = 0; i < ta->args.size(); ++i)
			argv.push_back(const_cast<char*>(ta->args[i].c_str()));
		argv.push_back(NULL);
		ret = ta->api->run((int)ta->args.size(), &argv[0]);
	}
	eExt3Msg m;
	m.type = eExt3Msg::msgEnded;
	m.value = ret;
	ta->link->send(m);
	std::shared_ptr<eExt3ThreadState> state = ta->state;
	delete ta;
	g_atomic_int_set(&state->done, 1);
	return NULL;
}

void eServiceExt3::messageCallback(const char *line, size_t len, void *context)
{
	eExt3Link *link = static_cast<eExt3Link*>(context);
	eExt3Msg m;
	m.type = eExt3Msg::msgLine;
	while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
		--len;
	m.text.assign(line, len);
	link->send(m);
}

void eServiceExt3::graphicCallback(uint32_t track, int64_t start_ms, int64_t end_ms, uint32_t count, const Ext3GraphicRect *rects, int32_t window_w, int32_t window_h, void *context)
{
	eExt3Link *link = static_cast<eExt3Link*>(context);
	eExt3Msg m;
	m.type = eExt3Msg::msgGraphic;
	m.track = track;
	m.start_ms = start_ms;
	m.end_ms = end_ms;
	m.window_w = window_w;
	m.window_h = window_h;
	for (uint32_t i = 0; i < count; ++i)
	{
		eExt3Msg::Rect r;
		r.x = rects[i].x;
		r.y = rects[i].y;
		r.w = rects[i].w;
		r.h = rects[i].h;
		r.rgba.assign((const char*)rects[i].rgba, (size_t)rects[i].w * rects[i].h * 4);
		m.rects.push_back(r);
	}
	link->send(m);
}

RESULT eServiceExt3::stop()
{
	if (m_stopped)
		return 0;
	m_stopped = true;
	m_poll_timer->stop();
	m_sub_timer->stop();
	m_gfx_timer->stop();
	m_gfx_hide_timer->stop();
	if (m_subtitle_widget)
		m_subtitle_widget->clearPage();
	m_subtitle_widget = NULL;

	if (m_thread)
	{
		/* not waited for: a thread of its own sees it out (eExt3Teardown), and a playback that starts now waits there */
		g_atomic_int_set(&m_state->stop, 1);
		if (!g_atomic_int_get(&m_state->done))
			m_module->api()->command("q\n");
		m_link->detach();
		eExt3Teardown(m_thread, m_state, m_module, m_link, std::shared_ptr<eSharedStream>(), true);
		m_module.reset();
		m_thread = NULL;
		m_link = NULL;
	}
	return 0;
}

void eServiceExt3::send(const std::string &cmd)
{
	if (m_module && m_thread && !g_atomic_int_get(&m_state->done))
		m_module->api()->command(cmd.c_str());
}

void eServiceExt3::gotMessage(const eExt3Msg &m)
{
	if (m_stopped)
		return;
	switch (m.type)
	{
	case eExt3Msg::msgLine:
		handleLine(m.text);
		break;
	case eExt3Msg::msgGraphic:
	{
		/* only the track that is switched on is decoded, and only while it is on */
		if (!m_subtitle_widget || m_sub_current < 0 || m_sub_current >= (int)m_subs.size())
			break;
		GraphicCue cue;
		cue.start_ms = m.start_ms;
		cue.end_ms = m.end_ms;
		cue.window_w = m.window_w;
		cue.window_h = m.window_h;
		cue.rects = m.rects;
		m_gfx_cues.push_back(cue);
		while (m_gfx_cues.size() > 50)
			m_gfx_cues.pop_front();
		pushGraphicSubtitles();
		break;
	}
	case eExt3Msg::msgEnded:
		eDebug(EXT3_TAG "the player ended (%d)", m.value);
		m_playing = false;
		m_poll_timer->stop();
		if (!m_eof_sent)
		{
			m_eof_sent = true;
			emit(evEOF);
		}
		break;
	}
}

std::string eServiceExt3::cleanCodec(const std::string &e)
{
	if (e.size() > 2 && e[1] == '_' && (e[0] == 'A' || e[0] == 'S' || e[0] == 'V'))
		return e.substr(2);
	return e;
}

void eServiceExt3::handleLine(const std::string &line)
{
	size_t b = line.find('{');
	if (b == std::string::npos)
		return;
	std::string text = line.substr(b);
	JsonParser jp(text);
	Json root = jp.parseValue();
	if (!jp.ok || root.type != Json::tObj || root.obj.empty())
	{
		eDebug(EXT3_TAG "unparsable output: %s", text.c_str());
		return;
	}
	const std::string &key = root.obj[0].first;
	const Json &v = root.obj[0].second;

	if (key == "PLAYBACK_PLAY")
	{
		if (!v.getInt("sts"))
		{
			m_playing = true;
			m_paused = false;
			send("l\nal\nac\nsl\nsc\n");
			emit(evUpdatedInfo);
			emit(evSeekableStatusChanged);
			emit(evGstreamerPlayStarted);
		}
	}
	else if (key == "v_c")
	{
		m_width = v.getInt("w", -1);
		m_height = v.getInt("h", -1);
		m_framerate = v.getInt("f", -1);
		m_progressive = v.getInt("p", -1);
		emit(evVideoSizeChanged);
		emit(evVideoFramerateChanged);
		emit(evVideoProgressiveChanged);
		emit(evUpdatedInfo);
	}
	else if (key == "a_l")
	{
		std::vector<AudioStream> list;
		for (size_t i = 0; i < v.arr.size(); ++i)
		{
			AudioStream a;
			a.id = v.arr[i].getInt("id", -1);
			a.description = cleanCodec(v.arr[i].getStr("e"));
			a.language = v.arr[i].getStr("n");
			list.push_back(a);
		}
		m_audio = list;
		if (!m_audio_restored && !m_audio.empty())
		{
			m_audio_restored = true;
			if (m_stored_audio >= 0 && m_stored_audio < (int)m_audio.size())
			{
				m_audio_current_id = m_audio[m_stored_audio].id;
				send("a" + std::to_string(m_audio_current_id) + "\n");
				eDebug(EXT3_TAG "audio track %d remembered for this service", m_stored_audio);
			}
		}
		emit(evUpdatedInfo);
	}
	else if (key == "a_c" || (key == "a_s" && !v.getInt("sts")))
	{
		m_audio_current_id = v.getInt("id", -1);
		emit(evUpdatedInfo);
	}
	else if (key == "s_l")
	{
		std::vector<SubStream> list;
		for (size_t i = 0; i < v.arr.size(); ++i)
		{
			SubStream s;
			s.id = v.arr[i].getInt("id", -1);
			s.description = cleanCodec(v.arr[i].getStr("e"));
			s.language = v.arr[i].getStr("n");
			list.push_back(s);
		}
		m_player_subs = list;
		m_subs_ready = true;
		rebuildSubtitleList();
		emit(evUpdatedInfo);
	}
	else if (key == "s_a")
	{
		/* a text cue; bitmap cues do not come as json here, they come through the graphic callback */
		if (m_sub_current >= 0 && m_sub_current < (int)m_subs.size() && m_subs[m_sub_current].path.empty() && v.get("t"))
		{
			TextPage p;
			p.start_ms = v.getInt("s");
			p.end_ms = v.getInt("e");
			p.text = cleanSubtitleText(v.getStr("t"));
			int delay = eConfigManager::getConfigIntValue("config.subtitles.pango_subtitles_delay", 0) / 90;
			p.start_ms += delay;
			p.end_ms += delay;
			if (!p.text.empty())
			{
				m_text_pages.insert(std::make_pair(p.end_ms, p));
				while (m_text_pages.size() > 200)
					m_text_pages.erase(m_text_pages.begin());
				m_sub_timer->start(1, true);
			}
		}
	}
	else if (key == "PLAYBACK_LENGTH")
	{
		if (!v.getInt("sts"))
		{
			int ms = (int)(v.getNum("length") * 1000);
			bool changed = (ms > 0) != (m_length_ms > 0);
			m_length_ms = ms;
			if (changed)
				emit(evSeekableStatusChanged);
		}
	}
	else if (key == "J")
	{
		m_pos_ms = v.getInt("ms");
		m_pos_stamp_us = g_get_monotonic_time();
		m_pos_valid = true;
	}
	else if (key == "PLAYBACK_PAUSE")
	{
		if (!v.getInt("sts"))
			m_paused = true;
	}
	else if (key == "PLAYBACK_CONTINUE")
	{
		if (!v.getInt("sts"))
		{
			m_paused = false;
			m_pos_stamp_us = g_get_monotonic_time();
		}
	}
	else if (key == "PLAYBACK_OPEN" || key == "OUTPUT_OPEN")
		eDebug(EXT3_TAG "%s", text.c_str());
	else if (key == "PLAYBACK_STOP" || key == "PLAYBACK_SEEK" || key == "PLAYBACK_SEEK_ABS" || key == "s_c" || key == "s_s" || key == "BR" ||
		key == "EXTENDED" || key == "log" || key == "c_l" || key == "a_m")
	{
	}
}

void eServiceExt3::poll()
{
	++m_tick;
	if (!m_playing)
		return;
	send("j\n");
	if (m_tick % 5 == 0)
	{
		if (m_length_ms <= 0 && m_tick % 25 == 0)
			send("l\n");
		if (m_audio.empty() && m_tick < 100)
			send("al\nac\n");
		if (m_player_subs.empty() && m_tick < 100)
			send("sl\n");
	}
}

/* ---- position, seek, pause */

int eServiceExt3::positionMs()
{
	if (!m_pos_valid)
		return 0;
	int ms = m_pos_ms;
	if (m_playing && !m_paused)
	{
		gint64 d = (g_get_monotonic_time() - m_pos_stamp_us) / 1000;
		ms += (int)std::min<gint64>(std::max<gint64>(d, 0), 1000);
	}
	return ms;
}

RESULT eServiceExt3::getPlayPosition(pts_t &pts)
{
	if (!m_playing || !m_pos_valid)
		return -1;
	pts = (pts_t)positionMs() * 90;
	return 0;
}

RESULT eServiceExt3::getLength(pts_t &pts)
{
	if (!m_playing || m_length_ms <= 0)
		return -1;
	pts = (pts_t)m_length_ms * 90;
	return 0;
}

RESULT eServiceExt3::isCurrentlySeekable()
{
	return (m_playing && m_length_ms > 0) ? 1 : 0;
}

RESULT eServiceExt3::seekTo(pts_t to)
{
	if (!m_playing || m_length_ms <= 0)
		return -1;
	int ms = (int)(to / 90);
	send("gc" + std::to_string(ms / 1000) + "\n");
	m_pos_ms = ms;
	m_pos_stamp_us = g_get_monotonic_time();
	clearSubtitles();
	return 0;
}

RESULT eServiceExt3::seekRelative(int direction, pts_t to)
{
	if (!m_playing || m_length_ms <= 0)
		return -1;
	int sec = (int)(direction * (to / 90000));
	if (!sec)
		return 0;
	send("kc" + std::to_string(sec) + "\n");
	m_pos_ms = std::max(0, positionMs() + sec * 1000);
	m_pos_stamp_us = g_get_monotonic_time();
	clearSubtitles();
	return 0;
}

RESULT eServiceExt3::setTrickmode(int trick) { return -1; }
RESULT eServiceExt3::setSlowMotion(int ratio) { return -1; }
RESULT eServiceExt3::setFastForward(int ratio) { return (ratio == 0 || ratio == 1) ? unpause() : -1; }

RESULT eServiceExt3::pause()
{
	if (!m_playing)
		return -1;
	m_pos_ms = positionMs();
	m_pos_stamp_us = g_get_monotonic_time();
	m_paused = true;
	send("p\n");
	return 0;
}

RESULT eServiceExt3::unpause()
{
	if (!m_playing)
		return -1;
	m_paused = false;
	m_pos_stamp_us = g_get_monotonic_time();
	send("c\n");
	return 0;
}

/* ---- information */

RESULT eServiceExt3::getName(std::string &name)
{
	if (!m_ref.name.empty())
	{
		name = m_ref.name;
		return 0;
	}
	name = fileBaseName(m_url.substr(0, m_url.find('?')));
	return 0;
}

int eServiceExt3::getInfo(int w)
{
	switch (w)
	{
	case sVideoHeight: return m_height;
	case sVideoWidth: return m_width;
	case sFrameRate: return m_framerate;
	case sProgressive: return m_progressive;
	case sAspect:
		if (m_height <= 0 || m_width <= 0)
			return -1;
		return m_width / (float)m_height > 1.37 ? 3 : 1;
	case sTimeCreate:
	case sIsCrypted:
		return 0;
	case sVideoPID: case sAudioPID: case sPCRPID: case sPMTPID: case sTXTPID: case sSID: case sONID: case sTSID: case sNamespace:
		return -1;
	}
	return iServiceInformation::getInfo(w);
}

std::string eServiceExt3::getInfoString(int w)
{
	switch (w)
	{
	case sServiceref: return m_ref.toString();
	case sProvider: return "ffmpeg";
	}
	return iServiceInformation::getInfoString(w);
}

/* ---- audio */

int eServiceExt3::getNumberOfTracks()
{
	return (int)m_audio.size();
}

RESULT eServiceExt3::getTrackInfo(struct iAudioTrackInfo &info, unsigned int n)
{
	if (n >= m_audio.size())
		return -1;
	info.m_description = m_audio[n].description;
	info.m_language = m_audio[n].language;
	info.m_pid = m_audio[n].id;
	info.m_channels = 0;
	return 0;
}

int eServiceExt3::getCurrentTrack()
{
	for (size_t i = 0; i < m_audio.size(); ++i)
		if (m_audio[i].id == m_audio_current_id)
			return (int)i;
	return m_audio.empty() ? -1 : 0;
}

RESULT eServiceExt3::selectTrack(unsigned int i)
{
	if (i >= m_audio.size())
		return -1;
	m_audio_current_id = m_audio[i].id;
	setCacheEntry(true, (int)i);
	send("a" + std::to_string(m_audio[i].id) + "\n");
	return 0;
}

/* ---- subtitles */

void eServiceExt3::findExternalSubtitles()
{
	m_external_subs.clear();
	if (isHttp(m_url))
		return;
	std::string path = startsWith(m_url, "file://") ? m_url.substr(7) : m_url;
	size_t dot = path.rfind('.');
	if (dot != std::string::npos && dot > path.rfind('/'))
	{
		std::string dir = fileDirName(path), base = fileBaseName(path.substr(0, dot));
		DIR *d = opendir(dir.c_str());
		if (d)
		{
			struct dirent *e;
			while ((e = readdir(d)))
			{
				std::string n = e->d_name;
				if (n.size() > base.size() + 4 && n.compare(0, base.size(), base) == 0 && lower(n.substr(n.size() - 4)) == ".srt")
				{
					SubStream s;
					s.path = dir + "/" + n;
					s.language = n.substr(base.size(), n.size() - base.size() - 4);
					if (!s.language.empty() && s.language[0] == '.')
						s.language.erase(0, 1);
					s.description = "SRT";
					m_external_subs.push_back(s);
				}
			}
			closedir(d);
		}
	}
	if (!m_suburi.empty() && extensionOf(m_suburi) == "srt")
	{
		SubStream s;
		s.path = startsWith(m_suburi, "file://") ? m_suburi.substr(7) : m_suburi;
		s.description = "SRT";
		m_external_subs.push_back(s);
	}
	std::sort(m_external_subs.begin(), m_external_subs.end(), [](const SubStream &a, const SubStream &b) { return a.path < b.path; });
}

void eServiceExt3::rebuildSubtitleList()
{
	SubStream current;
	bool had = m_sub_current >= 0 && m_sub_current < (int)m_subs.size();
	if (had)
		current = m_subs[m_sub_current];
	std::vector<SubStream> list = m_player_subs;
	for (size_t i = 0; i < m_external_subs.size(); ++i)
		list.push_back(m_external_subs[i]);
	m_subs = list;
	if (had)
	{
		m_sub_current = -1;
		for (size_t i = 0; i < m_subs.size(); ++i)
			if (m_subs[i].id == current.id && m_subs[i].path == current.path && m_subs[i].language == current.language)
				m_sub_current = (int)i;
	}
}

RESULT eServiceExt3::getSubtitleList(std::vector<SubtitleTrack> &list)
{
	for (size_t i = 0; i < m_subs.size(); ++i)
	{
		bool bitmap = m_subs[i].path.empty() && m_subs[i].description.find("GRAPHIC") == 0;
		SubtitleTrack t = {};
		t.type = bitmap ? 0 : 2;
		t.pid = (int)i + 1;
		t.page_number = bitmap ? 7 : 4; /* the codes eServiceMP3 hands out for dvb / srt */
		t.magazine_number = 0;
		t.language_code = m_subs[i].language;
		list.push_back(t);
	}
	return 0;
}

RESULT eServiceExt3::getCachedSubtitle(SubtitleTrack &track)
{
	/* the remembered index is one of the list of the player, which comes first: wait for it, the list is not final before */
	if (!m_subs_ready || m_sub_cached < 0 || m_sub_cached >= (int)m_subs.size())
		return -1;
	bool bitmap = m_subs[m_sub_cached].path.empty() && m_subs[m_sub_cached].description.find("GRAPHIC") == 0;
	track = SubtitleTrack();
	track.type = bitmap ? 0 : 2;
	track.pid = m_sub_cached + 1;
	track.page_number = bitmap ? 7 : 4;
	track.magazine_number = 0;
	track.language_code = m_subs[m_sub_cached].language;
	return 0;
}

void eServiceExt3::clearSubtitles()
{
	m_text_pages.clear();
	m_gfx_cues.clear();
	m_text_shown_start = -1;
	m_sub_timer->stop();
	m_gfx_timer->stop();
	m_gfx_hide_timer->stop();
	if (m_subtitle_widget)
		m_subtitle_widget->clearPage();
}

RESULT eServiceExt3::enableSubtitles(iSubtitleUser *user, SubtitleTrack &track)
{
	if (track.pid < 1 || track.pid > (int)m_subs.size())
		return -1;
	clearSubtitles();
	m_subtitle_widget = user;
	m_sub_current = track.pid - 1;
	m_sub_cached = m_sub_current;
	setCacheEntry(false, m_sub_current);
	const SubStream &s = m_subs[m_sub_current];
	eDebug(EXT3_TAG "enable subtitle %d: %s %s lang=%s id=%d", m_sub_current, s.description.c_str(), s.path.c_str(), s.language.c_str(), s.id);
	if (!s.path.empty())
	{
		/* an external file: its cues are all loaded and shown by the clock of the player */
		std::ifstream f(s.path.c_str(), std::ios::binary);
		std::stringstream ss;
		ss << f.rdbuf();
		std::string data = toUtf8(ss.str());
		if (data.compare(0, 3, "\xEF\xBB\xBF") == 0)
			data.erase(0, 3);
		int delay = eConfigManager::getConfigIntValue("config.subtitles.pango_subtitles_delay", 0) / 90;
		std::istringstream in(data);
		std::string line;
		while (std::getline(in, line))
		{
			size_t arrow = line.find("-->");
			if (arrow == std::string::npos)
				continue;
			TextPage p;
			if (!parseSrtTime(line.substr(0, arrow), p.start_ms) || !parseSrtTime(line.substr(arrow + 3), p.end_ms))
				continue;
			std::string text;
			while (std::getline(in, line))
			{
				if (!line.empty() && line[line.size() - 1] == '\r')
					line.erase(line.size() - 1);
				if (line.empty())
					break;
				text += (text.empty() ? "" : "\n") + line;
			}
			p.text = cleanSubtitleText(text);
			p.start_ms += delay;
			p.end_ms += delay;
			if (!p.text.empty())
				m_text_pages.insert(std::make_pair(p.end_ms, p));
		}
		eDebug(EXT3_TAG "loaded %d subtitle cues from %s", (int)m_text_pages.size(), s.path.c_str());
		m_sub_timer->start(1, true);
	}
	else
		send("s" + std::to_string(s.id) + "\n");
	return 0;
}

RESULT eServiceExt3::disableSubtitles()
{
	clearSubtitles();
	m_sub_current = -1;
	m_sub_cached = -1;
	setCacheEntry(false, -1);
	m_subtitle_widget = NULL;
	return 0;
}

/* text cues (of the player and of external files), by the position of the player */
void eServiceExt3::pushTextSubtitles()
{
	if (m_sub_current < 0 || !m_subtitle_widget)
		return;
	int clock = positionMs();
	int next = 500;
	for (std::multimap<int, TextPage>::iterator it = m_text_pages.lower_bound(clock); it != m_text_pages.end(); ++it)
	{
		const TextPage &p = it->second;
		int until_start = p.start_ms - clock;
		if (until_start > 20)
		{
			next = std::min(next, until_start);
			break;
		}
		if (!m_paused && m_text_shown_start != p.start_ms)
		{
			ePangoSubtitlePage page;
			page.m_elements.push_back(ePangoSubtitlePageElement(gRGB(0xD0, 0xD0, 0xD0), p.text));
			page.m_show_pts = (pts_t)p.start_ms * 90;
			page.m_timeout = std::max(p.end_ms - clock, 100);
			m_subtitle_widget->setPage(page);
			m_text_shown_start = p.start_ms;
		}
		next = std::min(next, std::max(p.end_ms - clock, 50));
	}
	m_sub_timer->start(next, true);
}

/* bitmap cues: each replaces the one before, shown when the position of the player gets to its start */
void eServiceExt3::pushGraphicSubtitles()
{
	if (!m_subtitle_widget)
		return;
	int clock = positionMs();
	while (!m_gfx_cues.empty())
	{
		const GraphicCue &cue = m_gfx_cues.front();
		int64_t diff = cue.start_ms - clock;
		if (!m_pos_valid || diff <= 20 || diff > 30000)
		{
			showGraphicCue(cue);
			m_gfx_cues.pop_front();
		}
		else
		{
			m_gfx_timer->start((int)diff, true);
			return;
		}
	}
}

void eServiceExt3::showGraphicCue(const GraphicCue &cue)
{
	eDVBSubtitlePage page;
	page.m_show_time = cue.start_ms;
	page.m_display_size = eSize(cue.window_w > 0 ? cue.window_w : 1920, cue.window_h > 0 ? cue.window_h : 1080);
	const int color = eConfigManager::getConfigIntValue("config.subtitles.dvb_subtitles_color", 0);
	const int bcktrans = eConfigManager::getConfigIntValue("config.subtitles.dvb_subtitles_backtrans", -1);
	const bool centered = eConfigManager::getConfigBoolValue("config.subtitles.dvb_subtitles_centered", false);
	for (size_t i = 0; i < cue.rects.size(); ++i)
	{
		const eExt3Msg::Rect &r = cue.rects[i];
		if (r.w <= 0 || r.h <= 0 || r.rgba.size() < (size_t)r.w * r.h * 4)
			continue;
		ePtr<gPixmap> pixmap = new gPixmap(eSize(r.w, r.h), 32);
		if (!pixmap || !pixmap->surface || !pixmap->surface->data)
			continue;
		const uint8_t *src = (const uint8_t*)r.rgba.data();
		for (int y = 0; y < r.h; ++y)
		{
			uint8_t *dst = (uint8_t*)pixmap->surface->data + (size_t)y * pixmap->surface->stride;
			for (int x = 0; x < r.w; ++x, src += 4, dst += 4)
			{
				unsigned int pr = src[0], pg = src[1], pb = src[2], pa = src[3];
				/* the colour and background settings of dvb subtitles, as eDVBSubtitleParser applies them to its palette */
				if (pa > 0 && color)
				{
					unsigned int luma = (299 * pr + 587 * pg + 114 * pb) / 1000;
					if (color == 1) pb = 0; /* yellow */
					else if (color == 2) { pr = pb = 0; pg = luma; } /* green */
					else if (color == 3) pg = 0; /* magenta */
					else if (color == 4) pg = pb; /* cyan, as the parser does it */
				}
				if (bcktrans >= 0 && !(pr || pg || pb))
					pa = 255 - bcktrans; /* the setting is a transparency, 255 is clear */
				/* R G B A to the B G R A of a little endian ARGB surface */
				dst[0] = pb;
				dst[1] = pg;
				dst[2] = pr;
				dst[3] = pa;
			}
		}
		eDVBSubtitleRegion region;
		region.m_pixmap = pixmap;
		region.m_position = ePoint(centered ? (page.m_display_size.width() - r.w) / 2 : r.x, r.y);
		page.m_regions.push_back(region);
	}
	m_subtitle_widget->setPage(page);
	/* a screen that is not replaced is taken away after a while, as the page timeout of DVB says */
	if (!page.m_regions.empty())
		m_gfx_hide_timer->start(10000, true);
	else
		m_gfx_hide_timer->stop();
}

/* ------------------------------------------------------------------ eServiceExt3Record */

eServiceExt3Record::eServiceExt3Record(const eServiceReference &ref)
	: m_ref(ref), m_state(stateIdle), m_error(0), m_simulate(false), m_pump(eApp, 1, "ext3record"),
	  m_link(NULL), m_thread(NULL), m_tstate(new eExt3ThreadState())
{
	parsePath(ref.path, m_url, m_useragent, m_headers);
	CONNECT(m_pump.recv_msg, eServiceExt3Record::gotMessage);
}

eServiceExt3Record::~eServiceExt3Record()
{
	if (m_state > stateIdle)
		stop();
}

RESULT eServiceExt3Record::connectEvent(const sigc::slot<void(iRecordableService*,int)> &event, ePtr<eConnection> &connection)
{
	connection = new eConnection((iRecordableService*)this, m_event.connect(event));
	return 0;
}

RESULT eServiceExt3Record::prepare(const char *filename, time_t begTime, time_t endTime, int eit_event_id, const char *name, const char *descr, const char *tags, bool descramble, bool recordecm, int packetsize)
{
	eDebug(EXT3_TAG "record prepare %s", filename);
	if (m_state != stateIdle)
		return -1;
	m_filename = filename;
	eDVBMetaParser meta;
	meta.m_time_create = begTime;
	meta.m_ref = eServiceReferenceDVB(m_ref.toString());
	meta.m_data_ok = 1;
	if (name)
		meta.m_name = name;
	if (descr)
		meta.m_description = descr;
	if (tags)
		meta.m_tags = tags;
	meta.m_scrambled = recordecm;
	if (meta.updateMeta(m_filename.c_str()))
		return -255;
	std::string fname = m_filename;
	if (fname.size() > 2)
	{
		fname.erase(fname.length() - 2, 2);
		fname += "eit";
		eEPGCache::getInstance()->saveEventToFile(fname.c_str(), m_ref, eit_event_id, begTime, endTime);
	}
	m_state = statePrepared;
	return 0;
}

namespace {

struct RecordThreadArgs
{
	const Ext3PlayerApi *api;
	std::string url, useragent, headers, filename;
	eExt3Link *link;
	std::shared_ptr<eExt3ThreadState> state;
	void *context;
	Ext3RecordCallback cb;
	Ext3RecordFeed feed;
	void *feed_context;
};

}

RESULT eServiceExt3Record::start(bool simulate)
{
	m_simulate = simulate;
	m_event((iRecordableService*)this, evStart);
	if (simulate)
		return 0;
	if (m_state != statePrepared)
		return -1;
	m_module = eExt3Module::load();
	if (!m_module)
	{
		m_error = 1;
		m_event((iRecordableService*)this, evRecordFailed);
		return -1;
	}
	m_link = new eExt3Link(&m_pump);
	if (shareable(m_ref.path))
	{
		/* this recording holds the connection, playback of the same url reads it from a loopback port */
		m_stream = eSharedStream::create(m_ref.path);
		if (m_stream)
			eDebug(EXT3_TAG "recording %s, sharing its connection with playback", m_ref.path.c_str());
	}
	RecordThreadArgs *ta = new RecordThreadArgs();
	ta->api = m_module->api();
	ta->url = m_url;
	ta->useragent = m_useragent;
	ta->headers = m_headers;
	ta->filename = m_filename;
	ta->link = m_link;
	ta->state = m_tstate;
	ta->context = m_link;
	ta->cb = recordCallback;
	ta->feed = m_stream ? feedCallback : NULL;
	ta->feed_context = m_stream.get();
	m_state = stateRecording;
	m_thread = g_thread_new("ext3record", recordThread, ta);
	return 0;
}

gpointer eServiceExt3Record::recordThread(gpointer data)
{
	RecordThreadArgs *ta = static_cast<RecordThreadArgs*>(data);
	int ret = ta->api->record(ta->url.c_str(), ta->useragent.c_str(), ta->headers.c_str(), ta->filename.c_str(), &ta->state->stop, ta->cb, ta->context, ta->feed, ta->feed_context);
	eExt3Msg m;
	m.type = eExt3Msg::msgEnded;
	m.value = ret;
	ta->link->send(m);
	std::shared_ptr<eExt3ThreadState> state = ta->state;
	delete ta;
	g_atomic_int_set(&state->done, 1);
	return NULL;
}

void eServiceExt3Record::recordCallback(int event, int value, void *context)
{
	eExt3Link *link = static_cast<eExt3Link*>(context);
	eExt3Msg m;
	m.type = eExt3Msg::msgRecord;
	m.value = event;
	m.value2 = value;
	link->send(m);
}

void eServiceExt3Record::gotMessage(const eExt3Msg &m)
{
	if (m_state != stateRecording)
		return;
	if (m.type == eExt3Msg::msgRecord)
	{
		switch (m.value)
		{
		case EXT3_REC_RUNNING:
			m_event((iRecordableService*)this, evRecordRunning);
			break;
		case EXT3_REC_RECONNECT:
			eDebug(EXT3_TAG "record: the source is gone, connecting again (%d)", m.value2);
			break;
		case EXT3_REC_FAILED:
			eDebug(EXT3_TAG "record failed (%d)", m.value2);
			m_error = 1;
			m_event((iRecordableService*)this, evRecordFailed);
			break;
		case EXT3_REC_WRITE_ERROR:
			eDebug(EXT3_TAG "record: cannot write the file (%d)", m.value2);
			m_error = 2;
			m_event((iRecordableService*)this, evRecordWriteError);
			break;
		case EXT3_REC_ENDED:
			eDebug(EXT3_TAG "record: the source ended");
			m_event((iRecordableService*)this, evRecordStopped);
			break;
		}
	}
}

RESULT eServiceExt3Record::stop()
{
	if (m_state == stateIdle)
		return -1;
	if (m_stream)
		m_stream->close(); /* playback that used the connection is given its own, the url is free for the next one */
	if (m_thread)
	{
		/* the file is finished by a thread of its own (eExt3Teardown), the main thread does not wait for it */
		g_atomic_int_set(&m_tstate->stop, 1);
		m_link->detach();
		eExt3Teardown(m_thread, m_tstate, m_module, m_link, m_stream, false);
		m_module.reset();
		m_stream.reset();
		m_thread = NULL;
		m_link = NULL;
	}
	if (m_state == stateRecording)
		m_event((iRecordableService*)this, evRecordStopped);
	m_state = stateIdle;
	return 0;
}
