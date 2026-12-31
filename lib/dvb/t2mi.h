#ifndef __lib_dvb_t2mi_h
#define __lib_dvb_t2mi_h

#include <atomic>
#include <lib/base/message.h>
#include <lib/base/thread.h>
#include <lib/dvb/t2miunpack.h>

class eDVBDemux;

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
	bool m_running;
	eT2MIUnpacker m_unpacker;
	eFixedMessagePump<int> m_messagepump;
};

/* true when the tuner driver does the decapsulation itself */
bool eDVBFrontendHasNativeT2MI(int slot);

#endif
