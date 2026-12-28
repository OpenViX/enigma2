import errno
import subprocess
from os import mkdir, path, rename, statvfs, system
import re

from enigma import getDeviceDB, eTimer

from Components.ActionMap import ActionMap
from Components.Label import Label
from Components.ConfigList import ConfigListScreen
from Components.config import getConfigListEntry, ConfigSelection, NoSave
from Components.Console import Console
from Components.Sources.List import List
from Components.SystemInfo import SystemInfo, DISPLAYBRAND, MACHINEBUILD, MACHINENAME, UBIMB
from Screens.MessageBox import MessageBox
from Screens.Screen import Screen
from Screens.Standby import QUIT_REBOOT, TryQuitMainloop
from Tools.LoadPixmap import LoadPixmap
from Tools.Directories import SCOPE_CURRENT_SKIN, resolveFilename

blacklistedDisks = [
	1,  	# RAM disk (/dev/ram0=0, /dev/initrd=250 [250=Initial RAM disk for old systems, new systems use 0])
	7,  	# Loopback devices (/dev/loop0=0)
	31,  	# ROM/flash memory card (/dev/rom0=0, /dev/rrom0=8, /dev/flash0=16, /dev/rflash0=24 [r=Read Only])
	240,  	# ROM/flash memory card (/dev/rom0=0, /dev/rrom0=8, /dev/flash0=16, /dev/rflash0=24 [r=Read Only])
	253,  	# LOCAL/EXPERIMENTAL USE
	254,  	# LOCAL/EXPERIMENTAL USE
	259  	# MMC block devices (/dev/mmcblk0=0, /dev/mmcblk0p1=1, /dev/mmcblk1=8)
]

hddConsole = Console()  # not owned by the panel, so "Use as HDD" is not killed when the panel closes


def readFile(filename):
	try:
		with open(filename, "r") as fd:
			data = fd.read().strip()
	except (IOError, OSError) as err:
		if err.errno != errno.ENOENT:  # No such file or directory.
			print("[MountManager] Error: Failed to read file! ", err)
		data = None
	return data


def getDiskName(partition):  # sda1 -> sda, mmcblk0p3 -> mmcblk0
	if partition.startswith("mmcblk"):
		return re.sub(r"p\d+$", "", partition)
	return re.sub(r"\d+$", "", partition)


def unescapeMount(mountpoint):  # /proc/mounts escapes spaces etc. as \040
	return re.sub(r"\\([0-7]{3})", lambda m: chr(int(m.group(1), 8)), mountpoint)


def getProcPartitions(partitionList, panel):
	partitions = []
	with open("/proc/partitions", "r") as fd:
		for line in fd.readlines():
			line = line.strip()
			if line == "":  # Skip empty lines.
				continue
			(devmajor, devminor, blocks, device) = line.split()
			if devmajor == "major":  # Skip label line.
				continue
			# print("[MountManager] device='%s', devmajor='%s', devminor='%s'." % (device, devmajor, devminor))
			devMajor = int(devmajor)
			if devMajor in blacklistedDisks:  # Ignore all blacklisted devices.
				continue
			if devMajor == 179 and MACHINEBUILD in ("dm900", "dm920"):
				print("[MountManager]2 device='%s', devmajor='%s', devminor='%s'." % (device, devmajor, devminor))
				if device not in ("mmcblk0p3", "mmcblk1p1"):
					continue
			else:
				if devMajor == 179:
					if not SystemInfo["HasSDnomount"]:  # Only interested in h9/i55/h9combo(+dups) mmc partitions.  h9combo(+dups) uses mmcblk1p[0-3].
						continue
					if SystemInfo["HasH9SD"]:
						if not re.search("mmcblk0p1", device):  # h9/i55 only mmcblk0p1 mmc partition
							continue
						if SystemInfo["HasMMC"]:  # With h9/i55 reject mmcblk0p1 mmc partition if root device.
							continue
					if SystemInfo["HasSDnomount"][0] and not re.search("mmcblk1p[0-3]", device):  # h9combo(+dups) uses mmcblk1p[0-3] include
						continue
				if devMajor == 8:
					if not re.search("sd[a-z][1-9]", device):  # If storage use partitions only.
						continue
					if SystemInfo["HasHiSi"] and path.exists("/dev/sda4") and re.search("sd[a][1-4]", device):  # Sf8008 using SDcard for slots ---> exclude
						continue
			if device in partitions:  # If device is already in partition list ignore it.
				continue
			if UBIMB and SystemInfo["canMultiBoot"] and getDiskName(SystemInfo["BootDevice"]) == getDiskName(device):  # don't show the boot device
				partitions.append(device)
				continue
			buildPartitionInfo(device, partitionList, panel)
			partitions.append(device)


def buildPartitionInfo(partition, partitionList, panel):
	device = getDiskName(partition)
	physicalDevice = path.realpath(path.join("/sys/block", device, "device"))

	# print("[MountManager] MachineBuild: %s" % getMachineBuild())
	# print("[MountManager] partition: %s" % partition)
	# print("[MountManager] device: %s" % device)
	# print("[MountManager] physicalDevice: %s" % physicalDevice)

	portDescription = ""
	for physdevprefix, pdescription in list(getDeviceDB().items()):
		if physicalDevice.replace("/sys", "").startswith(physdevprefix):
			portDescription = _(pdescription)

	description = readFile(path.join(physicalDevice, "model"))
	if description is None:
		description = readFile(path.join(physicalDevice, "name"))
	if description is None:
		description = _("Device %s") % partition
	description = portDescription + " " + str(description).replace("\n", "")

	hotplugBuses = ("usb", "mmc", "ata")
	busTranslate = ("usb", "sd", "hdd")
	count = -1
	for bus in hotplugBuses:
		count += 1
		if "/%s" % bus in physicalDevice:
			break
	# print("[MountManager1]bus: %s count : %s" % (bus, count))
	pngType = busTranslate[count] if partition != "mmcblk0p3" else "mmc"
	name = ""
	if not portDescription:
		name = "%s: " % pngType.upper()
	name += description

	if path.exists(resolveFilename(SCOPE_CURRENT_SKIN, "vixcore/dev_%s.png" % pngType)):
		mypixmap = resolveFilename(SCOPE_CURRENT_SKIN, "vixcore/dev_%s.png" % pngType)
	else:
		mypixmap = "/usr/lib/enigma2/python/Plugins/SystemPlugins/ViX/images/dev_%s.png" % pngType

	mediamount = _("None")
	_format = _("unavailable")
	rw = _("None")

	with open("/proc/mounts", "r") as f:
		for line in f.readlines():
			parts = line.strip().split()
			if parts[:1] == ["/dev/" + partition]:
				if MACHINEBUILD in ("dm900", "dm920") and partition == "mmcblk0p3" and parts[1] == "/":
					continue
				mediamount = parts[1]		# media mount e.g. /media/xxxxx
				_format = parts[2]		# _format e.g. ext4
# Also, map any fuseblk fstype to the real file-system behind it...
# Use blkid to get the info we need....
#
				if _format == 'fuseblk':
					res = subprocess.run(['blkid', '-sTYPE', '-ovalue', parts[0]], capture_output=True)
					if res.returncode == 0:
						_format = res.stdout.decode().strip()
				rw = parts[3]			# read/write
				break
	if mediamount == "/" and SystemInfo["HasKexecMultiboot"]:
		return
	if mediamount == _("None"):
		description = _("Size: ") + _("unavailable")
	else:
		try:
			stat = statvfs(unescapeMount(mediamount))
			size = (stat.f_blocks * stat.f_bsize) / (1000 * 1000)  # get size in MB
		except OSError as err:  # e.g. a dead network or pulled USB mount
			print("[MountManager] Error: statvfs('%s') failed! %s" % (mediamount, err))
			size = 0
		if size < 1:
			description = _("Size: unavailable")
		elif size < 1000:
			description = _("Size: %sMB") % str(int(size))
		elif size < 1000 * 1000:
			description = _("Size: %sGB") % format(size / 1000, '.2f')
		else:
			description = _("Size: %sTB") % format(size / (1000 * 1000), '.2f')

	if panel:  # VIXDevicesPanel, else DeviceMountSetup
		if rw.startswith("rw"):
			rw = " R/W"
		elif rw.startswith("ro"):
			rw = " R/O"
		else:
			rw = ""
		description += "\t" + _("Mount: ") + mediamount + "\n" + _("Device: ") + "/dev/" + partition + "\t" + _("Type: ") + _format + rw
		png = LoadPixmap(mypixmap)
		partitionInfo = (name, description, png, partition, mediamount)
	else:
		Gmedia = [
			("/media/" + partition, "/media/" + partition),
			("/media/hdd", "/media/hdd"),
			("/media/hdd2", "/media/hdd2"),
			("/media/hdd3", "/media/hdd3"),
			("/media/usb", "/media/usb"),
			("/media/usb2", "/media/usb2"),
			("/media/usb3", "/media/usb3"),
			("/media/sdcard", "/media/sdcard")
		]
		if MACHINEBUILD in ("dm900", "dm920"):
			Gmedia.append(("/media/data", "/media/data"))
			Gmedia.append(("/media/mmc", "/media/mmc"))
		if mediamount.startswith("/") and (mediamount, mediamount) not in Gmedia:
			Gmedia.append((mediamount, mediamount))
		elif mediamount == _("None"):  # not mounted: shown as None, so it only counts as changed when a mount point is chosen
			Gmedia.insert(0, (mediamount, mediamount))
		item = NoSave(ConfigSelection(default="/media/%s" % partition, choices=Gmedia))
		item.value = mediamount.strip()
		text = name + " " + description + " /dev/" + partition
		partitionInfo = getConfigListEntry(text, item, partition, mediamount)
	partitionList.append(partitionInfo)


class VIXDevicesPanel(Screen):
	skin = ["""
	<screen position="center,center" size="%d,%d">
		<widget source="list" render="Listbox" position="%d,%d" size="%d,%d" scrollbarMode="showOnDemand">
			<convert type="TemplatedMultiContent">
				{
				"template":
					[
					MultiContentEntryText(pos = (%d, %d), size = (%d, %d), font = 0, flags = RT_HALIGN_LEFT | RT_VALIGN_CENTER, text = 0),
					MultiContentEntryText(pos = (%d, %d), size = (%d, %d), font = 1, flags = RT_HALIGN_LEFT | RT_VALIGN_TOP, text = 1),
					MultiContentEntryPixmapAlphaBlend(pos = (%d, %d), size = (%d, %d), flags = BT_SCALE, png = 2),
					],
				"fonts": [gFont("Regular",%d), gFont("Regular",%d)],
				"itemHeight": %d
				}
			</convert>
		</widget>
		<widget name="lab1" position="%d,%d" size="%d,%d" font="Regular;%d" halign="center" transparent="1" valign="center" zPosition="+1" />
		<panel name="__DynamicColorButtonTemplate__"/>
	</screen>""",
		560, 495,  # screen
		10, 50, 540, 400,  # Listbox
		100, 0, 520, 30,
		120, 30, 500, 50,
		10, 0, 80, 80,
		24, 20,  # fonts
		80,
		10, 10, 540, 425, 25,
			]  # noqa: E124

	def __init__(self, session):
		Screen.__init__(self, session)
		self.setTitle(_("Mount manager"))
		self["key_red"] = Label("")
		self["key_green"] = Label(_("Setup mounts"))
		self["key_yellow"] = Label("")
		self["key_blue"] = Label("")
		self["lab1"] = Label(_("Please wait while scanning for devices..."))
		self.partitionList = []
		self["list"] = List(self.partitionList)
		self["list"].onSelectionChanged.append(self.selectionChanged)
		self["actions"] = ActionMap(["WizardActions", "ColorActions", "MenuActions"], {
			"back": self.close,
			"green": self.setupMounts,
			"red": self.saveMounts,
			"yellow": self.unmount,
			"blue": self.mount,
			"menu": self.close
		})
		self.activityTimer = eTimer()
		self.activityTimer.timeout.get().append(self.findPartitions)
		self.onClose.append(self.panelClosed)
		self.setTimer()

	def panelClosed(self):  # let a running "Use as HDD" finish, but do not report back to the closed panel
		for item in hddConsole.appContainers.values():
			item.callback = None

	def selectionChanged(self):
		sel = self["list"].getCurrent()  # partitionInfo = (name, description, png, partition, mediamount)
		if not sel:
			for key in ("key_red", "key_yellow", "key_blue"):
				self[key].setText("")
			return
		self["key_red"].setText(_("Use as HDD") if sel[4] not in ("/media/hdd", "/") else "")
		self["key_yellow"].setText(_("Un-mount") if sel[4].startswith("/") and sel[4] != "/" else "")
		self["key_blue"].setText("" if sel[4].startswith("/") else _("Mount"))

	def setTimer(self, result=None, retval=None, extra_args=None):
		self["lab1"].show()
		self.activityTimer.start(10)

	def findPartitions(self):
		self.activityTimer.stop()
		self.partitionList = []
		getProcPartitions(self.partitionList, True)
		self["list"].list = self.partitionList
		self["lab1"].hide()
		self.selectionChanged()  # the selection may not move when the list is replaced

	def setupMounts(self):
		self.session.openWithCallback(self.setTimer, DeviceMountSetup)  # print("[MountManager][setupMounts")

	def unmount(self):
		sel = self["list"].getCurrent()
		# print("[MountManager][unmount] sel1=%s sel2=%s" % (sel[0], sel[1]))
		if sel and sel[4].startswith("/") and sel[4] != "/":
			mountp = sel[4]
			device = "/dev/" + sel[3]
			exitStatus = subprocess.run(["umount", unescapeMount(mountp)]).returncode
			if exitStatus == 0:
				self.session.open(MessageBox, _("Partition: %s  Mount: %s unmounted successfully; if all partitions now unmounted you can remove device.") % (device, unescapeMount(mountp)), MessageBox.TYPE_INFO)
				self.setTimer()
			else:
				self.session.open(MessageBox, _("Cannot unmount partition '%s'.  Make sure this partition is not in use.  (SWAP, record/timeshift, etc.)") % unescapeMount(mountp), MessageBox.TYPE_INFO)

	def mount(self):
		sel = self["list"].getCurrent()
		# print("[MountManager][mount] sel1=%s sel2=%s" % (sel[0], sel[1]))
		if sel and not sel[4].startswith("/"):
			device = "/dev/" + sel[3]
			exitStatus = system("mount %s" % device)
			if exitStatus != 0:
				self.session.open(MessageBox, _("Mount failed for '%s', error code = '%s'.") % (device, exitStatus >> 8), MessageBox.TYPE_INFO, timeout=10)
			self.setTimer()

	def saveMounts(self):
		sel = self["list"].getCurrent()
		# print("[MountManager][saveMounts] selection=%s" % sel)
		if sel and sel[4] != "/":
			device = "/dev/" + sel[3]
			if sel[4] != "/media/hdd":
				hddConsole.ePopen("/sbin/blkid | grep '^%s:'" % device, self.addFstab, [device])
			else:
				self.session.open(MessageBox, _("This device is already mounted as HDD."), MessageBox.TYPE_INFO, timeout=10, close_on_any_key=True)

	def addFstab(self, result=None, retval=None, extra_args=None):
		# print("[MountManager] RESULT:", result)
		if result:
			self.device = extra_args[0]
			uuid = re.search(r'\bUUID="([^"]+)"', result)
			if not uuid:
				self.session.open(MessageBox, _("Cannot read the UUID of '%s'.") % self.device, MessageBox.TYPE_ERROR, timeout=10)
				return
			if re.search(r'\bTYPE="swap"', result):
				self.session.open(MessageBox, _("'%s' is a swap partition and cannot be used as HDD.") % self.device, MessageBox.TYPE_ERROR, timeout=10)
				return
			self.device_uuid = "UUID=" + uuid.group(1)
			# print("[MountManager1][addFstab1]: device = %s, mountp=%s, UUID=%s" %(self.device, self.mountp, self.device_uuid))
			if not path.exists("/media/hdd"):
				mkdir("/media/hdd", 0o755)
			open("/etc/fstab.tmp", "w").writelines([x for x in open("/etc/fstab").readlines() if x.split()[1:2] != ["/media/hdd"]])
			rename("/etc/fstab.tmp", "/etc/fstab")
			open("/etc/fstab.tmp", "w").writelines([x for x in open("/etc/fstab").readlines() if x.split()[:1] != [self.device]])
			rename("/etc/fstab.tmp", "/etc/fstab")
			open("/etc/fstab.tmp", "w").writelines([x for x in open("/etc/fstab").readlines() if x.split()[:1] != [self.device_uuid]])
			rename("/etc/fstab.tmp", "/etc/fstab")
			with open("/etc/fstab", "a") as fd:
				line = self.device_uuid + "\t/media/hdd\tauto\tdefaults\t0 0\n"
				fd.write(line)
			hddConsole.ePopen("umount %s; umount /media/hdd; mount -a" % self.device, self.setTimer)


class DeviceMountSetup(ConfigListScreen, Screen):
	skin = ["""
	<screen position="center,center" size="%d,%d">
		<panel name="__DynamicColorButtonTemplate__"/>
		<widget name="config" position="%d,%d" size="%d,%d" itemHeight="%d" font="Regular;%d" scrollbarMode="showOnDemand"/>
		<widget name="lab1" position="%d,%d" size="%d,%d" font="Regular;%d" halign="center" valign="center" backgroundColor="#9f1313"/>
	</screen>""",
		560, 450,  # screen
		0, 50, 560, 275, 26, 20,  # config
		0, 365, 560, 20, 18,
			]  # noqa: E124

	def __init__(self, session):
		Screen.__init__(self, session)
		self.partitionList = []
		ConfigListScreen.__init__(self, self.partitionList)
		self.setTitle(_("Choose where to mount your devices to:"))
		self["key_green"] = Label(_("Save"))
		self["key_red"] = Label(_("Cancel"))
		self["lab1"] = Label()
		self["actions"] = ActionMap(["WizardActions", "ColorActions"], {
			"red": self.close,
			"green": self.saveconfMounts,
			"back": self.close
		})
		self.Console = Console()
		self.activityTimer = eTimer()
		self.activityTimer.timeout.get().append(self.findconfPartitions)
		self.setconfTimer()

	def setconfTimer(self, result=None, retval=None, extra_args=None):
		scanning = _("Please wait while scanning your %s %s devices...") % (DISPLAYBRAND, MACHINENAME)
		self["lab1"].setText(scanning)
		self.activityTimer.start(10)

	def findconfPartitions(self):
		self.activityTimer.stop()
		self.partitionList = []
		getProcPartitions(self.partitionList, False)
		self["config"].list = self.partitionList
		self["config"].l.setList(self.partitionList)
		self["lab1"].hide()

	def saveconfMounts(self):
		self.changed = [x for x in self["config"].list if x[1].value != x[3]]  # partitionInfo = getConfigListEntry(text, item, partition, mediamount)
		if not self.changed:
			self.close()
			return
		self.written = False
		self.updateBox = self.session.openWithCallback(self.delay, MessageBox, _("Updating mount locations..."), type=MessageBox.TYPE_INFO, enable_input=False)
		self.updateBox.setTitle(_("Please wait."))
		self.nextMount()

	def nextMount(self):
		if self.changed:
			x = self.changed.pop(0)
			self.Console.ePopen("/sbin/blkid | grep '^/dev/%s:' && opkg list-installed ntfs-3g" % x[2], self.addconfFstab, [x[2], x[1].value])
		else:
			self.updateBox.close()

	def delay(self, *args):
		if not self.written:  # e.g. only swap or unformatted partitions
			self.close()
			return
		message = _("The changes need a system restart to take effect.\nRestart your %s %s now?") % (DISPLAYBRAND, MACHINENAME)
		ybox = self.session.openWithCallback(self.restartBox, MessageBox, message, MessageBox.TYPE_YESNO)
		ybox.setTitle(_("Restart %s %s.") % (DISPLAYBRAND, MACHINENAME))

	def addconfFstab(self, result=None, retval=None, extra_args=None):
		# print("[MountManager] RESULT:", result)
		if result:
			self.device = extra_args[0]
			self.mountp = extra_args[1]
			uuid = re.search(r'\bUUID="([^"]+)"', result)
			type = re.search(r'\bTYPE="([^"]+)"', result)
			if uuid and type and type.group(1) != "swap":
				self.device_uuid = "UUID=" + uuid.group(1)
				self.device_type = type.group(1)
				# print("[MountManager][addFstab2] device_uuid:%s device_type:%s" % (self.device_uuid, self.device_type))
				if self.device_type.startswith("ext"):
					self.device_type = "auto"
				elif self.device_type.startswith("ntfs") and result.find("ntfs-3g") != -1:
					self.device_type = "ntfs-3g"
				elif self.device_type.startswith("ntfs") and result.find("ntfs-3g") == -1:
					self.device_type = "ntfs"
				if not path.exists(unescapeMount(self.mountp)):
					mkdir(unescapeMount(self.mountp), 0o755)
				open("/etc/fstab.tmp", "w").writelines([x for x in open("/etc/fstab").readlines() if x.split()[:1] != ["/dev/" + self.device]])
				rename("/etc/fstab.tmp", "/etc/fstab")
				open("/etc/fstab.tmp", "w").writelines([x for x in open("/etc/fstab").readlines() if x.split()[:1] != [self.device_uuid]])
				rename("/etc/fstab.tmp", "/etc/fstab")
				with open("/etc/fstab", "a") as fd:
					line = self.device_uuid + "\t" + self.mountp + "\t" + self.device_type + "\tdefaults\t0 0\n"
					fd.write(line)
				self.written = True
		self.nextMount()

	def restartBox(self, answer):
		if answer is True:
			self.session.open(TryQuitMainloop, QUIT_REBOOT)
		else:
			self.close()
