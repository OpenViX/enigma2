#ifndef __sharedstream_h
#define __sharedstream_h

#include <glib.h>
#include <gio/gio.h>
#include <string>
#include <list>
#include <deque>
#include <memory>
#include <utility>

struct eSharedStreamClient;

/* One provider connection used by playback and recording together (config.recording.iptv_single_connection).
 * Whoever holds the connection (playback, or a recording when it started first) feeds every byte it receives to
 * an eSharedStream. The stream serves them on a loopback http port, so the other side simply opens
 * http://127.0.0.1:<port>/ and runs its usual souphttpsrc pipeline. At most one stream exists per url. */
class eSharedStream
{
public:
		/* NULL if a stream for this url exists already or the port cannot be opened */
	static std::shared_ptr<eSharedStream> create(const std::string &url);
	static std::shared_ptr<eSharedStream> find(const std::string &url);
		/* the loopback url of the stream of this url, or empty */
	static std::string urlFor(const std::string &url);

		/* any thread; never blocks on a client */
	void feed(const guint8 *data, gsize size);
		/* stops serving: clients are disconnected, the url is free again. The owner calls it when it gives up the connection */
	void close();
	~eSharedStream();

private:
	eSharedStream(const std::string &url);
	bool start();
	bool flushClient(eSharedStreamClient *c);
	static gpointer acceptThread(gpointer data);
	static gpointer sendThread(gpointer data);

	std::string m_url;
	GMutex m_lock; /* guards everything below */
	GCond m_cond; /* a client has data waiting */
	bool m_closed;
	GSocket *m_socket;
	GCancellable *m_cancel;
	GThread *m_accept_thread;
	GThread *m_send_thread;
	int m_port;
	std::list<eSharedStreamClient*> m_clients;
		/* the last seconds of the stream, sent to a client when it connects: it fills its buffer at once, as it does from a provider's start-up burst */
	std::deque<std::pair<gint64, std::string> > m_history;
		/* diagnostics: what the stream looks like where it comes in */
	gint64 m_diag_last, m_diag_report, m_diag_max_gap;
	guint64 m_diag_bytes, m_diag_chunks;
};

#endif
