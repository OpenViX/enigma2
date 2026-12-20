#ifndef __lib_dvb_dmxcsastatus_h
#define __lib_dvb_dmxcsastatus_h

#include <lib/base/ebase.h>
#include <map>
#include <sigc++/sigc++.h>

/*
 * The software descrambler (dmxcsa) lists the demuxes that carry a service it
 * descrambles in /sys/module/dmxcsa/active and wakes whoever waits on that
 * file when the list changes. What a viewer should hear of - a control word
 * that came late or does not fit - it sends as a uevent. That is all enigma2
 * knows of it: a state and three events to show, nothing to control.
 *
 * Newer modules also list in /sys/module/dmxcsa/shadows, per source demux, the shadow demux its
 * decoder runs through ("0:10 1:11"), and wake on a change the same way. Without that file only
 * parameters/shadow is known, which is a guess (one value, for the first path only).
 */
class eDMXCSAStatus: public sigc::trackable
{
	static eDMXCSAStatus *instance;
	int m_adapter, m_shadow;
	int m_fd = -1;
	unsigned int m_active = 0;	/* one bit per demux */
	ePtr<eSocketNotifier> m_sn;
	int m_uevent_fd = -1;
	ePtr<eSocketNotifier> m_uevent_sn;
	ePtr<eTimer> m_retry;
	int m_retries = 0;
	bool openActive();
	void closeActive();
	bool readActive();
	void changed(unsigned int was) const;
	void lost();
	void retryOpen();
	void notified(int what);
	void readUevent(int what);
	int m_shadows_fd;
	ePtr<eSocketNotifier> m_shadows_sn;
	std::map<int, int> m_shadows;	/* source demux -> shadow demux */
	void readShadows();
	void shadowsNotified(int what);
public:
	enum { evDelayRaised, evDelayLimit, evBadCw };
	eDMXCSAStatus();
	~eDMXCSAStatus();
	eDMXCSAStatus(const eDMXCSAStatus &) = delete;
	eDMXCSAStatus &operator=(const eDMXCSAStatus &) = delete;
	static eDMXCSAStatus *getInstance() { return instance; }
	/* The module is loaded on this box */
	bool isLoaded() const { return m_fd >= 0; }
	/* Where the decoder of a service the module descrambles is fed from:
	 * the descrambled stream of that service is on this demux. -1 = not known */
	int adapter() const { return m_adapter; }
	/* The shadow demux the decoder of the service on demux source runs through, -1 = none.
	 * From the shadows file; a module without it: parameters/shadow, whatever the source. */
	int shadowDemux(int source) const;
	/* The module says where it is: the shadows file exists */
	bool hasShadows() const { return m_shadows_fd >= 0; }
	bool isActive(int demux) const { return demux >= 0 && demux < 32 && (m_active & (1u << demux)); }
	sigc::signal<void()> activeChanged;
	sigc::signal<void()> shadowsChanged;
	sigc::signal<void(int, int)> event;	/* demux, one of the events above */
};

#endif
