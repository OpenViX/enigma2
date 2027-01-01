#include <algorithm>
#include <dvbsi++/ca_descriptor.h>
#include <dvbsi++/descriptor_tag.h>
#include <lib/base/eerror.h>
#include <lib/dvb/cahandler.h>
#include <lib/dvb/pmt.h>
#include <lib/dvb/scan.h>
#include <lib/dvb/specs.h>
#include <lib/dvb/t2mica.h>

eDVBT2MIDescrambler::eDVBT2MIDescrambler(const ePtr<iDVBDemux> &demux, int pid, unsigned long hash):
	m_demux(demux), m_pid(pid), m_hash(hash), m_tsid(0), m_onid(0), m_next(0), m_registered(false)
{
	m_PAT = new eTable<ProgramAssociationSection>;
	CONNECT(m_PAT->tableReady, eDVBT2MIDescrambler::patReady);
	if (m_PAT->start(m_demux, eDVBPATSpec()))
		eDebug("[eDVBT2MIDescrambler] cannot read the PAT");
}

eDVBT2MIDescrambler::~eDVBT2MIDescrambler()
{
	if (m_registered)
	{
		uint8_t demux = 0, adapter = 0;
		m_demux->getCADemuxID(demux);
		m_demux->getCAAdapterID(adapter);
		int demuxes[2] = { demux, demux };
		eDVBCAHandler::getInstance()->unregisterService(m_ref, adapter, demuxes, (int)eDVBServicePMTHandler::streamserver, m_PMT);
	}
}

static void addCAIDs(const DescriptorList &descriptors, CAID_LIST &caids)
{
	for (DescriptorConstIterator desc = descriptors.begin(); desc != descriptors.end(); ++desc)
	{
		if ((*desc)->getTag() != CA_DESCRIPTOR)
			continue;
		uint16_t caid = ((CaDescriptor*)*desc)->getCaSystemId();
		if (caid && std::find(caids.begin(), caids.end(), caid) == caids.end())
			caids.push_back(caid);
	}
}

void eDVBT2MIDescrambler::patReady(int error)
{
	if (error)
	{
		eDebug("[eDVBT2MIDescrambler] no PAT");
		return;
	}
	for (std::vector<ProgramAssociationSection*>::const_iterator section = m_PAT->getSections().begin();
		section != m_PAT->getSections().end(); ++section)
	{
		m_tsid = (*section)->getTableIdExtension();
		for (ProgramAssociationConstIterator program = (*section)->getPrograms()->begin();
			program != (*section)->getPrograms()->end(); ++program)
		{
			if ((*program)->getProgramNumber())
				m_programs.push_back(std::make_pair((*program)->getProgramNumber(), (*program)->getProgramMapPid()));
		}
	}

		/* the softcam may derive keys from the ONID, so read the SDT first */
	m_SDT = new eTable<ServiceDescriptionSection>;
	CONNECT(m_SDT->tableReady, eDVBT2MIDescrambler::sdtReady);
	if (m_SDT->start(m_demux, eDVBSDTSpec()))
		nextPMT();
}

void eDVBT2MIDescrambler::sdtReady(int error)
{
	if (!error && !m_SDT->getSections().empty())
		m_onid = m_SDT->getSections().front()->getOriginalNetworkId();
	nextPMT();
}

void eDVBT2MIDescrambler::nextPMT()
{
	while (m_next < m_programs.size())
	{
		std::pair<int, int> program = m_programs[m_next++];
			/* we may be called by the current table, so keep it alive */
		m_previous_PMT = m_PMT;
		m_PMT = new eTable<ProgramMapSection>;
		CONNECT(m_PMT->tableReady, eDVBT2MIDescrambler::pmtReady);
		if (!m_PMT->start(m_demux, eDVBPMTSpec(program.second, program.first, 4000)))
			return;
	}
	eDebug("[eDVBT2MIDescrambler] pid %d is in no PMT, cannot ask the softcam to descramble it", m_pid);
}

void eDVBT2MIDescrambler::pmtReady(int error)
{
	if (!error)
	{
		for (std::vector<ProgramMapSection*>::const_iterator section = m_PMT->getSections().begin();
			section != m_PMT->getSections().end(); ++section)
		{
			for (ElementaryStreamInfoConstIterator es = (*section)->getEsInfo()->begin();
				es != (*section)->getEsInfo()->end(); ++es)
			{
				if ((*es)->getPid() != m_pid)
					continue;

				addCAIDs(*(*section)->getDescriptors(), m_caids);
				addCAIDs(*(*es)->getDescriptors(), m_caids);

				int sid = m_programs[m_next - 1].first;
				eDVBNamespace dvbnamespace = eDVBScan::buildNamespace(
					eOriginalNetworkID(m_onid), eTransportStreamID(m_tsid), m_hash);
				m_ref = eServiceReferenceDVB(dvbnamespace, eTransportStreamID(m_tsid),
					eOriginalNetworkID(m_onid), eServiceID(sid), 1);

				uint8_t demux = 0, adapter = 0;
				m_demux->getCADemuxID(demux);
				m_demux->getCAAdapterID(adapter);
				int demuxes[2] = { demux, demux };
				eDVBCAService *caservice = 0;
				eDebug("[eDVBT2MIDescrambler] pid %d belongs to service %s", m_pid, m_ref.toString().c_str());
				eDVBCAHandler::getInstance()->registerService(m_ref, adapter, demuxes, (int)eDVBServicePMTHandler::streamserver, caservice);
				m_registered = true;
				eDVBCAHandler::getInstance()->handlePMT(m_ref, m_PMT);
				return;
			}
		}
	}
	nextPMT();
}
