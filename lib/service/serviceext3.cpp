#include <lib/service/serviceext3.h>
#include <lib/base/eerror.h>
#include <lib/base/eenv.h>
#include <lib/base/init.h>
#include <lib/base/init_num.h>
#include <lib/base/nconfig.h>
#include <lib/base/cfile.h>
#include <lib/base/estring.h>
#include <lib/dvb/db.h>
#include <lib/dvb/decoder.h>
#include <lib/dvb/epgcache.h>
#include <lib/dvb/metaparser.h>
#include <lib/gdi/gpixmap.h>
#ifdef HAVE_EGL
#include <lib/gdi/egl/gegldc.h> 
#endif
#include <lib/service/service.h>
#include <lib/service/ext3/include/ext3_host_wire.h>

#include <algorithm>
#include <arpa/inet.h>
#include <endian.h>
#include <fstream>
#include <sstream>
#include <thread>
#include <dirent.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>

extern char **environ;

#define EXT3_TAG "[FFPlayer] "

DEFINE_REF(eStaticServiceExt3Info)
DEFINE_REF(eServiceFactoryExt3)
DEFINE_REF(eServiceExt3)
DEFINE_REF(eServiceExt3Record)

/* a number tag (gain, peak, beats per minute) for getInfoObject, as the container of servicemp3 */
class eExt3InfoContainer: public iServiceInfoContainer
{
	DECLARE_REF(eExt3InfoContainer);
	double m_value;
public:
	eExt3InfoContainer(double value = 0): m_value(value) {}
	double getDouble(unsigned int) const { return m_value; }
};
DEFINE_REF(eExt3InfoContainer)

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

/* a local proxy url: the proxy itself takes the keys and the other options and serves plain TS, so
 * ext3 must leave its url exactly as it is - not strip "&keys=" / "&cenc_decryption_key=" / "&manifest=" out of it,
 * nor turn a "keys=" after the "#" into player arguments. Host 127.0.0.0/8, ::1 or localhost. */
bool isLoopbackUrl(const std::string &url)
{
	size_t s = url.find("://");
	if (s == std::string::npos)
		return false;
	s += 3;
	size_t e = url.find_first_of("/:?#", s);
	std::string host = url.substr(s, e == std::string::npos ? std::string::npos : e - s);
	if (host == "localhost" || host == "::1" || host == "[::1]")
		return true;
	return host.compare(0, 4, "127.") == 0;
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

/* a .ts file, "...x.ts?..." or "...x.ts&...": MPEG-TS has no ClearKey keys, those in its url are for the server, a proxy
 * that decrypts (on this box under its LAN address too, or on another one) */
bool isTsUrl(const std::string &url)
{
	return extensionOf(url.substr(0, url.find_first_of("?&#"))) == "ts";
}

std::string fileDirName(const std::string &p) { size_t s = p.rfind('/'); return s == std::string::npos ? "." : p.substr(0, s); }
std::string fileBaseName(const std::string &p) { size_t s = p.rfind('/'); return s == std::string::npos ? p : p.substr(s + 1); }

int hexDigit(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

bool isHex32(const std::string &s)
{
	if (s.size() != 32)
		return false;
	for (size_t i = 0; i < s.size(); ++i)
		if (hexDigit(s[i]) < 0)
			return false;
	return true;
}

/* %xx decoding of one query value ('+' stays a '+'); false on a bad escape or a control character */
bool percentDecode(const std::string &in, std::string &out)
{
	out.clear();
	for (size_t i = 0; i < in.size(); ++i)
	{
		unsigned char c = in[i];
		if (c == '%')
		{
			if (i + 2 >= in.size() || hexDigit(in[i + 1]) < 0 || hexDigit(in[i + 2]) < 0)
				return false;
			c = (unsigned char)(hexDigit(in[i + 1]) << 4 | hexDigit(in[i + 2]));
			i += 2;
		}
		if (c < 0x20 || c == 0x7f)
			return false;
		out += (char)c;
	}
	return true;
}

/* ClearKey keys as: "KID:KEY" or "KID=KEY" pairs (32 hex digits each) separated by ',' ';' or blanks,
 * or a bare KEY for every KID. Every pair is a --key kid:key of the player (CENC key per KID for DASH, HLS fMP4 and
 * MP4), a bare key -5 (cenc_decryption_key). False, and nothing added, if any part of it is not a key. */
bool clearKeysToArgs(const std::string &keys, std::vector<std::string> &args)
{
	std::vector<std::string> out;
	size_t i = 0;
	while (i < keys.size())
	{
		size_t e = keys.find_first_of(",; \t\r\n", i);
		std::string tok = keys.substr(i, e == std::string::npos ? std::string::npos : e - i);
		i = e == std::string::npos ? keys.size() : e + 1;
		if (tok.empty())
			continue;
		size_t sep = tok.find(':');
		if (sep == std::string::npos)
			sep = tok.find('=');
		if (sep != std::string::npos)
		{
			std::string kid = tok.substr(0, sep), key = tok.substr(sep + 1);
			if (!isHex32(kid) || !isHex32(key))
				return false;
			out.push_back("--key");
			out.push_back(lower(kid) + ":" + lower(key));
		}
		else if (isHex32(tok))
		{
			out.push_back("-5");
			out.push_back(lower(tok));
		}
		else
			return false;
	}
	if (out.empty())
		return false;
	args.insert(args.end(), out.begin(), out.end());
	return true;
}

/* path of a 5002 reference: the url, an optional "#User-Agent=..&Name=Value" of request headers, "&suburi=" */
/* a parameter that is for the player and not for the server (as serviceapp takes them): the decryption keys of DASH and
 * the representations to start with. Returns the option of the player for it, or NULL if it is no such parameter. */
const char *playerOptionFor(const std::string &name)
{
	if (name == "cenc_decryption_key") return "-5";
	if (name == "cenc_decryption_video_key") return "-6";
	if (name == "cenc_decryption_audio_key") return "-7";
	if (name == "sapp_dash_video_id") return "-0";
	if (name == "sapp_dash_audio_id") return "-1";
	return NULL;
}

/* a KID or key as 32 hex digits if it is one of these with "0x" or in the UUID form, else as it is */
std::string plainKey(const std::string &in)
{
	std::string k = startsWith(in, "0x") || startsWith(in, "0X") ? in.substr(2) : in;
	k.erase(std::remove(k.begin(), k.end(), '-'), k.end());
	return isHex32(k) ? lower(k) : in;
}

/* The options of serviceapp after the "#" of a url, so that its bouquets play here too: "sapp_key=KID:KEY,..." (hex,
 * UUID or base64), "sapp_5", "sapp_6", "sapp_7" (the keys without KID), "sapp_ffmpeg_option=name=value" and
 * "sapp_audio_id" (index of the audio track to start with). Every "sapp_" name is for a player: true, also if this one
 * has no such option, and it does not go to the server. */
bool serviceappOption(const std::string &name, const std::string &raw, std::vector<std::string> &args)
{
	if (!startsWith(name, "sapp_"))
		return false;
	std::string value;
	if (!percentDecode(raw, value) || value.empty())
		return true;
	if (name == "sapp_audio_id")
	{
		if (value.size() < 4 && value.find_first_not_of("0123456789") == std::string::npos)
		{
			args.push_back("-t");
			args.push_back(value);
		}
	}
	else if (name == "sapp_5" || name == "sapp_6" || name == "sapp_7")
	{
		args.push_back(std::string("-") + name[5]);
		args.push_back(plainKey(value));
	}
	else if (name == "sapp_ffmpeg_option")
	{
		size_t eq = value.find('=');
		if (eq != std::string::npos && eq > 0)
		{
			args.push_back("-f");
			args.push_back(value);
		}
	}
	else if (name == "sapp_key")
	{
		size_t i = 0;
		while (i < value.size())
		{
			size_t e = std::min(value.find_first_of(",;", i), value.size());
			std::string pair = value.substr(i, e - i);
			i = e + 1;
			size_t sep = pair.find(':');
			if (sep == std::string::npos || sep == 0 || sep + 1 == pair.size())
				continue;
			args.push_back("--key");
			args.push_back(plainKey(pair.substr(0, sep)) + ":" + plainKey(pair.substr(sep + 1)));
		}
	}
	return true;
}

/* the value of an option of the player in args, NULL if it is not there */
const std::string *playerArg(const std::vector<std::string> &args, const char *option)
{
	for (size_t i = 0; i + 1 < args.size(); i += 2)
		if (args[i] == option)
			return &args[i + 1];
	return NULL;
}

/* takes the player parameters out of the url itself ("...mpd&cenc_decryption_key=..." or "?name=value&...") */
void extractUrlPlayerOptions(std::string &url, std::vector<std::string> &extra)
{
	static const char *names[] = {"cenc_decryption_key", "cenc_decryption_video_key", "cenc_decryption_audio_key",
		"sapp_dash_video_id", "sapp_dash_audio_id"};
	for (size_t n = 0; n < sizeof(names) / sizeof(names[0]); ++n)
	{
		for (int sep = 0; sep < 2; ++sep)
		{
			std::string key = std::string(sep ? "?" : "&") + names[n] + "=";
			size_t pos = url.find(key);
			if (pos == std::string::npos)
				continue;
			size_t vstart = pos + key.size();
			size_t vend = url.find('&', vstart);
			std::string value = url.substr(vstart, vend == std::string::npos ? std::string::npos : vend - vstart);
			extra.push_back(playerOptionFor(names[n]));
			extra.push_back(value);
			if (vend == std::string::npos)
				url.erase(pos);
			else if (sep) /* the next parameter takes the place of the first one */
				url.replace(pos, vend - pos + 1, "?");
			else
				url.erase(pos, vend - pos);
			break;
		}
	}
	/* ClearKey keys in the url, "...mpd&keys=KID=KEY,KID=KEY[&manifest=dash]" every
	 * pair a --key kid:key of the player. Left to the server unless the whole value
	 * is keys; with keys, manifest=dash|mpd|hls goes as well (the demuxer finds the
	 * format itself).
	 */
	bool haveKeys = false;
	for (int sep = 0; sep < 2 && !haveKeys; ++sep)
	{
		std::string key = std::string(sep ? "?" : "&") + "keys=";
		size_t pos = url.find(key);
		if (pos == std::string::npos)
			continue;
		size_t vstart = pos + key.size();
		size_t vend = url.find('&', vstart);
		std::string value, raw = url.substr(vstart, vend == std::string::npos ? std::string::npos : vend - vstart);
		if (!percentDecode(raw, value) || !clearKeysToArgs(value, extra))
			continue;
		haveKeys = true;
		if (vend == std::string::npos)
			url.erase(pos);
		else if (sep)
			url.replace(pos, vend - pos + 1, "?");
		else
			url.erase(pos, vend - pos);
	}
	for (int sep = 0; sep < 2 && haveKeys; ++sep)
	{
		std::string key = std::string(sep ? "?" : "&") + "manifest=";
		size_t pos = url.find(key);
		if (pos == std::string::npos)
			continue;
		size_t vstart = pos + key.size();
		size_t vend = url.find('&', vstart);
		std::string value = lower(url.substr(vstart, vend == std::string::npos ? std::string::npos : vend - vstart));
		if (value != "dash" && value != "mpd" && value != "hls")
			continue;
		if (vend == std::string::npos)
			url.erase(pos);
		else if (sep)
			url.replace(pos, vend - pos + 1, "?");
		else
			url.erase(pos, vend - pos);
		break;
	}
}

/* the end of the item at i after the "#" of a url: "&", or another "#" when a "name=" follows it ("#a=1#User-Agent=x",
 * as servicemp3 has it; the "#" in "Referer=http://host/#/live" is part of the value) */
size_t fragmentItemEnd(const std::string &s, size_t i)
{
	for (; (i = s.find_first_of("&#", i)) != std::string::npos; ++i)
	{
		if (s[i] == '&')
			return i;
		size_t e = i + 1;
		while (e < s.size() && (isalnum((unsigned char)s[e]) || s[e] == '-' || s[e] == '_'))
			++e;
		if (e > i + 1 && e < s.size() && s[e] == '=')
			return i;
	}
	return std::string::npos;
}

void parsePath(const std::string &path, std::string &url, std::string &useragent, std::string &headers, std::vector<std::string> *playerArgs = NULL)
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
		if (playerArgs && isHttp(url) && !isLoopbackUrl(url) && !isTsUrl(url))
			extractUrlPlayerOptions(url, *playerArgs);
		return;
	}
	url = p.substr(0, pos);
	const bool proxy = isLoopbackUrl(url); /* a local proxy: pass it everything untouched */
	if (playerArgs && !proxy && !isTsUrl(url))
		extractUrlPlayerOptions(url, *playerArgs);
	std::string extra = p.substr(pos + 1);
	size_t i = 0;
	while (i < extra.size())
	{
		size_t amp = fragmentItemEnd(extra, i);
		std::string item = extra.substr(i, amp == std::string::npos ? std::string::npos : amp - i);
		i = amp == std::string::npos ? extra.size() : amp + 1;
		size_t eq = item.find('=');
		if (eq == std::string::npos || eq == 0)
			continue;
		std::string name = item.substr(0, eq), value = item.substr(eq + 1);
		if (name == "User-Agent")
			useragent = value;
		else if (!proxy && name == "keys" && playerArgs && clearKeysToArgs(value, *playerArgs))
			; /* ClearKey keys, see clearKeysToArgs() */
		else if (const char *opt = !proxy ? playerOptionFor(name) : NULL)
		{
			if (playerArgs)
			{
				playerArgs->push_back(opt);
				playerArgs->push_back(value);
			}
		}
		/* the start track is for the player with a local proxy too */
		else if (playerArgs && (!proxy || name == "sapp_audio_id") && serviceappOption(name, value, *playerArgs))
			;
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
	/* the url itself: its player parameters (DASH keys "...mpd&cenc_decryption_key=...") hide the extension */
	std::string url, ua, headers;
	std::vector<std::string> playerArgs;
	parsePath(path, url, ua, headers, &playerArgs);
	if (playerArgs.size() > (playerArg(playerArgs, "-t") ? 2 : 0))
		return false; /* keys and representations are DASH */
	/* HLS: a recording that started first hands on what it writes */
	return extensionOf(url) != "mpd";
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

/* where the threads of a player process that does not end are: state and the kernel function each sleeps in (D is a driver) */
void dumpProcess(pid_t pid)
{
	char path[64];
	snprintf(path, sizeof(path), "/proc/%d/task", (int)pid);
	DIR *d = opendir(path);
	if (!d)
	{
		eDebug(EXT3_TAG "process %d: no /proc entry", (int)pid);
		return;
	}
	struct dirent *e;
	while ((e = readdir(d)))
	{
		if (e->d_name[0] == '.')
			continue;
		std::string base = std::string(path) + "/" + e->d_name, comm, stat, wchan;
		std::ifstream(base + "/comm") >> comm;
		std::ifstream f(base + "/stat");
		std::getline(f, stat);
		size_t p = stat.rfind(')');
		std::string state = p != std::string::npos && p + 2 < stat.size() ? stat.substr(p + 2, 1) : "?";
		std::ifstream(base + "/wchan") >> wchan;
		/* number and arguments of the system call: the descriptor and the ioctl it sits in */
		std::string syscallLine, frame, stack;
		std::ifstream sc(base + "/syscall");
		std::getline(sc, syscallLine);
		std::ifstream st(base + "/stack");
		while (std::getline(st, frame))
			stack += "\n    " + frame;
		eDebug(EXT3_TAG "process %d thread %s %s state %s waiting in %s syscall %s%s", (int)pid, e->d_name, comm.c_str(), state.c_str(), wchan.c_str(), syscallLine.c_str(), stack.c_str());
	}
	closedir(d);
}

gpointer teardownThread(gpointer data)
{
	TeardownJob *j = static_cast<TeardownJob*>(data);
	gint64 start = g_get_monotonic_time(), last = start;
	bool warned = false, termed = false, killed = false;
	while (!g_atomic_int_get(&j->state->done))
	{
		usleep(20000);
		gint64 now = g_get_monotonic_time();
		if (j->player)
		{
			/* the player is a process: what does not end after its q is ended as the standalone player was. SIGTERM makes it
			 * stop the decoders and release their devices before it ends, SIGKILL is what nothing can refuse */
			pid_t pid = j->state->getPid();
			if (pid > 0 && !termed && now - start >= 1000000)
			{
				termed = true;
				eDebug(EXT3_TAG "the playback does not end after 1 s, terminating its process %d", (int)pid);
				dumpProcess(pid);
				kill(pid, SIGTERM);
			}
			if (pid > 0 && termed && !killed && now - start >= 2500000)
			{
				killed = true;
				eDebug(EXT3_TAG "the playback process %d does not end, killing it", (int)pid);
				dumpProcess(pid);
				kill(pid, SIGKILL);
			}
		}
		if (now - last >= 2000000)
		{
			/* told again: a player that was still opening its source takes the first one only when it has got that far */
			last = now;
			if (j->player)
				j->state->command("q\n");
			else
				g_atomic_int_set(&j->state->stop, 1);
		}
		if (!warned && now - start > 20000000)
		{
			warned = true;
			eDebug(EXT3_TAG "a %s does not end, still waiting for it", j->player ? "playback" : "recording");
			/* what outlived SIGKILL: the thread a driver does not let go */
			pid_t pid = j->player ? j->state->getPid() : 0;
			if (pid > 0)
				dumpProcess(pid);
		}
	}
	gint64 ended = g_get_monotonic_time();
	g_thread_join(j->thread);
	if (!j->player)
		usleep(20000); /* the last of the threads of the module itself */
	eTrace(EXT3_TAG "%s ended %d ms after it was told to stop", j->player ? "playback" : "recording", (int)((ended - start) / 1000));
	delete j->link;
	j->stream.reset();
	j->module.reset(); /* unloads it (recordings) */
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
	GThread *t = g_thread_new("ffplayer-teardown", teardownThread, j);
	g_thread_unref(t);
}

/* ------------------------------------------------------------------ factory */

/* for Python (SystemInfo["Ext3Service"]): the 5002 service can play, its player process and module are installed */
/* the ServiceApp plugin brings its own 5001/5002 services: when it is installed this built in one stays out of its way */
static bool serviceAppInstalled() 
{
	static const char *files[] = {"plugin.pyc", "plugin.py", "plugin.pyo"};
	for (const char *f : files)
	{
		std::string p = eEnv::resolve("${libdir}/enigma2/python/Plugins/SystemPlugins/ServiceApp/") + f;
		if (access(p.c_str(), R_OK) == 0)
			return true;
	}
	return false;
}

bool ext3ServiceAvailable()
{
	if (serviceAppInstalled())
		return false;
	return access(eEnv::resolve("${bindir}/enigma2_ext3host").c_str(), X_OK) == 0 &&
		access(eEnv::resolve("${libdir}/enigma2/libenigma2_ext3player.so").c_str(), R_OK) == 0;
}

/* config.misc.ext3_4097: the 4097 services (servicemp3, servicehisilicon) are played and recorded by this player,
 * or (enable false) by their own factory again. Takes effect with the next service that is started. */
void ext3TakeOverServiceMP3(bool enable)
{
	ePtr<eServiceCenter> sc;
	eServiceCenter::getPrivInstance(sc);
	if (sc && ext3ServiceAvailable())
	{
		/* a type redirected to itself is not redirected */
		sc->redirectPlayback(0x1001 /* 4097 */, enable ? (int)eServiceFactoryExt3::id : 0x1001);
		eDebug(EXT3_TAG "4097 services are played by %s", enable ? "the 5002 player" : "their own player");
	}
}

/* Plugins start /usr/bin/exteplayer3 themselves (E2iPlayer and others). Without that binary the script that runs the
 * player of enigma2 in its place (enigma2_exteplayer3) is linked there. A binary or a link that is already there is left
 * alone, so an installed exteplayer3 is always the one that is used. */
static void provideExteplayer3()
{
	static const char *const path = "/usr/bin/exteplayer3";
	struct stat st;
	if (lstat(path, &st) == 0)
		return;
	const std::string script = eEnv::resolve("${bindir}/enigma2_exteplayer3");
	if (access(script.c_str(), X_OK) != 0 || !ext3ServiceAvailable())
		return;
	if (symlink(script.c_str(), path) == 0)
		eDebug(EXT3_TAG "exteplayer3 for plugins: %s -> %s", path, script.c_str());
	else
		eDebug(EXT3_TAG "cannot link %s: %m", path);
}

eServiceFactoryExt3::eServiceFactoryExt3()
{
	ePtr<eServiceCenter> sc;
	eServiceCenter::getPrivInstance(sc);
	if (sc && !serviceAppInstalled())
	{
		std::list<std::string> extensions; /* 5001 and 5002 are only ever used by reference type */
		sc->addServiceFactory(eServiceFactoryExt3::id, this, extensions);
		sc->addServiceFactory(eServiceFactoryExt3::idGst, this, extensions);
	}
	provideExteplayer3();
	m_service_info = new eStaticServiceExt3Info();
}

eServiceFactoryExt3::~eServiceFactoryExt3()
{
	ePtr<eServiceCenter> sc;
	eServiceCenter::getPrivInstance(sc);
	if (sc && !serviceAppInstalled())
	{
		sc->removeServiceFactory(eServiceFactoryExt3::id);
		sc->removeServiceFactory(eServiceFactoryExt3::idGst);
	}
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

RESULT eStaticServiceExt3Info::getEvent(const eServiceReference &ref, ePtr<eServiceEvent> &evt, time_t start_time)
{
	/* The EPG cache is keyed by sid/tsid/onid only; strip the stream URL so
	 * IPTV refs with a path resolve to their EPG like the infobar does. */
	eServiceReference epgref(ref);
	epgref.path.clear();
	evt = 0;
	return eEPGCache::getInstance()->lookupEventTime(epgref, start_time, evt);
}

/* ------------------------------------------------------------------ eExt3Resolver */

static const char resolvePrefix[] = "resolve://";
static const int resolveTimeoutMs = 30000;
static const size_t resolveMaxOutput = 64 * 1024;

bool eExt3Resolver::wanted(const std::string &path)
{
	return startsWith(path, resolvePrefix);
}

eExt3Resolver::eExt3Resolver(const std::string &path, const sigc::slot<void(const std::string&)> &done)
	: m_path(path), m_done(done), m_timeout(eTimer::create(eApp)), m_deliver(eTimer::create(eApp))
{
	CONNECT(m_timeout->timeout, eExt3Resolver::timeout);
	CONNECT(m_deliver->timeout, eExt3Resolver::deliver);

	std::vector<std::string> args(1, "/etc/enigma2/script");
	const std::string params = m_path.substr(sizeof(resolvePrefix) - 1);
	size_t last = 0, next;
	while ((next = params.find('|', last)) != std::string::npos)
	{
		args.push_back(params.substr(last, next - last));
		last = next + 1;
	}
	args.push_back(params.substr(last));
	std::vector<const char*> argv;
	for (size_t i = 0; i < args.size(); ++i)
		argv.push_back(args[i].c_str());
	argv.push_back(NULL);

	m_console = new eConsoleAppContainer();
	CONNECT(m_console->stdoutAvail, eExt3Resolver::gotOutput);
	CONNECT(m_console->appClosed, eExt3Resolver::scriptClosed);
	if (access(argv[0], X_OK) || m_console->execute(argv[0], argv.data()) < 0)
	{
		eDebug(EXT3_TAG "resolve: cannot run %s", argv[0]);
		m_deliver->start(0, true);
	}
	else
		m_timeout->start(resolveTimeoutMs, true);
}

eExt3Resolver::~eExt3Resolver()
{
	killScript();
}

void eExt3Resolver::killScript()
{
	const int pid = m_console->getPID();
	if (pid <= 0)
		return;
	m_console->kill();
	/* the console does not wait for a killed process, it would stay as a zombie */
	std::thread([pid] { ::waitpid(pid, NULL, 0); }).detach();
}

void eExt3Resolver::gotOutput(std::pair<const char*, int> data)
{
	/* the address is the last line: the end is kept */
	m_output.append(data.first, data.second);
	if (m_output.size() > resolveMaxOutput)
		m_output.erase(0, m_output.size() - resolveMaxOutput);
}

void eExt3Resolver::scriptClosed(int retval)
{
	m_timeout->stop();
	if (retval)
		eDebug(EXT3_TAG "resolve: the script ended with %d", retval);
	else
	{
		/* the last line that is not empty; what the script printed before it is not part of the address */
		size_t end = m_output.find_last_not_of(" \t\r\n");
		if (end != std::string::npos)
		{
			size_t start = m_output.find_last_of("\r\n", end);
			start = m_output.find_first_not_of(" \t", start == std::string::npos ? 0 : start + 1);
			m_result = m_output.substr(start, end - start + 1);
		}
		if (m_result.empty())
			eDebug(EXT3_TAG "resolve: the script gave no address");
		else if (wanted(m_result))
		{
			eDebug(EXT3_TAG "resolve: the script gave another resolve:// address, refused");
			m_result.clear();
		}
	}
	/* not from here: the receiver may delete this object, and the console with it */
	m_deliver->start(0, true);
}

void eExt3Resolver::timeout()
{
	eDebug(EXT3_TAG "resolve: the script still runs after %d s, stopped", resolveTimeoutMs / 1000);
	killScript();
	m_deliver->start(0, true);
}

void eExt3Resolver::deliver()
{
	std::string path = m_result;
	if (!path.empty())
	{
		/* what the reference has behind '#' (headers, keys, sapp_ options) and as &suburi= is for the address too, unless
		 * the script gave its own */
		size_t sub = m_path.find("&suburi="), hash = m_path.find('#');
		if (hash != std::string::npos && (sub == std::string::npos || hash < sub) && path.find('#') == std::string::npos)
			path.insert(std::min(path.find("&suburi="), path.size()), m_path.substr(hash, sub == std::string::npos ? sub : sub - hash));
		if (sub != std::string::npos && path.find("&suburi=") == std::string::npos)
			path += m_path.substr(sub);
	}
	sigc::slot<void(const std::string&)> done = m_done;
	done(path); /* may delete this object */
}

eAutoInitPtr<eServiceFactoryExt3> init_eServiceFactoryExt3(eAutoInitNumbers::service + 1, "eServiceFactoryExt3");

/* ------------------------------------------------------------------ eServiceExt3 */

namespace {

/* what the thread of a playback needs, alive until it is done */
struct PlayerThreadArgs
{
	std::vector<std::string> args;
	eExt3Link *link;
	std::shared_ptr<eExt3ThreadState> state;
};

}

eServiceExt3::eServiceExt3(const eServiceReference &ref)
	: m_ref(ref), m_path(ref.path), m_pump(eApp, 1, "ffplayer"), m_link(NULL), m_thread(NULL), m_state(new eExt3ThreadState()),
	  m_started(false), m_playing(false), m_paused(false), m_stopped(false), m_eof_sent(false),
	  m_wind(0), m_wind_jumps(false), m_trick_ok(false), m_avplay(false), m_slow(0),
	  m_width(-1), m_height(-1), m_framerate(-1), m_progressive(-1), m_gamma(-1), m_osd_gamma_set(false), m_pip_decoder(-1), m_length_ms(0), m_pos_ms(0), m_pos_stamp_us(0), m_pos_valid(false), m_tick(0),
	  m_audio_current_id(-1), m_audio_pending_id(-1), m_audio_pending_until_us(0), m_br_v_prev(-1), m_br_a_prev(-1), m_br_prev_us(0), m_br_video_kbps(-1), m_br_audio_kbps(-1), m_stored_audio(-1), m_audio_restored(false), m_subs_ready(false), m_sub_current(-1), m_sub_cached(-1), m_subtitle_widget(NULL), m_text_shown_start(-1),
	  m_ac3_delay(0), m_pcm_delay(0), m_cuesheet_changed(false), m_audio_channel(STEREO), m_buffer_percent(-1),
	  m_buffering(false), m_play_started(false), m_buffer_pos_ms(-1), m_buffer_since_us(0), m_buffer_event_us(0)
{
	setPath(ref.path);

	/* the tracks chosen for this stream the last time, kept with the other iptv services (as eServiceMP3 does) */
	{
		std::string sref = ref.toString();
		std::vector<eIPTVDBItem> &iptv = eDVBDB::getInstance()->iptv_services;
		for (std::vector<eIPTVDBItem>::iterator it = iptv.begin(); it != iptv.end(); ++it)
			if (!it->s_ref.empty() && sref.find(it->s_ref) != std::string::npos)
			{
				/* a track given with the url (sapp_audio_id) comes first, as in serviceapp */
				if (!playerArg(m_player_args, "-t"))
					m_stored_audio = it->ampeg_pid;
				m_sub_cached = it->subtitle_pid;
				eTrace(EXT3_TAG "remembered tracks of this service: audio %d, subtitle %d", m_stored_audio, m_sub_cached);
				break;
			}
	}

	m_launch_us = 0;
	m_restart_timer = eTimer::create(eApp);
	CONNECT(m_restart_timer->timeout, eServiceExt3::restartLive);
	m_poll_timer = eTimer::create(eApp);
	m_wind_timer = eTimer::create(eApp);
	CONNECT(m_wind_timer->timeout, eServiceExt3::jump);
	m_sub_timer = eTimer::create(eApp);
	m_gfx_timer = eTimer::create(eApp);
	m_gfx_hide_timer = eTimer::create(eApp);
	m_passthrough_fix_timer = eTimer::create(eApp);
	CONNECT(m_passthrough_fix_timer->timeout, eServiceExt3::passthroughFix);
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

/* PiP: PictureInPicture calls setTarget(1, true) before start(). The player then runs video only on /dev/dvb/adapter0/videoN
 * and leaves the audio device, the HDR state of the OSD and the proc nodes of the main picture alone. */
RESULT eServiceExt3::setTarget(int target, bool noaudio)
{
	if (m_started || m_stopped)
		return -1;
	if (target == 0)
	{
		m_pip_decoder = -1;
		return 0;
	}
	char dev[40];
	snprintf(dev, sizeof(dev), "/dev/dvb/adapter0/video%d", target);
	if (target < 1 || target > 9 || access(dev, F_OK))
	{
		eDebug(EXT3_TAG "setTarget: %s does not exist, PiP unsupported", dev);
		return -1;
	}
	m_pip_decoder = target;
	return 0;
}

RESULT eServiceExt3::start()
{
	if (m_started || m_stopped)
		return -1;
	m_started = true;
	loadCuesheet(); /* before evStart: the movie list reads the cuts on it */
	emit(evUpdatedEventInfo);
	emit(evStart);
	emit(evCuesheetChanged);
	if (isNetworkStream())
		startBuffering();
	findExternalSubtitles();
	rebuildSubtitleList();
	if (eExt3Resolver::wanted(m_ref.path))
		resolve();
	else
		launch();
	return 0;
}

void eServiceExt3::setPath(const std::string &path)
{
	m_path = path;
	m_suburi.clear();
	m_player_args.clear();
	size_t pos = path.find("&suburi=");
	if (pos != std::string::npos)
		m_suburi = path.substr(pos + 8);
	parsePath(path, m_url, m_useragent, m_headers, &m_player_args);
}

/* resolve://: the player starts when the script has given the address (resolved) */
void eServiceExt3::resolve()
{
	eTrace(EXT3_TAG "asking the script for the address of %s", m_ref.path.c_str());
	m_resolver.reset(new eExt3Resolver(m_ref.path, sigc::mem_fun(*this, &eServiceExt3::resolved)));
}

void eServiceExt3::resolved(const std::string &path)
{
	m_resolver.reset();
	if (m_stopped)
		return;
	if (path.empty())
	{
		m_error_message = "Resolving the stream address failed";
		m_eof_sent = true;
		/* the first one shows the message (sUser+12); it may stop this service */
		ePtr<eServiceExt3> self(this);
		emit(evUser + 12);
		if (!m_stopped)
			emit(evEOF);
		return;
	}
	setPath(path);
	if (playerArg(m_player_args, "-t"))
		m_stored_audio = -1;
	findExternalSubtitles();
	rebuildSubtitleList();
	launch();
}

void eServiceExt3::launch()
{
	/* the module is loaded by the thread of the player: dlopen of it waits for the loader lock, which a module that is
	 * still being unloaded by a teardown thread holds, and the main thread must not wait for that */

	/* the url a recording of it serves on a loopback port: one connection to the provider for both */
	std::string url = m_url;
	bool shared = false;
	if (shareable(m_path))
	{
		std::string s = eSharedStream::urlFor(m_ref.path);
		if (!s.empty())
		{
			url = s;
			shared = true;
			eTrace(EXT3_TAG "%s is being recorded, playing through its connection", m_ref.path.c_str());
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
	/* DASH keys and representations given in the url, not to be sent to the server */
	for (size_t i = 0; i < m_player_args.size(); ++i)
		args.push_back(m_player_args[i]);
	if (!m_suburi.empty() && extensionOf(m_suburi) != "srt")
	{
		args.push_back("-x");
		args.push_back(m_suburi);
	}
	if (m_pip_decoder >= 0)
	{
		/* video only: no subtitles, no audio options (the player drops the audio streams) */
		args.push_back("--pip");
		args.push_back(std::to_string(m_pip_decoder));
	}
	else
	{
	/* bitmap subtitles (DVB, PGS) are decoded by the player and come back as bitmaps, the directory only turns them on */
	if (m_audio_channel != STEREO)
	{
		args.push_back("--audio-channel");
		args.push_back(std::to_string(m_audio_channel));
	}
	/* the picture embedded in a music file, where servicemp3 has it too */
	args.push_back("--cover");
	args.push_back("/tmp/.id3coverart");
	args.push_back("-G");
	args.push_back("/tmp");
	args.push_back("-W");
	args.push_back("1920");
	args.push_back("-H");
	args.push_back("1080");
	}
	/* how far behind the live edge a live DASH stream starts: 0 leaves it to the demuxer (12 s or more), a value in the
	 * url (sapp_ffmpeg_option=live_delay=...) comes first */
	if (extensionOf(m_url) == "mpd" && m_pip_decoder < 0 && !playerArg(m_player_args, "-t"))
	{
		/* the player opens only the audio track it starts with: the one that will be selected anyway */
		const int track = m_audio_restored ? getCurrentTrack() : m_stored_audio;
		if (track >= 0)
		{
			args.push_back("-t");
			args.push_back(std::to_string(track));
		}
	}
	if (extensionOf(m_url) == "mpd")
	{
		const int delay = eConfigManager::getConfigIntValue("config.misc.ext3_dash_live_delay", 0);
		bool given = false;
		for (size_t i = 0; i < m_player_args.size(); ++i)
			given = given || startsWith(m_player_args[i], "live_delay=");
		if (delay > 0 && !given)
		{
			args.push_back("-f");
			args.push_back("live_delay=" + std::to_string(delay));
		}
	}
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
		/* hd audio the box cannot pass through or decode: transcoded to (E-)AC-3 */
		{ "config.misc.ext3_dts_ac3", "--dts-ac3", false },
		{ "config.misc.ext3_truehd_ac3", "--truehd-ac3", false },
		{ "config.misc.ext3_dts_eac3", "--dts-eac3", false },
		{ "config.misc.ext3_truehd_eac3", "--truehd-eac3", false },
		{ "config.misc.ext3_heaac_aaclc", "--heaac-aaclc", false },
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
	/* HiSilicon only (the player ignores it on other boxes), picture in picture included */
	if (eConfigManager::getConfigBoolValue("config.misc.ext3_hisi_avplay", false))
		args.push_back("--hisi-avplay");
	/* the DTS / DTS-HD and TrueHD transcoding of the audio menu (config.av.*_playback, as servicemp3 follows it): "ac3"
	 * to Dolby Digital, "eac3" to Dolby Digital + (the player falls back to Dolby Digital when FFmpeg has no E-AC-3
	 * encoder), unless the own options of the player are on for the same codec */
	{
		struct { const char *key, *flag, *flagE, *own, *ownE; } hd[] = {
			{ "config.av.dts_playback", "--dts-ac3", "--dts-eac3", "config.misc.ext3_dts_ac3", "config.misc.ext3_dts_eac3" },
			{ "config.av.truehd_playback", "--truehd-ac3", "--truehd-eac3", "config.misc.ext3_truehd_ac3", "config.misc.ext3_truehd_eac3" },
		};
		for (size_t i = 0; i < sizeof(hd) / sizeof(hd[0]); ++i)
		{
			if (eConfigManager::getConfigBoolValue(hd[i].own, false) || eConfigManager::getConfigBoolValue(hd[i].ownE, false))
				continue;
			const std::string mode = eConfigManager::getConfigValue(hd[i].key);
			if (mode == "ac3")
				args.push_back(hd[i].flag);
			else if (mode == "eac3")
				args.push_back(hd[i].flagE);
		}
	}

	/* the timeline of the player (open, first packets, decoder start) in a file: config.misc.ext3_debug */
	/* the lines of the player on the console only at the trace level of enigma2 (ENIGMA_DEBUG_LVL=5) */
	if (debugLvl >= lvlTrace)
	{
		args.push_back("-L");
		args.push_back("EXT3_VERBOSE:1");
	}
	if (eConfigManager::getConfigBoolValue("config.misc.ext3_debug", false) || access("/tmp/ffplayer_debug", F_OK) == 0)
	{
		static const char *debug[] = {
			"--log", "/tmp/ffplayer.log", "-L", "LOG_TIME:1", "-L", "LINUXDVB_DEBUG_LEVEL:10", "-L", "PLAYBACK_DEBUG_LEVEL:10",
			"-L", "OUTPUT_DEBUG_LEVEL:10", "-L", "VIDEO_MGR_DEBUG_LEVEL:10", "-L", "FFMPEG_DEBUG_LEVEL:10", "-L", "CONTAINER_DEBUG_LEVEL:10",
		};
		/* --log and its time stamps always, the levels (they print to the console too) at the trace level only */
		const size_t n = debugLvl >= lvlTrace ? sizeof(debug) / sizeof(debug[0]) : 4;
		for (size_t i = 0; i < n; ++i)
			args.push_back(debug[i]);
	}

	std::string cmdline;
	for (size_t i = 0; i < args.size(); ++i)
		cmdline += (i ? " \"" : "\"") + args[i] + "\"";
	eTrace(EXT3_TAG "starting %s", cmdline.c_str());

	m_link = new eExt3Link(&m_pump);

	PlayerThreadArgs *ta = new PlayerThreadArgs();
	ta->args = args;
	ta->link = m_link;
	ta->state = m_state;
	m_thread = g_thread_new("ffplayer", playerThread, ta);
	m_launch_us = g_get_monotonic_time();
	m_poll_timer->start(200, false);
}

/* A live HLS stream does not end by itself: its address has expired or the server has dropped the session. A new player
 * asks for the address of the service again, which is redirected to a fresh one. */
void eServiceExt3::restartLive()
{
	if (m_stopped || !m_thread)
		return;
	eTrace(EXT3_TAG "the live stream ended, starting it again");
	m_link->detach();
	eExt3Teardown(m_thread, m_state, std::shared_ptr<eExt3Module>(), m_link, std::shared_ptr<eSharedStream>(), true);
	m_thread = NULL;
	m_link = NULL;
	m_state.reset(new eExt3ThreadState());
	m_playing = false;
	startBuffering();
	/* the address of a script may be good for one connection or some time only */
	if (eExt3Resolver::wanted(m_ref.path))
		resolve();
	else
		launch();
}

namespace {

/* what ends the thread of a playback: the main thread is told and the teardown thread sees it as done */
struct PlayerEnd
{
	PlayerThreadArgs *ta;
	int ret;
	PlayerEnd(PlayerThreadArgs *a): ta(a), ret(-1) {}
	~PlayerEnd()
	{
		eExt3Msg m;
		m.type = eExt3Msg::msgEnded;
		m.value = ret;
		ta->link->send(m);
		std::shared_ptr<eExt3ThreadState> state = ta->state;
		delete ta;
		g_atomic_int_set(&state->done, 1);
	}
};

bool readFull(int fd, void *buf, size_t n)
{
	char *p = static_cast<char*>(buf);
	while (n)
	{
		ssize_t r = read(fd, p, n);
		if (r < 0 && errno == EINTR)
			continue;
		if (r <= 0)
			return false;
		p += r;
		n -= (size_t)r;
	}
	return true;
}

/* a graphic subtitle of the player process (ext3_host_wire.h) */
bool readGraphic(int fd, eExt3Link *link)
{
	ext3_gfx_header h;
	if (!readFull(fd, &h, sizeof(h)) || h.magic != EXT3_GFX_MAGIC || h.count > 64)
		return false;
	eExt3Msg m;
	m.type = eExt3Msg::msgGraphic;
	m.track = h.track;
	m.start_ms = h.start_ms;
	m.end_ms = h.end_ms;
	m.window_w = h.window_w;
	m.window_h = h.window_h;
	for (uint32_t i = 0; i < h.count; ++i)
	{
		ext3_gfx_rect wr;
		if (!readFull(fd, &wr, sizeof(wr)) || wr.w < 0 || wr.h < 0 || (size_t)wr.w * wr.h > 4096 * 4096)
			return false;
		eExt3Msg::Rect r;
		r.x = wr.x;
		r.y = wr.y;
		r.w = wr.w;
		r.h = wr.h;
		r.rgba.resize((size_t)wr.w * wr.h * 4);
		if (r.rgba.size() && !readFull(fd, &r.rgba[0], r.rgba.size()))
			return false;
		m.rects.push_back(r);
	}
	link->send(m);
	return true;
}

}

/* The playback is a process of its own (enigma2_ext3host runs the player module). The thread starts it, hands what it
 * writes to the main thread and reports its end. Its stop is a signal when it takes too long: see teardownThread. */
gpointer eServiceExt3::playerThread(gpointer data)
{
	PlayerThreadArgs *ta = static_cast<PlayerThreadArgs*>(data);
	PlayerEnd end(ta);
	eExt3ThreadState *state = ta->state.get();
	if (g_atomic_int_get(&state->stop)) /* stopped before it began */
		return NULL;

	std::string host = eEnv::resolve("${bindir}/enigma2_ext3host");
	std::string module = eEnv::resolve("${libdir}/enigma2/libenigma2_ext3player.so");
	int cmd[2], msg[2], gfx[2];
	if (pipe2(cmd, O_CLOEXEC))
		return NULL;
	if (pipe2(msg, O_CLOEXEC))
	{
		close(cmd[0]); close(cmd[1]);
		return NULL;
	}
	if (pipe2(gfx, O_CLOEXEC))
	{
		close(cmd[0]); close(cmd[1]); close(msg[0]); close(msg[1]);
		return NULL;
	}
	posix_spawn_file_actions_t fa;
	posix_spawn_file_actions_init(&fa);
	posix_spawn_file_actions_adddup2(&fa, cmd[0], 0);
	posix_spawn_file_actions_adddup2(&fa, msg[1], 3);
	posix_spawn_file_actions_adddup2(&fa, gfx[1], 4);
	/* a process of its own as serviceapp made it (new session, default signals, none blocked): signals that enigma2 ignores
	 * or blocks are inherited through exec, and an ignored SIGTERM is discarded before the host can wait for it */
	posix_spawnattr_t sa;
	posix_spawnattr_init(&sa);
	sigset_t none, dfl;
	sigemptyset(&none);
	sigemptyset(&dfl);
	sigaddset(&dfl, SIGTERM);
	sigaddset(&dfl, SIGINT);
	sigaddset(&dfl, SIGHUP);
	sigaddset(&dfl, SIGPIPE);
	sigaddset(&dfl, SIGCHLD);
	posix_spawnattr_setsigmask(&sa, &none);
	posix_spawnattr_setsigdefault(&sa, &dfl);
	posix_spawnattr_setflags(&sa, POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSID);
	std::vector<char*> argv;
	argv.push_back(const_cast<char*>(host.c_str()));
	argv.push_back(const_cast<char*>(module.c_str()));
	for (size_t i = 0; i < ta->args.size(); ++i)
		argv.push_back(const_cast<char*>(ta->args[i].c_str()));
	argv.push_back(NULL);
	pid_t pid = 0;
	int err = posix_spawn(&pid, host.c_str(), &fa, &sa, &argv[0], environ);
	posix_spawn_file_actions_destroy(&fa);
	posix_spawnattr_destroy(&sa);
	close(cmd[0]);
	close(msg[1]);
	close(gfx[1]);
	if (err)
	{
		eDebug(EXT3_TAG "cannot start %s: %s", host.c_str(), strerror(err));
		close(cmd[1]); close(msg[0]); close(gfx[0]);
		return NULL;
	}
	fcntl(cmd[1], F_SETFL, O_NONBLOCK);
	eTrace(EXT3_TAG "player process %d started", (int)pid);
	state->setProcess(pid, cmd[1]);
	if (g_atomic_int_get(&state->stop)) /* stopped while it was being started */
		state->command("q\n");

	std::string buf;
	bool msgOpen = true, gfxOpen = true;
	while (msgOpen || gfxOpen)
	{
		struct pollfd p[2];
		int n = 0, mi = -1, gi = -1;
		if (msgOpen) { p[n].fd = msg[0]; p[n].events = POLLIN; p[n].revents = 0; mi = n++; }
		if (gfxOpen) { p[n].fd = gfx[0]; p[n].events = POLLIN; p[n].revents = 0; gi = n++; }
		if (::poll(p, n, -1) < 0)
		{
			if (errno == EINTR)
				continue;
			break;
		}
		if (mi >= 0 && p[mi].revents)
		{
			char chunk[4096];
			ssize_t r = read(msg[0], chunk, sizeof(chunk));
			if (r > 0)
			{
				buf.append(chunk, (size_t)r);
				size_t nl;
				while ((nl = buf.find('\n')) != std::string::npos)
				{
					eExt3Msg m;
					m.type = eExt3Msg::msgLine;
					m.text = buf.substr(0, nl);
					buf.erase(0, nl + 1);
					ta->link->send(m);
				}
				if (buf.size() > (1 << 20))
					buf.clear();
			}
			else if (r == 0 || errno != EINTR)
				msgOpen = false;
		}
		if (gi >= 0 && p[gi].revents && !readGraphic(gfx[0], ta->link))
			gfxOpen = false;
	}
	close(msg[0]);
	close(gfx[0]);
	int status = 0;
	while (waitpid(pid, &status, 0) < 0 && errno == EINTR)
		;
	state->clearProcess();
	end.ret = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
	eTrace(EXT3_TAG "player process %d ended: %s %d", (int)pid, WIFEXITED(status) ? "exit code" : "killed by signal", WIFEXITED(status) ? WEXITSTATUS(status) : WTERMSIG(status));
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
	m_resolver.reset();
	m_restart_timer->stop();
	endWinding();
	saveCuesheet();
	/* the next service may be SDR: the OSD must not stay in HDR mode */
	if (m_osd_gamma_set)
		setGamma(0);
	m_poll_timer->stop();
	m_passthrough_fix_timer->stop();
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
			m_state->command("q\n");
		m_link->detach();
		eExt3Teardown(m_thread, m_state, std::shared_ptr<eExt3Module>(), m_link, std::shared_ptr<eSharedStream>(), true);
		m_thread = NULL;
		m_link = NULL;
	}
	return 0;
}

void eServiceExt3::send(const std::string &cmd)
{
	if (m_thread && !g_atomic_int_get(&m_state->done))
		m_state->command(cmd.c_str());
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
		eTrace(EXT3_TAG "the player ended (%d)", m.value);
		m_playing = false;
		m_poll_timer->stop();
		endWinding();
		m_trick_ok = false;
		m_avplay = false;
		m_slow = 0;
		/* not for a stream that ended within a minute: it would go round and round */
		if (!m_stopped && m_length_ms <= 0 && isHttp(m_url) && extensionOf(m_url) == "m3u8" &&
			g_get_monotonic_time() - m_launch_us > 60 * G_USEC_PER_SEC)
		{
			m_restart_timer->start(1000, true);
			break;
		}
		endBuffering(); /* a stream that could not be opened: no indicator is left behind */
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

/* the name the audio selection and the skin converters know the codec by */
std::string eServiceExt3::audioDescription(const AudioStream &a)
{
	/* the player names the codec ("Dolby Atmos", "DTS-HD MA", "HE-AAC v2"): the description is that name alone, the
	 * channel count goes in m_channels. Not the layout and not the track title: the converters match the codec. */
	if (!a.codec_name.empty())
		return a.codec_name;
	std::string desc = cleanCodec(a.description);
	static const struct { const char *from, *to; } names[] = {
		{ "EAC3", "AC3+" }, { "MPEG/L3", "MP2" }, { "IPCM", "PCM" }, { "AAC_PLUS", "AAC+" }, { "AAC_LATM", "AAC" }, { "WMA/PRO", "WMA Pro" },
		{ "HIAO/TRUEHD", "Dolby TrueHD" },
		{ "BCMAO/TRUEHD", "Dolby TrueHD" },
	};
	for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i)
		if (desc == names[i].from)
			return names[i].to;
	return desc;
}

/* an entry of a_l or the answer of a_c; "c", "d", "sr" and "br" are the live values of the track */
static void readAudioEntry(const Json &j, int &id, std::string &enc, std::string &lang, std::string &codec, int &channels, int &rate, int &bitrate)
{
	id = j.getInt("id", -1);
	enc = j.getStr("e");
	lang = j.getStr("n");
	codec = j.getStr("d");
	channels = j.getInt("c", 0);
	rate = j.getInt("sr", 0);
	bitrate = j.getInt("br", 0);
}

/* the live values of the track that plays into the list; tells the skin if what the audio selection shows changed */
void eServiceExt3::updateLiveAudio(const AudioStream &live)
{
	m_live_audio[live.id] = live;
	for (size_t i = 0; i < m_audio.size(); ++i)
	{
		if (m_audio[i].id != live.id)
			continue;
		bool changed = false;
		if (live.channels > 0 && m_audio[i].channels != live.channels)
		{
			m_audio[i].channels = live.channels;
			changed = true;
		}
		if (!live.codec_name.empty() && m_audio[i].codec_name != live.codec_name)
		{
			m_audio[i].codec_name = live.codec_name;
			changed = true;
		}
		m_audio[i].sample_rate = live.sample_rate;
		m_audio[i].bitrate = live.bitrate;
		if (changed)
		{
			eTrace(EXT3_TAG "audio track %d is now %s, %d channels", live.id, audioDescription(m_audio[i]).c_str(), m_audio[i].channels);
			emit(evUpdatedInfo);
		}
		return;
	}
}

/* Vu+ Ultimo4K / Duo4KSE: with AC-3 / E-AC-3 on passthrough the audio driver has to be started again after the player
 * began (as serviceapp does): the Bluetooth audio output is switched on and off, which makes the driver set up the
 * audio output again. config.misc.ext3_passthrough_fix, delay config.misc.ext3_passthrough_fix_delay (ms) */
void eServiceExt3::passthroughFix()
{
	std::string btaudio = CFile::read("/proc/stb/audio/btaudio");
	if (!btaudio.empty() && btaudio.find("off") != std::string::npos)
	{
		eTrace(EXT3_TAG "passthrough fix: toggling btaudio on and back off");
		CFile::writeStr("/proc/stb/audio/btaudio", "on");
		CFile::writeStr("/proc/stb/audio/btaudio", "off");
	}
}

void eServiceExt3::schedulePassthroughFix()
{
	if (m_pip_decoder >= 0 || !eConfigManager::getConfigBoolValue("config.misc.ext3_passthrough_fix", false))
		return;
	std::string pass = CFile::read("/proc/stb/audio/ac3");
	if (replace_all(replace_all(pass, "\r", ""), "\n", "") != "passthrough")
		return;
	int delay = eConfigManager::getConfigIntValue("config.misc.ext3_passthrough_fix_delay", 0);
	m_passthrough_fix_timer->stop();
	m_passthrough_fix_timer->start(1000 + delay, true);
}

/* decoder gamma (as iServiceInformation::sGamma): 0 SDR, 1 HDR, 2 HDR10, 3 HLG; the EGL OSD tone maps while it is HDR10 */
void eServiceExt3::setGamma(int gamma)
{
	if (m_pip_decoder >= 0) /* the OSD follows the main picture */
		return;
#ifdef HAVE_EGL
	gEGLDC::setVideoGamma(gamma > 0 ? gamma : 0);
#endif
	m_osd_gamma_set = gamma > 0;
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
		eTrace(EXT3_TAG "unparsable output: %s", text.c_str());
		return;
	}
	const std::string &key = root.obj[0].first;
	const Json &v = root.obj[0].second;

	/* what the player says about the codecs and the picture: the first thing to look at when a name or the HDR type is wrong */
	if (key == "a_l" || key == "hdr_sei")
		eTrace(EXT3_TAG "%s", text.c_str());
	else if (key == "a_c" || key == "v_c")
	{
		/* asked for every 2 s: only when the answer differs (the bit rate moves with every packet) */
		static std::string last_ac, last_vc;
		std::string &last = key == "a_c" ? last_ac : last_vc;
		std::string head = text.substr(0, text.find("\"br\""));
		if (head != last)
		{
			last = head;
			eTrace(EXT3_TAG "%s", text.c_str());
		}
	}

	if (key == "PLAYBACK_PLAY")
	{
		if (!v.getInt("sts"))
		{
			m_playing = true;
			m_paused = false;
			/* the audio device is open now */
			setAC3Delay(m_ac3_delay);
			setPCMDelay(m_pcm_delay);
			send("l\nal\nac\nvc\nsl\nsc\n");
			m_buffer_since_us = g_get_monotonic_time();
			emit(evUpdatedInfo);
			/* serviceapp does it with the first info update, one second after the start of the player */
			schedulePassthroughFix();
			emit(evSeekableStatusChanged);
			/* a stream: when its position moves, see endBuffering() */
			if (!m_buffering && !m_play_started)
			{
				m_play_started = true;
				emit(evGstreamerPlayStarted);
			}
		}
	}
	else if (key == "v_c")
	{
		/* the answer when the player has no video track (yet, or just now while it lists them again) is an empty entry
		 * with id -1: it must not blank what is known */
		if (v.getInt("id", -1) < 0 || v.getStr("e").empty())
			return;
		/* live TS, HLS: ffmpeg has not seen the picture yet, w and h are 0: keep the size already known */
		int w = v.getInt("w", -1), h = v.getInt("h", -1);
		bool size_changed = false;
		if (w > 0 && h > 0)
		{
			size_changed = w != m_width || h != m_height;
			m_width = w;
			m_height = h;
		}
		int f = v.getInt("f", -1);
		bool rate_changed = f > 0 && f != m_framerate;
		if (f > 0)
			m_framerate = f;
		int p = v.getInt("p", -1);
		bool prog_changed = p >= 0 && p != m_progressive;
		if (p >= 0)
			m_progressive = p;
		/* "hdr": 0 SDR, 1 HDR10, 2 HLG, 3 other HDR; sGamma has 0 SDR, 1 HDR, 2 HDR10, 3 HLG */
		int gamma = m_gamma;
		int hdr = v.getInt("hdr", -1);
		if (hdr >= 0 && hdr <= 3)
		{
			static const int gammas[] = { 0, 2, 3, 1 };
			gamma = gammas[hdr];
		}
		/* the detector of the player reads the stream and needs some packets: until it has an answer (SDR) the colour
		 * description of the container decides: PQ is HDR10, HLG is HLG */
		if (hdr <= 0)
		{
			if (v.getStr("tc") == "smpte2084")
				gamma = 2;
			else if (v.getStr("tc") == "arib-std-b67")
				gamma = 3;
		}
		/* asked again every 2 s for a minute: tell the skin and the track menus only when something is new, every
		 * evUpdatedInfo rebuilds the audio / subtitle selection and puts its cursor back on the active track */
		VideoInfo old_video = m_video;
		m_video.description = v.getStr("e");
		m_video.profile = v.getStr("pr");
		m_video.bit_depth = v.getInt("bd", 0);
		m_video.bitrate = v.getInt("br", 0);
		m_video.dolby_vision = v.getInt("dv", 0);
		m_video.sar_num = v.getInt("an", 0);
		m_video.sar_den = v.getInt("ad", 0);
		bool info_changed = size_changed || rate_changed || prog_changed || old_video.description != m_video.description ||
			old_video.profile != m_video.profile || old_video.bit_depth != m_video.bit_depth ||
			old_video.dolby_vision != m_video.dolby_vision || old_video.sar_num != m_video.sar_num || old_video.sar_den != m_video.sar_den;
		/* a Dolby Vision stream with an HDR10 / HLG base layer plays as that; one without is still HDR */
		if (m_video.dolby_vision > 0 && gamma <= 0)
			gamma = 1;
		if (gamma != m_gamma)
		{
			info_changed = true;
			m_gamma = gamma;
			eTrace(EXT3_TAG "video gamma %d (hdr %d, dv %d, %s)", m_gamma, hdr, m_video.dolby_vision, v.getStr("tc").c_str());
			setGamma(m_gamma);
			emit(evVideoGammaChanged);
		}
		/* as serviceapp does: the three video events come with every answer that has the value, changed or not. AutoResolution
		 * starts its 200 ms timer from them and reads the values then; a change filter lost the event for it when the
		 * first answer had only some of the values. Only evUpdatedInfo is filtered (the track menus rebuild on it) */
		if (m_width > 0 && m_height > 0)
			emit(evVideoSizeChanged);
		if (m_framerate > 0)
			emit(evVideoFramerateChanged);
		if (m_progressive >= 0)
			emit(evVideoProgressiveChanged);
		if (size_changed || rate_changed || prog_changed)
			eTrace(EXT3_TAG "video %dx%d rate %d progressive %d reported", m_width, m_height, m_framerate, m_progressive);
		if (info_changed)
			emit(evUpdatedInfo);
	}
	else if (key == "a_l")
	{
		std::vector<AudioStream> list;
		for (size_t i = 0; i < v.arr.size(); ++i)
		{
			AudioStream a;
			std::string enc;
			readAudioEntry(v.arr[i], a.id, enc, a.language, a.codec_name, a.channels, a.sample_rate, a.bitrate);
			a.description = cleanCodec(enc);
			/* the list is the snapshot of the open: what the player learned while playing is newer */
			std::map<int, AudioStream>::const_iterator l = m_live_audio.find(a.id);
			if (l != m_live_audio.end())
			{
				if (l->second.channels > 0)
					a.channels = l->second.channels;
				if (!l->second.codec_name.empty())
					a.codec_name = l->second.codec_name;
			}
			list.push_back(a);
		}
		bool list_changed = list.size() != m_audio.size();
		for (size_t i = 0; !list_changed && i < list.size(); ++i)
			list_changed = list[i].id != m_audio[i].id || list[i].description != m_audio[i].description ||
				list[i].language != m_audio[i].language || list[i].channels != m_audio[i].channels ||
				list[i].codec_name != m_audio[i].codec_name;
		m_audio = list;
		if (!m_audio_restored && !m_audio.empty())
		{
			m_audio_restored = true;
			if (m_stored_audio >= 0 && m_stored_audio < (int)m_audio.size())
			{
				m_audio_current_id = m_audio[m_stored_audio].id;
				send("a" + std::to_string(m_audio_current_id) + "\n");
				eTrace(EXT3_TAG "audio track %d remembered for this service", m_stored_audio);
				list_changed = true;
			}
		}
		if (list_changed)
			emit(evUpdatedInfo);
	}
	else if (key == "a_c")
	{
		AudioStream a;
		std::string enc;
		readAudioEntry(v, a.id, enc, a.language, a.codec_name, a.channels, a.sample_rate, a.bitrate);
		/* the answer to a poll that went out before a switch the user just made still names the old track: it must not
		 * take the selection back */
		bool pending = m_audio_pending_id >= 0 && g_get_monotonic_time() < m_audio_pending_until_us;
		bool id_changed = false;
		if (!pending || a.id == m_audio_pending_id)
		{
			id_changed = m_audio_current_id != a.id;
			m_audio_current_id = a.id;
			if (!pending || a.id == m_audio_pending_id)
				m_audio_pending_id = -1;
		}
		/* the answer carries the live channel count and codec name: a DD+ track turns Atmos, a channel count changes */
		if (a.channels > 0 || !a.codec_name.empty())
			updateLiveAudio(a);
		if (id_changed)
			emit(evUpdatedInfo);
	}
	else if (key == "a_s" && !v.getInt("sts"))
	{
		int id = v.getInt("id", -1);
		bool id_changed = m_audio_current_id != id;
		m_audio_current_id = id;
		if (m_audio_pending_id == id || g_get_monotonic_time() >= m_audio_pending_until_us)
			m_audio_pending_id = -1;
		if (id_changed)
			emit(evUpdatedInfo);
	}
	else if (key == "a_added")
		send("al\nac\n");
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
		bool list_changed = !m_subs_ready || list.size() != m_player_subs.size();
		for (size_t i = 0; !list_changed && i < list.size(); ++i)
			list_changed = list[i].id != m_player_subs[i].id || list[i].description != m_player_subs[i].description ||
				list[i].language != m_player_subs[i].language;
		m_player_subs = list;
		m_subs_ready = true;
		if (list_changed)
		{
			rebuildSubtitleList();
			emit(evUpdatedInfo);
		}
	}
	else if (key == "BR")
	{
		/* compressed bytes of the selected video and audio track so far, 32 bit and wrapping, -1 for no such track */
		gint64 now = g_get_monotonic_time();
		gint64 vb = (gint64)v.getNum("v", -1), ab = (gint64)v.getNum("a", -1);
		if (m_br_prev_us && now - m_br_prev_us >= 800000)
		{
			/* bytes * 8 / 1000 / (us / 1e6) == bytes * 8000 / us */
			m_br_video_kbps = (vb >= 0 && m_br_v_prev >= 0) ? (int)(((vb - m_br_v_prev) & 0xFFFFFFFFLL) * 8000 / (now - m_br_prev_us)) : -1;
			m_br_audio_kbps = (ab >= 0 && m_br_a_prev >= 0) ? (int)(((ab - m_br_a_prev) & 0xFFFFFFFFLL) * 8000 / (now - m_br_prev_us)) : -1;
		}
		if (!m_br_prev_us || now - m_br_prev_us >= 800000)
		{
			m_br_prev_us = now;
			m_br_v_prev = vb;
			m_br_a_prev = ab;
		}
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
		if (m_wind && m_wind_jumps)
			return; /* the position is the one of the jumps */
		m_pos_ms = v.getInt("ms");
		m_pos_stamp_us = g_get_monotonic_time();
		m_pos_valid = true;
		/* lms: how far the stream has been read */
		if (!m_wind)
			updateBuffer(m_pos_ms, v.get("lms") ? (int)(v.getNum("lms") - v.getNum("ms")) : -1);
	}
	else if (key == "stall")
	{
		/* the position stands: with data read ahead it is not the network */
		if (!v.getInt("s"))
			endBuffering();
		else if (isNetworkStream() && v.getNum("ahead", -1) < 2000)
		{
			startBuffering();
			m_buffer_pos_ms = m_pos_ms;
		}
	}
	else if (key == "m_t")
	{
		/* radio text / ICY title of the stream: rt, t (title), a (artist) */
		std::string rt = v.getStr("rt"), t = v.getStr("t"), a = v.getStr("a");
		if (t != m_tag_title || a != m_tag_artist || rt != m_tag_comment)
		{
			m_tag_title = t;
			m_tag_artist = a;
			m_tag_comment = rt;
			emit(evUpdatedInfo);
		}
	}
	else if (key == "tags")
	{
		for (size_t i = 0; i < v.obj.size(); ++i)
			if (v.obj[i].second.type == Json::tStr)
				m_file_tags[v.obj[i].first] = v.obj[i].second.str;
		emit(evUpdatedInfo);
	}
	else if (key == "log")
	{
		/* "ffmpeg: HTTP error 404 Not Found (last opened: ...)": the last one is the error message of the service */
		std::string t = v.type == Json::tStr ? v.str : std::string();
		if (t.compare(0, 8, "ffmpeg: ") == 0)
			m_error_message = t.substr(8);
		/* the output the player took */
		if (t == "output: HisiAvPlay")
			m_avplay = true;
		else if (t.compare(0, 19, "AVPLAY did not open") == 0)
			m_avplay = false;
		eTrace(EXT3_TAG "%s", text.c_str());
	}
	else if (key == "EPLAYER3_EXTENDED")
		m_trick_ok = v.getInt("trick") == 1; /* sent again with 0 when the input turns out not to be windable */
	else if (key == "PLAYBACK_FASTFORWARD" || key == "PLAYBACK_FASTBACKWARD" || key == "PLAYBACK_TRICK_FAILED")
	{
		/* sts: the player refused to wind (MPEG-4 part 2, live, ...); TRICK_FAILED: it gave up */
		if (m_wind && !m_wind_jumps && (key == "PLAYBACK_TRICK_FAILED" || v.getInt("sts")))
			startJumps(m_wind);
	}
	else if (key == "PLAYBACK_TRICK_END")
	{
		/* the winding stands at the start or the end */
		int dir = v.getInt("dir");
		if (m_wind && !m_wind_jumps && (dir < 0) == (m_wind < 0))
			emit(dir < 0 ? evSOF : evEOF);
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
		eTrace(EXT3_TAG "%s", text.c_str());
	else if (key == "PLAYBACK_SEEK" || key == "PLAYBACK_SEEK_ABS")
		eDebug(EXT3_TAG "%s", text.c_str());
	else if (key == "c_l")
	{
		/* the chapters of the file as marks, as servicemp3 does; the start of the file needs none */
		bool added = false;
		for (size_t i = 0; m_pip_decoder < 0 && i < v.arr.size(); ++i)
		{
			const pts_t where = (pts_t)v.arr[i].getNum("s") * 90;
			if (where <= 0 || !m_chapter_marks.insert(where).second)
				continue;
			bool known = false;
			auto range = m_cue_entries.equal_range(where);
			for (auto e = range.first; e != range.second; ++e)
				known = known || e->second == 2;
			if (!known)
			{
				m_cue_entries.insert(std::make_pair(where, 2u));
				added = true;
			}
		}
		if (added)
		{
			eTrace(EXT3_TAG "%zu chapters", m_chapter_marks.size());
			emit(evCuesheetChanged);
		}
	}
	else if (key == "cover")
	{
		/* {}: there is none */
		if (!v.getStr("file").empty())
			emit(evUpdateIDv3Cover);
	}
	else if (key == "a_m")
		eTrace(EXT3_TAG "%s", text.c_str());
	else if (key == "PLAYBACK_STOP" || key == "s_c" || key == "s_s" || key == "BR" ||
		key == "EXTENDED")
	{
	}
}

void eServiceExt3::poll()
{
	++m_tick;
	/* nothing is known while the stream is opened: 0, repeated as the indicator takes no event in its first second */
	if (!m_playing)
	{
		if (m_buffering && m_tick % 5 == 0)
			reportBuffer(0);
		return;
	}
	send("j\n");
	if (m_tick % 5 == 0)
		send("BR\n");
	/* reads of /proc entries of the video driver: it can hold them for a while, and this is the main thread */
	if (m_tick == 10 || m_tick == 25 || m_tick == 100)
	{
		/* what the video driver made of the stream: it makes the HDMI HDR signal from it (raw eotf: 0 SDR, 1 HLG, 2 ST2084) */
		std::string eotf, gamma;
		std::ifstream f1("/proc/stb/vmpeg/0/eotf"), f2("/proc/stb/vmpeg/0/gamma");
		std::getline(f1, eotf);
		std::getline(f2, gamma);
		eTrace(EXT3_TAG "video driver: eotf '%s', gamma '%s' (player says gamma %d)", eotf.c_str(), gamma.c_str(), m_gamma);
		/* the HDMI side: what the box was told to send (hdmi_hdrtype, hdr10_support) and what the TV can take */
		static const char *procs[] = { "/proc/stb/video/hdmi_hdrtype", "/proc/stb/hdmi/hdr10_support", "/proc/stb/hdmi/hlg_support", "/proc/stb/hdmi/hdr10_support_choices", "/proc/stb/video/hdmi_colorspace", "/proc/stb/video/hdmi_colorimetry",
			"/proc/stb/vmpeg/0/framerate", "/proc/stb/vmpeg/0/fallback_framerate", "/proc/stb/vmpeg/0/progressive", "/proc/stb/video/videomode", "/proc/stb/video/videomode_24hz" };
		for (size_t i = 0; i < sizeof(procs) / sizeof(procs[0]); ++i)
		{
			std::string v;
			std::ifstream f(procs[i]);
			if (f && std::getline(f, v))
				eTrace(EXT3_TAG "%s: '%s'", procs[i], v.c_str());
		}
	}
	if (m_tick % 5 == 0)
	{
		if (m_length_ms <= 0 && m_tick % 25 == 0)
			send("l\n");
		if (m_audio.empty() && m_tick < 100)
			send("al\nac\n");
		else if (m_tick % 10 == 0)
			send("ac\n"); /* the live channel count and codec name (DD+ to Atmos on the same track) */
		/* the HDR type is found in the packets, some time after the start: ask again, in case the player's own message was missed */
		if (m_tick % 10 == 0 && m_tick <= 300)
			send("vc\n");
		if (m_player_subs.empty() && m_tick < 100)
			send("sl\n");
	}
}

/* ---- audio delay: the delay of the audio decoder of the box, as eServiceMP3 sets it */

void eServiceExt3::setAC3Delay(int delay)
{
	m_ac3_delay = delay;
	if (m_playing && !m_stopped && m_pip_decoder < 0)
		eTSMPEGDecoder::setHwAC3Delay(delay + eConfigManager::getConfigIntValue("config.av.generalAC3delay"));
}

void eServiceExt3::setPCMDelay(int delay)
{
	m_pcm_delay = delay;
	if (m_playing && !m_stopped && m_pip_decoder < 0)
		eTSMPEGDecoder::setHwPCMDelay(delay + eConfigManager::getConfigIntValue("config.av.generalPCMdelay"));
}

/* ---- cue sheet: the ".cuts" file next to a recording or media file, records of big endian 64 bit pts and 32 bit type */

std::string eServiceExt3::cutsFile() const
{
	std::string path = startsWith(m_url, "file://") ? m_url.substr(7) : m_url;
	if (path.empty() || path.find("://") != std::string::npos)
		return std::string();
	return path + ".cuts";
}

void eServiceExt3::loadCuesheet()
{
	std::string filename = cutsFile();
	if (filename.empty() || m_pip_decoder >= 0)
		return;
	FILE *f = fopen(filename.c_str(), "rb");
	if (!f)
		return;
	unsigned long long where;
	unsigned int what;
	while (fread(&where, sizeof(where), 1, f) == 1 && fread(&what, sizeof(what), 1, f) == 1)
	{
		what = ntohl(what);
		if (what > 3)
			break;
		m_cue_entries.insert(std::make_pair((pts_t)be64toh(where), what));
	}
	fclose(f);
	eTrace(EXT3_TAG "%s: %zu entries", filename.c_str(), m_cue_entries.size());
}

/* only what was changed with setCutList: a file that was merely read is left as it is */
/* The buffer level of a stream. It is told only while the stream starts or has run dry: then it is what has been read
 * ahead of the position, 2 s being full. While it plays it is 100: how far a live stream is ahead is up to the server,
 * and one that stays 1.5 s ahead is not buffering at 75%. */
bool eServiceExt3::isNetworkStream() const
{
	return m_url.find("://") != std::string::npos && !startsWith(m_url, "file://");
}

void eServiceExt3::startBuffering()
{
	m_buffering = true;
	m_buffer_pos_ms = -1;
	m_buffer_since_us = g_get_monotonic_time();
	m_buffer_event_us = 0;
	reportBuffer(0);
}

void eServiceExt3::endBuffering()
{
	if (!m_buffering)
		return;
	m_buffering = false;
	reportBuffer(100);
	if (!m_play_started)
	{
		m_play_started = true;
		emit(evGstreamerPlayStarted);
	}
}

void eServiceExt3::updateBuffer(int pos_ms, int ahead_ms)
{
	if (!m_buffering)
		return;
	if (m_buffer_pos_ms < 0)
		m_buffer_pos_ms = std::max(pos_ms, 0);
	/* it plays; or it has enough; or its position never moves */
	else if (pos_ms > m_buffer_pos_ms || ahead_ms >= 2000 || g_get_monotonic_time() - m_buffer_since_us > 15 * G_USEC_PER_SEC)
	{
		endBuffering();
		return;
	}
	reportBuffer(std::min(std::max(ahead_ms, 0) / 20, 99));
}

void eServiceExt3::reportBuffer(int percent)
{
	const gint64 now = g_get_monotonic_time();
	if (percent < 100 && now - m_buffer_event_us < G_USEC_PER_SEC)
		return;
	m_buffer_percent = percent;
	m_buffer_event_us = now;
	emit(evBuffering);
}

/* left or right of a track with a language on each channel; it acts on decoded sound, not on passthrough */
RESULT eServiceExt3::selectChannel(int i)
{
	if (i < LEFT || i > RIGHT || m_pip_decoder >= 0)
		return -1;
	m_audio_channel = i;
	send("am" + std::to_string(i) + "\n"); /* before the start of the player it comes with its options */
	return 0;
}

void eServiceExt3::saveCuesheet()
{
	if (!m_cuesheet_changed)
		return;
	m_cuesheet_changed = false;
	std::string filename = cutsFile();
	/* not for a file that is gone (deleted while it played) */
	if (filename.empty() || ::access(filename.substr(0, filename.size() - 5).c_str(), R_OK))
		return;
	/* the chapters come with the file every time, they are not saved */
	std::multimap<pts_t, unsigned int> entries;
	for (std::multimap<pts_t, unsigned int>::const_iterator i = m_cue_entries.begin(); i != m_cue_entries.end(); ++i)
		if (i->second != 2 || !m_chapter_marks.count(i->first))
			entries.insert(*i);
	if (entries.empty())
	{
		::unlink(filename.c_str());
		return;
	}
	FILE *f = fopen(filename.c_str(), "wb");
	if (!f)
	{
		eDebug(EXT3_TAG "cannot write %s: %m", filename.c_str());
		return;
	}
	for (std::multimap<pts_t, unsigned int>::const_iterator i = entries.begin(); i != entries.end(); ++i)
	{
		unsigned long long where = htobe64(i->first);
		unsigned int what = htonl(i->second);
		fwrite(&where, sizeof(where), 1, f);
		fwrite(&what, sizeof(what), 1, f);
	}
	fclose(f);
}

PyObject *eServiceExt3::getCutList()
{
	ePyObject list = PyList_New(0);
	for (std::multimap<pts_t, unsigned int>::const_iterator i = m_cue_entries.begin(); i != m_cue_entries.end(); ++i)
	{
		ePyObject tuple = PyTuple_New(2);
		PyTuple_SET_ITEM(tuple, 0, PyLong_FromLongLong(i->first));
		PyTuple_SET_ITEM(tuple, 1, PyLong_FromLong(i->second));
		PyList_Append(list, tuple);
		Py_DECREF(tuple);
	}
	return list;
}

void eServiceExt3::setCutList(ePyObject list)
{
	if (!PyList_Check(list))
		return;
	m_cue_entries.clear();
	int size = PyList_Size(list);
	for (int i = 0; i < size; ++i)
	{
		ePyObject tuple = PyList_GET_ITEM(list, i);
		if (!PyTuple_Check(tuple) || PyTuple_Size(tuple) != 2)
			continue;
		ePyObject pts = PyTuple_GET_ITEM(tuple, 0), type = PyTuple_GET_ITEM(tuple, 1);
		if (PyLong_Check(pts) && PyLong_Check(type))
			m_cue_entries.insert(std::make_pair((pts_t)PyLong_AsLongLong(pts), (unsigned int)PyLong_AsLong(type)));
	}
	m_cuesheet_changed = true;
	emit(evCuesheetChanged);
}

/* ---- position, seek, pause */

int eServiceExt3::positionMs()
{
	if (!m_pos_valid)
		return 0;
	int ms = m_pos_ms;
	/* not while the player winds: it reports the keyframe on screen, carried on by the speed the position
	 * ran ahead (at 128x by up to two minutes) and fell back with the next report */
	if (m_playing && !m_paused && !(m_wind && !m_wind_jumps))
	{
		gint64 d = (g_get_monotonic_time() - m_pos_stamp_us) / 1000;
		d = std::min<gint64>(std::max<gint64>(d, 0), 1000);
		if (m_slow > 1)
			d /= m_slow;
		ms += (int)d;
		ms = std::max(0, m_length_ms > 0 ? std::min(ms, m_length_ms) : ms);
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
	/* also without a length (catchup, live), as eServiceMP3: without it the skins and plugins do not ask for the play
	 * position. A seek in such a stream still fails in seekTo() / seekRelative() */
	/* 2: fast winding (InfoBarSeek) */
	return m_playing ? (m_length_ms > 0 ? 3 : 1) : 0;
}

RESULT eServiceExt3::seekTo(pts_t to)
{
	if (!m_playing || m_length_ms <= 0)
		return -1;
	/* slow motion ends first: its resume seeks to the picture, the seek asked for comes after */
	if (m_slow)
		unpause();
	int ms = (int)(to / 90);
	/* negative: from the end (InfoBar does this when a winding reaches it) */
	if (to < 0)
		ms = std::max(0, m_length_ms + ms - 5000);
	if (to < 0)
		endWinding();
	eDebug(EXT3_TAG "seek to %d s (at %d ms of %d ms)", ms / 1000, positionMs(), m_length_ms);
	send("gc" + std::to_string(ms / 1000) + "\n");
	m_pos_ms = ms;
	m_pos_stamp_us = g_get_monotonic_time();
	clearSubtitles();
	if (m_wind)
		startJumps(m_wind); /* the seek ends the winding of the player: it goes on from here by jumps */
	return 0;
}

RESULT eServiceExt3::seekRelative(int direction, pts_t to)
{
	if (!m_playing || m_length_ms <= 0)
		return -1;
	/* slow motion ends first: its resume seeks to the picture, the seek asked for comes after */
	if (m_slow)
		unpause();
	int sec = (int)(direction * (to / 90000));
	if (!sec)
		return 0;
	eDebug(EXT3_TAG "seek by %d s (at %d ms of %d ms)", sec, positionMs(), m_length_ms);
	send("kc" + std::to_string(sec) + "\n");
	m_pos_ms = std::max(0, positionMs() + sec * 1000);
	m_pos_stamp_us = g_get_monotonic_time();
	clearSubtitles();
	if (m_wind)
		startJumps(m_wind);
	return 0;
}

RESULT eServiceExt3::setTrickmode(int trick) { return -1; }

/* the DVB output has none: only with the HiSilicon AVPLAY output */
RESULT eServiceExt3::setSlowMotion(int ratio)
{
	if (!m_avplay)
		return -1;
	if (ratio == 0 || ratio == 1)
		return unpause();
	if (!m_playing || m_video.description.empty())
		return -1;
	m_pos_ms = positionMs();
	m_pos_stamp_us = g_get_monotonic_time();
	endWinding();
	m_paused = false;
	m_slow = ratio;
	send("m" + std::to_string(ratio) + "\n");
	return 0;
}

RESULT eServiceExt3::setFastForward(int ratio)
{
	if (ratio == 0 || ratio == 1)
		return unpause();
	if (!m_playing || !m_pos_valid || m_length_ms <= 0)
		return -1;
	if (m_slow)
		unpause();
	/* the player winds on the keyframes of the picture; audio only goes by jumps.
	 * /tmp/ffplayer_no_trick: jumps always, to compare */
	if (m_trick_ok && !m_video.description.empty() && access("/tmp/ffplayer_no_trick", F_OK) != 0)
		startTrick(ratio);
	else
		startJumps(ratio);
	return 0;
}

void eServiceExt3::startTrick(int ratio)
{
	m_pos_ms = positionMs();
	m_pos_stamp_us = g_get_monotonic_time();
	m_wind_timer->stop();
	m_wind = ratio;
	m_wind_jumps = false;
	m_paused = false;
	clearSubtitles();
	eTrace(EXT3_TAG "wind %dx on keyframes from %d ms", ratio, m_pos_ms);
	send((ratio > 0 ? "f" : "b") + std::to_string(std::abs(ratio)) + "\n");
}

void eServiceExt3::startJumps(int ratio)
{
	m_pos_ms = positionMs();
	m_pos_stamp_us = g_get_monotonic_time();
	/* the player does not seek while paused, and ends a winding of its own with c */
	if (m_paused || (m_wind && !m_wind_jumps))
		send("c\n");
	m_paused = false;
	m_wind = ratio;
	m_wind_jumps = true;
	eTrace(EXT3_TAG "wind %dx by jumps from %d ms", ratio, m_pos_ms);
	/* a seek in a network stream takes longer than in a file */
	m_wind_timer->start(m_url.find("://") != std::string::npos && m_url.compare(0, 7, "file://") != 0 ? 1000 : 500, false);
}

void eServiceExt3::jump()
{
	if (!m_playing || !m_wind || !m_wind_jumps || m_length_ms <= 0)
	{
		endWinding();
		return;
	}
	gint64 now = g_get_monotonic_time();
	/* the time since the last jump at the speed asked for, what played meanwhile included */
	int ms = m_pos_ms + (int)((now - m_pos_stamp_us) / 1000) * m_wind;
	bool end = m_wind > 0 && ms >= m_length_ms - 2000;
	bool start = m_wind < 0 && ms <= 0;
	if (end || start)
	{
		endWinding();
		emit(end ? evEOF : evSOF);
		return;
	}
	m_pos_ms = ms;
	m_pos_stamp_us = now;
	send("gc" + std::to_string(ms / 1000) + "\n");
	clearSubtitles();
}

/* forgets a winding, the player is not told */
void eServiceExt3::endWinding()
{
	m_wind_timer->stop();
	m_wind = 0;
	m_wind_jumps = false;
	m_slow = 0;
}

RESULT eServiceExt3::pause()
{
	if (!m_playing)
		return -1;
	m_pos_ms = positionMs();
	m_pos_stamp_us = g_get_monotonic_time();
	/* a winding of the player ends with the pause, its picture stays */
	endWinding();
	m_paused = true;
	send("p\n");
	return 0;
}

RESULT eServiceExt3::unpause()
{
	if (!m_playing)
		return -1;
	m_pos_ms = m_paused ? m_pos_ms : positionMs();
	endWinding();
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
	case sVideoType:
	{
		/* the stream type numbers of the video decoder (VIDEO_CODEC_DISPLAY of the skin converters); -1 unknown */
		const std::string &e = m_video.description;
		if (e == "V_MPEG2") return 0;
		if (e == "V_MPEG4/ISO/AVC") return 1;
		if (e == "V_H263") return 2;
		if (e == "V_VC1" || e == "V_WMV") return 3;
		if (e == "V_MPEG4") return 4;
		if (e == "V_MPEG1") return 6;
		if (e == "V_HEVC") return 7;
		if (e == "V_VP8") return 8;
		if (e == "V_VP9") return 9;
		return -1;
	}
	case sGamma: return m_gamma;
	case sVideoBitrate: return m_br_video_kbps;
	case sAudioBitrate: return m_br_audio_kbps;
	case sHDRType:
		/* sGamma 0 SDR, 1 HDR, 2 HDR10, 3 HLG -> sHDRType 0 SDR, 1 HDR10, 2 HLG, 3 HDR */
		switch (m_gamma)
		{
		case 1: return 3;
		case 2: return 1;
		case 3: return 2;
		default: return 0;
		}
	case sAspect:
	{
		if (m_height <= 0 || m_width <= 0)
			return -1;
		float aspect = m_width / (float)m_height;
		/* the sample aspect ratio: anamorphic SD (720x576 shown as 16:9) is wide although its pixels are not */
		if (m_video.sar_num > 0 && m_video.sar_den > 0)
			aspect = aspect * m_video.sar_num / (float)m_video.sar_den;
		return aspect > 1.37 ? 3 : 1;
	}
	case sTimeCreate:
	case sIsCrypted:
		return 0;
	case sSID: return m_ref.getData(1);
	case sVideoPID: case sAudioPID: case sPCRPID: case sPMTPID: case sTXTPID: case sONID: case sTSID: case sNamespace:
		return -1;
	/* the kinds of the answers, as servicemp3 and serviceapp give them: strings come from getInfoString, objects from getInfoObject */
	case sTagTitle: case sTagArtist: case sTagAlbum: case sTagTitleSortname: case sTagArtistSortname: case sTagAlbumSortname:
	case sTagDate: case sTagComposer: case sTagGenre: case sTagComment: case sTagExtendedComment: case sTagLocation:
	case sTagHomepage: case sTagDescription: case sTagVersion: case sTagISRC: case sTagOrganization: case sTagCopyright:
	case sTagCopyrightURI: case sTagContact: case sTagLicense: case sTagLicenseURI: case sTagCodec: case sTagAudioCodec:
	case sTagVideoCodec: case sTagEncoder: case sTagLanguageCode: case sTagKeywords: case sTagChannelMode: case sUser+12:
		return resIsString;
	case sTagTrackGain: case sTagTrackPeak: case sTagAlbumGain: case sTagAlbumPeak: case sTagReferenceLevel:
	case sTagBeatsPerMinute: case sTagImage: case sTagPreviewImage: case sTagAttachment:
		return resIsPyObject;
	case sTagTrackNumber: return fileTagNumber("track", 0);
	case sTagTrackCount: return fileTagNumber("track", 1);
	case sTagAlbumVolumeNumber: return fileTagNumber("disc", 0);
	case sTagAlbumVolumeCount: return fileTagNumber("disc", 1);
	case sTagBitrate: case sTagNominalBitrate: return fileTagNumber("bitrate", 0);
	case sTagMinimumBitrate: case sTagMaximumBitrate: case sTagSerial: case sTagEncoderVersion: case sTagCRC:
		return 0;
	case sBuffer: return m_buffer_percent;
	}
	return iServiceInformation::getInfo(w);
}

std::string eServiceExt3::getInfoString(int w)
{
	switch (w)
	{
	case sServiceref: return m_ref.toString();
	case sProvider:
		if (m_ref.path.find("://") != std::string::npos)
			return m_ref.prov.empty() ? "IPTV" : m_ref.prov;
		return "FILE";
	/* what the stream says now (radio text, ICY) comes before the tags of the file */
	case sTagTitle: return m_tag_title.empty() ? fileTag("title") : m_tag_title;
	case sTagArtist: return m_tag_artist.empty() ? fileTag("artist") : m_tag_artist;
	case sTagComment: return m_tag_comment.empty() ? fileTag("comment") : m_tag_comment;
	case sTagAlbum: return fileTag("album");
	case sTagTitleSortname: return fileTag("title-sort");
	case sTagArtistSortname: return fileTag("artist-sort");
	case sTagAlbumSortname: return fileTag("album-sort");
	case sTagDate:
	{
		/* the year, as servicemp3 */
		std::string d = fileTag("date");
		return d.size() > 4 ? d.substr(0, 4) : d;
	}
	case sTagComposer: return fileTag("composer");
	case sTagGenre: return fileTag("genre");
	case sTagCopyright: return fileTag("copyright");
	case sTagEncoder: return fileTag("encoder");
	case sTagLanguageCode: return fileTag("language");
	case sTagDescription: return fileTag("description");
	case sTagOrganization: return fileTag("publisher");
	case sTagISRC: return fileTag("isrc");
	case sTagKeywords: return fileTag("keywords");
	case sUser+12: return m_error_message;
	case sVideoInfo:
	{
		char buff[100];
		snprintf(buff, sizeof(buff), "%d|%d|%d|%d|%d|%d", m_width, m_height, m_framerate, m_progressive, getInfo(sAspect), m_gamma);
		return buff;
	}
	case sTagVideoCodec:
	{
		/* "HEVC Main 10@5.1 10 bit DV8" */
		std::string codec = cleanCodec(m_video.description);
		if (codec.empty())
			return "";
		size_t slash = codec.find('/');
		if (slash != std::string::npos && codec.compare(0, 5, "MPEG4") != 0)
			codec.erase(slash);
		if (codec == "MPEG4/ISO/AVC")
			codec = "H.264";
		if (!m_video.profile.empty())
			codec += " " + m_video.profile;
		if (m_video.bit_depth > 8)
			codec += " " + std::to_string(m_video.bit_depth) + " bit";
		if (m_video.dolby_vision > 0)
			codec += " DV" + std::to_string(m_video.dolby_vision);
		return codec;
	}
	case sTagCodec:
	case sTagAudioCodec:
	{
		/* the codec as the audio selection shows it, with the sample rate */
		int n = getCurrentTrack();
		if (n < 0 || n >= (int)m_audio.size())
			return "";
		std::string codec = audioDescription(m_audio[n]);
		if (m_audio[n].sample_rate > 0)
			codec += " " + std::to_string(m_audio[n].sample_rate / 1000) + "." + std::to_string(m_audio[n].sample_rate % 1000 / 100) + " kHz";
		return codec;
	}
	}
	return iServiceInformation::getInfoString(w);
}

std::string eServiceExt3::fileTag(const char *key) const
{
	std::map<std::string, std::string>::const_iterator i = m_file_tags.find(key);
	return i == m_file_tags.end() ? std::string() : i->second;
}

/* "3/12": part 0 is the 3, part 1 the 12; a plain number has only part 0 */
int eServiceExt3::fileTagNumber(const char *key, int part) const
{
	std::string t = fileTag(key);
	if (t.empty())
		return 0;
	if (!part)
		return atoi(t.c_str());
	size_t slash = t.find('/');
	return slash == std::string::npos ? 0 : atoi(t.c_str() + slash + 1);
}

ePtr<iServiceInfoContainer> eServiceExt3::getInfoObject(int w)
{
	const char *key = NULL;
	switch (w)
	{
	case sTagTrackGain: key = "rg_track_gain"; break;
	case sTagTrackPeak: key = "rg_track_peak"; break;
	case sTagAlbumGain: key = "rg_album_gain"; break;
	case sTagAlbumPeak: key = "rg_album_peak"; break;
	case sTagBeatsPerMinute: key = "bpm"; break;
	}
	/* "-6.5 dB" and "0.98" are both read by atof */
	double value = key ? atof(fileTag(key).c_str()) : 0.0;
	ePtr<iServiceInfoContainer> container = new eExt3InfoContainer(value);
	return container;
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
	info.m_description = audioDescription(m_audio[n]);
	info.m_language = m_audio[n].language;
	info.m_pid = m_audio[n].id;
	info.m_channels = m_audio[n].channels > 0 ? m_audio[n].channels : 0;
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
	m_audio_pending_id = m_audio_current_id;
	m_audio_pending_until_us = g_get_monotonic_time() + 4000000;
	m_br_a_prev = -1; /* another track: the counter starts over */
	m_br_audio_kbps = -1;
	setCacheEntry(true, (int)i);
	/* a live stream that is started again keeps this track, not the one given with the url */
	for (size_t n = 0; n + 1 < m_player_args.size(); n += 2)
		if (m_player_args[n] == "-t")
			m_player_args[n + 1] = std::to_string(i);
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
	eTrace(EXT3_TAG "enable subtitle %d: %s %s lang=%s id=%d", m_sub_current, s.description.c_str(), s.path.c_str(), s.language.c_str(), s.id);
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
		eTrace(EXT3_TAG "loaded %d subtitle cues from %s", (int)m_text_pages.size(), s.path.c_str());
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
	: m_ref(ref), m_state(stateIdle), m_error(0), m_simulate(false), m_pump(eApp, 1, "ffrecord"),
	  m_link(NULL), m_thread(NULL), m_tstate(new eExt3ThreadState())
{
	setPath(ref.path);
	CONNECT(m_pump.recv_msg, eServiceExt3Record::gotMessage);
}

void eServiceExt3Record::setPath(const std::string &path)
{
	m_path = path;
	m_options.clear();
	std::vector<std::string> playerArgs;
	parsePath(path, m_url, m_useragent, m_headers, &playerArgs);
	/* the DASH keys and representations of the url, as options of the demuxer of the recorder (-5 -6 -7 -0 -1 of the player) */
	for (size_t i = 0; i + 1 < playerArgs.size(); i += 2)
	{
		const std::string &f = playerArgs[i];
		const char *name = f == "-5" ? "cenc_decryption_key" : f == "-6" ? "cenc_decryption_video_key" :
			f == "-7" ? "cenc_decryption_audio_key" : f == "-0" ? "video_rep_index" : f == "-1" ? "audio_rep_index" : NULL;
		if (name && playerArgs[i + 1].find('\n') == std::string::npos)
			m_options += std::string(name) + "=" + playerArgs[i + 1] + "\n";
		else if (f == "-f" && playerArgs[i + 1].find('\n') == std::string::npos)
			m_options += playerArgs[i + 1] + "\n"; /* sapp_ffmpeg_option: name=value */
	}
	/* the ClearKey keys per KID (--key kid:key of the player): kid=key:kid=key for the DASH (cenc_decryption_keys) and
	 * MP4 (decryption_keys) demuxers, and for the fMP4 segments of HLS */
	{
		std::string list, seg;
		for (size_t i = 0; i + 1 < playerArgs.size(); i += 2)
		{
			if (playerArgs[i] != "--key")
				continue;
			std::string pair = playerArgs[i + 1];
			size_t c = pair.find(':');
			list += (list.empty() ? "" : ":") + pair.substr(0, c) + "=" + pair.substr(c + 1);
			seg += (seg.empty() ? "" : "\\:") + pair.substr(0, c) + "\\=" + pair.substr(c + 1);
		}
		if (!list.empty())
		{
			m_options += "cenc_decryption_keys=" + list + "\n";
			m_options += "decryption_keys=" + list + "\n";
			m_options += "seg_format_options=decryption_keys=" + seg + "\n";
		}
	}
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
	eTrace(EXT3_TAG "record prepare %s", filename);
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
	std::string url, useragent, headers, options, filename;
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
	m_state = stateRecording;
	if (eExt3Resolver::wanted(m_ref.path))
		m_resolver.reset(new eExt3Resolver(m_ref.path, sigc::mem_fun(*this, &eServiceExt3Record::resolved)));
	else
		startThread();
	return 0;
}

/* the script of a resolve:// reference has ended */
void eServiceExt3Record::resolved(const std::string &path)
{
	m_resolver.reset();
	if (m_state != stateRecording)
		return;
	if (path.empty())
	{
		m_error = 1;
		m_event((iRecordableService*)this, evRecordFailed);
		return;
	}
	setPath(path);
	startThread();
}

void eServiceExt3Record::startThread()
{
	m_link = new eExt3Link(&m_pump);
	if (shareable(m_path))
	{
		/* this recording holds the connection, playback of the same url reads it from a loopback port */
		m_stream = eSharedStream::create(m_ref.path);
		if (m_stream)
			eTrace(EXT3_TAG "recording %s, sharing its connection with playback", m_ref.path.c_str());
	}
	RecordThreadArgs *ta = new RecordThreadArgs();
	ta->api = m_module->api();
	ta->url = m_url;
	ta->useragent = m_useragent;
	ta->headers = m_headers;
	ta->options = m_options;
	ta->filename = m_filename;
	ta->link = m_link;
	ta->state = m_tstate;
	ta->context = m_link;
	ta->cb = recordCallback;
	ta->feed = m_stream ? feedCallback : NULL;
	ta->feed_context = m_stream.get();
	m_thread = g_thread_new("ffrecord", recordThread, ta);
}

gpointer eServiceExt3Record::recordThread(gpointer data)
{
	RecordThreadArgs *ta = static_cast<RecordThreadArgs*>(data);
	int ret = ta->api->record(ta->url.c_str(), ta->useragent.c_str(), ta->headers.c_str(), ta->options.c_str(), ta->filename.c_str(), &ta->state->stop, ta->cb, ta->context, ta->feed, ta->feed_context);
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
			eTrace(EXT3_TAG "record: the source is gone, connecting again (%d)", m.value2);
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
			eTrace(EXT3_TAG "record: the source ended");
			m_event((iRecordableService*)this, evRecordStopped);
			break;
		}
	}
}

RESULT eServiceExt3Record::stop()
{
	if (m_state == stateIdle)
		return -1;
	m_resolver.reset();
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