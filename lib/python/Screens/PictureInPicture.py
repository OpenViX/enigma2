from Screens.Screen import Screen
from Screens.Dish import Dishpip
from enigma import ePoint, eSize, eRect, eServiceCenter, getBestPlayableServiceReference, eServiceReference, eTimer
from Components.ServicePlayer import serviceplayer
from Components.SystemInfo import SystemInfo
from Components.VideoWindow import VideoWindow
from Components.Sources.StreamService import StreamServiceList
from Components.config import config, ConfigPosition, ConfigSelection
import Tools.Notifications
from Tools.BoundFunction import boundFunction
from Screens.MessageBox import MessageBox

MAX_X = 720
MAX_Y = 576
pip_config_initialized = False
PipPigModeEnabled = False
PipPigModeTimer = eTimer()


def openPip(serviceRef=None):
	pipOpened = False
	from Screens.InfoBar import InfoBar
	session = InfoBar.instance and InfoBar.instance.session
	if session:
		if not session.pipshown:
			session.pip = session.instantiateDialog(PictureInPicture)
			session.pip.show()
			session.pipshown = True
			pipOpened = True
		if serviceRef:
			session.pip.playService(serviceRef)
	return pipOpened


def closePip():
	from Screens.InfoBar import InfoBar
	session = InfoBar.instance and InfoBar.instance.session
	if session and session.pipshown and session.pip:
		slist = InfoBar.instance.servicelist
		if slist and slist.dopipzap:
			slist.togglePipzap()
		if session.pipshown:
			session.pipshown = False
			del session.pip
		return True
	return False


def isBackgroundPip(session):
	return getattr(getattr(session, "pip", None), "background", False)


def timedStopPipPigMode():
	from Screens.InfoBar import InfoBar
	if InfoBar.instance and InfoBar.instance.session and not isBackgroundPip(InfoBar.instance.session):
		if SystemInfo["hasPIPVisibleProc"]:
			open(SystemInfo["hasPIPVisibleProc"], "w").write("1")
		elif hasattr(InfoBar.instance.session, "pip"):
			InfoBar.instance.session.pip.relocate()
	global PipPigModeEnabled
	PipPigModeEnabled = False


PipPigModeTimer.callback.append(timedStopPipPigMode)


def PipPigMode(value):
	from Screens.InfoBar import InfoBar
	if InfoBar.instance and InfoBar.instance.session and hasattr(InfoBar.instance.session, "pip") and not isBackgroundPip(InfoBar.instance.session) and config.av.pip_mode.value != "external":
		if value:
			PipPigModeTimer.stop()
			global PipPigModeEnabled
			if not PipPigModeEnabled:
				if SystemInfo["hasPIPVisibleProc"]:
					open(SystemInfo["hasPIPVisibleProc"], "w").write("0")
				else:
					import skin
					x, y, w, h = skin.parameters.get("PipHidePosition", (16, 16, 16, 16))
					pip = InfoBar.instance.session.pip
					pip.move(x, y, doSave=False)
					pip.resize(w, h, doSave=False)
				PipPigModeEnabled = True
		else:
			PipPigModeTimer.start(100, True)


class PictureInPictureZapping(Screen):
	def __init__(self, session):
		skin = """<screen name="PictureInPictureZapping" flags="wfNoBorder" position="50,50" size="90,26" zPosition="-1">
				<eLabel text="PiP-Zap" position="0,0" size="90,26" foregroundColor="#00ff66" font="Regular;26" />
			</screen>"""  # noqa: F841
		Screen.__init__(self, session)
		self.title = _("PiPZap")


class PictureInPicture(Screen):
	playServiceExtensions = []

	def __init__(self, session, background=False):
		global pip_config_initialized
		Screen.__init__(self, session)
		# background: PiP used for a download (OpenTV zapper), hidden, and the main picture and the external PiP are left alone
		self.background = background
		self["video"] = VideoWindow()
		self.pipActive = session.instantiateDialog(PictureInPictureZapping)
		self.dishpipActive = session.instantiateDialog(Dishpip)
		self.currentService = None
		self.currentServiceReference = None
		self.is_current_sr = False
		self.pipservice = None
		session.nav.pnav.clearPiPService()

		self.choicelist = [("standard", _("Standard"))]
		if SystemInfo["VideoDestinationConfigurable"]:
			self.choicelist.append(("cascade", _("Cascade PiP")))
			if not SystemInfo["PiPLimited720x576"]:
				self.choicelist.append(("split", _("Splitscreen")))
			self.choicelist.append(("byside", _("Side by side")))
		if not SystemInfo["PiPLimited720x576"]:
			self.choicelist.append(("bigpig", _("Big PiP")))
		if SystemInfo["HasExternalPIP"]:
			self.choicelist.append(("external", _("External PiP")))

		if not pip_config_initialized:
			config.av.pip = ConfigPosition(default=[510, 28, 180, 135], args=(MAX_X, MAX_Y, MAX_X, MAX_Y))
			config.av.pip_mode = ConfigSelection(default="standard", choices=self.choicelist)
			pip_config_initialized = True

		self.onLayoutFinish.append(self.LayoutFinished)

	def __del__(self):
		if self.pipservice:
			del self.pipservice
		if not self.background:
			self.setExternalPiP(False)
			self.setSizePosMainWindow()
		if hasattr(self, "dishpipActive") and self.dishpipActive is not None:
			self.dishpipActive.setHide()

	def relocate(self):
		if self.background:
			return
		x = config.av.pip.value[0]
		y = config.av.pip.value[1]
		w = config.av.pip.value[2]
		h = config.av.pip.value[3]
		self.move(x, y)
		self.resize(w, h)

	def LayoutFinished(self):
		self.onLayoutFinish.remove(self.LayoutFinished)
		if self.background:
			# a window of 1 x 0 pixels in the corner
			self.instance.move(ePoint(0, 0))
			self.instance.resize(eSize(1, 0))
			self["video"].instance.resize(eSize(1, 0))
			return
		self.relocate()
		self.setExternalPiP(config.av.pip_mode.value == "external")

	def move(self, x, y, doSave=True):
		if doSave:
			config.av.pip.value[0] = x
			config.av.pip.value[1] = y
			config.av.pip.save()
		w = config.av.pip.value[2]
		# h = config.av.pip.value[3]
		if config.av.pip_mode.value == "cascade":
			x = MAX_X - w
			y = 0
		elif config.av.pip_mode.value == "split":
			x = MAX_X // 2
			y = 0
		elif config.av.pip_mode.value == "byside":
			x = MAX_X // 2
			y = MAX_Y // 4
		elif config.av.pip_mode.value in "bigpig external":
			x = 0
			y = 0
		self.instance.move(ePoint(x, y))

	def resize(self, w, h, doSave=True):
		if doSave:
			config.av.pip.value[2] = w
			config.av.pip.value[3] = h
			config.av.pip.save()
		if config.av.pip_mode.value == "standard":
			self.instance.resize(eSize(*(w, h)))
			self["video"].instance.resize(eSize(*(w, h)))
			self.setSizePosMainWindow()
		elif config.av.pip_mode.value == "cascade":
			self.instance.resize(eSize(*(w, h)))
			self["video"].instance.resize(eSize(*(w, h)))
			self.setSizePosMainWindow(0, h, MAX_X - w, MAX_Y - h)
		elif config.av.pip_mode.value == "split":
			self.instance.resize(eSize(*(MAX_X // 2, MAX_Y)))
			self["video"].instance.resize(eSize(*(MAX_X // 2, MAX_Y)))
			self.setSizePosMainWindow(0, 0, MAX_X // 2, MAX_Y)
		elif config.av.pip_mode.value == "byside":
			self.instance.resize(eSize(*(MAX_X // 2, MAX_Y // 2)))
			self["video"].instance.resize(eSize(*(MAX_X // 2, MAX_Y // 2)))
			self.setSizePosMainWindow(0, MAX_Y // 4, MAX_X // 2, MAX_Y // 2)
		elif config.av.pip_mode.value in "bigpig external":
			self.instance.resize(eSize(*(MAX_X, MAX_Y)))
			self["video"].instance.resize(eSize(*(MAX_X, MAX_Y)))
			self.setSizePosMainWindow()

	def setSizePosMainWindow(self, x=0, y=0, w=0, h=0):
		if SystemInfo["VideoDestinationConfigurable"]:
			self["video"].instance.setFullScreenPosition(eRect(x, y, w, h))

	def setExternalPiP(self, onoff):
		if SystemInfo["HasExternalPIP"]:
			open(SystemInfo["HasExternalPIP"], "w").write(onoff and "on" or "off")

	def show(self):
		Screen.show(self)

	def hide(self):
		Screen.hide(self)

	def active(self):
		self.pipActive.show()

	def inactive(self):
		self.pipActive.hide()

	def getPosition(self):
		return self.instance.position().x(), self.instance.position().y()

	def getSize(self):
		return self.instance.size().width(), self.instance.size().height()

	def togglePiPMode(self):
		self.setMode(config.av.pip_mode.choices[(config.av.pip_mode.index + 1) % len(config.av.pip_mode.choices)])

	def setMode(self, mode):
		config.av.pip_mode.value = mode
		config.av.pip_mode.save()
		self.setExternalPiP(config.av.pip_mode.value == "external")
		self.relocate()

	def getMode(self):
		return config.av.pip_mode.value

	def getModeName(self):
		return self.choicelist[config.av.pip_mode.index][1]

	def playService(self, ref, checkParentalControl=True):
		if ref is None:
			self.session.nav.pnav.clearPiPService()
			return 0
		from Components.ParentalControl import parentalControl
		if not checkParentalControl or parentalControl.isServicePlayable(ref, boundFunction(self.playService, checkParentalControl=False), pip_service=self.pipservice):
			from Screens.InfoBarGenerics import streamrelay
			service = streamrelay.streamrelayChecker(self.resolveAlternatePipService(ref))[0]
			source_service = service
			for f in PictureInPicture.playServiceExtensions:
				service = f(self, service)
			serviceplayer.follow(source_service, service)
			if service:
				if SystemInfo["CanNotDoSimultaneousTranscodeAndPIP"] and StreamServiceList:
					self.pipservice = None
					self.currentService = None
					self.currentServiceReference = None
					if not config.usage.hide_zap_errors.value:
						Tools.Notifications.AddPopup(text="PiP...\n" + _("Connected transcoding, limit - no PiP!"), type=MessageBox.TYPE_ERROR, timeout=5, id="ZapPipError")
					return 0
				player = serviceplayer.chosen(service)  # chosen for this service in the channel list, or None
				if SystemInfo["Ext3Service"] and (player == 5002 or not player and service.toString().startswith(("5001", "5002"))):
					# The built in ffmpeg player (FFPlayer): video only on the second decoder.
					# If it refuses the PiP target (no video1 device) the service is not played as PiP.
					ext3pip = eServiceCenter.getInstance().play(service)
					if ext3pip and not ext3pip.setTarget(1, True):
						self.session.nav.pnav.setPiPService(service)
						self.pipservice = ext3pip
						self.pipservice.start()
						self.currentService = ref
						self.currentServiceReference = service
						return 1
					ext3pip = None
					if not config.usage.hide_zap_errors.value:
						Tools.Notifications.AddPopup(text="PiP...\n" + _("Incorrect service type for PiP!"), type=MessageBox.TYPE_ERROR, timeout=5, id="ZapPipError")
					return 0
				if player == 4097 or service.toString().startswith("4097"):
					# Try servicemp3 first (needs a dvbvideosink with the "decoder" property and a driver
					# that accepts memory writes on the PiP video device).
					# If it refuses the PiP target, change to service type 1 and try to play as type 1.
					mp3pip = SystemInfo["PiPServiceMP3"] and eServiceCenter.getInstance().play(service)
					if mp3pip and not mp3pip.setTarget(1, True):
						self.session.nav.pnav.setPiPService(service)
						self.pipservice = mp3pip
						self.pipservice.start()
						self.currentService = ref
						self.currentServiceReference = service
						return 1
					mp3pip = None
					service = eServiceReference("1" + service.toString()[4:])
				self.session.nav.pnav.setPiPService(service)
				if not self.isPlayableForPipService(service):
					is_sr = self.is_current_sr
					if is_sr:
						if self.pipservice:
							self.pipservice.stop()
						self.is_current_sr = False
					if not config.usage.hide_zap_errors.value and not is_sr:
						Tools.Notifications.AddPopup(text="PiP...\n" + _("No free tuner!"), type=MessageBox.TYPE_ERROR, timeout=5, id="ZapPipError")
					return 0 if not is_sr else 2
				print("[PictureInPicture] playing pip service", service and service.toString())
				self.pipservice = eServiceCenter.getInstance().play(service)
				if self.pipservice and not self.pipservice.setTarget(1, True):
					if hasattr(self, "dishpipActive") and self.dishpipActive is not None:
						self.dishpipActive.startPiPService(service)
					self.pipservice.start()
					self.currentService = ref
					self.currentServiceReference = service
					if service and service.getStreamRelay():
						self.is_current_sr = True
					return 1
				else:
					self.pipservice = None
					self.currentService = None
					self.currentServiceReference = None
					if not config.usage.hide_zap_errors.value:
						Tools.Notifications.AddPopup(text=_("Incorrect service type for PiP!"), type=MessageBox.TYPE_ERROR, timeout=5, id="ZapPipError")
		return 0

	def getCurrentService(self):
		return self.currentService

	def getCurrentServiceReference(self):
		return self.currentServiceReference

	def isPlayableForPipService(self, service):
		playingref = self.session.nav.getCurrentlyPlayingServiceReference()
		if playingref is None or service == playingref:
			return True
		info = eServiceCenter.getInstance().info(service)
		oldref = self.currentService or eServiceReference()
		if info and info.isPlayable(service, oldref):
			return True
		return False

	def resolveAlternatePipService(self, service):
		if service and (service.flags & eServiceReference.isGroup):
			oldref = self.currentServiceReference or eServiceReference()
			return getBestPlayableServiceReference(service, oldref)
		return service
