from datetime import date, datetime
from os import path, stat, mkdir, listdir, remove, scandir, statvfs, chmod
from time import localtime, time, strftime, mktime
import tarfile
from enigma import eTimer, eEnv, eDVBDB, quitMainloop

from Components.ActionMap import ActionMap
from Components.Button import Button
from Components.config import configfile, config, ConfigSubsection, ConfigYesNo, ConfigSelection, ConfigText, ConfigNumber, ConfigLocations, NoSave, ConfigClock, ConfigDirectory
from Components.Console import Console
from Components.FileList import MultiFileSelectList, FileList
from Components.Harddisk import harddiskmanager, bytesToHumanReadable
from Components.Label import Label
from Components.MenuList import MenuList
from Components.Sources.StaticText import StaticText
from Components.SystemInfo import SystemInfo, DISPLAYBRAND, IMAGETYPE, MACHINENAME
import Components.Task
from Components.UserInstalledPackages import UserInstalledPackages
from Screens.MessageBox import MessageBox
from Screens.PluginBrowser import PluginBrowserSummary
from Screens.Screen import Screen
from Screens.Setup import Setup
from Screens.TextBox import TextBox
from Tools.BoundFunction import boundFunction
from Tools.Notifications import AddPopupWithCallback

from . import getMountChoices, getMountDefault

autoBackupManagerTimer = None
SETTINGSRESTOREQUESTIONID = "RestoreSettingsNotification"
PLUGINRESTOREQUESTIONID = "RestorePluginsNotification"
PLUGINRESTORERESULTID = "RestorePluginsResultNotification"
NOPLUGINS = "NoPluginsNotification"
defaultprefix = SystemInfo["distro"][4:]


def __onPartitionChange(*args, **kwargs):
	choices = getMountChoices()
	config.backupmanager.backuplocation.setChoices(choices=choices, default=getMountDefault(choices))


config.backupmanager = ConfigSubsection()
config.backupmanager.backupdirs = ConfigLocations(
	default=[
		eEnv.resolve("${sysconfdir}/enigma2/"),
		eEnv.resolve("${sysconfdir}/fstab"),
		eEnv.resolve("${sysconfdir}/hostname"),
		eEnv.resolve("${sysconfdir}/network/interfaces"),
		eEnv.resolve("${sysconfdir}/passwd"),
		eEnv.resolve("${sysconfdir}/shadow"),
		eEnv.resolve("${sysconfdir}/resolv.conf"),
		eEnv.resolve("${sysconfdir}/ushare.conf"),
		eEnv.resolve("${sysconfdir}/inadyn.conf"),
		eEnv.resolve("${sysconfdir}/tuxbox/config/"),
		eEnv.resolve("${sysconfdir}/wpa_supplicant.conf"),
		"/usr/softcams/"])
choices = getMountChoices()
config.backupmanager.backuplocation = ConfigSelection(choices=choices, default=getMountDefault(choices))
harddiskmanager.on_partition_list_change.append(__onPartitionChange)  # to update backuplocation choices on mountpoint change
config.backupmanager.backupretry = ConfigNumber(default=30)
config.backupmanager.backupretrycount = NoSave(ConfigNumber(default=0))
config.backupmanager.folderprefix = ConfigText(default=defaultprefix, fixed_size=False)
config.backupmanager.lastlog = ConfigText(default="  ", fixed_size=False)
config.backupmanager.nextscheduletime = NoSave(ConfigNumber(default=0))
config.backupmanager.repeattype = ConfigSelection(default="daily", choices=[("daily", _("Daily")), ("weekly", _("Weekly")), ("monthly", _("30 Days"))])
config.backupmanager.schedule = ConfigYesNo(default=False)
config.backupmanager.scheduletime = ConfigClock(default=0)  # 1:00
config.backupmanager.showboxname = ConfigYesNo(default=False)
config.backupmanager.xtraplugindir = ConfigDirectory(default="")
# Querying is enabled by default - asthat is what used to happen always
#
config.backupmanager.query = ConfigYesNo(default=True)
# If we do not yet have a record of a backup, assume it has never happened.
#
config.backupmanager.lastbackup = ConfigNumber(default=0)
# Max no. of backups to keep.  0 == keep them all
#
config.backupmanager.types_to_prune = ConfigSelection(default="none", choices=[("all", _("All")), ("none", _("None")), ("sch", _("Only scheduled")), ("auto", _("Automatically created"))])
config.backupmanager.number_to_keep = ConfigNumber(default=0)


def BackupManagerautostart(reason, session=None, **kwargs):
	"""called at session start"""
	global autoBackupManagerTimer
	print("[BackupManager] AutoStart Enabled")
	if session is not None and autoBackupManagerTimer is None:
		autoBackupManagerTimer = AutoBackupManagerTimer(session)


BackupTime = 0


def notRestoredMessage(notAvailable, notRestored):
	# the report shown after a plugins restore: "" when every plugin was restored
	message = []
	if notAvailable:
		message.append(_("These plugins are not on the feeds or in the extra plugins folder:\n%s") % "\n".join(notAvailable))
	if notRestored:
		message.append(_("These plugins failed to install:\n%s") % "\n".join(notRestored))
	if message:
		print("[BackupManager] plugins restore report: not available %s, failed to install %s" % (notAvailable, notRestored))
	return "\n\n".join(message)


class PluginInstaller:
	# installs the packages one at a time and calls callback(notRestored) with the requested packages that are still not installed
	def __init__(self, packages, callback):
		self.packages = packages
		self.callback = callback
		self.index = 0
		self.process = None
		self.console = Console(binary=True)
		self.timer = eTimer()

	def start(self):
		self.installNextPackage()

	def installNextPackage(self):
		# opkg reports errors on stderr, which Console does not read, so it is merged into the output for the log
		cmd = ["/bin/sh", "/bin/sh", "-c", 'exec opkg install "$1" 2>&1', "opkg", self.packages[self.index]]
		print(f"[BackupManager] Console command:{cmd} index:{self.index}")
		self.startInstallTimer()
		self.process = self.console.ePopen(cmd, self.packageInstalled, extra_args=[self.index])

	def startInstallTimer(self):
		self.timer.stop()
		del self.timer.callback[:]
		self.timer.callback.append(boundFunction(self.installTimedOut, self.index))
		self.timer.start(300000, True)  # 5 mins, if no activity in that time something is wrong, so abort

	def packageInstalled(self, result, retval, extra_args):
		if extra_args[0] != self.index:
			return  # avoid race possibility
		self.timer.stop()
		print(f"[BackupManager] opkg install retval:{retval} result:\n", result.decode(errors="ignore"))
		self.continuePackageInstall()

	def continuePackageInstall(self):
		self.process = None
		self.index += 1
		if self.index < len(self.packages):
			self.installNextPackage()
		else:
			self.finished()

	def installTimedOut(self, index):
		if index != self.index:
			print("[BackupManager] ignoring stale timeout", index, self.index)
			return  # avoid race possibility

		self.timer.stop()
		del self.timer.callback[:]

		# kill the running opkg process
		if self.process and self.process.container:
			self.process.container.kill()
		print("[BackupManager] timed out restoring", self.packages[index])

		self.timer.callback.append(self.continuePackageInstall)
		self.timer.start(30000, True)  # 30 secs for the process to exit

	def finished(self):
		self.timer.stop()
		del self.timer.callback[:]
		self.console.ePopen(["opkg", "opkg", "list-installed"], self.checkInstalled)

	def checkInstalled(self, result, retval, extra_args):
		# check the result rather than parse the opkg messages
		installed = opkgPackages(result.decode(errors="ignore"))
		requested = [path.basename(p).split("_")[0] if p.endswith(".ipk") else p for p in self.packages]  # ipk files from the extra plugins folder are name_version_arch.ipk
		notRestored = [p for p in requested if p not in installed]
		if notRestored:
			print("[BackupManager] plugins not restored:", notRestored)
		print("[BackupManager] Plugin restore finished")
		self.callback(notRestored)


def feedsStatus(result):  # result is the output of "opkg update"
	if "wget returned 4" in result:  # probably no network adaptor connected
		return "NONETWORK"
	if "wget returned 8" in result:  # the server returned an error
		return "NOCONNECT"
	if "bad address" in result:  # probably DNS lookup failed
		return "BAD"
	if any(error in result for error in ("wget returned 1", "wget returned 255", "404 Not Found")):  # page not found or generic wget error
		return "DOWN"
	if "Collected errors" in result:  # background update check already in progress
		return "BUSY"
	return "OK"


def opkgPackages(result):  # package names from the output of "opkg list" or "opkg list-installed"
	return {p.split()[0] for line in result.split("\n") if (p := line.strip())}


def pluginsToRestore(available, installed):
	# returns the plugins listed in the extracted backup that are not installed:
	# (packages from the feeds, ipk files from the extra plugins folder, plugins found in neither so they can't be restored)
	pluginslist = []
	pluginslist2 = []
	notAvailable = []
	found = []  # plugins with an ipk file in the extra plugins folder
	if path.exists("/tmp/ExtraInstalledPlugins"):
		with open("/tmp/ExtraInstalledPlugins", "r") as fd:
			for line in fd.readlines():
				if (p := line.strip()) and p not in installed:
					(pluginslist if p in available else notAvailable).append(p)

	if path.exists("/tmp/3rdPartyPlugins"):
		thirdpartyPluginsLocation = ""
		if config.backupmanager.xtraplugindir.value and path.exists(config.backupmanager.xtraplugindir.value):
			thirdpartyPluginsLocation = config.backupmanager.xtraplugindir.value
			print("[BackupManager] thirdpartyPluginsLocation from config", "'%s'" % thirdpartyPluginsLocation)
		if not thirdpartyPluginsLocation and path.exists("/tmp/3rdPartyPluginsLocation"):
			with open("/tmp/3rdPartyPluginsLocation", "r") as fd:
				thirdpartyPluginsLocation = fd.readline().strip()
				print("[BackupManager] thirdpartyPluginsLocation from file", "'%s'" % thirdpartyPluginsLocation)
		with open("/tmp/3rdPartyPlugins", "r") as fd:
			tmppluginslist2 = [package.split("_")[0] for line in fd.readlines() if (package := line.strip())]  # ".split("_")[0]" should be redundant if the input is correct
		relative_path = len(x := thirdpartyPluginsLocation.split("/", 3)) > 3 and x[3] or None  # expects thirdpartyPluginsLocation to be in the format /media/mountpoint/relative_path... (XtraPluginsSelection.saveSelection() now enforces this)
		# Just in case the mount point has changed?
		devmounts = relative_path and ["/media/%s/%s" % (media, relative_path) for media in listdir("/media/") if media not in ("autofs", "net") and path.isdir(path.join("/media/", media)) and path.exists("/media/%s/%s" % (media, relative_path))]
		print("[BackupManager] search dir = %s" % str(devmounts))
		for ipk in tmppluginslist2:
			available_ipks = []
			if ipk not in installed:
				if path.exists(thirdpartyPluginsLocation):
					available_ipks = sorted([y for y in listdir(thirdpartyPluginsLocation) if y.startswith(ipk)], reverse=True)  # sort for most recent by name if multiple versions
				elif devmounts:
					for x in devmounts:
						try:  # Why is this try/except needed? What exception is it protecting against?
							available_ipks = sorted([y for y in listdir(x) if y.startswith(ipk)], reverse=True)  # sort for most recent by name if multiple versions
							print("[BackupManager] 3rdPartyPlugin found", x, available_ipks)
							thirdpartyPluginsLocation = x
							break
						except Exception as e:
							print("[BackupManager] exception trying to access 3rdPartyPlugin location:", x, "\n", e)
							continue
				if available_ipks:
					pluginslist2.append(path.join(thirdpartyPluginsLocation, available_ipks[0]))
					found.append(ipk)
					if ipk in pluginslist:
						pluginslist.remove(ipk)  # local version takes priority
				elif ipk not in pluginslist:  # no ipk file and not on the feeds
					notAvailable.append(ipk)
	notAvailable = [p for p in dict.fromkeys(notAvailable) if p not in found]  # a plugin not on the feeds may have an ipk file in the extra plugins folder
	if notAvailable:
		print("[BackupManager] plugins not found on the feeds or in the extra plugins folder:", notAvailable)
	return pluginslist, pluginslist2, notAvailable


class VIXBackupManager(Screen):
	skin = ["""<screen name="VIXBackupManager" position="center,center" size="%d,%d">
		<panel name="__DynamicColorButtonTemplate__"/>
		<ePixmap pixmap="skin_default/buttons/key_menu.png" position="%d,%d" size="%d,%d" alphatest="blend" transparent="1" zPosition="3" scale="1" />
		<ePixmap pixmap="skin_default/buttons/key_info.png" position="%d,%d" size="%d,%d" alphatest="blend" transparent="1" zPosition="3" scale="1" />
		<widget name="lab1" position="%d,%d" size="%d,%d" font="Regular; %d" zPosition="2" transparent="0" halign="center"/>
		<widget name="list" position="%d,%d" size="%d,%d" font="Regular;%d" scrollbarMode="showOnDemand" />
		<widget name="backupstatus" position="%d,%d" size="%d,%d" font="Regular;%d" zPosition="5" />
		<applet type="onLayoutFinish">
			self["list"].instance.setItemHeight(%d)
		</applet>
	</screen>""",
		560, 400,  # screen
		0, 45, 35, 25,  # menu key
		40, 45, 35, 25,  # info key
		0, 50, 560, 50, 18,  # lab1
		10, 105, 540, 260, 20,  # list
		10, 370, 400, 30, 20,  # backupstatus
		26,
			]  # noqa: E124

	def __init__(self, session):
		Screen.__init__(self, session)
		self.setTitle(_("Backup manager"))

		self["lab1"] = Label()
		self["backupstatus"] = Label()
		self["key_green"] = Button(_("New backup"))
		self["key_yellow"] = Button(_("Restore"))
		self["key_red"] = Button(_("Delete"))

		self["key_menu"] = StaticText(_("MENU"))
		self["key_info"] = StaticText(_("INFO"))

		self["essentialActions"] = ActionMap(
			["OkCancelActions", "MenuActions"],
			{
				"cancel": self.close,
				"menu": self.createSetup,
			}, -1)

		self["optionalActions"] = ActionMap(
			["ColorActions", "OkCancelActions", "DirectionActions", "TimerEditActions"],
			{
				"ok": self.keyRestore,
				"red": self.keyDelete,
				"green": self.GreenPressed,
				"yellow": self.keyRestore,
				"log": self.showLog,
			}, -1)
		self["optionalActions"].setEnabled(False)

		self.BackupRunning = False
		self.restoreOutcome = None
		self.BackupDirectory = " "
		self.backupFiles = None  # the files in the backup folder when the list was built
		self.onChangedEntry = []
		self["list"] = MenuList([])
		self.populate_List()
		self.activityTimer = eTimer()
		self.activityTimer.timeout.get().append(self.backupRunning)
		self.activityTimer.start(10)
		self.Console = Console()
		self.ConsoleB = Console(binary=True)

		if BackupTime > 0:
			t = localtime(BackupTime)
			backuptext = _("Next backup: ") + strftime(_("%a %e %b  %-H:%M"), t)
		else:
			backuptext = _("Next backup: ")
		self["backupstatus"].setText(str(backuptext))
		if self.selectionChanged not in self["list"].onSelectionChanged:
			self["list"].onSelectionChanged.append(self.selectionChanged)

	def createSummary(self):
		return PluginBrowserSummary

	def selectionChanged(self):
		item = self["list"].getCurrent()
		desc = self["backupstatus"].text
		name = item or ""
		for cb in self.onChangedEntry:
			cb(name, desc)

	def backupRunning(self):
		self.BackupRunning = False
		for job in Components.Task.job_manager.getPendingJobs():
			if job.name.startswith(_("Backup manager")):
				self.BackupRunning = True
		self["key_green"].text = _("View progress") if self.BackupRunning else _("New backup")
		self.activityTimer.startLongTimer(5)
		if self.backupFilesChanged():
			self.populate_List()
		elif self.backupFiles is not None:  # the free space changes without the list of files changing, e.g. while a backup is written
			self.showDevice()

	def backupFilesChanged(self):  # files added or removed, e.g. by a finished backup or by FTP
		if self.BackupDirectory == " ":  # no backup location yet
			return True
		try:
			files = sorted(listdir(self.BackupDirectory))
		except OSError:
			files = None
		return files != self.backupFiles

	def getJobName(self, job):
		return "%s: %s (%d%%)" % (job.getStatustext(), job.name, int(100 * job.progress / float(job.end)))

	def showJobView(self, job, backgroundable=True):
		from Screens.TaskView import JobView
		Components.Task.job_manager.in_background = False
		self.session.openWithCallback(self.JobViewCB, JobView, job, cancelable=False, backgroundable=backgroundable, afterEventChangeable=False, afterEvent="close")

	def JobViewCB(self, in_background):
		Components.Task.job_manager.in_background = in_background
		msg = None
		if self.restoreOutcome == "nothing":
			msg = _("Settings restore was cancelled and there are no plugins to restore.")
		elif self.restoreOutcome == "failed":
			msg = _("Settings restore failed.")
		self.restoreOutcome = None
		if msg:
			self.session.open(MessageBox, msg, MessageBox.TYPE_INFO, timeout=15)

	def populate_List(self):
		self["optionalActions"].setEnabled(False)
		self["key_red"].hide()
		self["key_green"].hide()
		self["key_yellow"].hide()
		if not config.backupmanager.backuplocation.choices.choices:  # the location is always one of the choices, unless there are none
			self["lab1"].setText(_("Device: Press 'Menu' to select a storage device - none available"))
		else:
			self.showDevice()
			self.BackupDirectory = path.join(config.backupmanager.backuplocation.value, "backup", "")
			try:
				if not path.exists(self.BackupDirectory):
					mkdir(self.BackupDirectory, 0o755)
				mtimes = []
				self.backupFiles = sorted(listdir(self.BackupDirectory))
				for fil in self.backupFiles:
					if fil.endswith(".tar.gz") and ("vix" in fil.lower() or fil.startswith(defaultprefix)):
						mtimes.append((fil, fil.startswith(defaultprefix), stat(path.join(self.BackupDirectory, fil)).st_mtime))
				backups = [x[0] for x in sorted(mtimes, key=lambda x: (x[1], x[2]), reverse=True)]
				self["list"].setList(backups)
				self["list"].show()
				if backups:
					self["key_red"].show()
					self["key_yellow"].show()
				else:
					self["key_red"].hide()
					self["key_yellow"].hide()
				self["key_green"].show()
				self["optionalActions"].setEnabled(True)
			except OSError as err:
				self.backupFiles = None
				print("[BackupManager] populate_List:", err)
				self["lab1"].setText(
					_("Device: ") + path.normpath(config.backupmanager.backuplocation.value) + "\n" +
					_("Unable to read from the backup device. Please check that it is accessible and contains valid backups."))

	def showDevice(self):
		try:
			s = statvfs(config.backupmanager.backuplocation.value)
		except OSError as err:  # e.g. a dead network mount or a pulled USB device
			print("[BackupManager] showDevice:", err)
			self["lab1"].setText(_("Device: ") + path.normpath(config.backupmanager.backuplocation.value) + "\n" + _("Unable to read from the backup device. Please check that it is accessible and contains valid backups."))
			return
		self["lab1"].setText(_("Device: ") + path.normpath(config.backupmanager.backuplocation.value) + " - " + _("Free space:") + " " + bytesToHumanReadable(s.f_bsize * s.f_bavail) + "\n" + _("Select a backup to restore:"))

	def createSetup(self):
		self.session.openWithCallback(self.setupDone, VIXBackupManagerMenu, 'vixbackupmanager', 'SystemPlugins/ViX')

	def showLog(self):
		self.sel = self["list"].getCurrent()
		if self.sel:
			filename = self.BackupDirectory + self.sel
			self.session.open(VIXBackupManagerLogView, filename)

	def setupDone(self, test=None):
		self.populate_List()
		self.doneConfiguring()

	def doneConfiguring(self):
		now = int(time())
		if config.backupmanager.schedule.value:
			if autoBackupManagerTimer is not None:
				print("[BackupManager] Backup schedule enabled at", strftime("%c", localtime(now)))
				autoBackupManagerTimer.backupupdate()
		else:
			if autoBackupManagerTimer is not None:
				global BackupTime
				BackupTime = 0
				print("[BackupManager] Backup schedule disabled at", strftime("%c", localtime(now)))
				autoBackupManagerTimer.backupstop()
		if BackupTime > 0:
			t = localtime(BackupTime)
			backuptext = _("Next backup: ") + strftime(_("%a %e %b  %-H:%M"), t)
		else:
			backuptext = _("Next backup: ")
		self["backupstatus"].setText(str(backuptext))

	def keyDelete(self):
		self.sel = self["list"].getCurrent()
		if self.sel is not None:
			self["list"].moveToIndex(self["list"].getSelectedIndex() if len(self["list"].list) > self["list"].getSelectedIndex() + 1 else max(len(self["list"].list) - 2, 0))  # hold the selection current possition if the list is long enough, else go to last item
			try:
				remove(self.BackupDirectory + self.sel)
			except Exception as err:
				print("[BackupManager] keyDelete: error while deleting", err)
				self.session.open(MessageBox, _("Delete failure - check device available."), MessageBox.TYPE_INFO, timeout=10)
			self.populate_List()

	def GreenPressed(self):
		self.BackupRunning = False
		for job in Components.Task.job_manager.getPendingJobs():
			if job.name.startswith(_("Backup manager")):
				self.BackupRunning = True
				break
		if self.BackupRunning:
			self.showJobView(job)
		else:
			self.keyBackup()

	def keyBackup(self):
		self.BackupFiles = BackupFiles(self.session)
		Components.Task.job_manager.AddJob(self.BackupFiles.createBackupJob())
		self.BackupRunning = True
		self["key_green"].setText(_("View progress"))
		self["key_green"].show()
		for job in Components.Task.job_manager.getPendingJobs():
			if job.name.startswith(_("Backup manager")):
				self.showJobView(job)
				break

	def jobRunning(self):  # True after telling the user, when a job is running: a restore would wait for it with its job view open
		jobs = Components.Task.job_manager.getPendingJobs()
		if not jobs:
			return False
		if any(job.name.startswith(_("Backup manager")) for job in jobs):
			self.session.open(MessageBox, _("Backup in progress,\nPlease wait for it to finish, before trying again."), MessageBox.TYPE_INFO, timeout=10)
		else:
			self.session.open(MessageBox, _("Another job is running,\nPlease wait for it to finish, before trying again."), MessageBox.TYPE_INFO, timeout=10)
		return True

	def keyRestore(self):
		self.sel = self["list"].getCurrent()
		if self.jobRunning():
			return
		if self.sel:
			self.session.openWithCallback(self.doRestore, MessageBox, _("Are you sure you want to restore this backup:\n ") + self.sel, MessageBox.TYPE_YESNO, title=_("Restore Confirmation"))
		else:
			self.session.open(MessageBox, _("There is no backup to restore."), MessageBox.TYPE_INFO, timeout=10)

	def doRestore(self, answer):
		if answer is True and not self.jobRunning():  # a job may have started while the question was open
			Components.Task.job_manager.AddJob(self.createRestoreJob())
			self.BackupRunning = True
			self["key_green"].setText(_("View progress"))
			self["key_green"].show()
			for job in Components.Task.job_manager.getPendingJobs():
				if job.name.startswith(_("Backup manager")):
					self.showJobView(job, backgroundable=False)  # the restore runs in this screen, so it must stay open until the restore has finished
					break

	def createRestoreJob(self):
		self.pluginslist = []
		self.pluginslist2 = []
		self.notAvailable = []
		self.didSettingsRestore = False
		self.doPluginsRestore = False
		self.didPluginsRestore = False
		self.pluginsRestoreDeclined = False
		self.pluginsRestoreNotNeeded = False
		self.Stage1Completed = False
		self.Stage2Completed = False
		self.Stage3Completed = False
		self.Stage4Completed = False
		self.Stage5Completed = False
		job = Components.Task.Job(_("Backup manager"))

		task = Components.Task.PythonTask(job, _("Restoring backup..."))
		task.work = self.JobStart
		task.weighting = 1

		task = Components.Task.ConditionTask(job, _("Restoring backup..."), timeoutCount=60)
		task.check = lambda: self.Stage1Completed
		task.weighting = 1

		task = Components.Task.PythonTask(job, _("Creating list of installed plugins..."))
		task.work = self.Stage2
		task.weighting = 1

		task = Components.Task.ConditionTask(job, _("Creating list of installed plugins..."), timeoutCount=300)
		task.check = lambda: self.Stage2Completed
		task.weighting = 1

		task = Components.Task.PythonTask(job, _("Comparing against backup..."))
		task.work = self.Stage3
		task.weighting = 1

		task = Components.Task.ConditionTask(job, _("Comparing against backup..."), timeoutCount=300)
		task.check = lambda: self.Stage3Completed
		task.weighting = 1

		task = Components.Task.PythonTask(job, _("Restoring plugins..."))
		task.work = self.Stage4
		task.weighting = 1

		task = Components.Task.ConditionTask(job, _("Restoring plugins..."), timeoutCount=300)
		task.check = lambda: self.Stage4Completed
		task.weighting = 1

		task = Components.Task.PythonTask(job, _("Restoring plugins, this can take a long time..."))
		task.work = self.Stage5
		task.weighting = 1

		task = Components.Task.ConditionTask(job, _("Restoring plugins, this can take a long time..."), timeoutCount=1200)
		task.check = lambda: self.Stage5Completed
		task.weighting = 1

		task = Components.Task.PythonTask(job, _("Rebooting..."))
		task.work = self.Stage6
		task.weighting = 1

		return job

	def JobStart(self):
		AddPopupWithCallback(
			self.Stage1,
			_("Do you want to restore your enigma2 settings ?"),
			MessageBox.TYPE_YESNO,
			10,
			SETTINGSRESTOREQUESTIONID
		)

	def Stage1(self, answer=None):
		print("[BackupManager] Restoring Stage 1:")
		if answer is True:
			self.ConsoleB.ePopen("tar -xzvf " + self.BackupDirectory + self.sel + " -C /", self.Stage1SettingsComplete)
		elif answer is False:
			self.ConsoleB.ePopen("tar -xzvf " + self.BackupDirectory + self.sel + " -C / tmp/ExtraInstalledPlugins tmp/3rdPartyPlugins tmp/3rdPartyPluginsLocation", self.Stage1PluginsComplete)

	def Stage1SettingsComplete(self, result, retval, extra_args):
		print("[BackupManager] Restoring Stage 1 RESULT:", result)
		print("[BackupManager] Restoring Stage 1 retval:", retval)
		if retval == 0:
			print("[BackupManager] Restoring Stage 1 Complete:")
			self.didSettingsRestore = True
			self.Stage1Completed = True
			eDVBDB.getInstance().reloadServicelist()
			eDVBDB.getInstance().reloadBouquets()
			self.session.nav.PowerTimer.timer_list = []  # replace the power timers with the restored ones instead of adding them a second time
			self.session.nav.PowerTimer.processed_timers = []
			self.session.nav.PowerTimer.loadTimer()
			self.session.nav.RecordTimer.processed_timers = []  # finished and disabled timers are not checked for duplicates when loading
			self.session.nav.RecordTimer.loadTimer(justLoad=True)  # Don't check RecordTimers for conflicts. On a restore we may not have the correct tuner configuration (and no USB tuners)...
			configfile.load()
		else:
			print("[BackupManager] Restoring Stage 1 Failed:")
			AddPopupWithCallback(
				self.Stage2,
				_("Sorry, but the restore failed."),
				MessageBox.TYPE_INFO,
				15,
				"StageOneFailedNotification"
			)

	def Stage1PluginsComplete(self, result, retval, extra_args):
		print("[BackupManager] Restoring Stage 1 Complete:")
		self.Stage1Completed = True

	def Stage2(self, result=False):
		print("[BackupManager] Restoring Stage 2: Checking feeds")
		self.Console.ePopen("opkg update", self.Stage2Complete)

	def Stage2Complete(self, result, retval, extra_args):
		print("[BackupManager] Restoring Stage 2: Result", result)
		self.feeds = feedsStatus(result)
		if self.feeds == "BUSY":
			AddPopupWithCallback(
				self.Stage2,
				_("A background update check is in progress, please try again."),
				MessageBox.TYPE_INFO,
				10,
				NOPLUGINS
			)
			return
		print("[BackupManager] Restoring Stage 2: Complete")
		self.Stage2Completed = True

	def Stage3(self):
		print("[BackupManager] Restoring Stage 3: Feeds Checks")
		if self.feeds == "OK":
			print("[BackupManager] Restoring Stage 3: Feeds are OK")
			self.Console.ePopen("opkg list", self.Stage3Part2)
		elif self.feeds == "NONETWORK":
			print("[BackupManager] Restoring Stage 3: No network connection, plugin restore not possible")
			AddPopupWithCallback(
				self.Stage6,
				_("Your %s %s is not connected to a network. Please check your network settings and try again.") % (DISPLAYBRAND, MACHINENAME),
				MessageBox.TYPE_INFO,
				15,
				NOPLUGINS
			)
		elif self.feeds in ("NOCONNECT", "DOWN"):
			print("[BackupManager] Restoring Stage 3: Feeds are down, plugin restore not possible")
			AddPopupWithCallback(
				self.Stage6,
				_("Sorry the feeds are down for maintenance. Please try again later."),
				MessageBox.TYPE_INFO,
				15,
				NOPLUGINS
			)
		elif self.feeds == "BAD":
			print("[BackupManager] Restoring Stage 3: no network connection, plugin restore not possible")
			AddPopupWithCallback(
				self.Stage6,
				_("Your %s %s is not connected to the Internet. Please check your network settings and try again.") % (DISPLAYBRAND, MACHINENAME),
				MessageBox.TYPE_INFO,
				15,
				NOPLUGINS
			)

	def Stage3Part2(self, result, retval, extra_args):
		self.opkg_available_packages = opkgPackages(result)  # list of all packages available from the feeds
		self.Console.ePopen("opkg list-installed", self.Stage3Complete)

	def Stage3Complete(self, result, retval, extra_args):
		self.pluginslist, self.pluginslist2, self.notAvailable = pluginsToRestore(self.opkg_available_packages, opkgPackages(result))
		print("[BackupManager] Restoring Stage 3: Complete")
		self.Stage3Completed = True

	def Stage4(self):
		if self.pluginslist or self.pluginslist2:
			print("[BackupManager] Restoring Stage 4: Plugins to restore (from the feeds)", self.pluginslist)
			print("[BackupManager] Restoring Stage 4: Plugins to restore (from local media)", self.pluginslist2)
			AddPopupWithCallback(
				self.Stage4Complete,
				_("Do you want to restore your Enigma2 plugins ?"),
				MessageBox.TYPE_YESNO,
				15,
				PLUGINRESTOREQUESTIONID
			)
		else:
			self.pluginsRestoreNotNeeded = True
			print("[BackupManager] Restoring Stage 4: plugin restore not required")
			if self.notAvailable:
				AddPopupWithCallback(
					self.Stage6,
					notRestoredMessage(self.notAvailable, []),
					MessageBox.TYPE_INFO,
					30,
					PLUGINRESTORERESULTID
				)
			else:
				self.Stage6()

	def Stage4Complete(self, answer=None):
		if answer is True:
			print("[BackupManager] Restoring Stage 4: plugin restore chosen")
			self.doPluginsRestore = True
			self.Stage4Completed = True
		elif answer is False:
			self.pluginsRestoreDeclined = True
			print("[BackupManager] Restoring Stage 4: plugin restore skipped by user")
			self.Stage6()

	def Stage5(self):
		if self.doPluginsRestore:
			print("[BackupManager] Restoring Stage 5: starting plugin restore")
			self.pluginInstaller = PluginInstaller(self.pluginslist + self.pluginslist2, self.Stage5Complete)
			self.pluginInstaller.start()
		else:
			print("[BackupManager] Restoring Stage 5: plugin restore not requested")
			self.Stage6()

	def Stage5Complete(self, notRestored):
		self.didPluginsRestore = True
		if self.notAvailable or notRestored:  # the job waits for Stage5Completed, so the reboot follows when the popup is closed
			AddPopupWithCallback(
				self.Stage5Reported,
				notRestoredMessage(self.notAvailable, notRestored),
				MessageBox.TYPE_INFO,
				30,
				PLUGINRESTORERESULTID
			)
		else:
			self.Stage5Reported()

	def Stage5Reported(self, *args):
		self.Stage5Completed = True
		print("[BackupManager] Restoring Stage 5: Completed")

	def Stage6(self, result=None, retval=None, extra_args=None):
		self.Stage1Completed = True
		self.Stage2Completed = True
		self.Stage3Completed = True
		self.Stage4Completed = True
		self.Stage5Completed = True
		if self.didPluginsRestore or self.didSettingsRestore:
			if self.didSettingsRestore:
				self.ConsoleB.ePopen("tar -xzvf " + self.BackupDirectory + self.sel + " -C /" + " etc/enigma2/settings")
				print("[BackupManager] Restoring Stage 6: restored settings file again")
				self.ConsoleB.ePopen("killall -9 enigma2 && init 6")
			else:
				print("[BackupManager] Stage 6 Restoring Completed rebooting")
				quitMainloop(2)
		elif self.pluginsRestoreDeclined or self.pluginsRestoreNotNeeded:
			print("[BackupManager] Stage 6 Restoring: Settings restore was cancelled and there were no plugins to restore")
			self.restoreOutcome = "nothing"
		else:
			print("[BackupManager] Stage 6 Restoring failed")
			self.restoreOutcome = "failed"


class BackupSelection(Screen):
	skin = ["""
		<screen name="BackupSelection" position="center,center" size="%d,%d">
			<panel name="__DynamicColorButtonTemplate__"/>
			<widget name="checkList" position="%d,%d" size="%d,%d" itemHeight="%d" font="Regular;%d" transparent="1" scrollbarMode="showOnDemand"/>
		</screen>""",
			560, 400,  # screen
			5, 50, 550, 250, 25, 19,
			]  # noqa: E124

	def __init__(self, session):
		Screen.__init__(self, session)
		self.setTitle(_("Select files/folders to backup"))

		self["key_red"] = StaticText(_("Cancel"))
		self["key_green"] = StaticText(_("Save"))
		self["key_yellow"] = StaticText()

		self.selectedFiles = config.backupmanager.backupdirs.value
		defaultDir = "/"
		self.filelist = MultiFileSelectList(self.selectedFiles, defaultDir)
		self["checkList"] = self.filelist

		self["actions"] = ActionMap(
			["DirectionActions", "OkCancelActions", "ShortcutActions", "MenuActions"],
			{
				"cancel": self.close,
				"red": self.close,
				"yellow": self.changeSelectionState,
				"green": self.saveSelection,
				"ok": self.okClicked,
				"left": self["checkList"].pageUp,
				"right": self["checkList"].pageDown,
				"down": self["checkList"].down,
				"up": self["checkList"].up,
				"menu": self.close,
			}, -1)
		if self.selectionChanged not in self["checkList"].onSelectionChanged:
			self["checkList"].onSelectionChanged.append(self.selectionChanged)
		self.onLayoutFinish.append(self.layoutFinished)

	def layoutFinished(self):
		self["checkList"].moveToIndex(0)
		self.selectionChanged()

	def selectionChanged(self):
		cursor = self["checkList"].getCurrent()
		if not cursor:
			return
		self["key_yellow"].text = _("Deselect") if cursor[0][2] is True else _("Select")

	def changeSelectionState(self):
		self["checkList"].changeSelectionState()
		self.selectedFiles = self["checkList"].getSelectedList()

	def saveSelection(self):
		self.selectedFiles = self["checkList"].getSelectedList()
		config.backupmanager.backupdirs.value = self.selectedFiles
		config.backupmanager.backupdirs.save()
		config.backupmanager.save()
		config.save()
		self.close()

	def okClicked(self):
		if self.filelist.canDescent():
			self.filelist.descent()


class XtraPluginsSelection(Screen):
	def __init__(self, session):
		Screen.__init__(self, session)
		self.skinName = "Setup"
		self.title = _("Select folder under /media containing plugins(.ipk) and Save")

		self["key_red"] = StaticText(_("Cancel"))
		self["key_green"] = StaticText(_("Save"))

		self["config"] = FileList(config.backupmanager.backuplocation.value, showFiles=True, matchingPattern=r"^.*\.ipk$")

		self["actions"] = ActionMap(
			["DirectionActions", "SetupActions"],
			{
				"cancel": self.close,
				"save": self.saveSelection,
				"ok": self.okClicked,
				"left": self["config"].pageUp,
				"right": self["config"].pageDown,
				"down": self["config"].down,
				"up": self["config"].up,
			}, -1)

		self.onChangedEntry = []
		if self.selectionChanged not in self["config"].onSelectionChanged:
			self["config"].onSelectionChanged.append(self.selectionChanged)

	def saveSelection(self):
		current = self["config"].getCurrent()[0]
		print("[BackupManager][saveSelection] current", str(current))

		if not current[0] or not current[0].startswith("/media/"):
			self.session.open(MessageBox, _("Please select a folder under /media, i.e. a mount point that is not in the internal flash"), MessageBox.TYPE_INFO, timeout=30)
			return

		elif not (len(x := current[0].split("/", 3)) > 3 and x[3]):  # match formula in VIXBackupManager.Stage3Complete()
			self.session.open(MessageBox, _("Please select a folder inside a mount point, not the mount point itself."), MessageBox.TYPE_INFO, timeout=30)

		elif not any(entry.name.endswith(".ipk") for entry in scandir(current[0])):  # no .ipk found in the selected folder
			self.session.open(MessageBox, _("Please select folder that contains .ipk packages."), MessageBox.TYPE_INFO, timeout=10)

		else:  # success
			config.backupmanager.xtraplugindir.setValue(current[0])
			config.backupmanager.xtraplugindir.save()
			config.backupmanager.save()
			configfile.save()
			self.close(None)

	def okClicked(self):
		if self["config"].canDescent():
			self["config"].descent()

	def createSummary(self):
		return XtraPluginsSelectionSummary

	def selectionChanged(self):
		item = self["config"].getCurrent()
		desc = ""
		if item:
			name = str(item[0][0] or "")
		else:
			name = ""
		for cb in self.onChangedEntry:
			cb(name, desc)


class XtraPluginsSelectionSummary(PluginBrowserSummary):
	def __init__(self, session, parent):
		PluginBrowserSummary.__init__(self, session, parent=parent)
		self.skinName = "PluginBrowserSummary"


class VIXBackupManagerMenu(Setup):
	def __init__(self, session, setup, plugin=None, PluginLanguageDomain=None):
		self.skinName = "VIXBackupManagerMenu"
		Setup.__init__(self, session, setup, plugin, PluginLanguageDomain)

		self["actions2"] = ActionMap(
			["ColorActions"],
			{
				"yellow": self.chooseFiles,
				"blue": self.chooseXtraPluginDir,
			}, -2)

		self["key_red"] = Button(_("Cancel"))
		self["key_green"] = Button(_("Save"))
		self["key_yellow"] = Button(_("Choose files"))
		self["key_blue"] = Button(_("Choose IPK folder"))

	def chooseFiles(self):
		self.session.openWithCallback(self.backupfiles_choosen, BackupSelection)

	def chooseXtraPluginDir(self):
		self.session.open(XtraPluginsSelection)

	def backupfiles_choosen(self):
		config.backupmanager.backupdirs.save()
		config.backupmanager.save()
		config.save()

	def keySave(self):
		if " " in config.backupmanager.folderprefix.value:
			config.backupmanager.folderprefix.value = config.backupmanager.folderprefix.value.replace(" ", "")
		if config.backupmanager.folderprefix.value == "":
			config.backupmanager.folderprefix.value = defaultprefix
		if not config.backupmanager.folderprefix.value.startswith(defaultprefix):  # If the prefix doesn't start with the defaultprefix it is a tag...
			config.backupmanager.folderprefix.value = defaultprefix + "-" + config.backupmanager.folderprefix.value
		Setup.keySave(self)


class VIXBackupManagerLogView(TextBox):
	skin = ["""
<screen name="VIXBackupManagerLogView" position="center,center" size="%d,%d">
	<widget name="list" position="%d,%d" size="%d,%d" font="Regular;%d"/>
</screen>""",
		560, 400,
		0, 0, 560, 400, 16,
			]  # noqa: E124

	def __init__(self, session, filename):
		TextBox.__init__(self, session, label="list")
		self.setTitle(_("Logs"))
		self.skinName = "VIXBackupManagerLogView"
		filedate = str(date.fromtimestamp(stat(filename).st_mtime))
		tar = tarfile.open(filename, "r")
		self["list"].setText("\n".join([_("Backup created") + ": " + filedate + "\n"] + [str(tarinfo.name) for tarinfo in tar]))
		tar.close()


class AutoBackupManagerTimer:
	def __init__(self, session):
		self.session = session
		self.backuptimer = eTimer()
		self.backuptimer.callback.append(self.BackuponTimer)
		self.backupactivityTimer = eTimer()
		self.backupactivityTimer.timeout.get().append(self.backupupdatedelay)
		now = int(time())
		global BackupTime
		if config.backupmanager.schedule.value:
			print("[BackupManager] Backup Schedule Enabled at ", strftime("%c", localtime(now)))
			if now > 1262304000:
				self.backupupdate()
			else:
				print("[BackupManager] Backup Time not yet set.")
				BackupTime = 0
				self.backupactivityTimer.start(36000)
		else:
			BackupTime = 0
			print("[BackupManager] Backup Schedule Disabled at", strftime("(now=%c)", localtime(now)))
			self.backupactivityTimer.stop()

	def backupupdatedelay(self):
		self.backupactivityTimer.stop()
		self.backupupdate()

	def getBackupTime(self):
		backupclock = config.backupmanager.scheduletime.value
#
# Work out the time of the *NEXT* backup - which is the configured clock
# time on the nth relevant day after the last recorded backup day.
# The last backup time will have been set as 12:00 on the day it
# happened. All we use is the actual day from that value.
#
		lastbkup_t = int(config.backupmanager.lastbackup.value)
		if config.backupmanager.repeattype.value == "daily":
			nextbkup_t = lastbkup_t + 24 * 3600
		elif config.backupmanager.repeattype.value == "weekly":
			nextbkup_t = lastbkup_t + 7 * 24 * 3600
		elif config.backupmanager.repeattype.value == "monthly":
			nextbkup_t = lastbkup_t + 30 * 24 * 3600
		nextbkup = localtime(nextbkup_t)
		return int(mktime((nextbkup.tm_year, nextbkup.tm_mon, nextbkup.tm_mday, backupclock[0], backupclock[1], 0, nextbkup.tm_wday, nextbkup.tm_yday, nextbkup.tm_isdst)))

	def backupupdate(self, atLeast=0):
		self.backuptimer.stop()
		global BackupTime
		BackupTime = self.getBackupTime()
		now = int(time())
		if BackupTime > 0:
			if BackupTime < now + atLeast:
				self.backuptimer.startLongTimer(60)  # Backup missed - run it 60s from now
				print("[BackupManager] Backup Time overdue - running in 60s")
			else:
				delay = BackupTime - now  # Backup in future - set the timer...
				self.backuptimer.startLongTimer(delay)
		else:
			BackupTime = -1
		print("[BackupManager] Backup Time set to", strftime("%c", localtime(BackupTime)), strftime("(now=%c)", localtime(now)))
		return BackupTime

	def backupstop(self):
		self.backuptimer.stop()

	def BackuponTimer(self):
		self.backuptimer.stop()
		now = int(time())
		wake = self.getBackupTime()
		if wake - now < 60:
			print("[BackupManager] Backup onTimer occured at", strftime("%c", localtime(now)))
			from Screens.Standby import inStandby
			if not inStandby and config.backupmanager.query.value:  # Check for querying enabled
				message = _("Your %s %s is about to run a backup of your settings and to detect your plugins.\nDo you want to allow this?") % (DISPLAYBRAND, MACHINENAME)
				ybox = self.session.openWithCallback(self.doBackup, MessageBox, message, MessageBox.TYPE_YESNO, timeout=30)
				ybox.setTitle("Scheduled backup.")
			else:
				print("[BackupManager] in standby or no querying, so just running backup", strftime("%c", localtime(now)))
				self.doBackup(True)
		else:
			print("[BackupManager] We are not close enough", strftime("%c", localtime(now)))
			self.backupupdate(60)

	def doBackup(self, answer):
		global BackupTime
		now = int(time())
		if answer is False:
			if config.backupmanager.backupretrycount.value < 2:
				print("[BackupManager] Number of retries", config.backupmanager.backupretrycount.value)
				print("[BackupManager] Backup delayed.")
				repeat = config.backupmanager.backupretrycount.value
				repeat += 1
				config.backupmanager.backupretrycount.value = repeat
				BackupTime = now + (int(config.backupmanager.backupretry.value) * 60)
				print("[BackupManager] Backup Time now set to", strftime("%c", localtime(BackupTime)), strftime("(now=%c)", localtime(now)))
				self.backuptimer.startLongTimer(int(config.backupmanager.backupretry.value) * 60)
			else:
				atLeast = 60
				print("[BackupManager] Enough Retries, delaying till next schedule.", strftime("%c", localtime(now)))
				self.session.open(MessageBox, _("Enough retries, delaying till next schedule."), MessageBox.TYPE_INFO, timeout=10)
				config.backupmanager.backupretrycount.value = 0
				self.backupupdate(atLeast)
		else:
			print("[BackupManager] Running Backup", strftime("%c", localtime(now)))
			self.BackupFiles = BackupFiles(self.session, backuptype=BackupFiles.TYPE_SCHEDULE)
			Components.Task.job_manager.AddJob(self.BackupFiles.createBackupJob())
# Note that fact that the job has been *scheduled*.
# We do *not* only note a successful completion, as that would result
# in a loop on issues such as disk-full.
# Also all that we actually want to know is the day, not the time, so we
# actually remember midday, which avoids problems around DLST changes
# for backups scheduled within an hour of midnight.
#
			sched = localtime(time())
			sched_t = int(mktime((sched.tm_year, sched.tm_mon, sched.tm_mday, 12, 0, 0, sched.tm_wday, sched.tm_yday, sched.tm_isdst)))
			config.backupmanager.lastbackup.value = sched_t
			config.backupmanager.lastbackup.save()
			self.backupupdate(60)  # set the next backup now, as BackupComplete is not reached when the job fails


class BackupFiles(Screen):
	TYPE_IMAGEMANAGER = 0
	TYPE_SOFTWAREUPDATE = 1
	TYPE_SCHEDULE = 2
	TYPE_FACTORYRESET = 3

	def __init__(self, session, backuptype=None):
		Screen.__init__(self, session)
		self.pluginreader = UserInstalledPackages()
		self.ConsoleB = Console(binary=True)
		self.backuptype = backuptype
		self.backupSucceeded = False  # set only when the archive was written and read back
		self.BackupDevice = config.backupmanager.backuplocation.value
		print("[BackupManager] Device: " + self.BackupDevice)
		self.BackupDirectory = path.join(self.BackupDevice, "backup", "")
		print("[BackupManager] Directory: " + self.BackupDirectory)
		self.Stage1Completed = False
		self.Stage2Completed = False
		self.Stage3Completed = False
		self.Stage4Completed = False
		self.startError = None
		self.softwareUpdateIcon = False

	def createBackupJob(self):
		job = Components.Task.Job(_("Backup manager"))

		task = Components.Task.PythonTask(job, _("Starting..."))
		task.work = self.JobStart
		task.weighting = 1

		task = Components.Task.ConditionTask(job, _("Starting..."), timeoutCount=30)
		task.check = self.checkStage1
		task.weighting = 1

		task = Components.Task.PythonTask(job, _("Creating list of installed plugins..."))
		task.work = self.Stage2
		task.weighting = 1

		task = Components.Task.ConditionTask(job, _("Creating list of installed plugins..."), timeoutCount=30)
		task.check = lambda: self.Stage2Completed
		task.weighting = 1

		task = Components.Task.PythonTask(job, _("Preparing extra plugins..."))
		task.work = self.Stage3
		task.weighting = 1

		task = Components.Task.ConditionTask(job, _("Preparing extra plugins..."), timeoutCount=600)
		task.check = lambda: self.Stage3Completed
		task.weighting = 1

		task = Components.Task.PythonTask(job, _("Backing up files..."))
		task.work = self.Stage4
		task.weighting = 1

		task = Components.Task.ConditionTask(job, _("Backing up files..."), timeoutCount=600)
		task.check = lambda: self.Stage4Completed
		task.weighting = 1

		task = Components.Task.PythonTask(job, _("Backup complete..."))
		task.work = self.BackupComplete
		task.weighting = 1

		return job

	def JobStart(self):
		self.selectedFiles = config.backupmanager.backupdirs.value
		backupLocations = [
			"/etc/auto.network",
			"/etc/CCcam.cfg",
			"/etc/CCcam.channelinfo",
			"/etc/CCcam.providers",
			"/etc/ciplus",
			"/etc/openvpn",
			"/etc/rc3.d/S99tuner.sh",
			"/etc/samba/private",
			"/etc/samba/smb-user.conf",
			"/etc/udev/known_devices",
			"/etc/wpa_supplicant.ath0.conf",
			"/etc/wpa_supplicant.wlan0.conf",
			"/opt",
			"/usr/crossepg/crossepg.config",
			"/usr/crossepg/providers",
			"/usr/lib/sabnzbd",
			"/usr/script",
			"/usr/sundtek",
			"/var/lib/bluetooth/",
		]
		for location in backupLocations:
			if location not in self.selectedFiles and path.exists(location):
				self.selectedFiles.append(location)

		if path.exists("/usr/keys") and "/etc/CCcam.cfg" not in self.selectedFiles:
			self.selectedFiles.append("/usr/keys")

		# temp measure: clear "/etc/samba" from settings as this is a system config location, not user files
		if "/etc/samba" in self.selectedFiles:
			self.selectedFiles.remove("/etc/samba")

		config.backupmanager.backupdirs.setValue(self.selectedFiles)
		config.backupmanager.backupdirs.save()
		configfile.save()

		try:
			if not path.exists(self.BackupDirectory):
				mkdir(self.BackupDirectory, 0o755)
		except Exception as e:
			print(str(e))
			print("[BackupManager] Device: " + path.normpath(self.BackupDevice) + ", i don't seem to have write access to this device.")

		s = statvfs(self.BackupDevice)
		free = (s.f_bsize * s.f_bavail) // (1024 * 1024)
		if int(free) < 50:
			self.startError = _("The backup location does not have enough free space.")
		else:
			self.Stage1Complete()

	def checkStage1(self):
		if self.startError:  # ends the job, the job manager shows the message
			raise Exception(self.startError)
		return self.Stage1Completed

	def Stage1Complete(self):
		self.Stage1Completed = True

	def Stage2(self):
		output = open("/var/log/backupmanager.log", "w")
		now = datetime.now()
		output.write(now.strftime("%Y-%m-%d %H:%M") + ": Backup started\n")
		output.close()
		print("[BackupManager] Listing installed plugins")
		self.pluginreader.run(self.Stage2Complete)

	def Stage2Complete(self, plugins_out):
		with open("/tmp/ExtraInstalledPlugins", "w") as output:
			output.write("\n".join(sorted(plugins_out)))
		self.Stage2Completed = True
		print("[BackupManager] Listing ExtraInstalledPlugins completed. Plugins found:", (plugins_out or "None"))

	def Stage3(self):
		if (xtraplugindir := config.backupmanager.xtraplugindir.value) and path.exists(xtraplugindir):
			ipks = [file.strip().split("_")[0] for file in listdir(xtraplugindir) if file.endswith(".ipk")]
			with open("/tmp/3rdPartyPlugins", "w") as output:
				output.write("\n".join(ipks))
			with open("/tmp/3rdPartyPluginsLocation", "w") as output:
				output.write(xtraplugindir)
				output.close()
		self.Stage3Completed = True

	tar_flist = "/tmp/_backup-files.list"  # Filename for backup list

	def Stage4(self):
		# Return config.usage.power.was_controlled_shutdown to the default value so it doesn't polute the settings file saved by the backup
		config.usage.power.was_controlled_shutdown.value = config.usage.power.was_controlled_shutdown.default
		config.usage.power.was_controlled_shutdown.save()
		configfile.save()

		self.softwareUpdateIcon = config.softwareupdate.updatefound.value  # remember value to restore after backup
		config.softwareupdate.updatefound.value = False  # switch off software-update-available icon so it doesn't polute the settings file saved by the backup
		config.softwareupdate.updatefound.save()
		configfile.save()

		tmplist = config.backupmanager.backupdirs.value
		tmplist.append("/tmp/ExtraInstalledPlugins")
		if path.exists("/tmp/3rdPartyPlugins"):
			tmplist.append("/tmp/3rdPartyPlugins")
		if path.exists("/tmp/3rdPartyPluginsLocation"):
			tmplist.append("/tmp/3rdPartyPluginsLocation")
		config.misc.restorewizardrun.setValue(True)
		config.misc.restorewizardrun.save()
		configfile.save()
		self.session.nav.PowerTimer.saveTimer()
		self.session.nav.RecordTimer.saveTimer()
		print("[BackupManager] Backup running")
		backupdate = datetime.now()
		backupType = "-"
		if self.backuptype == self.TYPE_SOFTWAREUPDATE:
			backupType = "-SU-"
		elif self.backuptype == self.TYPE_IMAGEMANAGER:
			backupType = "-IM-"
		elif self.backuptype == self.TYPE_SCHEDULE:
			backupType = "-Sch-"
		elif self.backuptype == self.TYPE_FACTORYRESET:
			backupType = "-FR-"
		imageSubBuild = ""
		if IMAGETYPE != "release":
			imageSubBuild = ".%s" % SystemInfo["imagedevbuild"]
		boxname = ""
		if config.backupmanager.showboxname.value:
			boxname = "-" + SystemInfo["machinebuild"]
		self.Backupfile = self.BackupDirectory + config.backupmanager.folderprefix.value + boxname + "-" + SystemInfo["imagetype"][0:3] + backupType + SystemInfo["imageversion"] + "." + SystemInfo["imagebuild"] + imageSubBuild + "-" + backupdate.strftime("%Y%m%d-%H%M") + ".tar.gz"
		with open(BackupFiles.tar_flist, "w") as tfl:  # Need to create a list of what to backup, so that spaces and special characters don't get lost on, or mangle, the command line
			for fn in tmplist:
				tfl.write(fn + "\n")
		self.ConsoleB.ePopen("tar -T " + BackupFiles.tar_flist + " -czvf " + self.Backupfile, self.Stage4Complete)

	def Stage4Complete(self, result, retval, extra_args):
		# tar also fails on a listed file that does not exist, so its return code says nothing about the archive: read it back instead
		if path.exists(self.Backupfile):
			self.ConsoleB.ePopen(["tar", "tar", "-tzf", self.Backupfile], self.Stage4Checked, [result])
		else:
			self.backupFailed(result)
		try:  # Delete the list of backup files now that it's finished. Ignore any failure here, as there's nothing useful we could do anyway...
			remove(BackupFiles.tar_flist)
		except:
			pass

	def Stage4Checked(self, result, retval, extra_args):
		if retval == 0:
			chmod(self.Backupfile, 0o644)
			print("[BackupManager] Complete.")
			remove("/tmp/ExtraInstalledPlugins")
			self.backupSucceeded = True
			self.Stage4Completed = True
		else:  # truncated or damaged, e.g. the device is full
			try:
				remove(self.Backupfile)
			except OSError:
				pass
			self.backupFailed(extra_args[0])

	def backupFailed(self, result):
		self.session.openWithCallback(self.BackupComplete, MessageBox, _("Backup failed - e. g. wrong backup destination or no space left on backup device."), MessageBox.TYPE_INFO, timeout=10)
		print("[BackupManager] Result.", result)
		print("{BackupManager] Backup failed - e. g. wrong backup destination or no space left on backup device")

	def BackupComplete(self, answer=None):
		self.Stage1Completed = True
		self.Stage2Completed = True
		self.Stage3Completed = True
		self.Stage4Completed = True

		# Return config.usage.power.was_controlled_shutdown to the normal running state
		config.usage.power.was_controlled_shutdown.value = not config.usage.power.was_controlled_shutdown.default
		config.usage.power.was_controlled_shutdown.save()
		configfile.save()

		# restore original setting after backup has completed
		config.softwareupdate.updatefound.value = self.softwareUpdateIcon
		config.softwareupdate.updatefound.save()
		configfile.save()

		# Trim the number of backups to the configured setting...
		#
		try:
			if config.backupmanager.types_to_prune.value != "none" and config.backupmanager.number_to_keep.value > 0 and path.exists(self.BackupDirectory):  # !?!
				images = listdir(self.BackupDirectory)
				emlist = []  # Only try to delete backups with the current user prefix
				for fil in images:
					if (fil.startswith(config.backupmanager.folderprefix.value) and fil.endswith(".tar.gz")):
						if config.backupmanager.types_to_prune.value == "all":
							emlist.append(fil)
						elif config.backupmanager.types_to_prune.value == "sch" and "-Sch-" in fil:
							emlist.append(fil)
						elif config.backupmanager.types_to_prune.value == "auto" and ("-Sch-" in fil or "-IM-" in fil or "-SU-" in fil):
							emlist.append(fil)

				# sort by oldest first...
				emlist.sort(key=lambda fil: path.getmtime(self.BackupDirectory + fil))
				# ...then, if we have too many, remove the <n> newest from the end
				# and delete what is left
				if len(emlist) > config.backupmanager.number_to_keep.value:
					emlist = emlist[0:len(emlist) - config.backupmanager.number_to_keep.value]
					for fil in emlist:
						remove(self.BackupDirectory + fil)
		except Exception as err:
			print("[BackupManager] BackupComplete: error while pruning", err)
