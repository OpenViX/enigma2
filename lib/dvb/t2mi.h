#ifndef __lib_dvb_t2mi_h
#define __lib_dvb_t2mi_h

#include <atomic>
#include <memory>
#include <set>
#include <lib/base/ebase.h>
#include <lib/base/message.h>
#include <lib/dvb/idemux.h>
#include <lib/base/thread.h>
#include <lib/dvb/t2miunpack.h>

class eDVBDemux;
class iDVBDemux;
class eDVBT2MIDescrambler;

/*
 * Reads the T2-MI PID from a demux which is connected to a tuner, and writes
 * the inner transport stream to the DVR device of a second demux.
 */
class eDVBT2MIPipe: public eThread, public sigc::trackable
{
public:
	eDVBT2MIPipe(int pid, int plp);
	virtual ~eDVBT2MIPipe();

	/* 0 on success */
	int start(eDVBDemux &source, eDVBDemux &target);
	void stop();

	/* bytes of the inner stream handed to the demux so far */
	long written() const { return m_written; }

	bool matches(int pid, int plp) const { return pid == m_pid && plp == m_plp; }

	/* the PID arrived scrambled, emitted once in the main thread */
	sigc::signal<void()> scrambled;

private:
	void thread();
	bool writeAll(const uint8_t *data, size_t len);
	void recvMessage(const int &message);

	int m_pid, m_plp;
	int m_source_fd, m_target_fd;
	std::atomic<bool> m_stop;
	std::atomic<long> m_written;
	bool m_running;
	eT2MIUnpacker m_unpacker;
	eFixedMessagePump<int> m_messagepump;
};

/*
 * Samples PIDs from the tuner demux for a short time, to find the ones which
 * carry T2-MI or a transport stream. Used by the service scan.
 */
class eDVBT2MIDetector: public sigc::trackable
{
public:
	eDVBT2MIDetector();
	~eDVBT2MIDetector();

	/*
	 * 0 on success, finished is emitted later from the main loop. The softcam
	 * is asked for scrambled PIDs, except those in clear_only. hash is the one
	 * of the tuned transponder.
	 */
	int start(iDVBDemux *demux, const std::vector<int> &pids, const std::set<int> &clear_only, unsigned long hash);
	void stop();

	/* (pid, plp) */
	std::vector<std::pair<int, int> > found() const;

	sigc::signal<void()> finished;

private:
	void data(int what);
	void timeout();
	void releaseSoftcam();

	int m_fd;
	ePtr<iDVBDemux> m_demux;
	unsigned long m_hash;
	std::vector<std::unique_ptr<eDVBT2MIDescrambler> > m_descramblers; /* per probe */
	bool m_waiting_softcam;
	int m_recognised; /* streams seen so far, shows that the softcam answers */
	std::set<int> m_clear_only;
	ePtr<eTimer> m_limit;
	ePtr<eSocketNotifier> m_notifier;
	ePtr<eTimer> m_timer;
	std::vector<std::unique_ptr<eT2MIProbe> > m_probes;
	std::vector<int> m_pids;
};

/* true when the tuner driver does the decapsulation itself */
bool eDVBFrontendHasNativeT2MI(int slot);

#endif
