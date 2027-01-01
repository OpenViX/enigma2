#ifndef __lib_dvb_t2mica_h
#define __lib_dvb_t2mica_h

#include <vector>
#include <lib/dvb/idvb.h>
#include <lib/dvb/esection.h>
#include <dvbsi++/program_association_section.h>
#include <dvbsi++/program_map_section.h>
#include <dvbsi++/service_description_section.h>

/*
 * The PID carrying T2-MI (or an inner TS) may be scrambled. This looks up the
 * service of the outer transponder which contains the PID and hands it to the
 * softcam for the demux connected to the tuner, so the PID is read in clear.
 */
class eDVBT2MIDescrambler: public sigc::trackable
{
public:
	/* hash is the one of the tuned transponder, it goes into the namespace */
	eDVBT2MIDescrambler(const ePtr<iDVBDemux> &demux, int pid, unsigned long hash);
	~eDVBT2MIDescrambler();

	/* CA systems of the outer service, empty until its PMT was read */
	const CAID_LIST &caids() const { return m_caids; }

private:
	void patReady(int error);
	void sdtReady(int error);
	void pmtReady(int error);
	void nextPMT();

	ePtr<iDVBDemux> m_demux;
	int m_pid;
	unsigned long m_hash;
	int m_tsid, m_onid;

	ePtr<eTable<ProgramAssociationSection> > m_PAT;
	ePtr<eTable<ServiceDescriptionSection> > m_SDT;
	ePtr<eTable<ProgramMapSection> > m_PMT, m_previous_PMT;
	std::vector<std::pair<int, int> > m_programs; /* service id, PMT pid */
	size_t m_next;

	eServiceReferenceDVB m_ref;
	CAID_LIST m_caids;
	bool m_registered;
};

#endif
