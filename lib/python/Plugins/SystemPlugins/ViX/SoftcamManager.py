import re
from os import path, makedirs, remove, rename, symlink, mkdir, listdir, unlink
from datetime import datetime
from time import time, sleep
from enigma import eTimer, eConsoleAppContainer

from Components.ActionMap import ActionMap
from Components.Button import Button
from Components.config import config, configfile, ConfigLocations, ConfigNumber, ConfigSubsection, ConfigYesNo
from Components.Console import Console
from Components.FileList import MultiFileSelectList
from Components.Label import Label
from Components.Pixmap import MultiPixmap
from Components.PluginComponent import plugins
from Components.ScrollLabel import ScrollLabel
from Components.Sources.StaticText import StaticText
from Components.SystemInfo import SystemInfo
import Components.Task
from Screens.Screen import Screen
from Screens.MessageBox import MessageBox
from Tools.Directories import resolveFilename, SCOPE_PLUGINS

config.softcammanager = ConfigSubsection()
config.softcammanager.softcams_autostart = ConfigLocations(default="")
config.softcammanager.softcamtimerenabled = ConfigYesNo(default=False)
config.softcammanager.softcamtimer = ConfigNumber(default=6)
config.softcammanager.showinextensions = ConfigYesNo(default=False)

softcamautopoller = None


def processName(cam):  # the kernel only keeps the first 15 characters of a process name
	return cam[:15]


def updateExtensions(configElement):
	plugins.clearPluginList()
	plugins.readPluginList(resolveFilename(SCOPE_PLUGINS))


config.softcammanager.showinextensions.addNotifier(updateExtensions, initial_call=False)


def SoftcamAutostart(reason, session=None, **kwargs):
	"""called with reason=1 to during shutdown, with reason=0 at startup?"""
	global softcamautopoller
	if reason == 0:
		link = "/etc/init.d/softcam"
		print("[SoftcamAutostart] config.misc.softcams.value=%s" % (config.misc.softcams.value))
		if path.exists(link) and config.misc.softcams.value != "None":
			scr = "softcam.%s" % config.misc.softcams.value
			unlink(link)
			symlink(scr, link)
			cmd = "%s %s" % (link, "start")
			print("[SoftcamAutostart][command]Executing %s" % cmd)
			eConsoleAppContainer().execute(cmd)
		else:
			print("[SoftcamManager] AutoStart Enabled")
			if path.exists("/tmp/SoftcamsDisableCheck"):
				remove("/tmp/SoftcamsDisableCheck")
			softcamautopoller = SoftcamAutoPoller()
			softcamautopoller.start()
	elif reason == 1:
		# Stop Poller
		if softcamautopoller is not None:
			softcamautopoller.stop()
			softcamautopoller = None


def spinnerSkin(skinName):
	imagePath = "%s/images/" % path.dirname(path.realpath(__file__))
	softcamSpinner = ','.join([imagePath + "busy%d.png" % x for x in range(1, 25) if path.exists(imagePath + "busy%d.png" % x)])
	return ["""
	<screen """ + 'name="%s"' % skinName + """ position="center,center" size="%d, %d">
		<widget name="connect" position="center, 0" size="64,64" zPosition="2" """ + 'pixmaps="%s"' % softcamSpinner + """ transparent="1" alphatest="blend"/>
		<widget name="lab1" position="center, 80" halign="center" size="%d,%d" zPosition="1" font="Regular;%d" valign="top" transparent="1"/>
	</screen>""",
		484, 150,
		460, 60, 20,
			]  # noqa: E124


class VIXSoftcamManager(Screen):
	skin = ["""
	<screen name="VIXSoftcamManager" position="center,center" size="%d,%d">
		<panel name="__DynamicColorButtonTemplate__"/>
		<ePixmap pixmap="skin_default/buttons/key_menu.png" position="%d,%d" size="%d,%d" alphatest="blend" transparent="1" zPosition="3" scale="1" />
		<ePixmap pixmap="skin_default/buttons/key_info.png" position="%d,%d" size="%d,%d" alphatest="blend" transparent="1" zPosition="3" scale="1" />
		<widget name="lab1" position="%d,%d" size="%d,%d" font="Regular;%d" halign="right" zPosition="2" transparent="0"/>
		<widget name="list" position="%d,%d" size="%d,%d" transparent="0" scrollbarMode="showOnDemand"/>
		<widget name="lab2" position="%d,%d" size="%d,%d" font="Regular;%d" halign="right" zPosition="2" transparent="0"/>
		<widget name="activecam" position="%d,%d" size="%d,%d" font="Regular;%d" halign="left" zPosition="2" transparent="0" noWrap="1"/>
		<applet type="onLayoutFinish">
			self["list"].instance.setItemHeight(%d)
		</applet>
	</screen>""",
		560, 400,  # screen
		0, 45, 35, 25,  # menu key
		40, 45, 35, 25,  # info key
		40, 110, 170, 20, 22,  # lab1
		225, 110, 240, 100,  # list
		40, 215, 170, 30, 22,  # lab2
		225, 216, 240, 100, 20,  # activecam
		25,
				]  # noqa: E124

	def __init__(self, session):
		Screen.__init__(self, session)
		self.setTitle(_("Softcam manager"))

		self["lab1"] = Label(_("Select:"))
		self["lab2"] = Label(_("Active:"))
		self["activecam"] = Label()
		self.onChangedEntry = []

		self.sentsingle = ""
		self.selectedFiles = config.softcammanager.softcams_autostart.value
		self.defaultDir = "/usr/softcams/"
		self.emlist = MultiFileSelectList(self.selectedFiles, self.defaultDir, showDirectories=False)
		self["list"] = self.emlist

		self["myactions"] = ActionMap(
			["ColorActions", "OkCancelActions", "DirectionActions", "TimerEditActions", "MenuActions"],
			{
				"ok": self.keyStart,
				"cancel": self.close,
				"red": self.close,
				"green": self.keyStart,
				"yellow": self.getRestartPID,
				"blue": self.changeSelectionState,
				"log": self.showLog,  # KEY_INFO
				"menu": self.createSetup,
			}, -1)

		self["key_red"] = Button(_("Close"))
		self["key_green"] = Button("")
		self["key_yellow"] = Button("")
		self["key_blue"] = Button(_("Autostart"))

		self["key_menu"] = StaticText(_("MENU"))
		self["key_info"] = StaticText(_("INFO"))

		self.currentactivecam = ""
		self.activecams = []
		self.activityTimer = eTimer()
		self.activityTimer.timeout.get().append(self.getActivecam)
		self.Console = Console()
		self.showActivecam()
		if self.selectionChanged not in self["list"].onSelectionChanged:
			self["list"].onSelectionChanged.append(self.selectionChanged)

	def createSummary(self):
		from Screens.PluginBrowser import PluginBrowserSummary
		return PluginBrowserSummary

	def createSetup(self):
		from Screens.Setup import Setup
		self.session.open(Setup, 'vixsoftcammanager', 'SystemPlugins/ViX')

	def selectionChanged(self):
		cams = []
		if path.exists("/usr/softcams/"):
			cams = listdir("/usr/softcams")
		SystemInfo["CCcamInstalled"] = False
		SystemInfo["OScamInstalled"] = False
		SystemInfo["NcamInstalled"] = False
		for softcam in cams:
			if softcam.lower().startswith("cccam"):
				SystemInfo["CCcamInstalled"] = True
			elif softcam.lower().startswith("oscam"):
				SystemInfo["OScamInstalled"] = True
			elif softcam.lower().startswith("ncam"):
				SystemInfo["NcamInstalled"] = True
		selcam = ""
		if cams:
			current = self["list"].getCurrent()[0]
			selcam = current[0]
			print("[SoftcamManager] Selectedcam: " + str(selcam))
			if not self.isActive(selcam):
				self["key_green"].setText(_("Start"))
			else:
				self["key_green"].setText(_("Stop"))
			if not self.isActive(selcam):
				self["key_yellow"].setText("")
			else:
				self["key_yellow"].setText(_("Restart"))

			if current[2] is True:
				self["key_blue"].setText(_("Disable startup"))
			else:
				self["key_blue"].setText(_("Enable startup"))
		desc = _("Active:") + " " + self["activecam"].text
		for cb in self.onChangedEntry:
			cb(selcam, desc)

	def changeSelectionState(self):
		cams = []
		if path.exists("/usr/softcams/"):
			cams = listdir("/usr/softcams")
		if cams:
			self["list"].changeSelectionState()
			self.saveSelection()

	def saveSelection(self):
		self.selectedFiles = self["list"].getSelectedList()
		config.softcammanager.softcams_autostart.value = self.selectedFiles
		config.softcammanager.softcams_autostart.save()
		configfile.save()

	def showActivecam(self):
		scanning = _("Wait please while scanning\nfor softcam's...")
		self["activecam"].setText(scanning)
		self.activityTimer.start(10)

	def getActivecam(self):
		self.activityTimer.stop()
		active = []
		for x in self["list"].list:
			active.append(processName(x[0][0]))
		activelist = ",".join(active)
		if activelist:
			self.Console.ePopen("ps.procps -C " + activelist + " | grep -v 'CMD' | sed 's/</ /g' | awk '{print $4}' | awk '{a[$1] = $0} END { for (x in a) { print a[x] } }'", self.showActivecam2)
		else:
			self["activecam"].setText("")
			self["activecam"].show()
		# self.Console.ePopen("ps.procps | grep softcams | grep -v 'grep' | sed 's/</ /g' | awk '{print $5}' | awk '{a[$1] = $0} END { for (x in a) { print a[x] } }' | awk -F'[/] '{print $4}'", self.showActivecam2)

	def showActivecam2(self, result, retval, extra_args):
		if retval == 0:
			self.activecams = [line.strip() for line in result.splitlines() if line.strip()]
			if path.exists("/tmp/SoftcamsScriptsRunning"):
				file = open("/tmp/SoftcamsScriptsRunning")
				SoftcamsScriptsRunning = file.read()
				file.close()
				self.activecams += [line.strip() for line in SoftcamsScriptsRunning.splitlines() if line.strip()]
			self.currentactivecam = ", ".join([x[0][0] for x in self["list"].list if self.isActive(x[0][0])])  # full names, ps only gives the first 15 characters
			self["activecam"].setText(self.currentactivecam)
			print("[SoftcamManager] Active:%s ScriptCam=%s" % (self.currentactivecam, config.misc.softcams.value))
			if config.misc.softcams.value != "None":
				self["activecam"].setText("SoftcamScript running")
			self["activecam"].show()
		else:
			print("[SoftcamManager] RESULT FAILED: " + str(result))
		self.selectionChanged()

	def isActive(self, cam):
		return processName(cam) in self.activecams or cam in self.activecams

	def keyStart(self):
		cams = []
		if path.exists("/usr/softcams/"):
			cams = listdir("/usr/softcams")
		if cams:
			self.sel = self["list"].getCurrent()[0]
			selcam = self.sel[0]
			if not self.isActive(selcam):
				if selcam.lower().startswith("cccam"):
					if not path.exists("/etc/CCcam.cfg"):
						self.session.open(MessageBox, _("No config files found, please setup CCcam first\nin /etc/CCcam.cfg."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
					else:
						if self.currentactivecam.lower().find("mgcam") < 0:
							self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
						else:
							self.session.open(MessageBox, _("CCcam can't run whilst MGcamd is running"), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
				elif selcam.lower().startswith("hypercam"):
					if not path.exists("/etc/hypercam.cfg"):
						self.session.open(MessageBox, _("No config files found, please setup Hypercam first\nin /etc/hypercam.cfg."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
					else:
						self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
				elif selcam.lower().startswith("oscam"):
					if not path.exists("/etc/tuxbox/config/oscam.conf"):
						self.session.open(MessageBox, _("No config files found, please setup Oscam first\nin /etc/tuxbox/config"), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
					else:
						self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
				elif selcam.lower().startswith("ncam"):
					if not path.exists("/etc/tuxbox/config/ncam.conf"):
						self.session.open(MessageBox, _("No config files found, please setup Ncam first\nin /etc/tuxbox/config"), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
					else:
						self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
				elif selcam.lower().startswith("mgcam"):
					if not path.exists("/var/keys/mg_cfg"):
						if self.currentactivecam.lower().find("cccam") < 0:
							self.session.open(MessageBox, _("No config files found, please setup MGcamd first\nin /usr/keys."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
						else:
							self.session.open(MessageBox, _("MGcamd can't run whilst CCcam is running."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
					else:
						self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
				elif selcam.lower().startswith("scam"):
					self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
				elif selcam.lower().startswith("gbox"):
					if not path.exists("/var/keys/gbox.cfg"):
						self.session.open(MessageBox, _("No config files found, please setup gbox first\nin /usr/keys."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
					else:
						self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
				else:
					self.session.open(MessageBox, _("Found non-standard softcam, trying to start, this may fail."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
					self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
			else:
				self.session.openWithCallback(self.showActivecam, VIXStopCam, self.sel[0])

	def getRestartPID(self):
		cams = []
		if path.exists("/usr/softcams/"):
			cams = listdir("/usr/softcams")
		if cams:
			self.sel = self["list"].getCurrent()[0]
			selectedcam = self.sel[0]
			self.Console.ePopen("pidof " + selectedcam, self.keyRestart, selectedcam)

	def keyRestart(self, result, retval, extra_args):
		selectedcam = extra_args
		if not self.isActive(selectedcam):
			return
		else:
			if retval == 0:
				stopcam = result
				print("[SoftcamManager] Stopping " + selectedcam + " PID " + stopcam.replace("\n", ""))
				output = open("/tmp/cam.check.log", "a")
				now = datetime.now()
				output.write(now.strftime("%Y-%m-%d %H:%M") + ": Stopping: " + selectedcam + "\n")
				output.close()
				self.Console.ePopen("kill -9 " + stopcam.replace("\n", ""))
				sleep(4)
			else:
				print("[SoftcamManager] RESULT FAILED: " + result)
			if selectedcam.lower().startswith("cccam") and path.exists("/etc/CCcam.cfg"):
				if self.currentactivecam.lower().find("mgcam") < 0:
					self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
				else:
					self.session.open(MessageBox, _("CCcam can't run whilst MGcamd is running."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
			elif selectedcam.lower().startswith("cccam") and not path.exists("/etc/CCcam.cfg"):
				self.session.open(MessageBox, _("No config files found, please setup CCcam first\nin /etc/CCcam.cfg."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
			elif selectedcam.lower().startswith("oscam") and path.exists("/etc/tuxbox/config/oscam.conf"):
				self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
			elif selectedcam.lower().startswith("oscam") and not path.exists("/etc/tuxbox/config/oscam.conf"):
				if not path.exists("/etc/tuxbox/config"):
					makedirs("/etc/tuxbox/config")
				self.session.open(MessageBox, _("No config files found, please setup Oscam first\nin /etc/tuxbox/config."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
			elif selectedcam.lower().startswith("ncam") and path.exists("/etc/tuxbox/config/ncam.conf"):
				self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
			elif selectedcam.lower().startswith("ncam") and not path.exists("/etc/tuxbox/config/ncam.conf"):
				if not path.exists("/etc/tuxbox/config"):
					makedirs("/etc/tuxbox/config")
				self.session.open(MessageBox, _("No config files found, please setup Ncam first\nin /etc/tuxbox/config."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
			elif selectedcam.lower().startswith("mgcam") and path.exists("/var/keys/mg_cfg"):
				self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
			elif selectedcam.lower().startswith("mgcam") and not path.exists("/var/keys/mg_cfg"):
				if self.currentactivecam.lower().find("cccam") < 0:
					self.session.open(MessageBox, _("No config files found, please setup MGcamd first\nin /usr/keys."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
				else:
					self.session.open(MessageBox, _("MGcamd can't run whilst CCcam is running."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
			elif selectedcam.lower().startswith("scam"):
				self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
			elif selectedcam.lower().startswith("hypercam"):
				if path.exists("/etc/hypercam.cfg"):
					self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
				else:
					self.session.open(MessageBox, _("No config files found, please setup Hypercam first\nin /etc/hypercam.cfg."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
			elif selectedcam.lower().startswith("gbox"):
				if path.exists("/var/keys/gbox.cfg"):
					self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])
				else:
					self.session.open(MessageBox, _("No config files found, please setup gbox first\nin /usr/keys."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
			else:
				self.session.open(MessageBox, _("Found non-standard softcam, trying to start, this may fail."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)
				self.session.openWithCallback(self.showActivecam, VIXStartCam, self.sel[0])

	def showLog(self):
		self.session.open(VIXSoftcamLog)

	def myclose(self):
		self.close()


class VIXStartCam(Screen):
	skin = None

	def __init__(self, session, selectedcam):
		Screen.__init__(self, session)
		Screen.setTitle(self, _("Softcam starting..."))
		if VIXStartCam.skin is None:
			VIXStartCam.skin = spinnerSkin("VIXStartCam")
		self["connect"] = MultiPixmap()
		self["lab1"] = Label(_("Please wait while starting\n") + selectedcam + "...")
		global startselectedcam
		startselectedcam = selectedcam
		# print("[SoftcamManager][VIXStartCam] init selectedCam=%s" % selectedcam)
		self.Console = Console()
		self.activityTimer = eTimer()
		self.activityTimer.timeout.get().append(self.updatepix)
		self.onShow.append(self.startShow)
		self.onClose.append(self.delTimer)

	def startShow(self):
		self.count = 0
		self["connect"].setPixmapNum(0)
		if path.exists("/tmp/SoftcamsDisableCheck"):
			file = open("/tmp/SoftcamsDisableCheck")
			data = file.read()
			file.close()
			if startselectedcam in data.splitlines():
				output = open("/tmp/cam.check.log", "a")
				now = datetime.now()
				output.write(now.strftime("%Y-%m-%d %H:%M") + ": Initialised timed check for " + startselectedcam + "\n")
				output.close()
				fileread = open("/tmp/SoftcamsDisableCheck")
				filewrite = open("/tmp/SoftcamsDisableCheck.tmp", "w")
				filewrite.writelines([cam for cam in fileread.readlines() if cam.strip() != startselectedcam])
				fileread.close()
				filewrite.close()
				rename("/tmp/SoftcamsDisableCheck.tmp", "/tmp/SoftcamsDisableCheck")
		if startselectedcam.endswith(".sh"):
			if path.exists("/tmp/SoftcamsScriptsRunning"):
				file = open("/tmp/SoftcamsScriptsRunning")
				data = file.read()
				file.close()
				if startselectedcam in data.splitlines():
					filewrite = open("/tmp/SoftcamsScriptsRunning.tmp", "w")
					fileread = open("/tmp/SoftcamsScriptsRunning")
					filewrite.writelines([cam for cam in fileread.readlines() if cam.strip() != startselectedcam])
					fileread.close()
					filewrite.close()
					rename("/tmp/SoftcamsScriptsRunning.tmp", "/tmp/SoftcamsScriptsRunning")
				elif startselectedcam not in data.splitlines():
					fileout = open("/tmp/SoftcamsScriptsRunning", "a")
					line = startselectedcam + "\n"
					fileout.write(line)
					fileout.close()
			else:
				fileout = open("/tmp/SoftcamsScriptsRunning", "w")
				line = startselectedcam + "\n"
				fileout.write(line)
				fileout.close()
			print("[SoftcamManager] Starting " + startselectedcam)
			output = open("/tmp/cam.check.log", "a")
			now = datetime.now()
			output.write(now.strftime("%Y-%m-%d %H:%M") + ": Starting " + startselectedcam + "\n")
			output.close()
			self.Console.ePopen("/usr/softcams/" + startselectedcam + " start")
		else:
			print("[SoftcamManager] Starting " + startselectedcam)
			output = open("/tmp/cam.check.log", "a")
			now = datetime.now()
			output.write(now.strftime("%Y-%m-%d %H:%M") + ": Starting " + startselectedcam + "\n")
			output.close()
			if startselectedcam.lower().startswith("hypercam"):
				self.Console.ePopen("ulimit -s 1024;/usr/softcams/" + startselectedcam + " -c /etc/hypercam.cfg")
			elif startselectedcam.lower().startswith("oscam"):
				# print("[SoftcamManager][VIXStartCam] ePopen start command selectedCam=%s" % startselectedcam)
				self.Console.ePopen("rm -rf /tmp/.ncam /tmp/*.pid* /tmp/ncam.* /tmp/*.ncam /tmp/status.*")
				self.Console.ePopen("ulimit -s 1024;/usr/softcams/" + startselectedcam + " -b")
			elif startselectedcam.lower().startswith("ncam"):
				self.Console.ePopen("rm -rf /tmp/.oscam /tmp/*.pid* /tmp/oscam.* /tmp/*.oscam /tmp/status.*")
				self.Console.ePopen("ulimit -s 1024;/usr/softcams/" + startselectedcam + " -b")
			elif startselectedcam.lower().startswith("gbox"):
				self.Console.ePopen("ulimit -s 1024;/usr/softcams/" + startselectedcam)
				sleep(3)
				self.Console.ePopen("start-stop-daemon --start --quiet --background --exec /usr/bin/gbox")
			else:
				self.Console.ePopen("ulimit -s 1024;/usr/softcams/" + startselectedcam)
		self.activityTimer.start(1)

	def updatepix(self):
		self.activityTimer.stop()
		maxcount = 120 if startselectedcam.lower().startswith("cccam") else 25
		if self.count < maxcount:  # timer on screen
			self["connect"].setPixmapNum(self.count % 24)
			self.activityTimer.start(120)  # cycle speed
			self.count += 1
		else:
			self.hide()
			self.close()

	def delTimer(self):
		del self.activityTimer


class VIXStopCam(Screen):
	skin = None

	def __init__(self, session, selectedcam):
		Screen.__init__(self, session)
		global stopselectedcam
		stopselectedcam = selectedcam
		Screen.setTitle(self, _("Softcam stopping..."))
		if VIXStopCam.skin is None:
			VIXStopCam.skin = spinnerSkin("VIXStopCam")
		self["connect"] = MultiPixmap()
		self["lab1"] = Label(_("Please wait while stopping\n") + selectedcam + "...")
		self.Console = Console()
		self.activityTimer = eTimer()
		self.activityTimer.timeout.get().append(self.updatepix)
		self.onShow.append(self.getStopPID)
		self.onClose.append(self.delTimer)

	def getStopPID(self):
		if stopselectedcam.endswith(".sh"):
			self.curpix = 0
			self.count = 0
			self["connect"].setPixmapNum(0)
			print("[SoftcamManager] Stopping " + stopselectedcam)
			output = open("/tmp/cam.check.log", "a")
			now = datetime.now()
			output.write(now.strftime("%Y-%m-%d %H:%M") + ": Stopping " + stopselectedcam + "\n")
			output.close()
			self.Console.ePopen("/usr/softcams/" + stopselectedcam + " stop")
			if path.exists("/tmp/SoftcamsScriptsRunning"):  # remove only this script, others may still be running
				with open("/tmp/SoftcamsScriptsRunning") as file:
					running = [line for line in file.read().splitlines() if line.strip() != stopselectedcam]
				with open("/tmp/SoftcamsScriptsRunning", "w") as file:
					file.write("".join(line + "\n" for line in running))
			if "/usr/softcams/" + stopselectedcam in config.softcammanager.softcams_autostart.value:
				print("[SoftcamManager] Temporarily disabled timed check for " + stopselectedcam)
				output = open("/tmp/cam.check.log", "a")
				now = datetime.now()
				output.write(now.strftime("%Y-%m-%d %H:%M") + ": Temporarily disabled timed check for " + stopselectedcam + "\n")
				output.close()
				fileout = open("/tmp/SoftcamsDisableCheck", "a")
				line = stopselectedcam + "\n"
				fileout.write(line)
				fileout.close()
			self.activityTimer.start(1)
		else:
			# print("[SoftcamManager][VIXStopCam] ePopen start command selectedCam=%s" % stopselectedcam)
			self.Console.ePopen("pidof " + stopselectedcam, self.startShow)

	def startShow(self, result, retval, extra_args):
		if retval == 0:
			self.count = 0
			self["connect"].setPixmapNum(0)
			stopcam = result
			print("[SoftcamManager][startShow] stopcam=%s" % stopcam)
			if "/usr/softcams/" + stopselectedcam in config.softcammanager.softcams_autostart.value:
				print("[SoftcamManager] Temporarily disabled timed check for " + stopselectedcam)
				output = open("/tmp/cam.check.log", "a")
				now = datetime.now()
				output.write(now.strftime("%Y-%m-%d %H:%M") + ": Temporarily disabled timed check for " + stopselectedcam + "\n")
				output.close()
				fileout = open("/tmp/SoftcamsDisableCheck", "a")
				line = stopselectedcam + "\n"
				fileout.write(line)
				fileout.close()
			print("[SoftcamManager] Stopping " + stopselectedcam + " PID " + stopcam.replace("\n", ""))
			output = open("/tmp/cam.check.log", "a")
			now = datetime.now()
			output.write(now.strftime("%Y-%m-%d %H:%M") + ": Stopping " + stopselectedcam + "\n")
			output.close()
			self.Console.ePopen("kill -9 " + stopcam.replace("\n", ""))
			self.activityTimer.start(1)
		else:  # not running (any more), nothing to stop
			print("[SoftcamManager] %s is not running" % stopselectedcam)
			self.close()

	def updatepix(self):
		self.activityTimer.stop()
		if self.count < 25:  # timer on screen
			self["connect"].setPixmapNum(self.count % 24)
			self.activityTimer.start(120)  # cycle speed
			self.count += 1
		else:
			self.hide()
			self.close()

	def delTimer(self):
		del self.activityTimer


class VIXSoftcamLog(Screen):
	skin = ["""
<screen name="VIXSoftcamLog" position="center,center" size="%d,%d">
	<widget name="list" position="%d,%d" size="%d,%d" font="Regular;%d"/>
</screen>""",
	560, 400,
	0, 0, 560, 400, 14,
			]  # noqa: E124

	def __init__(self, session):
		self.session = session
		Screen.__init__(self, session)
		self.setTitle(_("Logs"))

		if path.exists("/var/volatile/tmp/cam.check.log"):
			file = open("/var/volatile/tmp/cam.check.log")
			softcamlog = file.read()
			file.close()
		else:
			softcamlog = ""
		self["list"] = ScrollLabel(str(softcamlog))
		self["setupActions"] = ActionMap(["SetupActions", "ColorActions", "DirectionActions"],
			{
			"cancel": self.cancel,
			"ok": self.cancel,
			"up": self["list"].pageUp,
			"down": self["list"].pageDown
			}, -2)  # noqa: E123

	def cancel(self):
		self.close()


class SoftcamAutoPoller:
	"""Automatically Poll SoftCam"""

	def __init__(self):
		# Init Timer
		if not path.exists("/usr/softcams"):
			mkdir("/usr/softcams", 0o755)
		if not path.exists("/etc/scce"):
			mkdir("/etc/scce", 0o755)
		if not path.exists("/etc/tuxbox/config"):
			mkdir("/etc/tuxbox/config", 0o755)
		if not path.islink("/var/tuxbox"):
			symlink("/etc/tuxbox", "/var/tuxbox")
		if not path.exists("/usr/keys"):
			mkdir("/usr/keys", 0o755)
		if not path.islink("/var/keys"):
			symlink("/usr/keys", "/var/keys")
		if not path.islink("/etc/keys"):
			symlink("/usr/keys", "/etc/keys")
		if not path.islink("/var/scce"):
			symlink("/etc/scce", "/var/scce")
		self.timer = eTimer()

	def start(self):
		if self.softcam_check not in self.timer.callback:
			self.timer.callback.append(self.softcam_check)
		self.timer.startLongTimer(1)

	def stop(self):
		if self.softcam_check in self.timer.callback:
			self.timer.callback.remove(self.softcam_check)
		self.timer.stop()

	def softcam_check(self):
		now = int(time())
		if path.exists("/tmp/SoftcamRuningCheck.tmp"):
			remove("/tmp/SoftcamRuningCheck.tmp")

		if config.softcammanager.softcams_autostart.value:
			Components.Task.job_manager.AddJob(self.createCheckJob())

		if config.softcammanager.softcamtimerenabled.value:
			# 			print "[SoftcamManager] Timer Check Enabled"
			output = open("/tmp/cam.check.log", "a")
			now = datetime.now()
			output.write(now.strftime("%Y-%m-%d %H:%M") + ": Timer Check Enabled\n")
			output.close()
			self.timer.startLongTimer(config.softcammanager.softcamtimer.value * 60)
		else:
			output = open("/tmp/cam.check.log", "a")
			now = datetime.now()
			output.write(now.strftime("%Y-%m-%d %H:%M") + ": Timer Check Disabled\n")
			output.close()
			# 			print "[SoftcamManager] Timer Check Disabled"
			softcamautopoller.stop()

	def createCheckJob(self):
		job = Components.Task.Job(_("SoftcamCheck"))

		task = Components.Task.PythonTask(job, _("Checking softcams..."))
		task.work = self.JobStart
		task.weighting = 1

		return job

	def camLog(self, text):
		with open("/tmp/cam.check.log", "a") as output:
			output.write(datetime.now().strftime("%Y-%m-%d %H:%M") + ": " + text + "\n")

	def trimLog(self, logFile):
		# keep the last 40000 bytes
		if path.exists(logFile) and path.getsize(logFile) > 40000:
			with open(logFile, "rb+") as fh:
				fh.seek(-40000, 2)
				data = fh.read()
				fh.seek(0)  # rewind
				fh.write(data)
				fh.truncate()

	def readList(self, listFile):
		if path.exists(listFile):
			with open(listFile) as file:
				return file.read().splitlines()
		return []

	def isResponding(self, url, outFile):
		self.Console.ePopen("wget -T 1 " + url + " -O " + outFile + " &> /tmp/frozen")
		sleep(2)
		with open("/tmp/frozen") as f:
			frozen = f.read()
		return any(text in frozen for text in ("Unauthorized", "Authorization Required", "Forbidden", "Connection refused", "100%")) or path.exists(outFile)

	def stopCCcam(self, checkFile, ignoreCase):
		# stop CCcam if it is running alongside oscam or ncam
		self.Console.ePopen("ps.procps | grep softcams | grep -v grep | awk 'NR==1' | awk '{print $5}'| awk  -F'[/]' '{print $4}' > " + checkFile)
		sleep(2)
		with open(checkFile) as file:
			cccamcheck_process = file.read().replace("\n", "")
		if ("cccam" in cccamcheck_process.lower()) if ignoreCase else ("cccam" in cccamcheck_process or "CCcam" in cccamcheck_process):
			try:
				print("[SoftcamManager] Stopping ", cccamcheck_process)
				self.camLog("AutoStopping: " + cccamcheck_process)
				self.Console.ePopen("killall -9 /usr/softcams/" + str(cccamcheck_process))
			except Exception:
				pass

	def JobStart(self):
		self.autostartcams = config.softcammanager.softcams_autostart.value
		self.Console = Console()
		self.trimLog("/tmp/cam.check.log")

		if path.exists("/etc/CCcam.cfg"):
			logwarn = ""
			with open("/etc/CCcam.cfg") as f:
				for line in f.readlines():
					if line.find("LOG WARNINGS") != -1:
						parts = line.strip().split()
						logwarn = parts[2].replace(":", "")
						if logwarn == "":
							logwarn = parts[3]
						break
			self.trimLog(logwarn)

		for softcamcheck in self.autostartcams:
			softcamcheck = softcamcheck.replace("/usr/softcams/", "").replace("\n", "")
			if softcamcheck in self.readList("/tmp/SoftcamsDisableCheck"):
				continue
			camName = softcamcheck.lower()
			if softcamcheck.endswith(".sh"):
				if softcamcheck not in self.readList("/tmp/SoftcamsScriptsRunning"):
					with open("/tmp/SoftcamsScriptsRunning", "a") as fileout:
						fileout.write(softcamcheck + "\n")
					print("[SoftcamManager] Starting " + softcamcheck)
					self.Console.ePopen("/usr/softcams/" + softcamcheck + " start")
				continue

			import process
			p = process.ProcessList()
			softcamcheck_process = str(p.named(processName(softcamcheck))).strip("[]")
			if softcamcheck_process != "":
				for tmpFile in ("/tmp/frozen", "/tmp/status.html", "/tmp/index.html"):
					if path.exists(tmpFile):
						remove(tmpFile)
				print("[SoftcamManager] " + softcamcheck + " already running")
				self.camLog(softcamcheck + " running OK")
				if camName.startswith(("oscam", "ncam")):
					camType = "oscam" if camName.startswith("oscam") else "ncam"
					camconf = "/etc/tuxbox/config/%s.conf" % camType
					if not path.exists(camconf):
						print("[SoftcamManager] oscam.conf or ncam.conf not defined")
						continue
					port = ""
					with open(camconf) as f:
						for line in f.readlines():
							if line.find("httpport") != -1:
								port = re.sub(r"\D", "", line)
					print("[SoftcamManager] Checking if " + softcamcheck + " is frozen")
					if self.isResponding("http://127.0.0.1:" + (port or "16000") + "/status.html", "/tmp/status.html"):
						print("[SoftcamManager] " + softcamcheck + " is responding like it should")
						self.camLog(softcamcheck + " is responding like it should")
					else:
						print("[SoftcamManager] " + softcamcheck + " is frozen, Restarting...")
						self.camLog(softcamcheck + " is frozen, Restarting...")
						print("[SoftcamManager] Stopping " + softcamcheck)
						self.camLog("AutoStopping: " + softcamcheck)
						self.Console.ePopen("killall -9 " + softcamcheck)
						sleep(1)
						self.stopCCcam("/tmp/%sRuningCheck.tmp" % camType, True)
						print("[SoftcamManager] Starting " + softcamcheck)
						self.camLog("AutoStarting: " + softcamcheck)
						self.Console.ePopen("ulimit -s 1024;/usr/softcams/" + softcamcheck + " -b")
						sleep(10)

				elif camName.startswith("cccam"):
					allow = "no"
					port = ""
					for line in self.readList("/etc/CCcam.cfg"):
						if line.find("ALLOW WEBINFO") != -1 and not line.startswith("#"):
							parts = line.replace("ALLOW WEBINFO", "").replace(":", "").replace(" ", "").strip().split()
							if parts[0].startswith("yes"):
								allow = parts[0]
						if line.find("WEBINFO LISTEN PORT") != -1:
							port = re.sub(r"\D", "", line)
					if allow.lower().find("yes") != -1:
						print("[SoftcamManager] Checking if " + softcamcheck + " is frozen")
						if self.isResponding("http://127.0.0.1:" + (port or "16001"), "/tmp/index.html"):
							print("[SoftcamManager] " + softcamcheck + " is responding like it should")
							self.camLog(softcamcheck + " is responding like it should")
						else:
							print("[SoftcamManager] " + softcamcheck + " is frozen, Restarting...")
							self.camLog(softcamcheck + " is frozen, Restarting...")
							print("[SoftcamManager] Stopping " + softcamcheck)
							self.Console.ePopen("killall -9 " + softcamcheck)
							sleep(1)
							print("[SoftcamManager] Starting " + softcamcheck)
							self.Console.ePopen("ulimit -s 1024;/usr/softcams/" + softcamcheck)
					elif allow.lower().find("no") != -1:
						print("[SoftcamManager] Webinfo not allowed, can not check if frozen")
						self.camLog("Webinfo not allowed, can not check if frozen,\n\tplease enable 'ALLOW WEBINFO: YES'")
					else:
						print("[SoftcamManager] Webinfo not set up, can not check if frozen")
						self.camLog("Webinfo not set up, can not check if frozen,\n\tplease enable 'ALLOW WEBINFO: YES'")

			else:
				print("[SoftcamManager] Couldn't find " + softcamcheck + " running, Starting " + softcamcheck)
				self.camLog("Couldn't find " + softcamcheck + " running, Starting " + softcamcheck)
				if camName.startswith(("oscam", "ncam")):
					self.stopCCcam("/tmp/softcamRuningCheck.tmp", False)
					self.Console.ePopen("ulimit -s 1024;/usr/softcams/" + softcamcheck + " -b")
					sleep(10)
					remove("/tmp/softcamRuningCheck.tmp")
				else:
					self.Console.ePopen("ulimit -s 1024;/usr/softcams/" + softcamcheck)
					if camName.startswith("sbox"):
						sleep(7)
					elif camName.startswith("gbox"):
						sleep(3)
						self.Console.ePopen("start-stop-daemon --start --quiet --background --exec /usr/bin/gbox")
