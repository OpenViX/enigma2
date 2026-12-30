#ifndef __lib_dvb_t2miunpack_h
#define __lib_dvb_t2miunpack_h

#include <stddef.h>
#include <stdint.h>
#include <vector>

/*
 * Software T2-MI (ETSI TS 102 773) decapsulation: takes the TS packets of the
 * PID carrying T2-MI and returns the transport stream of one PLP.
 * With plp == rawPlp the PID payloads are themselves the inner transport stream
 * (Abertis style, no T2-MI framing).
 * Deliberately free of enigma dependencies so it can be tested on any host.
 */
class eT2MIUnpacker
{
public:
	enum { rawPlp = 256 };

	eT2MIUnpacker(int pid, int plp);

	/* true once the PID was seen scrambled, which cannot be unpacked */
	bool scrambled() const { return m_scrambled; }

	/* forget all partial data, e.g. after a demux overflow */
	void reset();

	/* len should be a multiple of 188. Inner TS packets are appended to out. */
	void push(const uint8_t *data, size_t len, std::vector<uint8_t> &out);

private:
	void pushPacket(const uint8_t *packet, std::vector<uint8_t> &out);
	void processFrame(const uint8_t *data, size_t size, std::vector<uint8_t> &out);
	void outputRaw(std::vector<uint8_t> &out);
	void outputPacket(const uint8_t *data, std::vector<uint8_t> &out);

	int m_pid, m_plp;
	int m_cc;                   /* last continuity counter, -1 = none */
	bool m_scrambled;
	bool m_sync;                /* aligned to T2-MI or inner packet boundaries */
	bool m_up_sync;             /* aligned to user packet boundaries */
	std::vector<uint8_t> m_t2mi; /* T2-MI bytes not yet consumed */
	std::vector<uint8_t> m_up;   /* user packet split over two baseband frames */
};

#endif
