#include <lib/service/sharedstream.h>
#include <lib/base/eerror.h>

#include <map>

struct eSharedStreamClient
{
	GSocket *sock;
	std::string pending;
	size_t sent; /* bytes of pending already sent */
	bool ready; /* has been given the history, now gets the live stream */
	eSharedStreamClient() : sock(NULL), sent(0), ready(false) {}
};

namespace {

GMutex s_registry_lock;
std::map<std::string, std::shared_ptr<eSharedStream> > s_streams;

	/* a player that stops reading (paused, buffering) is disconnected rather than allowed to queue without limit */
const gsize CLIENT_MAX_PENDING = 32 * 1024 * 1024;
	/* The stream arrives in real time and in bursts, so a player fed live runs dry on every late burst and shutters.
	 * A new player is therefore started CUSHION_US behind live: it gets the last CUSHION_US of the stream at once and
	 * then everything as it arrives, and as it plays in real time it keeps that cushion. If the stream has not run that
	 * long yet (the recording just started) the player waits until it has. */
const gint64 CUSHION_US = 1500 * 1000;
const gint64 HISTORY_US = CUSHION_US + 500 * 1000;


	/* the history from the first transport stream packet boundary, empty if there is none yet */
std::string alignedHistory(const std::deque<std::pair<gint64, std::string> > &history)
{
	std::string h;
	for (const std::pair<gint64, std::string> &e : history)
		h += e.second;
	size_t off = 0;
	while (off + 2 * 188 < h.size() && !(h[off] == 0x47 && h[off + 188] == 0x47 && h[off + 376] == 0x47))
		++off;
	if (off + 2 * 188 < h.size())
		return h.substr(off);
	return std::string();
}

}

eSharedStream::eSharedStream(const std::string &url)
	: m_url(url), m_closed(false), m_socket(NULL), m_cancel(NULL), m_accept_thread(NULL), m_send_thread(NULL), m_port(0),
	  m_diag_last(0), m_diag_report(0), m_diag_max_gap(0), m_diag_bytes(0), m_diag_chunks(0)
{
	g_mutex_init(&m_lock);
	g_cond_init(&m_cond);
}

eSharedStream::~eSharedStream()
{
	close();
	g_cond_clear(&m_cond);
	g_mutex_clear(&m_lock);
}

std::shared_ptr<eSharedStream> eSharedStream::create(const std::string &url)
{
	std::shared_ptr<eSharedStream> stream;
	g_mutex_lock(&s_registry_lock);
	if (s_streams.find(url) == s_streams.end())
	{
		stream.reset(new eSharedStream(url));
		if (stream->start())
			s_streams[url] = stream;
		else
		{
			stream->m_closed = true; /* nothing to close, and the registry lock is held */
			stream.reset();
		}
	}
	g_mutex_unlock(&s_registry_lock);
	return stream;
}

std::shared_ptr<eSharedStream> eSharedStream::find(const std::string &url)
{
	std::shared_ptr<eSharedStream> stream;
	g_mutex_lock(&s_registry_lock);
	std::map<std::string, std::shared_ptr<eSharedStream> >::iterator it = s_streams.find(url);
	if (it != s_streams.end())
		stream = it->second;
	g_mutex_unlock(&s_registry_lock);
	return stream;
}

std::string eSharedStream::urlFor(const std::string &url)
{
	std::shared_ptr<eSharedStream> stream = find(url);
	if (!stream)
		return std::string();
	return "http://127.0.0.1:" + std::to_string(stream->m_port) + "/";
}

bool eSharedStream::start()
{
	GError *err = NULL;
	GSocket *s = g_socket_new(G_SOCKET_FAMILY_IPV4, G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT, &err);
	if (!s)
	{
		eDebug("[eSharedStream] cannot create socket: %s", err ? err->message : "?");
		g_clear_error(&err);
		return false;
	}
	GInetAddress *lo = g_inet_address_new_loopback(G_SOCKET_FAMILY_IPV4);
	GSocketAddress *addr = g_inet_socket_address_new(lo, 0);
	g_object_unref(lo);
	bool ok = g_socket_bind(s, addr, TRUE, &err) && g_socket_listen(s, &err);
	g_object_unref(addr);
	int port = 0;
	if (ok)
	{
		GSocketAddress *local = g_socket_get_local_address(s, &err);
		if (local)
		{
			port = g_inet_socket_address_get_port(G_INET_SOCKET_ADDRESS(local));
			g_object_unref(local);
		}
	}
	if (!port)
	{
		eDebug("[eSharedStream] cannot listen: %s", err ? err->message : "?");
		g_clear_error(&err);
		g_object_unref(s);
		return false;
	}
	m_socket = s;
	m_cancel = g_cancellable_new();
	m_port = port;
	m_accept_thread = g_thread_new("sharedstream-accept", acceptThread, this);
	m_send_thread = g_thread_new("sharedstream-send", sendThread, this);
	eDebug("[eSharedStream] sharing %s on 127.0.0.1:%d, player cushion %d ms", m_url.c_str(), port, (int)(CUSHION_US / 1000));
	return true;
}

void eSharedStream::close()
{
	g_mutex_lock(&m_lock);
	if (m_closed)
	{
		g_mutex_unlock(&m_lock);
		return;
	}
	m_closed = true;
	g_mutex_unlock(&m_lock);

		/* the url is free for a new stream as of now. Keep this object alive until we are done with it. */
	std::shared_ptr<eSharedStream> keep;
	g_mutex_lock(&s_registry_lock);
	std::map<std::string, std::shared_ptr<eSharedStream> >::iterator it = s_streams.find(m_url);
	if (it != s_streams.end() && it->second.get() == this)
	{
		keep = it->second;
		s_streams.erase(it);
	}
	g_mutex_unlock(&s_registry_lock);

	if (m_cancel)
		g_cancellable_cancel(m_cancel);
	g_mutex_lock(&m_lock);
	g_cond_broadcast(&m_cond);
	g_mutex_unlock(&m_lock);
	if (m_accept_thread)
	{
		g_thread_join(m_accept_thread);
		m_accept_thread = NULL;
	}
	if (m_send_thread)
	{
		g_thread_join(m_send_thread);
		m_send_thread = NULL;
	}

	g_mutex_lock(&m_lock);
	std::list<eSharedStreamClient*> clients;
	clients.swap(m_clients);
	m_history.clear();
	g_mutex_unlock(&m_lock);
		/* closing them ends the other side's stream, as the provider closing the connection would */
	for (eSharedStreamClient *c : clients)
	{
		g_socket_close(c->sock, NULL);
		g_object_unref(c->sock);
		delete c;
	}
	if (m_socket)
	{
		g_socket_close(m_socket, NULL);
		g_object_unref(m_socket);
		m_socket = NULL;
	}
	if (m_cancel)
	{
		g_object_unref(m_cancel);
		m_cancel = NULL;
	}
	eDebug("[eSharedStream] closed %s", m_url.c_str());
}

gpointer eSharedStream::acceptThread(gpointer data)
{
	eSharedStream *s = static_cast<eSharedStream*>(data);
	static const char response[] = "HTTP/1.0 200 OK\r\nContent-Type: video/mp2t\r\nCache-Control: no-cache\r\n\r\n";
	while (!g_cancellable_is_cancelled(s->m_cancel))
	{
		GError *err = NULL;
		GSocket *c = g_socket_accept(s->m_socket, s->m_cancel, &err);
		if (!c)
		{
			g_clear_error(&err);
			break;
		}
		g_socket_set_timeout(c, 2);
		std::string request;
		char buf[2048];
		while (request.find("\r\n\r\n") == std::string::npos && request.size() < 8192)
		{
			gssize n = g_socket_receive(c, buf, sizeof(buf), s->m_cancel, &err);
			if (n <= 0)
				break;
			request.append(buf, n);
		}
		if (request.find("\r\n\r\n") == std::string::npos ||
		    g_socket_send(c, response, sizeof(response) - 1, s->m_cancel, &err) < 0)
		{
			g_clear_error(&err);
			g_socket_close(c, NULL);
			g_object_unref(c);
			continue;
		}
		g_socket_set_blocking(c, FALSE);
		eSharedStreamClient *client = new eSharedStreamClient;
		client->sock = c;
		g_mutex_lock(&s->m_lock);
		if (!s->m_history.empty() && g_get_monotonic_time() - s->m_history.front().first >= CUSHION_US)
		{
			client->pending = alignedHistory(s->m_history);
			client->ready = true;
		}
		s->m_clients.push_back(client);
		g_cond_broadcast(&s->m_cond);
		g_mutex_unlock(&s->m_lock);
		eDebug("[eSharedStream] a player connected to %s", s->m_url.c_str());
	}
	return NULL;
}

	/* m_lock held. Sends what the socket takes without blocking; true if the client is gone or cannot keep up */
bool eSharedStream::flushClient(eSharedStreamClient *c)
{
	while (c->sent < c->pending.size())
	{
		GError *err = NULL;
		gssize n = g_socket_send(c->sock, c->pending.data() + c->sent, c->pending.size() - c->sent, NULL, &err);
		if (n < 0)
		{
			bool dead = !g_error_matches(err, G_IO_ERROR, G_IO_ERROR_WOULD_BLOCK);
			g_clear_error(&err);
			if (dead)
				return true;
			break;
		}
		c->sent += n;
	}
	if (c->sent == c->pending.size())
	{
		c->pending.clear();
		c->sent = 0;
	}
	else if (c->sent > 1024 * 1024)
	{
		c->pending.erase(0, c->sent);
		c->sent = 0;
	}
	return c->pending.size() - c->sent > CLIENT_MAX_PENDING;
}

void eSharedStream::feed(const guint8 *data, gsize size)
{
	g_mutex_lock(&m_lock);
	if (m_closed)
	{
		g_mutex_unlock(&m_lock);
		return;
	}
	gint64 now = g_get_monotonic_time();
	if (m_diag_last && now - m_diag_last > m_diag_max_gap)
		m_diag_max_gap = now - m_diag_last;
	m_diag_last = now;
	m_diag_bytes += size;
	++m_diag_chunks;
	if (now - m_diag_report >= 5 * G_USEC_PER_SEC)
	{
		if (m_diag_report)
			eDebug("[eSharedStream] stream in: %llu kbit/s, %llu chunks, longest gap %lld ms, %d player(s)", (unsigned long long)(m_diag_bytes * 8 / 5000), (unsigned long long)m_diag_chunks, (long long)(m_diag_max_gap / 1000), (int)m_clients.size());
		m_diag_report = now;
		m_diag_max_gap = 0;
		m_diag_bytes = 0;
		m_diag_chunks = 0;
	}
	m_history.push_back(std::make_pair(now, std::string(reinterpret_cast<const char*>(data), size)));
	while (!m_history.empty() && now - m_history.front().first > HISTORY_US)
		m_history.pop_front();
	for (std::list<eSharedStreamClient*>::iterator it = m_clients.begin(); it != m_clients.end();)
	{
		eSharedStreamClient *c = *it;
		if (!c->ready)
		{
				/* still waiting for the stream to have run long enough for the cushion */
			if (now - m_history.front().first >= CUSHION_US)
			{
				c->pending = alignedHistory(m_history);
				c->ready = true;
			}
			++it;
			continue;
		}
		c->pending.append(reinterpret_cast<const char*>(data), size);
		if (flushClient(c))
		{
			eDebug("[eSharedStream] a player disconnected from %s", m_url.c_str());
			g_socket_close(c->sock, NULL);
			g_object_unref(c->sock);
			delete c;
			it = m_clients.erase(it);
		}
		else
			++it;
	}
		/* what the socket did not take now is sent by sendThread() as soon as it can */
	g_cond_broadcast(&m_cond);
	g_mutex_unlock(&m_lock);
}

	/* Drains what feed() could not send at once, e.g. a start-up burst. Without it the rest would wait for the next
	 * chunk from the provider, and the player would run dry while the data is still in our queue. */
gpointer eSharedStream::sendThread(gpointer data)
{
	eSharedStream *s = static_cast<eSharedStream*>(data);
	g_mutex_lock(&s->m_lock);
	while (!s->m_closed)
	{
		bool waiting = false;
		for (std::list<eSharedStreamClient*>::iterator it = s->m_clients.begin(); it != s->m_clients.end();)
		{
			eSharedStreamClient *c = *it;
			if (c->sent < c->pending.size() && s->flushClient(c))
			{
				eDebug("[eSharedStream] a player disconnected from %s", s->m_url.c_str());
				g_socket_close(c->sock, NULL);
				g_object_unref(c->sock);
				delete c;
				it = s->m_clients.erase(it);
				continue;
			}
			if (c->sent < c->pending.size())
				waiting = true;
			++it;
		}
		if (waiting)
		{
			g_mutex_unlock(&s->m_lock);
			g_usleep(2000);
			g_mutex_lock(&s->m_lock);
		}
		else
			g_cond_wait_until(&s->m_cond, &s->m_lock, g_get_monotonic_time() + G_USEC_PER_SEC);
	}
	g_mutex_unlock(&s->m_lock);
	return NULL;
}
