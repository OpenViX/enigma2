from enigma import eServiceCenter, eServiceReference

from Components.SystemInfo import SystemInfo
from Tools.Directories import fileReadLines, fileWriteLine

GSTREAMER = 4097
FFPLAYER = 5002
FFPLAYER_5001 = 5001  # the built in FFPlayer plays these references too


class ServicePlayer:
	"""The player chosen per IPTV / stream service, which overrides the type of the reference and config.misc.ext3_4097."""

	FILENAME = "/etc/enigma2/iptv_service_player"

	def __init__(self):
		self.data = {}  # eServiceReference.toCompareString() -> GSTREAMER or FFPLAYER
		for line in fileReadLines(self.FILENAME, default=[]):
			key, separator, player = line.strip().rpartition("|")
			if separator and player in (str(GSTREAMER), str(FFPLAYER)):
				self.data[key] = int(player)
				eServiceCenter.setPlayer(eServiceReference(key), int(player))

	def isIPTV(self, ref):
		"""Stream services only: not DVB (type 1, also with an url) and not local files."""
		if not ref or ref.type not in (GSTREAMER, FFPLAYER, FFPLAYER_5001):
			return False
		path = ref.getPath()
		return "://" in path and not path.startswith("file:")

	def chosen(self, ref):
		return self.data.get(ref.toCompareString()) if ref else None

	def player(self, ref):
		player = eServiceCenter.getPlayer(ref)
		return FFPLAYER if player == FFPLAYER_5001 else player

	def toggle(self, nav, ref):
		if not self.isIPTV(ref):
			return
		player = GSTREAMER if self.player(ref) == FFPLAYER else FFPLAYER
		default = FFPLAYER if ref.type == FFPLAYER_5001 or ref.type == GSTREAMER and SystemInfo["FFPlayerFor4097"] else ref.type
		if player == default:  # back to normal, the service follows the settings again
			self.data.pop(ref.toCompareString(), None)
			eServiceCenter.setPlayer(ref, 0)
		else:
			self.data[ref.toCompareString()] = player
			eServiceCenter.setPlayer(ref, player)
		fileWriteLine(self.FILENAME, "\n".join(f"{key}|{value}" for key, value in sorted(self.data.items())))
		if nav.getCurrentlyPlayingServiceReference() == ref:
			nav.restartService()

	def follow(self, source, target):
		"""A plugin has turned the reference into another one: it is played with the same player."""
		player = self.chosen(source)
		if player and target and target.toCompareString() != source.toCompareString():
			eServiceCenter.setPlayer(target, player)


serviceplayer = ServicePlayer()
