#include <lib/dvb/t2miunpack.h>

namespace
{
	const size_t TS_SIZE = 188;
	const size_t T2MI_HEADER_SIZE = 6;
	const size_t T2MI_CRC_SIZE = 4;
	const size_t BB_PREFIX_SIZE = 3; /* frame_idx, plp_id, intl_frame_start */
	const size_t BBHEADER_SIZE = 10;
	const uint8_t T2MI_BASEBAND_FRAME = 0x00;
	const int MODE_NORMAL = 0;
	const int MODE_HIGH_EFFICIENCY = 1;

	uint16_t get16(const uint8_t *p) { return (p[0] << 8) | p[1]; }

	struct Crc32Table
	{
		uint32_t value[256];
		Crc32Table()
		{
			for (uint32_t i = 0; i < 256; ++i)
			{
				uint32_t c = i << 24;
				for (int bit = 0; bit < 8; ++bit)
					c = (c & 0x80000000) ? (c << 1) ^ 0x04C11DB7 : c << 1;
				value[i] = c;
			}
		}
	};

	/* MPEG-2 CRC32; the result over data including its trailing CRC is zero */
	uint32_t crc32mpeg(const uint8_t *p, size_t len)
	{
		static const Crc32Table table;
		uint32_t crc = 0xFFFFFFFF;
		while (len--)
			crc = (crc << 8) ^ table.value[(crc >> 24) ^ *p++];
		return crc;
	}

	uint8_t crc8(const uint8_t *p, size_t len)
	{
		uint8_t crc = 0;
		while (len--)
		{
			crc ^= *p++;
			for (int bit = 0; bit < 8; ++bit)
				crc = (crc & 0x80) ? (crc << 1) ^ 0xD5 : crc << 1;
		}
		return crc;
	}
}

eT2MIUnpacker::eT2MIUnpacker(int pid, int plp):
	m_pid(pid), m_plp(plp), m_scrambled(false)
{
	reset();
}

void eT2MIUnpacker::reset()
{
	m_cc = -1;
	m_sync = false;
	m_up_sync = false;
	m_t2mi.clear();
	m_up.clear();
}

void eT2MIUnpacker::push(const uint8_t *data, size_t len, std::vector<uint8_t> &out)
{
	for (; len >= TS_SIZE; data += TS_SIZE, len -= TS_SIZE)
		pushPacket(data, out);
}

void eT2MIUnpacker::pushPacket(const uint8_t *packet, std::vector<uint8_t> &out)
{
	if (packet[0] != 0x47 || (((packet[1] & 0x1F) << 8) | packet[2]) != m_pid)
		return;
	if (packet[1] & 0x80) /* transport error */
	{
		reset();
		return;
	}
	if (!(packet[3] & 0x10)) /* no payload */
		return;
	if (packet[3] & 0xC0)
	{
		m_scrambled = true;
		return;
	}

	int cc = packet[3] & 0x0F;
	if (m_cc >= 0)
	{
		if (cc == m_cc) /* duplicate */
			return;
		if (cc != ((m_cc + 1) & 0x0F))
			reset();
	}
	m_cc = cc;

	size_t offset = 4;
	if (packet[3] & 0x20)
		offset += 1 + packet[4];
	if (offset >= TS_SIZE)
		return;

	if (m_plp == rawPlp)
	{
		m_t2mi.insert(m_t2mi.end(), packet + offset, packet + TS_SIZE);
		outputRaw(out);
		return;
	}

	if (packet[1] & 0x40) /* payload unit start: pointer field */
	{
		size_t pointer = packet[offset++];
		if (offset + pointer >= TS_SIZE)
		{
			reset();
			return;
		}
		if (!m_sync)
		{
			offset += pointer;
			m_t2mi.clear();
			m_sync = true;
		}
	}
	if (!m_sync)
		return;

	m_t2mi.insert(m_t2mi.end(), packet + offset, packet + TS_SIZE);

	size_t used = 0;
	while (m_t2mi.size() - used >= T2MI_HEADER_SIZE)
	{
		const uint8_t *t2 = &m_t2mi[used];
		size_t payload = (get16(t2 + 4) + 7) / 8;
		size_t total = T2MI_HEADER_SIZE + payload + T2MI_CRC_SIZE;
		if (m_t2mi.size() - used < total)
			break;
		if (crc32mpeg(t2, total))
		{
			/* wait for the next pointer field */
			m_sync = false;
			m_up_sync = false;
			m_t2mi.clear();
			m_up.clear();
			return;
		}
		const uint8_t *body = t2 + T2MI_HEADER_SIZE;
		if (t2[0] == T2MI_BASEBAND_FRAME && payload >= BB_PREFIX_SIZE + BBHEADER_SIZE && body[1] == m_plp)
			processFrame(body + BB_PREFIX_SIZE, payload - BB_PREFIX_SIZE, out);
		used += total;
	}
	m_t2mi.erase(m_t2mi.begin(), m_t2mi.begin() + used);
}

/* the buffered bytes are a plain TS which is not aligned to the outer packets */
void eT2MIUnpacker::outputRaw(std::vector<uint8_t> &out)
{
	size_t used = 0;
	while (m_t2mi.size() - used > TS_SIZE)
	{
		/* a packet counts when the next one starts right behind it */
		if (m_t2mi[used] != 0x47 || m_t2mi[used + TS_SIZE] != 0x47)
		{
			m_sync = false;
			++used;
			continue;
		}
		/* to find the alignment one sync byte more is asked for */
		if (!m_sync)
		{
			if (m_t2mi.size() - used <= 2 * TS_SIZE)
				break;
			if (m_t2mi[used + 2 * TS_SIZE] != 0x47)
			{
				++used;
				continue;
			}
			m_sync = true;
		}
		out.insert(out.end(), m_t2mi.begin() + used, m_t2mi.begin() + used + TS_SIZE);
		used += TS_SIZE;
	}
	m_t2mi.erase(m_t2mi.begin(), m_t2mi.begin() + used);
}

void eT2MIUnpacker::outputPacket(const uint8_t *data, std::vector<uint8_t> &out)
{
	out.push_back(0x47);
	out.insert(out.end(), data, data + TS_SIZE - 1);
}

/* one DVB-T2 baseband frame (ETSI EN 302 755, clause 5.1) */
void eT2MIUnpacker::processFrame(const uint8_t *data, size_t size, std::vector<uint8_t> &out)
{
	int mode = data[9] ^ crc8(data, 9);
	size_t npd = (data[0] & 0x04) ? 1 : 0;
	size_t up_size = 0, up_crc = 0;

	if (mode == MODE_HIGH_EFFICIENCY)
		up_size = TS_SIZE - 1 + npd; /* sync byte removed */
	else if (mode == MODE_NORMAL)
	{
		/* the sync byte is replaced by a CRC8; UPL covers ISSY and the deleted null packet counter */
		uint16_t upl = get16(data + 2);
		up_size = (upl % 8) ? 0 : upl / 8;
		up_crc = 1;
	}

	if ((data[0] >> 6) != 3 /* not a transport stream */ || up_size < up_crc + TS_SIZE - 1 + npd)
	{
		m_up_sync = false;
		m_up.clear();
		return;
	}

	size_t dfl = (get16(data + 4) + 7) / 8;
	size_t syncd = get16(data + 7);
	data += BBHEADER_SIZE;
	size -= BBHEADER_SIZE;
	if (dfl > size)
		dfl = size;

	/*
	 * Deleted null packets are not put back: the demux does not need them,
	 * and everything runs off the PCR.
	 */
	if (syncd == 0xFFFF) /* no user packet starts in this frame */
	{
		if (m_up_sync)
		{
			m_up.insert(m_up.end(), data, data + dfl);
			if (m_up.size() > up_size)
			{
				m_up_sync = false;
				m_up.clear();
			}
		}
		return;
	}

	syncd /= 8;
	if (syncd > dfl)
		syncd = dfl;
	if (m_up_sync)
	{
		m_up.insert(m_up.end(), data, data + syncd);
		if (m_up.size() == up_size)
			outputPacket(&m_up[up_crc], out);
	}
	m_up_sync = true;
	data += syncd;
	dfl -= syncd;

	for (; dfl >= up_size; data += up_size, dfl -= up_size)
		outputPacket(data + up_crc, out);

	m_up.assign(data, data + dfl);
}

eT2MIProbe::eT2MIProbe(int pid):
	m_pid(pid), m_cc(-1), m_rejected(false), m_scrambled(false), m_raw(false), m_sync(false)
{
}

std::set<int> eT2MIProbe::plps() const
{
	if (m_rejected)
		return std::set<int>();
	if (!m_plps.empty() || !m_raw)
		return m_plps;
	std::set<int> raw;
	raw.insert(eT2MIUnpacker::rawPlp);
	return raw;
}

void eT2MIProbe::push(const uint8_t *packet)
{
	if (m_rejected || packet[0] != 0x47 || (((packet[1] & 0x1F) << 8) | packet[2]) != m_pid)
		return;
	if ((packet[1] & 0x80) || !(packet[3] & 0x10))
		return;
	if (packet[3] & 0xC0)
	{
		m_scrambled = true;
		return;
	}

	int cc = packet[3] & 0x0F;
	if (cc == m_cc)
		return;
	if (m_cc >= 0 && cc != ((m_cc + 1) & 0x0F))
	{
		m_sync = false;
		m_t2mi.clear();
		m_bytes.clear();
	}
	m_cc = cc;

	size_t offset = 4;
	if (packet[3] & 0x20)
		offset += 1 + packet[4];
	if (offset >= TS_SIZE)
		return;
	bool start = packet[1] & 0x40;
	if (start && offset + 3 <= TS_SIZE && !packet[offset] && !packet[offset + 1] && packet[offset + 2] == 1)
	{
		m_rejected = true;
		return;
	}

	if (!m_raw)
	{
		/* a TS inside the payloads shows sync bytes 188 bytes apart */
		const size_t syncs = 6;
		m_bytes.insert(m_bytes.end(), packet + offset, packet + TS_SIZE);
		size_t at = 0;
		for (; !m_raw && at + (syncs - 1) * TS_SIZE < m_bytes.size(); ++at)
		{
			size_t n = 0;
			while (n < syncs && m_bytes[at + n * TS_SIZE] == 0x47)
				++n;
			m_raw = n == syncs;
		}
		m_bytes.erase(m_bytes.begin(), m_bytes.begin() + at);
	}

	if (start)
	{
		size_t pointer = packet[offset++];
		if (offset + pointer >= TS_SIZE)
		{
			m_sync = false;
			return;
		}
		if (!m_sync)
		{
			offset += pointer;
			m_t2mi.clear();
			m_sync = true;
		}
	}
	if (!m_sync)
		return;
	m_t2mi.insert(m_t2mi.end(), packet + offset, packet + TS_SIZE);

	size_t used = 0;
	while (m_t2mi.size() - used >= T2MI_HEADER_SIZE)
	{
		const uint8_t *t2 = &m_t2mi[used];
		size_t payload = (get16(t2 + 4) + 7) / 8;
		size_t total = T2MI_HEADER_SIZE + payload + T2MI_CRC_SIZE;
		if (m_t2mi.size() - used < total)
			break;
		if (crc32mpeg(t2, total))
		{
			m_sync = false;
			m_t2mi.clear();
			return;
		}
		if (t2[0] == T2MI_BASEBAND_FRAME && payload >= BB_PREFIX_SIZE + BBHEADER_SIZE)
			m_plps.insert(t2[T2MI_HEADER_SIZE + 1]);
		used += total;
	}
	m_t2mi.erase(m_t2mi.begin(), m_t2mi.begin() + used);
}
