from os import listdir, path, stat

from Components.config import config
from Components.Console import Console
from Components.Pixmap import Pixmap
from Components.SystemInfo import SystemInfo, DISPLAYBRAND, MACHINENAME
from Screens.MessageBox import MessageBox
from Screens.Rc import Rc
from Screens.WizardLanguage import WizardLanguage
from Tools.Directories import fileHas, resolveFilename, SCOPE_PLUGINS
from Tools.Multiboot import bootmviSlot, createInfo

from .BackupManager import PluginInstaller, feedsStatus, notRestoredMessage, opkgPackages, pluginsToRestore


class RestoreWizard(WizardLanguage, Rc):
	def __init__(self, session):
		self.xmlfile = resolveFilename(SCOPE_PLUGINS, "SystemPlugins/ViX/restorewizard.xml")
		WizardLanguage.__init__(self, session, showSteps=False, showStepSlider=False)
		Rc.__init__(self)
		self.session = session
		self.skinName = "StartWizard"
		self.skin = "StartWizard.skin"
		self["wizard"] = Pixmap()
		self.selectedAction = None
		self.NextStep = None
		self.Text = None
		self.buildListRef = None
		self.didSettingsRestore = False
		self.notAvailable = []
		self.notRestored = []
		self.didPluginRestore = False
		self.PluginsRestore = False
		self.fullbackupfilename = None
		self.delaymess = None
		self.selectedDevice = None
		self.Console = Console()

	def getTranslation(self, text):
		return _(text).replace("%s %s", "%s %s" % (DISPLAYBRAND, MACHINENAME))

	def listDevices(self):
		defaultprefix = SystemInfo["distro"][4:]
		mtimes = []
		for media in listdir("/media/"):
			devpath = path.join("/media/", media, "backup")
			if path.isdir(devpath):
				try:
					files = listdir(devpath)
				except OSError:
					continue
				for file in files:
					if file.endswith(".tar.gz") and ("vix" in file.lower() or file.startswith(defaultprefix)):
						mtimes.append((path.join(devpath, file), stat(path.join(devpath, file)).st_mtime))  # (filename, mtime)
		return [(file, file) for file, mtime in sorted(mtimes, key=lambda x: x[1], reverse=True)]  # sort by mtime

	def settingsdeviceSelectionMade(self, index):
		self.selectedAction = index
		self.settingsdeviceSelect(index)

	def settingsdeviceSelect(self, index):
		self.selectedDevice = index
		self.fullbackupfilename = index
		self.NextStep = "settingrestorestarted"

	def settingsdeviceSelectionMoved(self):
		self.settingsdeviceSelect(self.selection)

	def pluginsdeviceSelectionMade(self, index):
		self.selectedAction = index
		self.pluginsdeviceSelect(index)

	def pluginsdeviceSelect(self, index):
		self.selectedDevice = index
		self.fullbackupfilename = index
		self.NextStep = "plugindetection"

	def pluginsdeviceSelectionMoved(self):
		self.pluginsdeviceSelect(self.selection)

	def markDone(self):
		pass

	def listAction(self):
		list = [(_("OK, to perform a restore"), "settingsquestion"), (_("Exit the restore wizard"), "end")]
		return list

	def listAction2(self):
		list = [(_("YES, to restore settings"), "settingsrestore"), (_("NO, do not restore settings"), "pluginsquestion")]
		return list

	def listAction3(self):
		list = []
		if self.didSettingsRestore:
			list.append((_("YES, to restore plugins"), "pluginrestore"))
			list.append((_("NO, do not restore plugins"), "reboot"))
		else:
			list.append((_("YES, to restore plugins"), "pluginsrestoredevice"))
			list.append((_("NO, do not restore plugins"), "end"))
		return list

	def rebootAction(self):
		list = [(_("OK"), "reboot")]
		return list

	def ActionSelectionMade(self, index):
		self.selectedAction = index
		self.ActionSelect(index)

	def ActionSelect(self, index):
		self.NextStep = index

	def ActionSelectionMoved(self):
		self.ActionSelect(self.selection)

	def buildList(self, action):
		if self.NextStep == "reboot":
			if fileHas("/proc/cmdline", "kexec=1") and config.usage.bootlogo_identify.value:
				slot = SystemInfo["MultiBootSlot"]
				text = createInfo(slot)
				bootmviSlot(text=text, slot=slot)
			if self.didSettingsRestore:
				self.Console.ePopen("tar -xzvf " + self.fullbackupfilename + " -C /" + " etc/enigma2/settings")
			self.Console.ePopen("killall -9 enigma2 && init 6")
		elif self.NextStep == "settingsquestion" or self.NextStep == "settingsrestore" or self.NextStep == "pluginsquestion" or self.NextStep == "pluginsrestoredevice" or self.NextStep == "end" or self.NextStep == "noplugins":
			self.buildListfinishedCB(False)
		elif self.NextStep == "settingrestorestarted":
			self.Console.ePopen("tar -xzvf " + self.fullbackupfilename + " -C / tmp/ExtraInstalledPlugins", self.settingsRestore_Started)
			self.buildListRef = self.session.openWithCallback(self.pluginsRestoreReport, MessageBox, _("Please wait while the system gathers information..."), type=MessageBox.TYPE_INFO, enable_input=False, wizard=True)
			self.buildListRef.setTitle(_("Restore wizard"))
		elif self.NextStep == "plugindetection":
			print("[RestoreWizard] Stage 2: Restoring plugins")
			self.Console.ePopen("tar -xzvf " + self.fullbackupfilename + " -C / tmp/ExtraInstalledPlugins tmp/3rdPartyPlugins tmp/3rdPartyPluginsLocation", self.pluginsRestore_Started)
			self.buildListRef = self.session.openWithCallback(self.pluginsRestoreReport, MessageBox, _("Please wait while the system gathers information..."), type=MessageBox.TYPE_INFO, enable_input=False, wizard=True)
			self.buildListRef.setTitle(_("Restore wizard"))
		elif self.NextStep == "pluginrestore":
			print("[RestoreWizard] Stage 6: Restoring Plugins")
			print(f"[RestoreWizard] Stage 6: Plugins:{self.pluginslist + self.pluginslist2}")
			self.notRestored = []
			self.pluginInstaller = PluginInstaller(self.pluginslist + self.pluginslist2, self.pluginsRestore_Finished)
			self.pluginInstaller.start()
			self.buildListRef = self.session.openWithCallback(self.pluginsRestoreReport, MessageBox, _("Please wait while plugins restore completes..."), type=MessageBox.TYPE_INFO, enable_input=False, wizard=True)
			self.buildListRef.setTitle(_("Restore wizard"))

	def buildListfinishedCB(self, data=None):
		self.currStep = self.getStepWithID(self.NextStep)
		self.afterAsyncCode()

	def settingsRestore_Started(self, result, retval, extra_args=None):
		print("[RestoreWizard] Stage 2: Restoring settings")
		self.Console.ePopen("tar -xzvf " + self.fullbackupfilename + " -C /", self.settingRestore_Finished)
		self.pleaseWait = self.session.open(MessageBox, _("Please wait while settings restore completes..."), type=MessageBox.TYPE_INFO, enable_input=False, wizard=True)
		self.pleaseWait.setTitle(_("Restore wizard"))

	def settingRestore_Finished(self, result, retval, extra_args=None):
		self.didSettingsRestore = True
		# network = [x.split(" ")[3] for x in open("/etc/network/interfaces").read().splitlines() if x.startswith("iface eth0")]  # what is this?
		self.pleaseWait.close()
		self.doRestorePluginsTest()

	def pluginsRestore_Started(self, result, retval, extra_args=None):
		self.doRestorePluginsTest()

	def pluginsRestore_Finished(self, notRestored):
		self.didPluginRestore = True
		self.notRestored = notRestored
		self.NextStep = "reboot"
		self.buildListRef.close(True)

	def pluginsRestoreReport(self, *args):
		message = notRestoredMessage(self.notAvailable, self.notRestored)
		self.notAvailable = []
		self.notRestored = []
		if message:
			self.buildListRef = self.session.openWithCallback(self.buildListfinishedCB, MessageBox, message, type=MessageBox.TYPE_INFO, timeout=30, wizard=True)
			self.buildListRef.setTitle(_("Restore wizard"))
		else:
			self.buildListfinishedCB()

	def doRestorePluginsTest(self):
		print("[RestoreWizard] Stage 4: Feeds Test")
		self.Console.ePopen("opkg update", self.doRestorePluginsTestComplete)

	def doRestorePluginsTestComplete(self, result='', retval=None, extra_args=None):
		print("[RestoreWizard] Stage 4: Feeds Test Result", result)
		status = feedsStatus(result)
		if status == "OK":
			print("[RestoreWizard] Stage 4: Feeds OK")
			self.doListPlugins()
		elif status == "BUSY":
			print("[RestoreWizard] Stage 4: Update is in progress, delaying")
			self.delaymess = self.session.openWithCallback(self.delayClosed, MessageBox, _("A background update check is in progress, please try again."), type=MessageBox.TYPE_INFO, timeout=10, wizard=True)
			self.delaymess.setTitle(_("Restore wizard"))
		else:
			messages = {
				"NONETWORK": _("Your %s %s is not connected to a network. Please try using the Backup manager to restore plugins later when a network connection is available.") % (DISPLAYBRAND, MACHINENAME),
				"NOCONNECT": _("Your %s %s could not connect to the plugin feeds at this time. Please try using the Backup manager to restore plugins later.") % (DISPLAYBRAND, MACHINENAME),
				"BAD": _("Your %s %s is not connected to the Internet. Please try using the Backup manager to restore plugins later.") % (DISPLAYBRAND, MACHINENAME),
				"DOWN": _("Sorry the feeds are down for maintenance. Please try using the Backup manager to restore plugins later."),
			}
			self.NextStep = "reboot"
			self.buildListRef = self.session.openWithCallback(self.buildListfinishedCB, MessageBox, messages[status], type=MessageBox.TYPE_INFO, timeout=30, wizard=True)
			self.buildListRef.setTitle(_("Restore wizard"))

	def delayClosed(self, *args):
		self.doRestorePluginsTest()

	def doListPlugins(self):
		print("[RestoreWizard] Stage 4: Feeds Test")
		self.Console.ePopen("opkg list", self.doListPlugins2)

	def doListPlugins2(self, result, retval, extra_args):
		self.opkg_available_packages = opkgPackages(result)  # list of all packages available from the feeds
		self.Console.ePopen("opkg list-installed", self.doRestorePlugins2)

	def doRestorePlugins2(self, result, retval, extra_args):
		print("[RestoreWizard] Stage 5: Build list of plugins to restore")
		self.pluginslist, self.pluginslist2, self.notAvailable = pluginsToRestore(self.opkg_available_packages, opkgPackages(result))
		if self.pluginslist or self.pluginslist2:
			self.doRestorePluginsQuestion()
		else:
			self.notRestored = []  # nothing to install: the plugins in notAvailable are reported when the "please wait" box closes
			if self.didSettingsRestore:
				self.NextStep = "reboot"
			else:
				self.NextStep = "noplugins"
			self.buildListRef.close(True)

	def doRestorePluginsQuestion(self):  # only called when there are plugins to restore
		print("[RestoreWizard] Stage 6: Plugins to restore in feeds", self.pluginslist)
		print("[RestoreWizard] Stage 6: Plugins to restore in extra location", self.pluginslist2)
		if self.didSettingsRestore:
			print("[RestoreWizard] Stage 6: proceed to question")
			self.NextStep = "pluginsquestion"
		else:
			print("[RestoreWizard] Stage 6: proceed to restore")
			self.NextStep = "pluginrestore"
		self.buildListRef.close(True)
