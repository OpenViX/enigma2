from enigma import eTimer, eDVBDB

from Components.ActionMap import ActionMap
from Components.config import config, configfile
from Components.Ipkg import IpkgComponent
from Components.Pixmap import Pixmap
from Components.Label import Label
from Components.ScrollLabel import ScrollLabel  # noqa: F401
from Components.Sources.StaticText import StaticText
from Components.Slider import Slider
from Components.SystemInfo import SystemInfo, DISPLAYBRAND, MACHINENAME
import Components.Task
from Screens.ChoiceBox import ChoiceBox
from Screens.GitCommitInfo import CommitInfo
from Screens.MessageBox import MessageBox
from Components.OnlineUpdateCheck import feedsstatuscheck, kernelMismatch, statusMessage
from Screens.ParentalControlSetup import ProtectedScreen
from Screens.Screen import Screen
from Screens.TextBox import TextBox
from Screens.Standby import TryQuitMainloop, QUIT_REBOOT, QUIT_UPGRADE_PROGRAM
from Tools.BoundFunction import boundFunction

ocram = ''


class SoftwareUpdateChanges(CommitInfo):
	def __init__(self, session):
		CommitInfo.__init__(self, session)

	def readGithubCommitLogs(self):
		self.setTitle(self.gitcommitinfo.getScreenTitle())
		self.gitcommitinfo.readGithubCommitLogsSoftwareUpdate()

	def close(self):
		Screen.close(self, ("menu", "menu"))


class UpdateChoices(ChoiceBox):
	def __init__(self, session, title="", list=None, keys=None, selection=0, skin_name=None, text="", reorderConfig="", var=""):
		print('title:', title)
		ChoiceBox.__init__(self, session, title, list, keys, selection, skin_name, text, reorderConfig, var)
		print('title:', title)

		self.var = None
		if var and var in ("unstable", "updating", "stable", "unknown", "alien", "developer"):
			self.var = var
		self['feedStatusMSG'] = Label()
		self['tl_off'] = Pixmap()
		self['tl_red'] = Pixmap()
		self['tl_yellow'] = Pixmap()
		self['tl_green'] = Pixmap()
		self['tl_off'].hide()
		self['tl_red'].hide()
		self['tl_yellow'].hide()
		self['tl_green'].hide()

		self.onShown.append(self.onshow)

	def onshow(self):
		if self.var:
			from Components.OnlineUpdateCheck import feedsstatuscheck
			if self.var in feedsstatuscheck.feed_status_msgs:
				status_text = feedsstatuscheck.feed_status_msgs[self.var]
			else:
				status_text = _('Feeds status: Unexpected')
			self['feedStatusMSG'].setText(status_text)
			self['tl_off'].hide()
			self['tl_red'].hide()
			self['tl_yellow'].hide()
			self['tl_green'].hide()
			if self.var in ("unstable", "alien", "developer"):
				self['tl_red'].show()
			elif self.var == 'updating':
				self['tl_yellow'].show()
			elif self.var == 'stable':
				self['tl_green'].show()
			else:
				self['tl_off'].show()

	def cancelClick(self, dummy=False):
		self.close()


class UpdatePlugin(Screen, ProtectedScreen):
	def __init__(self, session, parent=None):
		Screen.__init__(self, session, parent=parent)
		ProtectedScreen.__init__(self)
		self.setTitle(_("Software update"))

		self["actions"] = ActionMap(["WizardActions"],
		{
			"ok": self.exit,
			"back": self.exit
		}, -1)
		self['actions'].csel = self
		self["actions"].setEnabled(False)

		self.sliderPackages = {"dreambox-dvb-modules": 1, "enigma2": 2, "tuxbox-image-info": 3}
		self.slider = Slider(0, 4)
		self["slider"] = self.slider
		self.activityslider = Slider(0, 100)
		self["activityslider"] = self.activityslider
		self.status = StaticText(_("Please wait..."))
		self["status"] = self.status
		self.package = StaticText(_("Package list update"))
		self["package"] = self.package
		self.oktext = _("Press OK on your remote control to continue.")

		self['tl_off'] = Pixmap()
		self['tl_red'] = Pixmap()
		self['tl_yellow'] = Pixmap()
		self['tl_green'] = Pixmap()
		self['tl_red'].hide()
		self['tl_yellow'].hide()
		self['tl_green'].hide()
		self['tl_off'].hide()
		self['feedStatusMSG'] = Label()

		self.channellist_only = 0
		self.channellist_name = ''
		self.SettingsBackupDone = False
		self.backupFailureAccepted = False
		self.ImageBackupDone = False
		self.autobackuprunning = False
		self.updating = False

		self.packages = 0
		self.error = 0
		self.processed_packages = []
		self.total_packages = None
		if not self.isProtected():
			self.onFirstExecBegin.append(self.checkNetworkState)

		self.options = {
			"changes": (_("View repository history"), "changes", _("View the history of the principal repositories. These show up to the minute changes but may not reflect the exact state of any new build.")),
			"cold": (_("Upgrade and reboot system"), "cold", _("Download and install any packages that have been updated since the last software update was performed.")),
			"backup": (_("Perform a settings backup"), "backup", _("Making a settings backup is advised before doing a software update and can be used later should a full reflash be required.")),
			"imagebackup": (_("Perform a full image backup"), "imagebackup", _("Make a full image backup if you want save an exact copy of your current image and its configuration.")),
			"channels": (_("Update channel list only"), "channels", _("Update to the newest version of any channel list package previously downloaded from the feeds. No other changes will be made.")),
			"showlist": (_("Show packages to be updated"), "showlist", _("View the list of packages which have newer versions and are marked for updating.")),
			"cancel": (_("Cancel"), ""),
		}

	def checkNetworkState(self):
		self.trafficLight = feedsstatuscheck.getFeedsBool()
		if self.trafficLight in feedsstatuscheck.feed_status_msgs:
			status_text = feedsstatuscheck.feed_status_msgs[self.trafficLight]
		else:
			status_text = _('Feeds status: Unexpected')
		if self.trafficLight:
			self['feedStatusMSG'].setText(status_text)
		if self.trafficLight == 'stable':
			self['tl_green'].show()
		elif self.trafficLight in ("unstable", "alien", "developer"):
			self['tl_red'].show()
		elif self.trafficLight == 'updating':
			self['tl_yellow'].show()
		else:
			self['tl_off'].show()
		if (SystemInfo["imagetype"] != 'release' and self.trafficLight not in ("unknown", "alien", "developer")) or (SystemInfo["imagetype"] == 'release' and self.trafficLight not in ("stable", "unstable", "alien", "developer")):
			self.session.openWithCallback(self.close, MessageBox, feedsstatuscheck.getFeedsErrorMessage(), type=MessageBox.TYPE_INFO, timeout=30, close_on_any_key=True)
			return
		else:
			if SystemInfo["imagetype"] != 'release' or (config.softwareupdate.updateisunstable.value == 1 and config.softwareupdate.updatebeta.value) or config.softwareupdate.updateisunstable.value == 0:
				if kernelMismatch():
					self.session.openWithCallback(self.close, MessageBox, _("The Linux kernel has changed, an update is not permitted. \nInstall latest image using USB stick or Image Manager."), type=MessageBox.TYPE_INFO, timeout=30, close_on_any_key=True)
					return
				message = statusMessage()
				if message:
					message += "\nDo you want to continue?"
					self.session.openWithCallback(self.statusMessageCallback, MessageBox, message, type=MessageBox.TYPE_YESNO, default=False)
				else:
					self.startCheck()
			else:
				self.session.openWithCallback(self.close, MessageBox, _("Sorry the feeds seem to be in an unstable state, if you wish to use them please enable 'Allow unstable (experimental) updates' in \"Software update settings\"."), type=MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)

	def statusMessageCallback(self, answer):
		if answer:
			self.startCheck()
		else:
			self.close()

	def startCheck(self):
		self.updating = True
		self.activity = 0
		self.activityTimer = eTimer()
		self.activityTimer.callback.append(self.doActivityTimer)

		self.ipkg = IpkgComponent()
		self.ipkg.addCallback(self.ipkgCallback)

		self.activityTimer.start(100, False)
		self.ipkg.startCmd(IpkgComponent.CMD_UPDATE)

# We've just manually checked for an update, so note this time as the last
# check time, then update the next autocheck time too.
#
		from time import time
		config.softwareupdate.updatelastcheck.setValue(int(time()))
		config.softwareupdate.updatelastcheck.save()
		from Components.OnlineUpdateCheck import onlineupdatecheckpoller
		onlineupdatecheckpoller.start()

	def isProtected(self):
		return config.ParentalControl.setuppinactive.value and config.ParentalControl.servicepin[0].value and\
			(not config.ParentalControl.config_sections.main_menu.value and not config.ParentalControl.config_sections.configuration.value or hasattr(self.session, 'infobar') and self.session.infobar is None) and\
			config.ParentalControl.config_sections.software_update.value

	def pinEntered(self, result):
		if result is None:
			self.closeProtectedScreen()
		elif not result:
			self.session.openWithCallback(self.closeProtectedScreen, MessageBox, _("The pin code you entered is wrong."), MessageBox.TYPE_ERROR, timeout=3)
		else:
			self.checkNetworkState()

	def doActivityTimer(self):
		self.activity += 1
		if self.activity == 100:
			self.activity = 0
		self.activityslider.setValue(self.activity)

	def showUpdateCompletedMessage(self):
		self.setEndMessage(ngettext("Update completed, %d package was installed.", "Update completed, %d packages were installed.", self.packages) % self.packages)

	def ipkgCallback(self, event, param):
		if not self.ipkg:
			return
		if event == IpkgComponent.EVENT_DOWNLOAD:
			self.status.setText(_("Downloading"))
		elif event == IpkgComponent.EVENT_UPGRADE:
			if param in self.sliderPackages:
				self.slider.setValue(self.sliderPackages[param])
			self.package.setText(param)
			self.status.setText(_("Upgrading") + ": %s/%s" % (self.packages, self.total_packages))
			if param not in self.processed_packages:
				self.processed_packages.append(param)
				self.packages += 1
		elif event == IpkgComponent.EVENT_INSTALL:
			self.package.setText(param)
			self.status.setText(_("Installing"))
			if param not in self.processed_packages:
				self.processed_packages.append(param)
				self.packages += 1
		elif event == IpkgComponent.EVENT_REMOVE:
			self.package.setText(param)
			self.status.setText(_("Removing"))
			if param not in self.processed_packages:
				self.processed_packages.append(param)
				self.packages += 1
		elif event == IpkgComponent.EVENT_CONFIGURING:
			self.package.setText(param)
			self.status.setText(_("Configuring"))
		elif event == IpkgComponent.EVENT_MODIFIED:
			if config.plugins.softwaremanager.overwriteConfigFiles.value in ("N", "Y"):
				self.ipkg.write(True and config.plugins.softwaremanager.overwriteConfigFiles.value)
			else:
				self["actions"].setEnabled(True)
				self.session.openWithCallback(
					self.modificationCallback,
					MessageBox,
					_("A configuration file (%s) has been modified since it was installed.\nDo you want to keep your modifications?") % param
				)
		elif event == IpkgComponent.EVENT_ERROR:
			self.error += 1
			self.updating = False
		elif event == IpkgComponent.EVENT_DONE:
			if self.updating:
				self.updating = False
				self.ipkg.startCmd(IpkgComponent.CMD_UPGRADE_LIST)
			elif self.ipkg.currentCommand == IpkgComponent.CMD_UPGRADE_LIST:
				self.total_packages = None
				if (SystemInfo["imagetype"] != 'release' or (config.softwareupdate.updateisunstable.value == 1 and config.softwareupdate.updatebeta.value)) or config.softwareupdate.updateisunstable.value == 0:
					self.total_packages = len(self.ipkg.getFetchedList())
					packagesMsg = "\n(" + (ngettext("%s updated package available", "%s updated packages available", self.total_packages) % self.total_packages) + ")"
					if SystemInfo["imagetype"] != 'release' or (config.softwareupdate.updateisunstable.value == 1 and config.softwareupdate.updatebeta.value):
						message = _("The current update may be unstable.") + "\n" + _("Are you sure you want to update your %s %s?") % (DISPLAYBRAND, MACHINENAME) + packagesMsg
					elif config.softwareupdate.updateisunstable.value == 0:
						message = _("Do you want to update your %s %s?") % (DISPLAYBRAND, MACHINENAME) + packagesMsg
				if self.total_packages:
					if self.total_packages > 150:
						message += " " + _("Reflash recommended!")
					if not config.softwareupdate.autosettingsbackup.value and hasattr(config, "backupmanager") and config.backupmanager.backuplocation.value:
						message += "\n" + _("Making a settings backup before updating is highly recommended.")
					global ocram
					ocram = ''
					for package_tmp in self.ipkg.getFetchedList():
						if package_tmp[0].startswith('enigma2-plugin-picons-snp'):
							ocram = ocram + '[ocram-picons] ' + package_tmp[0].split('enigma2-plugin-picons-snp-')[1].replace('.', ' ') + ' updated ' + package_tmp[2].replace('--', ' ') + '\n'
						elif package_tmp[0].startswith('enigma2-plugin-picons-srp'):
							ocram = ocram + '[ocram-picons] ' + package_tmp[0].split('enigma2-plugin-picons-srp-')[1].replace('.', ' ') + ' updated ' + package_tmp[2].replace('--', ' ') + '\n'
					config.softwareupdate.updatefound.setValue(True)
					choices = [self.options["showlist"], self.options["cold"]]
					if not config.softwareupdate.autosettingsbackup.value and hasattr(config, "backupmanager") and config.backupmanager.backuplocation.value:
						choices.append(self.options["backup"])
					if not config.softwareupdate.autoimagebackup.value and hasattr(config, "imagemanager") and config.imagemanager.backuplocation.value:
						choices.append(self.options["imagebackup"])
					choices.append(self.options["channels"])
					choices.append(self.options["changes"])
					choices.append(self.options["cancel"])
					self["actions"].setEnabled(True)
					upgrademessage = self.session.openWithCallback(self.startActualUpgrade, UpdateChoices, text=message, list=choices, skin_name="SoftwareUpdateChoices", var=self.trafficLight)
					upgrademessage.setTitle(self.getTitle())
				else:
					message = _("No updates found, Press OK to exit this screen.")
					choices = [(_("Nothing to upgrade"), "")]
					config.softwareupdate.updatefound.setValue(False)
					self["actions"].setEnabled(True)
					upgrademessage = self.session.openWithCallback(self.startActualUpgrade, UpdateChoices, text=message, list=choices, skin_name="SoftwareUpdateChoices", var=self.trafficLight)
					upgrademessage.setTitle(self.getTitle())
			elif self.channellist_only > 0:
				if self.channellist_only == 1:
					self.setEndMessage(_("Could not find installed channel list."))
				elif self.channellist_only == 2:
					self.slider.setValue(2)
					self.ipkg.startCmd(IpkgComponent.CMD_REMOVE, {'package': self.channellist_name})
					self.channellist_only += 1
				elif self.channellist_only == 3:
					self.slider.setValue(3)
					self.ipkg.startCmd(IpkgComponent.CMD_INSTALL, {'package': self.channellist_name})
					self.channellist_only += 1
				elif self.channellist_only == 4:
					self.showUpdateCompletedMessage()
					eDVBDB.getInstance().reloadBouquets()
					eDVBDB.getInstance().reloadServicelist()
			elif self.error == 0:
				self.showUpdateCompletedMessage()
			else:
				self.activityTimer.stop()
				self.activityslider.setValue(0)
				error = _("Your receiver might be unusable now. Please consult the manual for further assistance before rebooting your %s %s.") % (DISPLAYBRAND, MACHINENAME)
				if self.packages == 0:
					if self.error != 0:
						error = _("Problem retrieving update list.\nIf this issue persists please check/report on forum")
					else:
						error = _("A background update check is in progress,\nplease wait a few minutes and try again.")
				if self.updating:
					error = _("Update failed. Your %s %s does not have a working internet connection.") % (DISPLAYBRAND, MACHINENAME)
				self.status.setText(_("Error") + " - " + error)
				self["actions"].setEnabled(True)
		elif event == IpkgComponent.EVENT_LISTITEM:
			if 'enigma2-plugin-settings-' in param[0] and self.channellist_only > 0:
				self.channellist_name = param[0]
				self.channellist_only = 2
		# print( event, "-", param)
		pass

	def setEndMessage(self, txt):
		self.slider.setValue(4)
		self.activityTimer.stop()
		self.activityslider.setValue(0)
		self.package.setText(txt)
		self.status.setText(self.oktext)

	def startActualUpgrade(self, answer):
		if not answer or not answer[1]:
			self.close()
			return

		if answer[1] == "menu":
			packagesMsg = "\n(%s " % self.total_packages + _("Packages") + ")"
			if config.softwareupdate.updateisunstable.value == 1:
				message = _("The current update may be unstable.") + "\n" + _("Are you sure you want to update your %s %s?") % (DISPLAYBRAND, MACHINENAME) + packagesMsg
			elif config.softwareupdate.updateisunstable.value == 0:
				message = _("Do you want to update your %s %s?") % (DISPLAYBRAND, MACHINENAME) + packagesMsg
			choices = [self.options["showlist"], self.options["cold"]]
			if not self.SettingsBackupDone and not config.softwareupdate.autosettingsbackup.value and hasattr(config, "backupmanager") and config.backupmanager.backuplocation.value:
				choices.append(self.options["backup"])
				message += "\n" + _("Making a settings backup before updating is highly recommended.")
			if not self.ImageBackupDone and not config.softwareupdate.autoimagebackup.value and hasattr(config, "imagemanager") and config.imagemanager.backuplocation.value:
				choices.append(self.options["imagebackup"])
			choices.append(self.options["channels"])
			choices.append(self.options["changes"])
			choices.append(self.options["cancel"])
			self["actions"].setEnabled(True)
			upgrademessage = self.session.openWithCallback(self.startActualUpgrade, UpdateChoices, text=message, list=choices, skin_name="SoftwareUpdateChoices", var=self.trafficLight)
			upgrademessage.setTitle(self.getTitle())
		elif answer[1] == "showlist":
			text = "\n".join([x[0] for x in sorted(self.ipkg.getFetchedList(), key=lambda d: d[0])])
			self.session.openWithCallback(boundFunction(self.ipkgCallback, IpkgComponent.EVENT_DONE, None), TextBox, text, _("Packages to update"), True)
		elif answer[1] == "changes":
			self.session.openWithCallback(self.startActualUpgrade, SoftwareUpdateChanges)
		elif answer[1] == "backup":
			self.doSettingsBackup()
		elif answer[1] == "imagebackup":
			self.doImageBackup()
		elif answer[1] == "channels":
			self.channellist_only = 1
			self.slider.setValue(1)
			self.ipkg.startCmd(IpkgComponent.CMD_LIST, args={'installed_only': True})
		elif answer[1] == "cold":
			if (config.softwareupdate.autosettingsbackup.value and hasattr(config, "backupmanager") and config.backupmanager.backuplocation.value) or (config.softwareupdate.autoimagebackup.value and hasattr(config, "imagemanager") and config.imagemanager.backuplocation.value):
				self.doAutoBackup()
			else:
				self.session.open(TryQuitMainloop, retvalue=QUIT_UPGRADE_PROGRAM)
				self.close()

	def modificationCallback(self, res):
		self.ipkg.write(res and "N" or "Y")

	def doSettingsBackup(self):
		from Plugins.SystemPlugins.ViX.BackupManager import BackupFiles
		self.BackupFiles = BackupFiles(self.session, backuptype=BackupFiles.TYPE_SOFTWAREUPDATE)
		Components.Task.job_manager.AddJob(self.BackupFiles.createBackupJob())
		Components.Task.job_manager.in_background = False
		for job in Components.Task.job_manager.getPendingJobs():
			if job.name == _('Backup manager'):
				break
		self.showJobView(job)

	def doImageBackup(self):
		backup = None  # noqa: F841
		from Plugins.SystemPlugins.ViX.ImageManager import ImageBackup
		self.ImageBackup = ImageBackup(self.session, True)
		Components.Task.job_manager.AddJob(self.ImageBackup.createBackupJob())
		Components.Task.job_manager.in_background = False
		for job in Components.Task.job_manager.getPendingJobs():
			if job.name == _('Image manager'):
				break
		self.showJobView(job)

	def doAutoBackup(self, val=False):
		self.autobackuprunning = True
		if config.softwareupdate.autosettingsbackup.value and hasattr(config, "backupmanager") and config.backupmanager.backuplocation.value and not self.SettingsBackupDone:
			self.doSettingsBackup()
		elif config.softwareupdate.autoimagebackup.value and hasattr(config, "imagemanager") and config.imagemanager.backuplocation.value and not self.ImageBackupDone:
			self.doImageBackup()
		else:
			config.softwareupdate.updatefound.value = False  # switch off software-update-available icon
			config.softwareupdate.updatefound.save()
			configfile.save()
			self.session.open(TryQuitMainloop, retvalue=QUIT_UPGRADE_PROGRAM)
			self.close()

	def showJobView(self, job):
		if job.name == _('Image manager'):
			self.ImageBackupDone = True
		elif job.name == _('Backup manager'):
			self.SettingsBackupDone = True
		from Screens.TaskView import JobView
		Components.Task.job_manager.in_background = False
		if not self.autobackuprunning:
			self.session.openWithCallback(self.manualBackupDone, JobView, job, cancelable=False, backgroundable=False, afterEventChangeable=False, afterEvent="close")
		else:
			self.session.openWithCallback(self.autoBackupDone, JobView, job, cancelable=False, backgroundable=False, afterEventChangeable=False, afterEvent="close")

	def manualBackupDone(self, *args):
		if self.SettingsBackupDone and not self.BackupFiles.backupSucceeded:
			self.SettingsBackupDone = False  # offer the settings backup again
		self.startActualUpgrade(("menu", "menu"))

	def autoBackupDone(self, *args):
		if self.SettingsBackupDone and not self.BackupFiles.backupSucceeded and not self.backupFailureAccepted:
			self.session.openWithCallback(self.settingsBackupFailedAnswer, MessageBox, _("The settings backup failed. Do you want to continue anyway?"), MessageBox.TYPE_YESNO, default=False)
		else:
			self.doAutoBackup()

	def settingsBackupFailedAnswer(self, answer):
		if answer:
			self.backupFailureAccepted = True  # do not ask again after the image backup
			self.doAutoBackup()
		else:
			self.autobackuprunning = False
			self.SettingsBackupDone = False  # try the backup again if the update is chosen again
			self.startActualUpgrade(("menu", "menu"))

	def exit(self):
		if not self.ipkg.isRunning():
			if self.packages != 0 and self.error == 0 and self.channellist_only == 0:
				self.session.openWithCallback(self.exitAnswer, MessageBox, _("Upgrade finished.") + " " + _("Do you want to reboot your %s %s") % (DISPLAYBRAND, MACHINENAME))
			else:
				self.close()
		else:
			if not self.updating:
				self.close()

	def exitAnswer(self, result):
		if result is not None and result:
			self.session.open(TryQuitMainloop, retvalue=QUIT_REBOOT)
		self.close()
