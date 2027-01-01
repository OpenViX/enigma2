# shamelessly copied from pliExpertInfo (Vali, Mirakels, Littlesat)

from enigma import eAVSwitch, iServiceInformation, iPlayableService, eDVBCI_UI
from time import monotonic
from Components.Converter.Converter import Converter
from Components.Element import cached
from Components.config import config
from Tools.Transponder import ConvertToHumanReadable
from Tools.GetEcmInfo import GetEcmInfo
from Tools.Hex2strColor import ColorizeText
from Components.Converter.Poll import Poll
from Tools.Directories import pathExists
from Components.SystemInfo import SystemInfo

dvbCIUI = eDVBCI_UI.getInstance()
ecmdata = GetEcmInfo()

# ecmdata's own state (old_ecm_time/info/ecm/data in Tools.GetEcmInfo) is
# already module-level globals shared by every GetEcmInfo() object, so this
# cache is shared by every PliExtraInfo instance and both refreshCryptoInfo
# and getBool, not just calls within one instance. GetEcmInfo.pollEcmData()
# already avoids the expensive file-read-and-parse work unless the file's
# mtime actually changed - this just avoids the stat() call itself when
# something already checked within the last second.
_CRYPTO_CACHE_INTERVAL = 1.0
_cryptoCacheTime = 0.0
_cryptoCacheData = None
_cryptoCachePresent = False


# The only place that touches /tmp/ecm.info: the stat() and the parse are both done at most once per interval.
def getCachedEcmData():
	global _cryptoCacheTime, _cryptoCacheData, _cryptoCachePresent
	now = monotonic()
	if _cryptoCacheData is None or now - _cryptoCacheTime >= _CRYPTO_CACHE_INTERVAL:
		_cryptoCachePresent = pathExists("/tmp/ecm.info")
		_cryptoCacheData = ecmdata.getEcmData()
		_cryptoCacheTime = now
	return _cryptoCacheData


# Whether the softcam has written /tmp/ecm.info (as of the last refresh of the cache above).
def ecmFilePresent():
	getCachedEcmData()
	return _cryptoCachePresent


# Whether a softcam is loaded: only then does a missing /tmp/ecm.info mean something (used when the stream cannot be asked).
def softcamLoaded():
	return bool(SystemInfo["HasInitCam"])


# 1 = the packets of the current video (or audio) PID are scrambled right now, 0 = they are clear, -1 = not known
# (also on images without iServiceInformation.sIsScrambled, for IPTV, recordings, timeshift and in the first moments after a zap).
def scramblingState(info):
	return info.getInfo(iServiceInformation.sIsScrambled)


# Whether /tmp/ecm.info describes the current service. The softcam does not clear it on a zap and a recording can keep it
# busy, so it can be the other service's. It is not the current one's if the service has no CA descriptors and the stream
# is clear or not yet known to be scrambled (1 is the only state in which it could still be decoding).
def ecmFilePresentFor(info):
	if not ecmFilePresent():
		return False
	return not (info and info.getInfo(iServiceInformation.sIsCrypted) != 1 and scramblingState(info) in (0, 2))


# The (CAID, ECM PID) pairs of the service (what the PMT says), empty if they are not known.
def serviceEcmPairs(info):
	try:
		return {(pair[0], pair[1]) for pair in info.getInfoObject(iServiceInformation.sCAIDPIDs)}
	except Exception:
		return set()


# A hex number of ecm.info, None if the softcam did not give it ("0" is what GetEcmInfo makes of a missing line). A given
# 0x0000 is a number like any other, and it is no real CAID or ECM PID.
def ecmNumber(text):
	if text in ("", "0"):
		return None
	try:
		return int(text, 16)
	except (TypeError, ValueError):
		return None


NO_ECM_DATA = ("", "0", "0", "0", "")
_OWN_ECM_MAX = 8
_ownEcm = {}  # Service reference -> the last ecm.info data that belonged to that service (the most recent last).


# The data of /tmp/ecm.info for the current service. With two services decoding (a recording and the one playing) the softcam
# writes the file for both in turn, so what is in it is only the current service's if its CAID and ECM PID are a pair of the
# service. Only what the file gives is compared. Otherwise the last data that was the current service's is used, and without
# any nothing is known. If the file gives neither, or the pairs of the service are not known, the file is taken as it is.
def ecmDataFor(info):
	data = getCachedEcmData()
	if not info or not ecmFilePresent():
		return data
	pairs = serviceEcmPairs(info)
	caid = ecmNumber(data[1])
	pid = ecmNumber(data[3])
	if not pairs or (caid is None and pid is None):
		return data
	ref = info.getInfoString(iServiceInformation.sServiceref)
		# An ECM PID of -1 is a CAID taken from the channel list, as the PMT names none: any ECM PID fits it.
	if any((caid is None or pair[0] == caid) and (pid is None or pair[1] in (pid, -1)) for pair in pairs):
		_ownEcm.pop(ref, None)
		_ownEcm[ref] = data
		if len(_ownEcm) > _OWN_ECM_MAX:
			del _ownEcm[next(iter(_ownEcm))]
		return data
	return _ownEcm.get(ref, NO_ECM_DATA)


# Used when there is no ecm.info: True if the stream can be called free to air. If the stream can be asked, that decides,
# so an encrypted channel in a free news break is free to air (it still has CA descriptors, sIsCrypted == 1). Otherwise:
# with a softcam loaded no ecm.info on an encrypted service also means free; without one ecm.info never exists, so nothing
# is known. After a zap the video and audio PIDs read -1 until the PMT has arrived (the PCR PID keeps the previous
# service's value), so that moment is not free to air either.
def isFreeToAir(info):
	if not info or not info.getInfoString(iServiceInformation.sServiceref).startswith("1:"):
		return True
	scrambled = scramblingState(info)
	if scrambled != -1:
		return scrambled == 0
	if all(info.getInfo(pid) == -1 for pid in (iServiceInformation.sVideoPID, iServiceInformation.sAudioPID)):
		return False
	return info.getInfo(iServiceInformation.sIsCrypted) != 1 or softcamLoaded()


caid_data = tuple(
	(int(lo, 16), int(hi, 16), name, letter, altname, flag)
	for lo, hi, name, letter, altname, flag in (
		("0x100", "0x1ff", "Seca", "S", "SECA", True),
		("0x500", "0x5ff", "Via", "V", "VIA", True),
		("0x600", "0x6ff", "Irdeto", "I", "IRD", True),
		("0x900", "0x9ff", "NDS", "Nd", "NDS", True),
		("0xb00", "0xbff", "Conax", "Co", "CONAX", True),
		("0xd00", "0xdff", "CryptoW", "Cw", "CRW", True),
		("0xe00", "0xeff", "PowerVU", "P", "PV", False),
		("0x1000", "0x10FF", "Tandberg", "T", "TAND", False),
		("0x1700", "0x17ff", "Beta", "B", "BETA", True),
		("0x1800", "0x18ff", "Nagra", "N", "NAGRA", True),
		("0x2600", "0x2600", "Biss", "Bi", "BiSS", False),
		("0x2700", "0x2710", "Dre3", "D3", "DRE3", False),
		("0x4ae0", "0x4ae1", "Dre", "D", "DRE", False),
		("0x4aee", "0x4aee", "BulCrypt", "B1", "BUL", False),
		("0x5581", "0x5581", "BulCrypt", "B2", "BUL", False)
	)
)

# stream type to codec map
codec_data = {
	-1: "N/A",
	0: "MPEG2 H.262",
	1: "MPEG4 H.264",
	2: "H263",
	3: "VC1",
	4: "MPEG4 VC",
	5: "VC1 SM",
	6: "MPEG1 H.261",
	7: "HEVC H.265",
	8: "VP8",
	9: "VP9",
	10: "XVID",
	11: "N/A 11",
	12: "N/A 12",
	13: "DIVX 3.11",
	14: "DIVX 4",
	15: "DIVX 5",
	16: "AVS",
	17: "N/A 17",
	18: "VP6",
	19: "N/A 19",
	20: "N/A 20",
	21: "SPARK",
	40: "AVS2",
}

# Dynamic range ("gamma") value to text
gamma_data = {
	0: "SDR",
	1: "HDR",
	2: "HDR10",
	3: "HLG",
}


def addspace(text):
	if text:
		text += "  "
	return text


def getCryptoInfo(info):
	if info and info.getInfo(iServiceInformation.sIsCrypted) == 1 or ecmFilePresentFor(info):
		data = ecmDataFor(info)
		current_source = data[0]
		current_caid = int(data[1], 16)
		current_provid = data[2]
		current_ecmpid = data[3]
		current_device = data[4]
	else:
		current_source = ""
		current_device = ""
		current_caid = 0
		current_provid = "0"
		current_ecmpid = "0"
	return current_source, current_caid, current_provid, current_ecmpid, current_device


def createCurrentCaidLabel(info, currentCaid=None, currentDevice=None):
	if currentCaid is not None:
		current_caid = currentCaid
		current_device = currentDevice
	else:
		crypto_info = getCryptoInfo(info)
		current_caid = crypto_info[1]
		current_device = crypto_info[4]
	res = ""
	decodingCiSlot = -1
	NUM_CI = SystemInfo["CommonInterface"]
	if NUM_CI and NUM_CI > 0:
		if dvbCIUI:
			for slot in range(NUM_CI):
				stateDecoding = dvbCIUI.getDecodingState(slot)
				stateSlot = dvbCIUI.getState(slot)
				if stateDecoding == 2 and stateSlot not in (-1, 0, 3):
					decodingCiSlot = slot

	ecm_present = ecmFilePresentFor(info)
	if not ecm_present and decodingCiSlot == -1:
		return "FTA" if isFreeToAir(info) else ""

	if decodingCiSlot > -1 and not ecm_present:
		return "CI%d" % (decodingCiSlot)

	for caid_entry in caid_data:
		if caid_entry[0] <= current_caid <= caid_entry[1]:
			res = caid_entry[4]
	if decodingCiSlot > -1:
		return "CI%d + %s" % (decodingCiSlot, res)
	device_str = ecmdata.createCurrentDevice(current_device, False)
	return res + (("@" + device_str) if device_str else "")


class PliExtraInfo(Poll, Converter, object):

	# (lo, hi, letter) - a single generic method + this table replaces what used
	# to be twelve near-identical createCryptoXxx methods (Seca/Via/Irdeto/NDS/
	# Conax/CryptoW/PowerVU/Tandberg/Beta/Nagra/Biss/Dre). Note these ranges do
	# NOT all match caid_data above (e.g. Tandberg is 0x1010-0x1010 here vs
	# 0x1000-0x10FF in caid_data; Biss is 0x2600-0x26ff here vs just
	# 0x2600-0x2600 in caid_data) - that mismatch existed in the original code
	# too, kept as-is rather than silently "fixed". The letters themselves now
	# agree with caid_data/CA_TABLE (Tandberg's caid_data letter was 'TB' until
	# it was corrected to 'T' to match here and in CA_TABLE).
	CRYPTO_LETTER_RANGES = {
		"CryptoSeca": (0x100, 0x1ff, 'S'),
		"CryptoVia": (0x500, 0x5ff, 'V'),
		"CryptoIrdeto": (0x600, 0x6ff, 'I'),
		"CryptoNDS": (0x900, 0x9ff, 'NDS'),
		"CryptoConax": (0xb00, 0xbff, 'CO'),
		"CryptoCryptoW": (0xd00, 0xdff, 'CW'),
		"CryptoPowerVU": (0xe00, 0xeff, 'P'),
		"CryptoTandberg": (0x1010, 0x1010, 'T'),
		"CryptoBeta": (0x1700, 0x17ff, 'B'),
		"CryptoNagra": (0x1800, 0x18ff, 'N'),
		"CryptoBiss": (0x2600, 0x26ff, 'BI'),
		"CryptoDre": (0x4ae0, 0x4ae1, 'DC'),
	}

	# (letter, selected) keyed by converter arg
	CA_TABLE = {
		"CryptoCaidSecaAvailable": ("S", False),
		"CryptoCaidViaAvailable": ("V", False),
		"CryptoCaidIrdetoAvailable": ("I", False),
		"CryptoCaidNDSAvailable": ("Nd", False),
		"CryptoCaidConaxAvailable": ("Co", False),
		"CryptoCaidCryptoWAvailable": ("Cw", False),
		"CryptoCaidPowerVUAvailable": ("P", False),
		"CryptoCaidBetaAvailable": ("B", False),
		"CryptoCaidNagraAvailable": ("N", False),
		"CryptoCaidBissAvailable": ("Bi", False),
		"CryptoCaidDre3Available": ("D3", False),
		"CryptoCaidDreAvailable": ("D", False),
		"CryptoCaidBulCrypt1Available": ("B1", False),
		"CryptoCaidBulCrypt2Available": ("B2", False),
		"CryptoCaidTandbergAvailable": ("T", False),
		"CryptoCaidSecaSelected": ("S", True),
		"CryptoCaidViaSelected": ("V", True),
		"CryptoCaidIrdetoSelected": ("I", True),
		"CryptoCaidNDSSelected": ("Nd", True),
		"CryptoCaidConaxSelected": ("Co", True),
		"CryptoCaidCryptoWSelected": ("Cw", True),
		"CryptoCaidPowerVUSelected": ("P", True),
		"CryptoCaidBetaSelected": ("B", True),
		"CryptoCaidNagraSelected": ("N", True),
		"CryptoCaidBissSelected": ("Bi", True),
		"CryptoCaidDre3Selected": ("D3", True),
		"CryptoCaidDreSelected": ("D", True),
		"CryptoCaidBulCrypt1Selected": ("B1", True),
		"CryptoCaidBulCrypt2Selected": ("B2", True),
		"CryptoCaidTandbergSelected": ("T", True),
	}

	# textType -> method name; both take only `info` and are checked BEFORE the
	# feraw/fedata refresh runs, matching their original position in getTextByType
	EARLY_TEXT_TYPES = {
		"ResolutionString": "createResolution",
		"VideoCodec": "createVideoCodec",
	}

	# textType -> method name; both take only `info` and are checked AFTER the
	# feraw/fedata refresh runs (matching their original position), even though
	# neither of them actually needs feraw/fedata
	POST_REFRESH_TEXT_TYPES = {
		"PIDInfo": "createPIDInfo",
		"ServiceRef": "createServiceRef",
	}

	# textType -> (self, fedata, feraw) -> str; only reached once feraw is known
	# to be truthy (see the "if not feraw: return" guard in getTextByType).
	# Checking this dict as one block instead of the original interleaved
	# if-chain is safe with respect to the "OrbitalPositionOrTunerSystem"
	# self.type special case right after it: self.type is fixed for the life of
	# the instance and is never itself one of these textType keys, so the two
	# checks can never both match the same call.
	TRANSPONDER_TEXT_TYPES = {
		"TransponderFrequency": lambda self, fedata, feraw: self.createFrequency(feraw),
		"TransponderFrequencyMHz": lambda self, fedata, feraw: self.createFrequency(fedata),
		"TransponderSymbolRate": lambda self, fedata, feraw: self.createSymbolRate(fedata, feraw),
		"TransponderPolarization": lambda self, fedata, feraw: self.createPolarization(fedata),
		"TransponderFEC": lambda self, fedata, feraw: self.createFEC(fedata, feraw),
		"TransponderModulation": lambda self, fedata, feraw: self.createModulation(fedata),
		"OrbitalPosition": lambda self, fedata, feraw: self.createOrbPos(feraw),
		"TunerType": lambda self, fedata, feraw: self.createTunerType(feraw),
		"TunerSystem": lambda self, fedata, feraw: self.createTunerSystem(fedata),
		"TerrestrialChannelNumber": lambda self, fedata, feraw: self.createChannelNumber(fedata, feraw),
		"TransponderInfoMisPls": lambda self, fedata, feraw: self.createMisPls(fedata),
	}

	SAT_NAMES = {
		30: 'Rascom/Eutelsat 3E',
		48: 'SES 5',
		70: 'Eutelsat 7E',
		90: 'Eutelsat 9E',
		100: 'Eutelsat 10E',
		130: 'Hot Bird',
		160: 'Eutelsat 16E',
		192: 'Astra 1KR/1L/1M/1N',
		200: 'Arabsat 20E',
		216: 'Eutelsat 21.5E',
		235: 'Astra 3',
		255: 'Eutelsat 25.5E',
		260: 'Badr 4/5/6',
		282: 'Astra 2E/2F/2G',
		305: 'Arabsat 30.5E',
		315: 'Astra 5',
		330: 'Eutelsat 33E',
		360: 'Eutelsat 36E',
		380: 'Paksat',
		390: 'Hellas Sat',
		400: 'Express 40E',
		420: 'Turksat',
		450: 'Intelsat 45E',
		480: 'Afghansat',
		490: 'Yamal 49E',
		530: 'Express 53E',
		570: 'NSS 57E',
		600: 'Intelsat 60E',
		620: 'Intelsat 62E',
		685: 'Intelsat 68.5E',
		705: 'Eutelsat 70.5E',
		720: 'Intelsat 72E',
		750: 'ABS',
		765: 'Apstar',
		785: 'ThaiCom',
		800: 'Express 80E',
		830: 'Insat',
		851: 'Intelsat/Horizons',
		880: 'ST2',
		900: 'Yamal 90E',
		915: 'Mesat',
		950: 'NSS/SES 95E',
		1005: 'AsiaSat 100E',
		1030: 'Express 103E',
		1055: 'Asiasat 105E',
		1082: 'NSS/SES 108E',
		1100: 'BSat/NSAT',
		1105: 'ChinaSat',
		1130: 'KoreaSat',
		1222: 'AsiaSat 122E',
		1380: 'Telstar 18',
		1440: 'SuperBird',
		2310: 'Ciel',
		2390: 'Echostar/Galaxy 121W',
		2410: 'Echostar/DirectTV 119W',
		2500: 'Echostar/DirectTV 110W',
		2630: 'Galaxy 97W',
		2690: 'NIMIQ 91W',
		2780: 'NIMIQ 82W',
		2830: 'Echostar/QuetzSat',
		2880: 'AMC 72W',
		2900: 'Star One',
		2985: 'Echostar 61.5W',
		2990: 'Amazonas',
		3020: 'Intelsat 58W',
		3045: 'Intelsat 55.5W',
		3070: 'Intelsat 53W',
		3100: 'Intelsat 50W',
		3150: 'Intelsat 45W',
		3169: 'Intelsat 43.1W',
		3195: 'SES 40.5W',
		3225: 'NSS/Telstar 37W',
		3255: 'Intelsat 34.5W',
		3285: 'Intelsat 31.5W',
		3300: 'Hispasat',
		3325: 'Intelsat 27.5W',
		3355: 'Intelsat 24.5W',
		3380: 'SES 22W',
		3400: 'NSS 20W',
		3420: 'Intelsat 18W',
		3450: 'Telstar 15W',
		3460: 'Express 14W',
		3475: 'Eutelsat 12.5W',
		3490: 'Express 11W',
		3520: 'Eutelsat 8W',
		3530: 'Nilesat/Eutelsat 7W',
		3550: 'Eutelsat 5W',
		3560: 'Amos',
		3592: 'Thor/Intelsat'
	}

	def __init__(self, type):
		Converter.__init__(self, type)
		Poll.__init__(self)
		self.type = type
		self.poll_interval = 1000
		self.poll_enabled = True
		self.info_fields = {
			# Field combinations accessible from skin
			"All": (
				(  # config.usage.show_cryptoinfo.value <= 0
					"ProviderName",
					"TransponderInfo",
					"TransponderName",
					"NewLine",
					"CryptoBar",
					"CryptoCurrentSource",
					"NewLine",
					"CryptoSpecial",
					"VideoCodec",
					"ResolutionString",
				), (  # config.usage.show_cryptoinfo.value > 0
					"ProviderName",
					"TransponderInfo",
					"TransponderName",
					"NewLine",
					"CryptoBar",
					"CryptoSpecial",
					"NewLine",
					"PIDInfo",
					"VideoCodec",
					"ResolutionString",
				)
			),
			"CryptoInfo": (
				(  # config.usage.show_cryptoinfo.value <= 0
					"CryptoBar",
					"CryptoCurrentSource",
					"CryptoSpecial",
				), (  # config.usage.show_cryptoinfo.value > 0
					"CryptoBar",
					"CryptoSpecial",
				)
			),
			"ServiceInfo": (
				"ProviderName",
				"TunerSystem",
				"TransponderFrequencyMHz",
				"TransponderPolarization",
				"TransponderSymbolRate",
				"TransponderFEC",
				"TransponderModulation",
				"OrbitalPosition",
				"TransponderName",
				"VideoCodec",
				"ResolutionString",
			),
			"TransponderInfo": (
				(  # not feraw
					"StreamURLInfo",
				),
				(  # feraw and "DVB-T" not in feraw.get("tuner_type", "")
					"TunerSystem",
					"TransponderFrequencyMHz",
					"TransponderPolarization",
					"TransponderSymbolRate",
					"TransponderFEC",
					"TransponderModulation",
					"OrbitalPosition",
					"TransponderInfoMisPls",
				),
				(  # feraw and "DVB-T" in feraw.get("tuner_type", "")
					"TunerSystem",
					"TerrestrialChannelNumber",
					"TransponderFrequencyMHz",
					"TransponderPolarization",
					"TransponderSymbolRate",
					"TransponderFEC",
					"TransponderModulation",
					"OrbitalPosition",
				)
			),
			"TransponderInfo2line": (
				"ProviderName",
				"TunerSystem",
				"TransponderName",
				"NewLine",
				"TransponderFrequencyMHz",
				"TransponderPolarization",
				"TransponderSymbolRate",
				"TransponderModulationFEC",
			),
			"User": (),
		}
		self.type = self.type.split(',')
		if self.type[0] == "User":
			self.info_fields[self.type[0]] = tuple(self.type[1:])
		self.type = self.type[0]
		self.feraw = self.fedata = self.updateFEdata = None
		self.recursionCheck = set()
		self.crypto_bar_colors = ColorizeText("PliExtraInfoColors", [0x0000FF00, 0x00FFFF00, 0x007F7F7F, 0x00FFFFFF])
		self.crypto_letter_colors = ColorizeText("PliExtraInfoCryptoColors", [0x004C7D3F, 0x009F9F9F, 0x00EEEE00, 0x00FFFFFF])

	def refreshCryptoInfo(self, info):
		if info.getInfo(iServiceInformation.sIsCrypted) == 1:
			data = ecmDataFor(info)
			self.current_source = data[0]
			self.current_caid = int(data[1], 16)
			self.current_provid = data[2]
			self.current_ecmpid = data[3]
			self.current_device = data[4]
		else:
			self.current_source = ""
			self.current_device = ""
			self.current_caid = 0
			self.current_provid = "0"
			self.current_ecmpid = "0"

	def createCurrentCaidLabel(self, info):
		return createCurrentCaidLabel(info, self.current_caid, self.current_device)

	def createCryptoBar(self, info):
		res = ""
		available_caids = info.getInfoObject(iServiceInformation.sCAIDs)

		for caid_entry in caid_data:
			if caid_entry[0] <= self.current_caid <= caid_entry[1]:
				idx = 0  # found (green)
			else:
				idx = 2  # available (grey), may upgrade to "not found" below
				try:
					for caid in available_caids:
						if caid_entry[0] <= caid <= caid_entry[1]:
							idx = 1  # not found (yellow)
				except:
					pass

			if idx != 2 or caid_entry[5]:
				if res:
					res += " "
				res += self.crypto_bar_colors.addColor(caid_entry[3], idx)

		return res

	def createCryptoLetter(self, info, lo, hi, letter):
		"""Generic replacement for the old createCryptoSeca/Via/Irdeto/NDS/Conax/
		CryptoW/PowerVU/Tandberg/Beta/Nagra/Biss/Dre methods, which differed only
		in (lo, hi, letter) - see CRYPTO_LETTER_RANGES above."""
		available_caids = info.getInfoObject(iServiceInformation.sCAIDs)
		if lo <= self.current_caid <= hi:
			idx = 0  # current match
		else:
			idx = 1  # not present at all
			try:
				for caid in available_caids:
					if lo <= caid <= hi:
						idx = 2  # present among available, just not current
			except Exception:
				pass
		return self.crypto_letter_colors.addColor(letter, idx)

	def createCryptoSpecial(self, info):
		refstr = info.getInfoString(iServiceInformation.sServiceref)
		caid_name = "Free to Air"
		if "%3a//" in refstr.lower() and "127.0.0.1" not in refstr and "0.0.0.0" not in refstr and "localhost" not in refstr or "@" in refstr:
			return "IPTV" + ":%06X:%04X" % (int(self.current_provid, 16), info.getInfo(iServiceInformation.sSID))
		elif self.current_caid == 0:
			if not isFreeToAir(info):
				return ""  # No ECM, but not known to be free to air.
			return caid_name + ":%06X:%04X" % (int(self.current_provid, 16), info.getInfo(iServiceInformation.sSID))
		try:
			for caid_entry in caid_data:
				if caid_entry[0] <= self.current_caid <= caid_entry[1]:
					caid_name = caid_entry[2]
					break
			return caid_name + ":%04X:%06X:%04X" % (self.current_caid, int(self.current_provid, 16), info.getInfo(iServiceInformation.sSID))
		except:
			pass
		return ""

	def createCryptoNameCaid(self, info):
		caid_name = "FTA"
		if self.current_caid == 0:
			return caid_name if isFreeToAir(info) else ""
		try:
			for caid_entry in caid_data:
				if caid_entry[0] <= self.current_caid <= caid_entry[1]:
					caid_name = caid_entry[2]
					break
			return caid_name + ":%04X" % self.current_caid
		except:
			pass
		return ""

	def createResolution(self, info):
		avSwitch = eAVSwitch.getInstance()
		xres = avSwitch.getResolutionX(0)
		yres = avSwitch.getResolutionY(0)
		avSwitch.reportVideoResolutionState(xres, yres)
		if xres > 0:
			return f"{xres}x{yres}{'p' if avSwitch.getProgressive() else 'i'}{(avSwitch.getFrameRate(0) + 500) // 1000}"
		else:
			return ""

	def createVideoCodec(self, info):
		return codec_data.get(info.getInfo(iServiceInformation.sVideoType), _("N/A"))

	def createServiceRef(self, info):
		return info.getInfoString(iServiceInformation.sServiceref)

	def createPIDInfo(self, info):
		vpid = info.getInfo(iServiceInformation.sVideoPID)
		apid = info.getInfo(iServiceInformation.sAudioPID)
		pcrpid = info.getInfo(iServiceInformation.sPCRPID)
		sidpid = info.getInfo(iServiceInformation.sSID)
		tsid = info.getInfo(iServiceInformation.sTSID)
		onid = info.getInfo(iServiceInformation.sONID)
		if vpid < 0:
			vpid = 0
		if apid < 0:
			apid = 0
		if pcrpid < 0:
			pcrpid = 0
		if sidpid < 0:
			sidpid = 0
		if tsid < 0:
			tsid = 0
		if onid < 0:
			onid = 0
		return "%d-%d:%05d:%04d:%04d:%04d" % (onid, tsid, sidpid, vpid, apid, pcrpid)

	def createInfoString(self, fieldGroup, fedata, feraw, info):
		if fieldGroup in self.recursionCheck:
			return _("?%s-recursive?") % fieldGroup
		self.recursionCheck.add(fieldGroup)

		fields = self.info_fields[fieldGroup]
		if fields and isinstance(fields[0], (tuple, list)):
			if fieldGroup == "TransponderInfo":
				fields = fields[feraw and int("DVB-T" in feraw.get("tuner_type", "")) + 1 or 0]
			else:
				fields = fields[int(config.usage.show_cryptoinfo.value) > 0]

		ret = ""
		vals = []
		for field in fields:
			val = None
			if field == "CryptoCurrentSource":
				self.refreshCryptoInfo(info)
				vals.append(self.current_source)
			elif field == "StreamURLInfo":
				val = self.createStreamURLInfo(info)
			elif field == "TransponderModulationFEC":
				val = self.createModulation(fedata) + '-' + self.createFEC(fedata, feraw)
			elif field == "TransponderName":
				val = self.createTransponderName(feraw)
			elif field == "ProviderName":
				val = self.createProviderName(info)
			elif field in ("NewLine", "NL"):
				ret += "  ".join(vals) + "\n"
				vals = []
			else:
				val = self.getTextByType(field)

			if val:
				vals.append(val)

		return ret + "  ".join(vals)

	def createStreamURLInfo(self, info):
		refstr = info.getInfoString(iServiceInformation.sServiceref)
		if "%3a//" in refstr.lower():
			return refstr.replace("%3a", ":").replace("%3A", ":").split("://")[1].split("/")[0].split('@')[-1]
		return ""

	def createFrequency(self, fedata):
		frequency = fedata.get("frequency")
		if frequency:
			return str(frequency)
		return ""

	def createChannelNumber(self, fedata, feraw):
		return "DVB-T" in feraw.get("tuner_type", "") and fedata.get("channel") or ""

	def createSymbolRate(self, fedata, feraw):
		if "DVB-T" in feraw.get("tuner_type", ""):
			bandwidth = fedata.get("bandwidth")
			if bandwidth:
				return bandwidth
		else:
			symbolrate = fedata.get("symbol_rate")
			if symbolrate:
				return str(symbolrate)
		return ""

	def createPolarization(self, fedata):
		return fedata.get("polarization_abbreviation") or ""

	def createFEC(self, fedata, feraw):
		if "DVB-T" in feraw.get("tuner_type", ""):
			code_rate_lp = fedata.get("code_rate_lp")
			code_rate_hp = fedata.get("code_rate_hp")
			guard_interval = fedata.get('guard_interval')
			if code_rate_lp and code_rate_hp and guard_interval:
				return code_rate_lp + "-" + code_rate_hp + "-" + guard_interval
		else:
			fec = fedata.get("fec_inner")
			if fec:
				return fec
		return ""

	def createModulation(self, fedata):
		if fedata.get("tuner_type") == _("Terrestrial"):
			constellation = fedata.get("constellation")
			if constellation:
				return constellation
		else:
			modulation = fedata.get("modulation")
			if modulation:
				return modulation
		return ""

	def createTunerType(self, feraw):
		return feraw.get("tuner_type") or ""

	def createTunerSystem(self, fedata):
		return fedata.get("system") or ""

	def formatOrbPos(self, orbpos):
		if isinstance(orbpos, int) and 0 <= orbpos <= 3600:  # sanity
			if orbpos > 1800:
				return str((float(3600 - orbpos)) / 10.0) + "\xb0" + "W"
			else:
				return str((float(orbpos)) / 10.0) + "\xb0" + "E"
		return ""

	def createOrbPos(self, feraw):
		orbpos = feraw.get("orbital_position")
		return self.formatOrbPos(orbpos)

	def createOrbPosOrTunerSystem(self, fedata, feraw):
		orbpos = self.createOrbPos(feraw)
		if orbpos != "":
			return orbpos
		return self.createTunerSystem(fedata)

	def createTransponderName(self, feraw):
		orbpos = feraw.get("orbital_position")
		if orbpos is None:  # Not satellite
			return ""
		freq = feraw.get("frequency")
		if freq and freq < 10700000:  # C-band
			orbpos += 1 if orbpos > 1800 else -1
		return self.SAT_NAMES[orbpos] if orbpos in self.SAT_NAMES else self.formatOrbPos(orbpos)

	def createProviderName(self, info):
		return info.getInfoString(iServiceInformation.sProvider)

	def createMisPls(self, fedata):
		tmp = ""
		is_id = fedata.get("is_id")
		pls_mode = fedata.get("pls_mode")
		pls_code = fedata.get("pls_code")
		t2mi_plp_id = fedata.get("t2mi_plp_id")
		t2mi_pid = fedata.get("t2mi_pid")
		if is_id is not None and is_id > -1:
			tmp = "MIS %d" % is_id
		if pls_mode is not None and pls_code is not None and pls_code > 0:
			tmp = addspace(tmp) + "%s %d" % (pls_mode, pls_code)
		if t2mi_pid is not None and t2mi_plp_id is not None and t2mi_plp_id > -1:
			tmp = addspace(tmp) + "T2MI %d PID %d" % (t2mi_plp_id, t2mi_pid)
		return tmp

	@cached
	def getText(self):
		self.recursionCheck.clear()
		return self.getTextByType(self.type)

	def getTextByType(self, textType):
		try:
			service = self.source.service

			if service is None and textType != "CurrentCrypto":
				return ""

			info = service and service.info()

			if not info and textType != "CurrentCrypto":
				return ""

			if textType == "CurrentCrypto":
				if int(config.usage.show_cryptoinfo.value) > 0:
					self.refreshCryptoInfo(info)
					return self.createCurrentCaidLabel(info)
				else:
					return ""

			if textType == "CryptoBar":
				if int(config.usage.show_cryptoinfo.value) > 0:
					self.refreshCryptoInfo(info)
					return self.createCryptoBar(info)
				else:
					return ""

			# Replaces twelve near-identical "if textType == 'CryptoXxx':" blocks
			# (Seca/Via/Irdeto/NDS/Conax/CryptoW/PowerVU/Tandberg/Beta/Nagra/Biss/Dre)
			if textType in self.CRYPTO_LETTER_RANGES:
				if int(config.usage.show_cryptoinfo.value) > 0:
					self.refreshCryptoInfo(info)
					lo, hi, letter = self.CRYPTO_LETTER_RANGES[textType]
					return self.createCryptoLetter(info, lo, hi, letter)
				return ""

			if textType == "CryptoSpecial":
				if int(config.usage.show_cryptoinfo.value) > 0:
					self.refreshCryptoInfo(info)
					return self.createCryptoSpecial(info)
				else:
					return ""

			if textType == "CryptoNameCaid":
				if int(config.usage.show_cryptoinfo.value) > 0:
					self.refreshCryptoInfo(info)
					return self.createCryptoNameCaid(info)
				else:
					return ""

			if textType in self.EARLY_TEXT_TYPES:
				return getattr(self, self.EARLY_TEXT_TYPES[textType])(info)

			if self.updateFEdata:
				self.updateFEdata = False
				feinfo = service.frontendInfo()
				if feinfo:
					self.feraw = feinfo.getAll(config.usage.infobar_frontend_source.value == "settings")
					if self.feraw:
						self.fedata = ConvertToHumanReadable(self.feraw)

			feraw = self.feraw
			if not feraw:
				feraw = info.getInfoObject(iServiceInformation.sTransponderData)
				fedata = ConvertToHumanReadable(feraw)
			else:
				fedata = self.fedata

			if textType in self.info_fields:
				return self.createInfoString(textType, fedata, feraw, info)

			if textType in self.POST_REFRESH_TEXT_TYPES:
				return getattr(self, self.POST_REFRESH_TEXT_TYPES[textType])(info)

			if not feraw:
				return ""

			if textType in self.TRANSPONDER_TEXT_TYPES:
				return self.TRANSPONDER_TEXT_TYPES[textType](self, fedata, feraw)

			if self.type == "OrbitalPositionOrTunerSystem":
				return self.createOrbPosOrTunerSystem(fedata, feraw)

			return _("?%s?") % textType
		except:
			return ""

	text = property(getText)

	@cached
	def getBool(self):
		try:
			service = self.source.service
			info = service and service.info()

			if not info:
				return False

			entry = self.CA_TABLE.get(self.type)
			if entry is None:
				return False
			request_caid, request_selected = entry

			if info.getInfo(iServiceInformation.sIsCrypted) != 1:
				return False

			data = ecmDataFor(info)

			if data is None:
				return False

			current_caid = int(data[1], 16)

			available_caids = info.getInfoObject(iServiceInformation.sCAIDs)

			for caid_entry in caid_data:
				if caid_entry[3] == request_caid:
					if request_selected:
						if caid_entry[0] <= current_caid <= caid_entry[1]:
							return True
					else:  # request available
						try:
							for caid in available_caids:
								if caid_entry[0] <= caid <= caid_entry[1]:
									return True
						except:
							pass
		except:
			pass

		return False

	boolean = property(getBool)

	def changed(self, what):
		if what[0] == self.CHANGED_SPECIFIC:
			self.updateFEdata = False
			if what[1] == iPlayableService.evNewProgramInfo:
				self.updateFEdata = True
			if what[1] == iPlayableService.evEnd:
				self.feraw = self.fedata = None
			Converter.changed(self, what)
		elif what[0] == self.CHANGED_POLL and self.updateFEdata is not None:
			self.updateFEdata = False
			Converter.changed(self, what)
