from enigma import eListbox, eListboxPythonMultiContent, BT_ALIGN_CENTER, iPlayableService, iRecordableService, iServiceInformation, gFont, RT_HALIGN_LEFT, RT_VALIGN_CENTER, RT_VALIGN_TOP, RT_VALIGN_BOTTOM, RT_HALIGN_CENTER, eTimer, getDesktop, ePoint, eSize, eStreamServer
from skin import parseScale, applySkinFactor, parseBoolean, parseColor, parseFont, parameters

from Components.Addons.GUIAddon import GUIAddon
from Components.config import config
from Components.Converter.PliExtraInfo import createCurrentCaidLabel, scramblingState
from Components.Converter.ServiceInfo import AUDIO_CHANNEL_LABELS, AUDIO_CODEC_INFO, VIDEO_CODEC_INFO, getCurrentAudioChannels, getCurrentAudioCodec, getCurrentVideoCodec, getVideoHeight
from Components.Converter.VAudioInfo import StdAudioDesc
from Components.Label import Label
from Components.MultiContent import MultiContentEntryPixmapAlphaBlend, MultiContentEntryText
from Components.OnlineUpdateCheck import versioncheck
from Components.ServiceEventTracker import ServiceEventTracker
from Components.Sources.StreamService import StreamServiceList
from Components.NimManager import nimmanager
from Screens.InfoBarGenerics import hasActiveSubservicesForCurrentChannel
from Screens import Standby  # importing "inStandby" here won't work because it is a boolean so won't update
from Tools.Directories import resolveFilename, SCOPE_GUISKIN, fileExists
from Tools.LoadPixmap import LoadPixmap
from Tools.Hex2strColor import Hex2strColor

import NavigationInstance
import re

from os.path import join


# A DVB service played without a tuner is a stream from another box (fallback tuner). The other box sends it already
# descrambled, unless this box is set to descramble received streams itself, so its PMT CA descriptors do not make it
# encrypted here. Stream relay is descrambled on this box and keeps its icon.
def isFallbackStream(service, ref):
	if not ref or ref.getPath() or ref.getStreamRelay() or config.streaming.descramble_client.value:
		return False
	frontendInfo = service.frontendInfo()
	return not (frontendInfo and frontendInfo.getFrontendData())


class ServiceInfoBar(GUIAddon):
	def __init__(self):
		GUIAddon.__init__(self)
		self.nav = NavigationInstance.instance
		self.nav.record_event.append(self.gotRecordEvent)
		self.refreshCryptoInfo = eTimer()
		self.refreshCryptoInfo.callback.append(self.checkCrypto_update)
		self.refreshAddon = eTimer()
		self.refreshAddon.callback.append(self.updateAddon)
		self.elements = []
		self.l = eListboxPythonMultiContent()  # noqa: E741
		self.l.setBuildFunc(self.buildEntry)
		self.l.setItemHeight(36)
		self.l.setItemWidth(36)
		self.spacing = applySkinFactor(10)
		self.orientations = {"orHorizontal": eListbox.orHorizontal, "orVertical": eListbox.orVertical}
		self.orientation = eListbox.orHorizontal
		self.alignment = "left"
		self.pixmaps = {}
		self.pixmapsDisabled = {}
		self.audioCodecIconPath = ""
		self.audioCodecIconCache = {}
		self.videoCodecIconPath = ""
		self.videoCodecIconCache = {}
		self.audioChannelsIconPath = ""
		self.audioChannelsIconCache = {}
		self.cryptoIconPath = ""  # when set, "currentCrypto" is shown as an icon (e.g. icon_FTA, icon_NDS) if the skin has one, else as text
		self.cryptoIconCache = {}
		self.separatorLineColor = 0xC0C0C0
		self.foreColor = 0xFFFFFF
		self.textBackColor = None
		self.separatorLineThickness = 0
		self.autoresizeMode = "auto"  # possible values: auto, fixed, condensed
		self.autoresizeWidth = False  # resize the widget to the width of the shown elements (keeps the right edge when alignment is right)
		self.font = gFont("Regular", 18)
		self.textValign = "top"  # the vertical alignment of the texts (tuners, crypto): "top" (2 px over the top, as always), "center" or "bottom"
		self.__event_tracker = None
		self.currentCrypto = ""
		self.tuner_string = ""
		self.textRenderer = Label("")
		self.permanentIcons = []
		self.records_running = 0
		self.streamServer = eStreamServer.getInstance()
		self.currentServiceSource = None
		self.frontendInfoSource = None
		self.isCryptedDetected = False
		self.tunerColors = parameters.get("FrontendInfoColors", (0x0000FF00, 0x00FFFF00, 0x007F7F7F))  # tuner active, busy, available colors
		self.codecIconPrefix = "icon_"  # forced prefix used for video and audio codc icons
		self.updateStateKey = None
		self.serviceEnded = False
		config.softwareupdate.updatefound.addNotifier(self.checkUpdateState, initial_call=False, immediate_feedback=True)

	def onContainerShown(self):
		self.textRenderer.GUIcreate(self.relatedScreen.instance)
		self.l.setItemHeight(self.instance.size().height())
		self.l.setItemWidth(self.instance.size().width())
		self.checkUpdateState(refresh=False)
		self.updateAddon()
		if not self.__event_tracker:
			self.__event_tracker = ServiceEventTracker(screen=self.relatedScreen,
				eventmap={
					iPlayableService.evStart: self.scheduleAddonUpdate,
					iPlayableService.evEnd: self.onServiceEnd,
					iPlayableService.evUpdatedInfo: self.scheduleAddonUpdate,
					iPlayableService.evUpdatedEventInfo: self.scheduleAddonUpdate,
					iPlayableService.evVideoSizeChanged: self.updateAddon,
					iPlayableService.evHBBTVInfo: self.scheduleAddonUpdate,
					iPlayableService.evNewProgramInfo: self.scheduleAddonUpdate,
					iPlayableService.evCuesheetChanged: self.scheduleAddonUpdate,
					iPlayableService.evTunedIn: self.scheduleAddonUpdate,
					iPlayableService.evVideoGammaChanged: self.onGammaChanged,
				}
			)
		self.currentServiceSource = self.source.screen["CurrentService"]
		if self.currentServiceSource and self.updateAddon not in self.currentServiceSource.onManualNewService:
			self.currentServiceSource.onManualNewService.append(self.scheduleAddonUpdate)
		self.frontendInfoSource = self.source.screen["FrontendInfo"]

	def destroy(self):
		config.softwareupdate.updatefound.removeNotifier(self.checkUpdateState)
		self.nav.record_event.remove(self.gotRecordEvent)
		self.refreshCryptoInfo.stop()
		self.refreshAddon.stop()
		self.refreshCryptoInfo.callback.remove(self.checkCrypto_update)
		self.refreshAddon.callback.remove(self.updateAddon)
		GUIAddon.destroy(self)

	GUI_WIDGET = eListbox

	def remove_doubles(self, a_list):
		duplicate = None
		for item in a_list:
			if duplicate != item:
				duplicate = item
				yield item

	def gotRecordEvent(self, service, event):
		prevRecords = self.records_running
		if event in (iRecordableService.evEnd, iRecordableService.evStart, None):
			recs = self.nav.getRecordings()
			self.records_running = len(recs)
			if self.records_running != prevRecords:
				self.updateAddon()

	def onGammaChanged(self):
		self.serviceEnded = False  # the new service has reported its own gamma
		self.scheduleAddonUpdate()

	def onServiceEnd(self):
		self.serviceEnded = True  # keep gamma hidden until the new service reports its own
		self.updateAddon()

	def scheduleAddonUpdate(self):
		if hasattr(self, "refreshAddon"):
			self.refreshAddon.stop()
			self.refreshAddon.start(200)

	def checkCrypto_update(self):
		if NavigationInstance.instance is not None:
			service = NavigationInstance.instance.getCurrentService()
			info = service and service.info()
			if info:
				newCrypto = createCurrentCaidLabel(info)
				if newCrypto != self.currentCrypto and self.isCryptedDetected:
					self.currentCrypto = newCrypto
					self.updateAddon()

	def updateAddon(self):
		self.refreshAddon.stop()

		filteredElements = []

		for x in self.elements:
			enabledKey = self.detectVisible(x) if x != "separator" else "separator"
			is_off = isinstance(enabledKey, str) and "_off" in enabledKey
			if isinstance(enabledKey, str):
				enabledKey = enabledKey.replace("_off", "")
			if enabledKey:
				if not is_off:
					filteredElements.append(enabledKey)
			elif self.autoresizeMode in ["auto", "fixed"] or (x in self.permanentIcons and not is_off):
				filteredElements.append(x + "!")

		filteredElements = list(self.remove_doubles(filteredElements))

		if filteredElements and filteredElements[-1] == "separator" and len(filteredElements) > 1 and filteredElements[len(filteredElements) - 2] != "currentCrypto":
			del filteredElements[-1]

		if self.autoresizeWidth and self.instance and self.textRenderer.instance:
			self.fitWidthToElements(filteredElements)

		l_list = []
		l_list.append((filteredElements,))
		self.l.setList(l_list)

	def fitWidthToElements(self, sequence):
		items = self.resolveElements(sequence)
		width = sum(item[1] for item in items) + self.spacing * (len(items) - 1) + 2 if items else 0  # 2 is the margin used for texts
		size = self.instance.size()
		if width != size.width():
			if self.alignment == "right":
				pos = self.instance.position()
				self.instance.move(ePoint(pos.x() + size.width() - width, pos.y()))
			self.instance.resize(eSize(width, size.height()))
			self.l.setItemWidth(max(width, 1))

	def detectVisible(self, key):
		if self.nav is None:
			return None
		service = self.nav.getCurrentService()
		info = service and service.info()
		if not info:
			return None
		pending_service_ref = self.nav.getCurrentServiceReferenceOriginal()
		pending_sref = pending_service_ref and pending_service_ref.toString() or ""
		isIPTV = "%3a//" in pending_sref.lower() and not pending_service_ref.getStreamRelay()
		if isIPTV:
			self.isCryptedDetected = False

		if key == "videoRes":
			video_height = getVideoHeight(info)
			if video_height >= 1500:
				return "IS_4K"
			return "IS_HD" if video_height >= 720 else "IS_SD"
		elif key == "txt":
			tpid = info.getInfo(iServiceInformation.sTXTPID)
			if 0 < tpid < 100000:
				return key
		elif key == "dolby":
			audio = service.audioTracks()
			if audio:
				for idx in range(audio.getNumberOfTracks()):
					description = StdAudioDesc(audio.getTrackInfo(idx).getDescription())
					if description and description.split()[0] in ("AC4", "AAC+", "AC3", "AC3+", "Dolby", "DTS", "DTS-HD", "HE-AAC", "IPCM", "LPCM", "WMA Pro"):
						return key
		elif key == "audioCodec":
			description = getCurrentAudioCodec(service)
			icon = AUDIO_CODEC_INFO.get(description, (description, ""))[1]
			if icon:
				return ("dynamicIcon", "audioCodec", f"{self.codecIconPrefix}{icon}")
		elif key == "audioChannels":
			label = AUDIO_CHANNEL_LABELS.get(getCurrentAudioChannels(service))
			if label:
				icon = label.replace(".", "-")  # "5.1" -> "5-1", "2.0" -> "2-0"
				return ("dynamicIcon", "audioChannels", f"{self.codecIconPrefix}{icon}")
		elif key == "videoCodec":
			icon = VIDEO_CODEC_INFO.get(getCurrentVideoCodec(info), ("", ""))[1]
			if icon:
				return ("dynamicIcon", "videoCodec", f"{self.codecIconPrefix}{icon}")
		elif key == "crypt":
			if isIPTV:
				return key + "_off"
			isSoftCSA = info.getInfo(iServiceInformation.sIsSoftCSA) == 1
			if info.getInfo(iServiceInformation.sIsCrypted) == 1 and not isSoftCSA and scramblingState(info) != 0 and not isFallbackStream(service, pending_service_ref):
				self.isCryptedDetected = True
				return "IS_CRYPT"
			if isSoftCSA:
				self.isCryptedDetected = True
				return "IS_CRYPT_CSA"
		elif key == "cryptscsa":
			if isIPTV:
				return key + "_off"
			if info.getInfo(iServiceInformation.sIsSoftCSA) == 1:
				self.isCryptedDetected = True
				return key
		elif key == "audiotrack":
			audio = service.audioTracks()
			if audio and audio.getNumberOfTracks() > 1:
				return key
		elif key == "subtitletrack":
			subtitle = service.subtitle()
			if subtitle and subtitle.getSubtitleList():
				return key
		elif key == "hbbtv":
			if info.getInfoString(iServiceInformation.sHBBTVUrl):
				return key
		elif key == "pdc":
			event = info.getEvent(0)  # now
			if event and event.getPdcPil():
				return key
		elif key == "subservices":
			if hasActiveSubservicesForCurrentChannel(service):
				return key
		elif key == "stream":
			if self.streamServer and (self.streamServer.getConnectedClients() or StreamServiceList):
				return key
		elif key == "currentCrypto":
			if isIPTV:
				self.refreshCryptoInfo.stop()
				self.currentCrypto = ""
				return key + "_off"
			self.currentCrypto = createCurrentCaidLabel(info)
			self.refreshCryptoInfo.start(1000)
			return key
		elif key == "record":
			self.gotRecordEvent(None, None)
			if self.records_running > 0:
				return key
		elif key == "gamma":
			if not self.serviceEnded:
				hdr = info.getInfo(iServiceInformation.sHDRType)
				if hdr > 0:
					return {3: "IS_HDR", 1: "IS_HDR10", 2: "IS_HLG"}.get(hdr)
				return {1: "IS_HDR", 2: "IS_HDR10", 3: "IS_HLG"}.get(info.getInfo(iServiceInformation.sGamma))
		elif key == "tuners":
			tuners = []
			if self.frontendInfoSource:
				for n in nimmanager.nim_slots:
					if n.enabled:
						if n.slot == self.frontendInfoSource.slot_number:
							color = Hex2strColor(self.tunerColors[0])
						elif self.frontendInfoSource.tuner_mask & 1 << n.slot:
							color = Hex2strColor(self.tunerColors[1])
						else:
							continue
						tuners.append(color + chr(ord("A") + n.slot))
				self.tuner_string = " ".join(tuners)
			if tuners:
				return key
		elif key == "catchup":
			match = re.search(r"catchupdays=(\d*)", pending_sref)
			if match and int(match.group(1)) > 0:
				return key
		elif key == "servicetype":
			if isIPTV:
				return "iptv"
			tuner_system = self.frontendInfoSource and self.frontendInfoSource.frontend_type
			if tuner_system:
				for system, servicetype in (("DVB-S", "sat"), ("DVB-C", "cable"), ("DVB-T", "terestrial")):
					if system in tuner_system:
						return servicetype
		elif key in ("updateStable", "updateUnstable"):
			if self.updateStateKey == key:
				return key
		return None

	def findDynamicIcon(self, enabledKey):
		kind, iconName = enabledKey[1:3]
		if kind == "videoCodec":
			path, cache = self.videoCodecIconPath, self.videoCodecIconCache
		elif kind == "audioChannels":
			path, cache = self.audioChannelsIconPath, self.audioChannelsIconCache
		else:  # "audioCodec"
			path, cache = self.audioCodecIconPath, self.audioCodecIconCache
		if iconName in cache:
			return cache[iconName]
		pic = None
		for extension in (".svg", ".png"):
			filename = resolveFilename(SCOPE_GUISKIN, join(path, iconName + extension))
			if fileExists(filename):
				pic = LoadPixmap(filename)
				break
		cache[iconName] = pic
		return pic

	def findCryptoIcon(self, label):
		# label from createCurrentCaidLabel(): "FTA", "NDS", "NDS@device", "CI0" or "CI0 + NDS"
		name = label.split("@")[0].strip()
		if name in self.cryptoIconCache:
			return self.cryptoIconCache[name]
		pic = None
		for iconName in [name.replace(" + ", "_")] + [x.strip() for x in name.split("+")]:
			for extension in (".svg", ".png"):
				filename = resolveFilename(SCOPE_GUISKIN, join(self.cryptoIconPath, self.codecIconPrefix + iconName + extension))
				if fileExists(filename):
					pic = LoadPixmap(filename)
					break
			if pic:
				break
		self.cryptoIconCache[name] = pic
		return pic

	def resolveElements(self, sequence):
		# returns a list of (kind, width, data), kind is "pic", "separator" or "text"; elements with nothing to draw are left out
		items = []
		for x in sequence:
			enabledKey = x
			isOn = True
			if x[-1] == "!":
				enabledKey = enabledKey.rstrip("!")
				isOn = False

			pic = None
			if isOn:
				if isinstance(enabledKey, tuple) and enabledKey[0] == "dynamicIcon":
					pic = self.findDynamicIcon(enabledKey)
				elif isinstance(enabledKey, str) and enabledKey in self.pixmaps:
					pic = LoadPixmap(resolveFilename(SCOPE_GUISKIN, self.pixmaps[enabledKey]))
			else:
				if enabledKey == "videoRes":
					enabledKey = "IS_HD"
				if isinstance(enabledKey, str):
					if enabledKey in self.pixmaps:
						pic = LoadPixmap(resolveFilename(SCOPE_GUISKIN, self.pixmaps[enabledKey]))
					if enabledKey in self.pixmapsDisabled:
						pic = LoadPixmap(resolveFilename(SCOPE_GUISKIN, self.pixmapsDisabled[enabledKey]))

			if enabledKey != "separator" and enabledKey != "currentCrypto" and enabledKey != "tuners":
				if pic:
					items.append(("pic", pic.size().width(), pic))
			elif enabledKey == "separator":
				items.append(("separator", self.separatorLineThickness, None))
			else:
				res_string = self.tuner_string if enabledKey == "tuners" else self.currentCrypto
				if res_string and enabledKey == "currentCrypto" and self.cryptoIconPath and (pic := self.findCryptoIcon(res_string)):
					items.append(("pic", pic.size().width(), pic))
				elif res_string:
					textWidth = self._calcTextWidth(res_string, font=self.font, size=eSize(self.getDesktopWith() // 3, 0))
					items.append(("text", textWidth, res_string))
		return items

	def buildEntry(self, sequence):
		xPos = self.instance.size().width() if self.alignment == "right" else 0
		yPos = 0
		height = self.instance.size().height()

		res = [None]

		for kind, width, data in self.resolveElements(sequence):
			if kind == "pic":
				pixd_height = data.size().height()
				pic_x_pos = (xPos - width) if self.alignment == "right" else xPos
				pic_y_pos = yPos + (height - pixd_height) // 2
				res.append(MultiContentEntryPixmapAlphaBlend(
					pos=(pic_x_pos, pic_y_pos),
					size=(width, pixd_height),
					png=data,
					backcolor=None, backcolor_sel=None, flags=BT_ALIGN_CENTER))
			elif kind == "separator":
				res.append(MultiContentEntryText(
					pos=(xPos - self.separatorLineThickness, yPos), size=(self.separatorLineThickness, height),
					font=0, flags=RT_HALIGN_LEFT | RT_VALIGN_CENTER,
					text="",
					color=self.separatorLineColor, color_sel=self.separatorLineColor,
					backcolor=self.separatorLineColor, backcolor_sel=self.separatorLineColor))
			else:
				valign = {"center": RT_VALIGN_CENTER, "bottom": RT_VALIGN_BOTTOM}.get(self.textValign, RT_VALIGN_TOP)
				res.append(MultiContentEntryText(
					pos=(xPos - width - 2, yPos if valign != RT_VALIGN_TOP else yPos - 2), size=(width + 2, height),
					font=0, flags=RT_HALIGN_CENTER | valign,
					text=data,
					color=self.foreColor, color_sel=self.foreColor,
					textBWidth=1, textBColor=0x000000,
					backcolor=self.textBackColor, backcolor_sel=self.textBackColor))
			if self.alignment == "right":
				xPos -= width + self.spacing
			else:
				xPos += width + self.spacing
		return res

	def checkUpdateState(self, configElement=None, refresh=True):
		if versioncheck.getUnstableUpdateAvailable():
			newKey = "updateUnstable"
		elif versioncheck.getStableUpdateAvailable():
			newKey = "updateStable"
		else:
			newKey = None
		if newKey != self.updateStateKey:
			self.updateStateKey = newKey
			if refresh and not Standby.inStandby:
				self.updateAddon()

	def getDesktopWith(self):
		return getDesktop(0).size().width()

	def _calcTextWidth(self, text, font=None, size=None):
		if size:
			self.textRenderer.instance.resize(size)
		if font:
			self.textRenderer.instance.setFont(font)
		self.textRenderer.text = text
		return self.textRenderer.instance.calculateSize().width()

	def postWidgetCreate(self, instance):
		instance.setSelectionEnable(False)
		instance.setContent(self.l)
		instance.allowNativeKeys(False)

	def applySkin(self, desktop, parent):
		attribs = []
		for (attrib, value) in self.skinAttributes[:]:
			if attrib == "pixmaps":
				self.pixmaps = {k: v for k, v in (item.split(':') for item in value.split(','))}
			elif attrib == "pixmapsDisabled":
				self.pixmapsDisabled = {k: v for k, v in (item.split(':') for item in value.split(','))}
			elif attrib == "audioCodecIconPath":
				self.audioCodecIconPath = value
			elif attrib == "videoCodecIconPath":
				self.videoCodecIconPath = value
			elif attrib == "audioChannelsIconPath":
				self.audioChannelsIconPath = value
			elif attrib == "cryptoIconPath":
				self.cryptoIconPath = value
			elif attrib == "spacing":
				self.spacing = parseScale(value)
			elif attrib == "alignment":
				self.alignment = value
			elif attrib == "orientation":
				self.orientation = self.orientations.get(value, self.orientations["orHorizontal"])
				if self.orientation == eListbox.orHorizontal:
					self.instance.setOrientation(eListbox.orVertical)
					self.l.setOrientation(eListbox.orVertical)
				else:
					self.instance.setOrientation(eListbox.orHorizontal)
					self.l.setOrientation(eListbox.orHorizontal)
			elif attrib == "elements":
				self.elements = value.split(",")
			elif attrib == "separatorLineColor":
				self.separatorLineColor = parseColor(value).argb()
			elif attrib == "separatorLineThickness":
				self.separatorLineThickness = parseScale(value)
			elif attrib == "autoresizeMode":
				self.autoresizeMode = value
			elif attrib == "autoresizeWidth":
				self.autoresizeWidth = parseBoolean("autoresizeWidth", value)
			elif attrib == "font":
				self.font = parseFont(value, parent.scale)
			elif attrib == "foregroundColor":
				self.foreColor = parseColor(value).argb()
			elif attrib == "textBackColor":
				self.textBackColor = parseColor(value).argb()
			elif attrib == "textValign":
				self.textValign = value
			elif attrib == "permanent":
				self.permanentIcons = value.split(",")
			else:
				attribs.append((attrib, value))
		self.skinAttributes = attribs
		self.l.setFont(0, self.font)
		return GUIAddon.applySkin(self, desktop, parent)
