from Components.GUIComponent import GUIComponent
from skin import parseColor, parseFont, parseScale, applySkinFactor, serviceListTemplates

from enigma import eListboxServiceContent, eListboxServiceTemplateContent, eListbox, eServiceCenter, eServiceReference, gFont, eRect, eSize
from Tools.LoadPixmap import LoadPixmap
# from Tools.TextBoundary import getTextBoundarySize

from Tools.Directories import resolveFilename, SCOPE_CURRENT_SKIN

from Components.Renderer.Picon import getPiconName
from Components.config import config


def refreshServiceList(configElement=None):
	from Screens.InfoBar import InfoBar
	InfoBarInstance = InfoBar.instance
	if InfoBarInstance is not None:
		servicelist = InfoBarInstance.servicelist
		if servicelist:
			servicelist.setMode()


class ServiceList(GUIComponent):
	MODE_NORMAL = 0
	MODE_FAVOURITES = 1

	def createContent(self):
		return eListboxServiceContent()

	def __init__(self, serviceList):
		self.serviceList = serviceList
		GUIComponent.__init__(self)
		self.l = self.createContent()  # noqa: E741

		pic = LoadPixmap(cached=True, path=resolveFilename(SCOPE_CURRENT_SKIN, "icons/folder.png"))
		pic and self.l.setPixmap(self.l.picFolder, pic)

		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/marker.png"))
		pic and self.l.setPixmap(self.l.picMarker, pic)

		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/ico_dvb-s.png"))
		pic and self.l.setPixmap(self.l.picDVB_S, pic)

		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/ico_dvb-c.png"))
		pic and self.l.setPixmap(self.l.picDVB_C, pic)

		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/ico_dvb-t.png"))
		pic and self.l.setPixmap(self.l.picDVB_T, pic)

		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/ico_stream.png"))
		pic and self.l.setPixmap(self.l.picStream, pic)

		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/ico_service_group.png"))
		pic and self.l.setPixmap(self.l.picServiceGroup, pic)

		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/icon_crypt.png"))
		pic and self.l.setPixmap(self.l.picCrypto, pic)

		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/record.png"))
		pic and self.l.setPixmap(self.l.picRecord, pic)

		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/ico_hd-fs8.png"))
		pic and self.l.setPixmap(self.l.picHD, pic)
		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/ico_sd-fs8.png"))
		pic and self.l.setPixmap(self.l.picSD, pic)
		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/ico_uhd-fs8.png"))
		pic and self.l.setPixmap(self.l.pic4K, pic)
		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/ico_catchup-fs8.png"))
		pic and self.l.setPixmap(self.l.picCatchup, pic)
		pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, "icons/ico_altref-fs8.png"))
		pic and self.l.setPixmap(self.l.picBackup, pic)

		try:  # "config.recording" not available in VuRecovery mode
			self.l.setAlternativeRecordMatching(config.recording.record_icon_match.value == "Sref only")
		except AttributeError:
			pass

		self.root = None
		self.mode = self.MODE_NORMAL
		self.listHeight = 0
		self.listHeightOrig = 0
		self.listWidth = 0
		self.ServiceNumberFontName = "Regular"
		self.ServiceNumberFontSize = 20
		self.ServiceNameFontName = "Regular"
		self.ServiceNameFontSize = 22
		self.ServiceInfoFontName = "Regular"
		self.ServiceInfoFontSize = 18
		self.ServiceNextInfoFontName = "Regular"
		self.ServiceNextInfoFontSize = 15
		self.ServiceRemainingInfoFontName = "Regular"
		self.ServiceRemainingInfoFontSize = 18
		self.progressBarWidth = 52
		self.progressPercentWidth = 0
		self.fieldMargins = 10
		self.sidesMargin = 0
		self.ItemHeight = applySkinFactor(28)
		self.ItemHeightTwoLine = applySkinFactor(58)
		self.ItemHeightSkin = applySkinFactor(28)
		self.ItemHeightTwoLineSkin = applySkinFactor(58)
		self.selectionPixmapSingle = None
		self.selectionPixmapDouble = None

		self.onSelectionChanged = []

	def applySkin(self, desktop, parent):
		def foregroundColorMarked(value):
			self.l.setColor(eListboxServiceContent.markedForeground, parseColor(value))

		def foregroundColorMarkedSelected(value):
			self.l.setColor(eListboxServiceContent.markedForegroundSelected, parseColor(value))

		def backgroundColorMarked(value):
			self.l.setColor(eListboxServiceContent.markedBackground, parseColor(value))

		def backgroundColorMarkedSelected(value):
			self.l.setColor(eListboxServiceContent.markedBackgroundSelected, parseColor(value))

		def foregroundColorServiceNotAvail(value):
			self.l.setColor(eListboxServiceContent.serviceNotAvail, parseColor(value))

		def foregroundColorServiceSelected(value):
			self.l.setColor(eListboxServiceContent.serviceSelected, parseColor(value))

		def foregroundColorEvent(value):
			self.l.setColor(eListboxServiceContent.eventForeground, parseColor(value))

		def foregroundColorNextEvent(value):
			self.l.setColor(eListboxServiceContent.eventNextForeground, parseColor(value))

		def foregroundColorEventRemaining(value):
			self.l.setColor(eListboxServiceContent.eventRemainingForeground, parseColor(value))

		def colorServiceDescription(value):
			self.l.setColor(eListboxServiceContent.eventForeground, parseColor(value))

		def foregroundColorEventSelected(value):
			self.l.setColor(eListboxServiceContent.eventForegroundSelected, parseColor(value))

		def foregroundColorEventNextSelected(value):
			self.l.setColor(eListboxServiceContent.eventNextForegroundSelected, parseColor(value))

		def foregroundColorEventRemainingSelected(value):
			self.l.setColor(eListboxServiceContent.eventRemainingForegroundSelected, parseColor(value))

		def colorServiceDescriptionSelected(value):
			self.l.setColor(eListboxServiceContent.eventForegroundSelected, parseColor(value))

		def foregroundColorEventborder(value):
			self.l.setColor(eListboxServiceContent.eventborderForeground, parseColor(value))

		def foregroundColorEventborderSelected(value):
			self.l.setColor(eListboxServiceContent.eventborderForegroundSelected, parseColor(value))

		def colorEventProgressbar(value):
			self.l.setColor(eListboxServiceContent.serviceEventProgressbarColor, parseColor(value))

		def colorEventProgressbarSelected(value):
			self.l.setColor(eListboxServiceContent.serviceEventProgressbarColorSelected, parseColor(value))

		def colorEventProgressbarBorder(value):
			self.l.setColor(eListboxServiceContent.serviceEventProgressbarBorderColor, parseColor(value))

		def colorEventProgressbarBorderSelected(value):
			self.l.setColor(eListboxServiceContent.serviceEventProgressbarBorderColorSelected, parseColor(value))

		def colorServiceRecorded(value):
			self.l.setColor(eListboxServiceContent.serviceRecorded, parseColor(value))

		def colorFallbackItem(value):
			self.l.setColor(eListboxServiceContent.serviceItemFallback, parseColor(value))

		def colorServiceSelectedFallback(value):
			self.l.setColor(eListboxServiceContent.serviceSelectedFallback, parseColor(value))

		def colorServiceDescriptionFallback(value):
			self.l.setColor(eListboxServiceContent.eventForegroundFallback, parseColor(value))

		def colorServiceDescriptionSelectedFallback(value):
			self.l.setColor(eListboxServiceContent.eventForegroundSelectedFallback, parseColor(value))

		def colorServiceNextDescriptionFallback(value):
			self.l.setColor(eListboxServiceContent.eventNextForegroundFallback, parseColor(value))

		def colorServiceNextDescriptionSelectedFallback(value):
			self.l.setColor(eListboxServiceContent.eventNextForegroundSelectedFallback, parseColor(value))

		def colorServiceRemainingDescriptionFallback(value):
			self.l.setColor(eListboxServiceContent.eventRemainingForegroundFallback, parseColor(value))

		def colorServiceRemainingDescriptionSelectedFallback(value):
			self.l.setColor(eListboxServiceContent.eventRemainingForegroundSelectedFallback, parseColor(value))

		def picServiceEventProgressbar(value):
			pic = LoadPixmap(resolveFilename(SCOPE_CURRENT_SKIN, value))
			pic and self.l.setPixmap(self.l.picServiceEventProgressbar, pic)

		def serviceNameFont(value):
			font = parseFont(value, parent.scale)
			self.ServiceNameFontName = font.family
			self.ServiceNameFontSize = font.pointSize

		def serviceInfoFont(value):
			font = parseFont(value, parent.scale)
			self.ServiceInfoFontName = font.family
			self.ServiceInfoFontSize = font.pointSize
			font = parseFont(value, ((5, 6), (1, 1)))
			self.ServiceNextInfoFontName = font.family
			self.ServiceNextInfoFontSize = font.pointSize

		def serviceRemainingInfoFont(value):
			font = parseFont(value, parent.scale)
			self.ServiceRemainingInfoFontName = font.family
			self.ServiceRemainingInfoFontSize = font.pointSize

		def serviceNumberFont(value):
			font = parseFont(value, parent.scale)
			self.ServiceNumberFontName = font.family
			self.ServiceNumberFontSize = font.pointSize

		def progressbarHeight(value):
			self.l.setProgressbarHeight(parseScale(value))

		def progressbarBorderWidth(value):
			self.l.setProgressbarBorderWidth(parseScale(value))

		def progressBarWidth(value):
			self.progressBarWidth = parseScale(value)

		def progressPercentWidth(value):
			self.progressPercentWidth = parseScale(value)

		def fieldMargins(value):
			self.fieldMargins = parseScale(value)

		def nonplayableMargins(value):
			self.l.setNonplayableMargins(parseScale(value))

		def itemsDistances(value):
			self.l.setItemsDistances(parseScale(value))

		def piconMargin(value):
			self.l.setPiconMargin(parseScale(value))

		def sidesMargin(value):
			self.sidesMargin = parseScale(value)
			self.l.setSidesMargin(self.sidesMargin)

		def textSeparator(value):
			self.l.setTextSeparator(value)

		def serviceEventSeparator(value):
			self.l.setServiceEventSeparator(value)

		def itemHeightTwoLine(value):
			self.ItemHeightTwoLine = parseScale(value)
			self.ItemHeightTwoLineSkin = self.ItemHeightTwoLine

		def itemHeight(value):
			self.ItemHeight = parseScale(value)
			self.ItemHeightSkin = self.ItemHeight

		def markerLine(value):
			self.l.setMarkerAsLine(parseScale(value))

		def markerLineColor(value):
			self.l.setMarkerLineColor(parseColor(value))

		def markerTextAlignment(value):
			self.l.setMarkerTextAlignment(value)

		def serviceItemHeight(value):  # for legacy support
			itemHeight(value)

		for (attrib, value) in sorted(self.skinAttributes, key=lambda x: 0 if x[0] == "itemHeight" else 1):
			try:
				locals().get(attrib)(value)
				self.skinAttributes.remove((attrib, value))
			except Exception:
				pass
		rc = GUIComponent.applySkin(self, desktop, parent)
		self.listHeight = self.instance.size().height()
		self.listWidth = self.instance.size().width()
		self.listHeightOrig = self.listHeight
		self.setFontsize()
		self.setMode(self.mode)
		return rc

	def connectSelChanged(self, fnc):
		if fnc not in self.onSelectionChanged:
			self.onSelectionChanged.append(fnc)

	def disconnectSelChanged(self, fnc):
		if fnc in self.onSelectionChanged:
			self.onSelectionChanged.remove(fnc)

	def selectionChanged(self):
		for x in self.onSelectionChanged:
			x()

	def _lastRootFirst(self, bouquets):
		"""The bouquets with the one of the saved root (the bouquet of the last zap in the channel list) first. A service that is in
		several bouquets was otherwise found in the first of them that has it: when the service was not in the list that is
		shown (live TV played again after a movie), the channel list came back on another bouquet than the one it was played from."""
		lastroot = getattr(self.serviceList, "lastroot", None)
		path = [x for x in (lastroot.value if lastroot is not None else "").split(";") if x]
		if not path:
			return bouquets
		last = eServiceReference(path[-1])
		return sorted(bouquets, key=lambda bouquet: bouquet[1] != last)  # stable: the others keep their order

	def setCurrent(self, ref, adjust=True):
		if self.l.setCurrent(ref):
			return None
		from Components.ServiceEventTracker import InfoBarCount
		if adjust and config.usage.multibouquet.value and InfoBarCount == 1 and ref and ref.type != 8192:
			print("[servicelist] search for service in userbouquets")
			isRadio = ref.toString().startswith(("1:0:2:", "1:0:A:"))
			if self.serviceList:
				revert_mode = config.servicelist.lastmode.value
				revert_root = self.getRoot()
				if not isRadio:
					self.serviceList.setModeTv()
					revert_tv_root = self.getRoot()
					bouquets = self._lastRootFirst(self.serviceList.getBouquetList())
					for bouquet in bouquets:
						self.serviceList.enterUserbouquet(bouquet[1])
						if self.l.setCurrent(ref):
							print("[servicelist] service found in userbouquet", bouquet[0])
							config.servicelist.lastmode.save()
							self.serviceList.saveChannel(ref)
							self.serviceList.saveRoot()  # the bouquet of the service goes with it, else the saved root is the old one: after a restart the service is not in the channel list that is shown, and the EPG opens on the wrong bouquet
							return True
					self.serviceList.enterUserbouquet(revert_tv_root)
				else:
					self.serviceList.setModeRadio()
					revert_radio_root = self.getRoot()
					bouquets = self._lastRootFirst(self.serviceList.getBouquetList())
					for bouquet in bouquets:
						self.serviceList.enterUserbouquet(bouquet[1])
						if self.l.setCurrent(ref):
							print("[servicelist] service found in userbouquet", bouquet[0])
							config.servicelist.lastmode.save()
							self.serviceList.saveChannel(ref)
							self.serviceList.saveRoot()  # see above
							return True
					self.serviceList.enterUserbouquet(revert_radio_root)
				print("[servicelist] service not found in any userbouquets")
				if revert_mode == "tv":
					self.serviceList.setModeTv()
				elif revert_mode == "radio":
					self.serviceList.setModeRadio()
				self.serviceList.enterUserbouquet(revert_root)
		return False

	def getCurrent(self):
		r = eServiceReference()
		self.l.getCurrent(r)
		return r

	def getPrev(self):
		r = eServiceReference()
		self.l.getPrev(r)
		return r

	def getNext(self):
		r = eServiceReference()
		self.l.getNext(r)
		return r

	def getList(self):
		return self.l.getList()

	def atBegin(self):
		return self.instance.atBegin()

	def atEnd(self):
		return self.instance.atEnd()

	def moveUp(self):
		self.instance.moveSelection(self.instance.moveUp)

	def moveDown(self):
		self.instance.moveSelection(self.instance.moveDown)

	def moveToChar(self, char):
		# TODO fill with life
		print("[ServiceList] Next char: ")
		index = self.l.getNextBeginningWithChar(char)
		indexup = self.l.getNextBeginningWithChar(char.upper())
		if indexup != 0:
			if index > indexup or index == 0:
				index = indexup

		self.instance.moveSelectionTo(index)
		print("[ServiceList] Moving to character " + str(char))

	def moveToNextMarker(self):
		idx = self.l.getNextMarkerPos()
		self.instance.moveSelectionTo(idx)

	def moveToPrevMarker(self):
		idx = self.l.getPrevMarkerPos()
		self.instance.moveSelectionTo(idx)

	def moveToIndex(self, index):
		self.instance.moveSelectionTo(index)

	def getCurrentIndex(self):
		return self.instance.getCurrentIndex()

	GUI_WIDGET = eListbox

	def setItemsPerPage(self):
		numberOfRows = config.usage.serviceitems_per_page.value
		self.two_lines_val = int(config.usage.servicelist_twolines.value)
		if self.two_lines_val:
			numberOfRows = int(numberOfRows / ((self.ItemHeightTwoLineSkin / self.ItemHeightSkin)) if self.ItemHeightSkin and self.ItemHeightTwoLineSkin else 2)
		itemHeight = self.ItemHeightTwoLineSkin if self.two_lines_val else self.ItemHeightSkin
		if numberOfRows > 0:
			itemHeight = self.listHeight // numberOfRows
		if self.two_lines_val:
			self.ItemHeightTwoLine = itemHeight
		else:
			self.ItemHeight = itemHeight
		self.instance.resize(eSize(self.listWidth, self.listHeightOrig // itemHeight * itemHeight))
		self.l.setItemHeight(self.ItemHeightTwoLine if self.two_lines_val else self.ItemHeight)

	def getSelectionPosition(self):
		# Adjust absolute index to index in displayed view
		two_lines_val = int(config.usage.servicelist_twolines.value)
		itemHeight = self.ItemHeight if not two_lines_val else self.ItemHeightTwoLine
		rowsPerPage = self.listHeight // itemHeight
		index = self.getCurrentIndex() % rowsPerPage
		sely = self.instance.position().y() + itemHeight * index
		if sely >= self.instance.position().y() + self.listHeight:
			sely -= self.listHeight
		return self.listWidth + self.instance.position().x(), sely

	def setFontsize(self):
		self.ServiceNumberFont = gFont(self.ServiceNumberFontName, self.ServiceNumberFontSize + config.usage.servicenum_fontsize.value)
		self.ServiceNameFont = gFont(self.ServiceNameFontName, self.ServiceNameFontSize + config.usage.servicename_fontsize.value)
		self.ServiceInfoFont = gFont(self.ServiceInfoFontName, self.ServiceInfoFontSize + config.usage.serviceinfo_fontsize.value)
		self.ServiceNextInfoFont = gFont(self.ServiceNextInfoFontName, self.ServiceNextInfoFontSize + config.usage.serviceinfo_fontsize.value)
		self.ServiceRemainingInfoFont = gFont(self.ServiceRemainingInfoFontName, self.ServiceRemainingInfoFontSize + config.usage.serviceinfo_fontsize.value)
		self.l.setElementFont(self.l.celServiceName, self.ServiceNameFont)
		self.l.setElementFont(self.l.celServiceNumber, self.ServiceNumberFont)
		self.l.setElementFont(self.l.celServiceInfo, self.ServiceInfoFont)
		self.l.setElementFont(self.l.celServiceNextInfo, self.ServiceNextInfoFont)
		self.l.setElementFont(self.l.celServiceInfoRemainingTime, self.ServiceRemainingInfoFont)
		if "perc" in config.usage.show_event_progress_in_servicelist.value:
			self.l.setElementFont(self.l.celServiceEventProgressbar, self.ServiceInfoFont)

	def postWidgetCreate(self, instance):
		instance.setWrapAround(True)
		instance.setContent(self.l)
		instance.selectionChanged.get().append(self.selectionChanged)
		self.setFontsize()

	def preWidgetRemove(self, instance):
		instance.setContent(None)
		instance.selectionChanged.get().remove(self.selectionChanged)

	def getRoot(self):
		return self.root

	def getRootServices(self):
		serviceHandler = eServiceCenter.getInstance()
		list = serviceHandler.list(self.root)
		dest = []
		if list is not None:
			while True:
				s = list.getNext()
				if s.valid():
					dest.append(s.toString())
				else:
					break
		return dest

	def setPlayableIgnoreService(self, ref):
		self.l.setIgnoreService(ref)

	def setRoot(self, root, justSet=False):
		self.root = root
		self.l.setRoot(root, justSet)
		if not justSet:
			self.l.sort()
		self.selectionChanged()

	def resetRoot(self):
		index = self.instance.getCurrentIndex()
		self.l.setRoot(self.root, False)
		self.l.sort()
		self.instance.moveSelectionTo(index)

	def removeCurrent(self):
		self.l.removeCurrent()

	def addService(self, service, beforeCurrent=False):
		self.l.addService(service, beforeCurrent)

	def finishFill(self):
		self.l.FillFinished()
		self.l.sort()

# stuff for multiple marks (edit mode / later multiepg)
	def clearMarks(self):
		self.l.initMarked()

	def isMarked(self, ref):
		return self.l.isMarked(ref)

	def addMarked(self, ref):
		self.l.addMarked(ref)

	def removeMarked(self, ref):
		self.l.removeMarked(ref)

	def getMarked(self):
		i = self.l
		i.markedQueryStart()
		ref = eServiceReference()
		marked = []
		while i.markedQueryNext(ref) == 0:
			marked.append(ref.toString())
			ref = eServiceReference()
		return marked

	# just for movemode.. only one marked entry..
	def setCurrentMarked(self, state):
		self.l.setCurrentMarked(state)

	def setMode(self, mode):
		self.mode = mode
		self.setItemsPerPage()
		self.l.setVisualMode(eListboxServiceContent.visModeComplex if not self.two_lines_val else eListboxServiceContent.visSkinDefined)

		if self.two_lines_val:
			timeText = _("%d min")
			self.l.setTextTime(timeText)

		if self.two_lines_val > 1:
			nextTitle = _("NEXT") + ":  "
			self.l.setNextTitle(nextTitle)

		self.l.setHasNextEvent(self.two_lines_val > 1)

		if config.usage.service_icon_enable.value:
			self.l.setGetPiconNameFunc(getPiconName)
		else:
			self.l.setGetPiconNameFunc(None)

		progressWidth = self.progressBarWidth
		if "perc" in config.usage.show_event_progress_in_servicelist.value:
			progressWidth = self.progressPercentWidth or self.progressBarWidth

		self.l.setElementPosition(self.l.celServiceEventProgressbar, eRect(0, 0, progressWidth, self.ItemHeight))

		self.setFontsize()

		self.l.setHideNumberMarker(config.usage.hide_number_markers.value)
		self.l.setServiceTypeIconMode(int(config.usage.servicetype_icon_mode.value))
		self.l.setCryptoIconMode(int(config.usage.crypto_icon_mode.value))
		self.l.setRecordIndicatorMode(int(config.usage.record_indicator_mode.value))
		self.l.setColumnWidth(-1 if self.two_lines_val else int(config.usage.servicelist_column.value))
		self.l.setProgressBarMode(config.usage.show_event_progress_in_servicelist.value)
		self.l.setChannelNumbersVisible(config.usage.show_channel_numbers_in_servicelist.value)
		self.l.setAlternativeNumberingMode(config.usage.alternative_number_mode.value)

	def selectionEnabled(self, enabled):
		if self.instance is not None:
			self.instance.setSelectionEnable(enabled)


class TemplatedServiceList(ServiceList):
	"""Service list whose rows are designed by the skin, see doc/SERVICELIST_TEMPLATES.md.

	Only used when the skin defines <servicelisttemplates> and the user did not select the classic
	list; everything but the painting is shared with the classic ServiceList."""
	TEMPLATE_BY_TWOLINES = ("single", "double", "double_next")

	def createContent(self):
		return eListboxServiceTemplateContent()

	def __init__(self, serviceList):
		ServiceList.__init__(self, serviceList)
		self.templateName = None
		self.curItemHeight = self.ItemHeight

	def loadTemplates(self):
		self.l.clearTemplates()
		for style in serviceListTemplates["styles"].values():
			self.l.setStyle(style)
		for template in serviceListTemplates["templates"].values():
			self.l.addTemplate(template)

	def getTemplateName(self):
		templates = serviceListTemplates["templates"]
		wanted = config.usage.servicelist_template.value
		if wanted in templates:
			return wanted
		twoLines = int(config.usage.servicelist_twolines.value)
		name = self.TEMPLATE_BY_TWOLINES[twoLines] if twoLines < len(self.TEMPLATE_BY_TWOLINES) else None
		if name not in templates:
			name = next(iter(templates))
		return name

	def applySkin(self, desktop, parent):
		self.loadTemplates()
		return ServiceList.applySkin(self, desktop, parent)

	def setFontsize(self):
		ServiceList.setFontsize(self)
		usage = config.usage
		for group, delta in ((0, usage.servicename_fontsize.value), (1, usage.servicenum_fontsize.value), (2, usage.serviceinfo_fontsize.value), (3, usage.serviceinfo_fontsize.value), (4, usage.serviceinfo_fontsize.value)):
			self.l.setFontDelta(group, delta)

	def setFlags(self):
		usage = config.usage
		setFlag = self.l.setFlag
		setFlag("cfg.numbers", bool(usage.show_channel_numbers_in_servicelist.value))
		setFlag("cfg.picons", bool(usage.service_icon_enable.value))
		for key, option in (("type", usage.servicetype_icon_mode), ("crypto", usage.crypto_icon_mode), ("rec", usage.record_indicator_mode)):
			setFlag("cfg.%sLeft" % key, option.value == "1")
			setFlag("cfg.%sRight" % key, option.value == "2")
		setFlag("cfg.recColor", usage.record_indicator_mode.value == "3")
		setFlag("cfg.typeAny", usage.servicetype_icon_mode.value != "0")
		setFlag("cfg.cryptoAny", usage.crypto_icon_mode.value != "0")
		progress = usage.show_event_progress_in_servicelist.value
		for mode in ("barleft", "barright", "percleft", "percright"):
			setFlag("cfg." + mode, progress == mode)
		setFlag("cfg.bar", progress.startswith("bar"))
		setFlag("cfg.percent", progress.startswith("perc"))
		column = int(usage.servicelist_column.value)
		setFlag("cfg.column", column > 0)
		self.l.setParam("column", column)  # width="@column" in a template
		setFlag("cfg.altNumbering", bool(usage.alternative_number_mode.value))

	def setItemsPerPage(self):
		name = self.templateName or self.getTemplateName()
		cell = self.l.getTemplateItemHeight(name) or self.ItemHeight
		self.two_lines_val = int(config.usage.servicelist_twolines.value)  # still read by other code
		if self.l.getTemplateOrientation(name) == eListbox.orVertical:
			itemHeight = cell
			numberOfRows = config.usage.serviceitems_per_page.value
			if numberOfRows > 0:
				itemHeight = self.listHeight // max(1, numberOfRows // max(1, self.l.getTemplateRows(name)))
			itemHeight = max(1, itemHeight)
			self.instance.resize(eSize(self.listWidth, self.listHeightOrig // itemHeight * itemHeight))
		else:  # horizontal list or grid: the template defines the size of a cell
			itemHeight = cell
		self.curItemHeight = itemHeight
		self.l.setItemHeight(itemHeight)

	def getSelectionPosition(self):
		itemHeight = self.curItemHeight
		rowsPerPage = max(1, self.listHeight // itemHeight)
		index = self.getCurrentIndex() % rowsPerPage
		sely = self.instance.position().y() + itemHeight * index
		if sely >= self.instance.position().y() + self.listHeight:
			sely -= self.listHeight
		return self.listWidth + self.instance.position().x(), sely

	def setMode(self, mode):
		self.mode = mode
		self.templateName = self.getTemplateName()
		self.l.setTemplate(self.templateName)
		self.setItemsPerPage()
		self.l.setTextTime(_("%d min"))
		self.l.setHideNumberMarker(config.usage.hide_number_markers.value)
		self.l.setChannelNumbersVisible(config.usage.show_channel_numbers_in_servicelist.value)
		self.l.setAlternativeNumberingMode(config.usage.alternative_number_mode.value)
		self.l.setRecordIndicatorMode(int(config.usage.record_indicator_mode.value))
		self.l.setGetPiconNameFunc(getPiconName if config.usage.service_icon_enable.value else None)
		self.setFontsize()
		self.setFlags()
		self.l.invalidateRows()


def createServiceList(serviceList):
	"""Classic list unless the skin brings templates and the user asked for them (applied on GUI restart)."""
	if serviceListTemplates["templates"] and config.usage.servicelist_template.value != "legacy":
		return TemplatedServiceList(serviceList)
	return ServiceList(serviceList)
