#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <linux/dvb/dmx.h>

#include <lib/base/eerror.h>
#include <lib/base/ebase.h>
#include <lib/dvb/demux.h>
#include <lib/dvb/frontendparms.h>
#include <lib/dvb/t2mi.h>
#include <lib/dvb/t2mica.h>

static_assert((int)eT2MIUnpacker::rawPlp == (int)eDVBFrontendParametersSatellite::T2MI_Raw_PLP_Id, "raw PLP id mismatch");

static const size_t T2MI_READ_SIZE = 188 * 512;
static const unsigned long T2MI_DEMUX_BUFFER = 188 * 1024 * 16;

bool eDVBFrontendHasNativeT2MI(int slot)
{
	char path[64];
	snprintf(path, sizeof(path), "/proc/stb/frontend/%d/t2mi", slot);
	return ::access(path, F_OK) == 0;
}

static void t2mi_signal_handler(int)
{
}

static const int T2MI_DETECT_MS = 2000;
/* a slow softcam answers one PID after the other */
static const int T2MI_DETECT_SCRAMBLED_MS = 20000; /* for the first answer */
static const int T2MI_DETECT_NEXT_MS = 10000;      /* for each further one */
static const int T2MI_DETECT_LIMIT_MS = 60000;
static const size_t T2MI_DETECT_PIDS = 32;

eDVBT2MIDetector::eDVBT2MIDetector():
	m_fd(-1), m_hash(0), m_waiting_softcam(false), m_recognised(0),
	m_limit(eTimer::create(eApp)), m_timer(eTimer::create(eApp))
{
	CONNECT(m_timer->timeout, eDVBT2MIDetector::timeout);
	CONNECT(m_limit->timeout, eDVBT2MIDetector::timeout);
}

eDVBT2MIDetector::~eDVBT2MIDetector()
{
	stop();
}

int eDVBT2MIDetector::start(iDVBDemux *demux, const std::vector<int> &pids, const std::set<int> &clear_only, unsigned long hash)
{
	stop();
	m_notifier = 0;
	m_probes.clear();
	m_pids.clear();
	if (pids.empty())
		return -1;
	m_demux = demux;
	m_hash = hash;
	m_waiting_softcam = false;
	m_recognised = 0;
	m_clear_only = clear_only;

	m_fd = static_cast<eDVBDemux*>(demux)->openDemux();
	if (m_fd < 0)
		return -1;
	::fcntl(m_fd, F_SETFL, O_NONBLOCK);
	::ioctl(m_fd, DMX_SET_BUFFER_SIZE, T2MI_DEMUX_BUFFER);

	for (std::vector<int>::const_iterator pid = pids.begin(); pid != pids.end() && m_pids.size() < T2MI_DETECT_PIDS; ++pid)
	{
		if (m_pids.empty())
		{
			struct dmx_pes_filter_params filter;
			memset(&filter, 0, sizeof(filter));
			filter.pid = *pid;
			filter.input = DMX_IN_FRONTEND;
			filter.output = DMX_OUT_TSDEMUX_TAP;
			filter.pes_type = DMX_PES_OTHER;
			filter.flags = DMX_IMMEDIATE_START;
			if (::ioctl(m_fd, DMX_SET_PES_FILTER, &filter) < 0)
			{
				eDebug("[eDVBT2MIDetector] DMX_SET_PES_FILTER pid %04x failed: %m", *pid);
				stop();
				return -1;
			}
		}
		else
		{
			uint16_t value = *pid;
			if (::ioctl(m_fd, DMX_ADD_PID, &value) < 0)
			{
				eDebug("[eDVBT2MIDetector] DMX_ADD_PID %04x failed: %m", *pid);
				continue;
			}
		}
		m_pids.push_back(*pid);
		m_probes.push_back(std::unique_ptr<eT2MIProbe>(new eT2MIProbe(*pid)));
	}
	m_descramblers.resize(m_probes.size());

	m_notifier = eSocketNotifier::create(eApp, m_fd, eSocketNotifier::Read);
	CONNECT(m_notifier->activated, eDVBT2MIDetector::data);
	m_timer->start(T2MI_DETECT_MS, true);
	eDebug("[eDVBT2MIDetector] checking %d pids", (int)m_pids.size());
	return 0;
}

void eDVBT2MIDetector::releaseSoftcam()
{
	m_descramblers.clear();
}

void eDVBT2MIDetector::stop()
{
	m_timer->stop();
	m_limit->stop();
	releaseSoftcam();
	/* the notifier is only released later, we may be called while it is active */
	if (m_notifier)
		m_notifier->stop();
	if (m_fd >= 0)
		::close(m_fd);
	m_fd = -1;
}

void eDVBT2MIDetector::data(int)
{
	uint8_t buffer[188 * 256];
	for (int round = 0; round < 8; ++round)
	{
		ssize_t got = ::read(m_fd, buffer, sizeof(buffer));
		if (got <= 0)
			break;
		for (ssize_t at = 0; at + 188 <= got; at += 188)
			for (size_t i = 0; i < m_probes.size(); ++i)
				m_probes[i]->push(buffer + at);
	}

	bool done = true;
	int recognised = 0;
	for (size_t i = 0; i < m_probes.size(); ++i)
	{
		if (m_probes[i]->raw() || !m_probes[i]->plps().empty())
			++recognised;
		if (m_probes[i]->rejected() || m_probes[i]->raw())
			continue;
			/* a scrambled channel, not worth asking or waiting for */
		if (m_probes[i]->scrambled() && m_clear_only.count(m_pids[i]))
			continue;
		done = false;
		if (m_probes[i]->scrambled() && i < m_descramblers.size() && !m_descramblers[i])
		{
			eDebug("[eDVBT2MIDetector] pid %d is scrambled, asking the softcam", m_pids[i]);
			m_descramblers[i].reset(new eDVBT2MIDescrambler(m_demux, m_pids[i], m_hash));
			if (!m_waiting_softcam)
			{
				m_waiting_softcam = true;
				m_timer->start(T2MI_DETECT_SCRAMBLED_MS, true);
				m_limit->start(T2MI_DETECT_LIMIT_MS, true);
			}
		}
	}
	if (recognised > m_recognised)
	{
		m_recognised = recognised;
		if (m_waiting_softcam)
			m_timer->start(T2MI_DETECT_NEXT_MS, true);
	}
	if (done)
		m_timer->start(0, true); /* nothing left to wait for */
}

void eDVBT2MIDetector::timeout()
{
	stop();
	for (size_t i = 0; i < m_probes.size(); ++i)
		eDebug("[eDVBT2MIDetector] pid %d: %s", m_pids[i], !m_probes[i]->plps().empty() ? "stream found"
			: m_probes[i]->rejected() ? "PES"
			: m_probes[i]->scrambled() ? "scrambled, nothing recognised" : "nothing recognised");
	finished();
}

std::vector<std::pair<int, int> > eDVBT2MIDetector::found() const
{
	std::vector<std::pair<int, int> > result;
	for (size_t i = 0; i < m_probes.size(); ++i)
	{
		std::set<int> plps = m_probes[i]->plps();
		for (std::set<int>::const_iterator plp = plps.begin(); plp != plps.end(); ++plp)
			result.push_back(std::make_pair(m_pids[i], *plp));
	}
	return result;
}

eDVBT2MIPipe::eDVBT2MIPipe(int pid, int plp):
	m_pid(pid), m_plp(plp), m_source_fd(-1), m_target_fd(-1), m_stop(false), m_written(0), m_running(false),
	m_unpacker(pid, plp), m_messagepump(eApp, 0, "eDVBT2MIPipe")
{
	CONNECT(m_messagepump.recv_msg, eDVBT2MIPipe::recvMessage);
}

eDVBT2MIPipe::~eDVBT2MIPipe()
{
	stop();
}

void eDVBT2MIPipe::recvMessage(const int &)
{
	scrambled();
}

int eDVBT2MIPipe::start(eDVBDemux &source, eDVBDemux &target)
{
	m_source_fd = source.openDemux();
	if (m_source_fd < 0)
	{
		eDebug("[eDVBT2MIPipe] open demux failed: %m");
		return -1;
	}
	::fcntl(m_source_fd, F_SETFL, O_NONBLOCK);
	if (::ioctl(m_source_fd, DMX_SET_BUFFER_SIZE, T2MI_DEMUX_BUFFER) < 0)
		eDebug("[eDVBT2MIPipe] DMX_SET_BUFFER_SIZE failed: %m");

	struct dmx_pes_filter_params filter;
	memset(&filter, 0, sizeof(filter));
	filter.pid = m_pid;
	filter.input = DMX_IN_FRONTEND;
	filter.output = DMX_OUT_TSDEMUX_TAP;
	filter.pes_type = DMX_PES_OTHER;
	filter.flags = DMX_IMMEDIATE_START;
	if (::ioctl(m_source_fd, DMX_SET_PES_FILTER, &filter) < 0)
	{
		eDebug("[eDVBT2MIPipe] DMX_SET_PES_FILTER pid %04x failed: %m", m_pid);
		stop();
		return -1;
	}

	m_target_fd = target.openDVR(O_WRONLY | O_NONBLOCK);
	if (m_target_fd < 0)
	{
		eDebug("[eDVBT2MIPipe] open dvr failed: %m");
		stop();
		return -1;
	}

	m_stop = false;
	m_running = true;
	run();
	eDebug("[eDVBT2MIPipe] started, pid %d plp %d", m_pid, m_plp);
	return 0;
}

void eDVBT2MIPipe::stop()
{
	if (m_running)
	{
		m_stop = true;
		/* a driver may block in write() despite O_NONBLOCK, so interrupt it */
		do
			sendSignal(SIGUSR1);
		while (!join(100));
		m_running = false;
		eDebug("[eDVBT2MIPipe] stopped");
	}
	if (m_source_fd >= 0)
		::close(m_source_fd);
	if (m_target_fd >= 0)
		::close(m_target_fd);
	m_source_fd = m_target_fd = -1;
}

bool eDVBT2MIPipe::writeAll(const uint8_t *data, size_t len)
{
	while (len && !m_stop)
	{
		ssize_t written = ::write(m_target_fd, data, len);
		if (written > 0)
		{
			data += written;
			len -= written;
				/* saturates, only the first megabytes are of interest */
			if (m_written < 0x40000000)
				m_written += written;
			continue;
		}
		if (written < 0 && errno != EAGAIN && errno != EINTR && errno != EBUSY)
		{
			eDebug("[eDVBT2MIPipe] write failed: %m");
			return false;
		}
		struct pollfd pfd = { m_target_fd, POLLOUT, 0 };
		::poll(&pfd, 1, 100);
	}
	return true;
}

void eDVBT2MIPipe::thread()
{
	/* no SA_RESTART, stop() relies on EINTR */
	struct sigaction act;
	memset(&act, 0, sizeof(act));
	act.sa_handler = t2mi_signal_handler;
	sigaction(SIGUSR1, &act, 0);
	sigset_t mask;
	sigemptyset(&mask);
	sigaddset(&mask, SIGUSR1);
	pthread_sigmask(SIG_UNBLOCK, &mask, NULL);
	hasStarted();

	std::vector<uint8_t> in(T2MI_READ_SIZE), out;
	size_t fill = 0;
	int idle = 0;
	bool have_output = false, warned_scrambled = false;

	while (!m_stop)
	{
		struct pollfd pfd = { m_source_fd, POLLIN, 0 };
		if (::poll(&pfd, 1, 100) <= 0)
		{
			if (++idle == 50)
				eDebug("[eDVBT2MIPipe] no data on pid %d", m_pid);
			continue;
		}
		ssize_t got = ::read(m_source_fd, &in[fill], in.size() - fill);
		if (got <= 0)
		{
			if (got < 0 && errno == EOVERFLOW)
			{
				eDebug("[eDVBT2MIPipe] demux overflow");
				m_unpacker.reset();
				fill = 0;
			}
			else
				usleep(10000);
			continue;
		}
		idle = 0;
		fill += got;

		size_t start = 0;
		while (start < fill && in[start] != 0x47)
			++start;
		size_t length = (fill - start) / 188 * 188;
		out.clear();
		m_unpacker.push(&in[start], length, out);
		if (!warned_scrambled && m_unpacker.scrambled())
		{
			warned_scrambled = true;
			eDebug("[eDVBT2MIPipe] pid %d is scrambled, waiting for the softcam", m_pid);
			m_messagepump.send(0);
		}
		start += length;
		fill -= start;
		memmove(&in[0], &in[start], fill);

		if (out.empty())
			continue;
		if (!have_output)
		{
			have_output = true;
			eDebug("[eDVBT2MIPipe] first inner packets");
		}
		if (!writeAll(&out[0], out.size()))
			break;
	}
}
