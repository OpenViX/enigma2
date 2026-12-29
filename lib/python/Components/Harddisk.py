import errno
from fcntl import ioctl
from glob import glob
from os import listdir, major, mkdir, remove, rmdir, sep as ossep, stat, statvfs, system as ossystem, unlink
from os.path import abspath, dirname, exists, isdir, ismount, join, realpath
from re import sub
from string import ascii_letters, digits
from time import sleep, time

from enigma import getDeviceDB, eTimer
from Components.Console import Console
from Components.SystemInfo import SystemInfo, MACHINEBUILD
from Components.Task import Job, LoggingTask, ConditionTask, ReturncodePostcondition
from Tools.CList import CList
from Tools.Directories import fileReadLines, fileReadLine, fileWriteLines

# Removable if 1 --> With motor
# Internal if 1 --> SATA disk
# Rotational if 0 --> SSD or MMC, 1 --> HDD
# SDMMC if True --> MMC/CF

# List of Linux major device numbers for devices that will not be handled
# by Enigma2.
#
blacklistedDisks = [
	1,  # RAM disk (/dev/ram0=0, /dev/initrd=250 [250=Initial RAM disk for old systems, new systems use 0])
	7,  # Loopback devices (/dev/loop0=0)
	31,  # ROM/flash memory card (/dev/rom0=0, /dev/rrom0=8, /dev/flash0=16, /dev/rflash0=24 [r=Read Only])
	240,  # ROM/flash memory card (/dev/rom0=0, /dev/rrom0=8, /dev/flash0=16, /dev/rflash0=24 [r=Read Only])
	253,  # LOCAL/EXPERIMENTAL USE
	254,  # LOCAL/EXPERIMENTAL USE
	259  # MMC block devices (/dev/mmcblk0=0, /dev/mmcblk0p1=1, /dev/mmcblk1=8)
]

dm9x0Minor = [0, 8]  # dm9x0 devMinor values for mmcblk0p3 (without and with sd card)

# List of Linux major device numbers that represent optical drives.
#
opticalDisks = [
	3,  # First MFM, RLL and IDE hard disk/CD-ROM interface
	11,  # SCSI CD-ROM devices
	15,  # Sony CDU-31A/CDU-33A CD-ROM
	16,  # GoldStar CD-ROM
	17,  # Optics Storage CD-ROM
	18,  # Sanyo CD-ROM
	20,  # Hitachi CD-ROM (under development)
	22,  # Second IDE hard disk/CD-ROM interface
	23,  # Mitsumi proprietary CD-ROM
	24,  # Sony CDU-535 CD-ROM
	25,  # First Matsushita (Panasonic/SoundBlaster) CD-ROM
	26,  # Second Matsushita (Panasonic/SoundBlaster) CD-ROM
	27,  # Third Matsushita (Panasonic/SoundBlaster) CD-ROM
	28,  # Fourth Matsushita (Panasonic/SoundBlaster) CD-ROM
	29,  # Aztech/Orchid/Okano/Wearnes CD-ROM
	30,  # Philips LMS CM-205 CD-ROM
	32,  # Philips LMS CM-206 CD-ROM
	33,  # Third IDE hard disk/CD-ROM interface
	34,  # Fourth IDE hard disk/CD-ROM interface
	46,  # Parallel port ATAPI CD-ROM devices
	56,  # Fifth IDE hard disk/CD-ROM interface
	57,  # Sixth IDE hard disk/CD-ROM interface
	88,  # Seventh IDE hard disk/CD-ROM interface
	89,  # Eighth IDE hard disk/CD-ROM interface
	90,  # Ninth IDE hard disk/CD-ROM interface
	91,  # Tenth IDE hard disk/CD-ROM interface
	113  # IBM iSeries virtual CD-ROM
]


def checkFstabReservesMediaHDD(lines):
	for line in lines:
		line = (line or "").strip()
		if not line or line.startswith("#"):
			continue
		parts = line.split()
		if len(parts) < 3:
			continue
		spec, mnt, fstype = parts[0], parts[1], parts[2].lower()
		if mnt != "/media/hdd":
			continue
		if fstype in ("cifs", "nfs", "nfs4", "sshfs", "fuse.sshfs"):
			return True
		if spec.startswith("//") or (":/" in spec):
			return True
	return False


def readFile(filename):
	try:
		with open(filename, "r") as fd:
			data = fd.read().strip()
	except (IOError, OSError) as err:
		if err.errno != errno.ENOENT:  # No such file or directory.
			print("[Harddisk] Error: Failed to read file! ", err)
		data = None
	return data


def runCommand(command):
	print(f"[Harddisk][runCommand]: '{command}'.")
	exitStatus = ossystem(command)
	exitStatus = exitStatus >> 8
	if exitStatus:
		print(f"[Harddisk][runCommand] '{command}' returned error code {exitStatus}!")
	return exitStatus


def getProcMounts():
	try:
		with open("/proc/mounts", "r") as fd:
			lines = fd.readlines()
	except (IOError, OSError) as err:
		print("[Harddisk][getProcMounts] Error: Failed to open '/proc/mounts':", err)
		return []
	result = [line.strip().split(" ") for line in lines]
	for item in result:
		item[1] = item[1].replace("\\040", " ")  # Spaces are encoded as \040 in mounts.
		# Also, map any fuseblk fstype to the real file-system behind it...
		# Use blkid to get the info we need....
		#
		if item[2] == 'fuseblk':
			import subprocess
			res = subprocess.run(['blkid', '-sTYPE', '-ovalue', item[0]], capture_output=True)
			if res.returncode == 0:
				# print("[Harddisk][getProcMounts] fuseblk", res.stdout)
				item[2] = res.stdout.strip().decode()
	# print("[Harddisk][getProcMounts] ProcMounts", result)
	return result


def getProcMountsNew():
	lines = fileReadLines("/proc/mounts", default=[])
	result = []
	for line in [x for x in lines if x and x.startswith("/dev/")]:
		# Replace encoded space (\040) and newline (\012) characters with actual space and newline
		result.append([s.replace("\\040", " ").replace("\\012", "\n") for s in line.strip(" \n").split(" ")])
	return result


def fstabMountPoint(device):  # the mount point of a device in fstab, also for UUID=, LABEL= etc.
	device = realpath(device)
	for line in fileReadLines("/etc/fstab", default=[]):
		parts = line.split()
		if len(parts) < 2 or parts[0].startswith("#"):
			continue
		spec = parts[0]
		if "=" in spec:  # UUID=, LABEL=, PARTUUID=, PARTLABEL=
			key, value = spec.split("=", 1)
			spec = join("/dev/disk", f"by-{key.lower()}", value)
		if realpath(spec) == device:
			return parts[1].replace("\\040", " ")
	return None


def findMountPoint(path):
	'Example: findMountPoint("/media/hdd/some/file") returns "/media/hdd"'
	path = abspath(path)
	while not ismount(path):
		path = dirname(path)
	return path


def internalHDDNotSleeping():
	if harddiskmanager.HDDCount():
		for hdd in harddiskmanager.HDDList():
			if ("sata" in hdd[1].phys_path or "pci" in hdd[1].phys_path or "ahci" in hdd[1].phys_path) and hdd[1].max_idle_time and not hdd[1].isSleeping():
				return True
	return False


def addInstallTask(job, package):
	task = LoggingTask(job, _("Update packages..."))
	task.setTool("opkg")
	task.args.append("update")
	task = LoggingTask(job, _("Install '%s'") % package)
	task.setTool("opkg")
	task.args.append("install")
	task.args.append(package)


def bytesToHumanReadable(size_bytes, binary=False):
	# input is bytes, convert from KB, MB before use.
	size_units = ("B", "KiB", "MiB", "GiB", "TiB") if binary else ("B", "kB", "MB", "GB", "TB")
	base = 1024 if binary else 1000
	i = 0
	L = len(size_units) - 1
	while i < L and round(size_bytes) >= base:
		size_bytes /= base
		i += 1
	return ("%.2f %s" if i != 0 and size_bytes < 10 else "%.0f %s") % (size_bytes, size_units[i])


class Harddisk:
	def __init__(self, device, removable=False, model=None):
		self.device = device
		self.removable = removable
		self.sdmmc = False
		self.max_idle_time = 0
		self.idle_running = False
		self.last_access = time()
		self.last_stat = 0
		self.timer = None
		self.is_sleeping = False
		self.dev_path = ""
		self.disk_path = ""
		self.mount_path = None
		self.mount_device = None
		self.phys_path = realpath(self.sysfsPath("device"))
		data = readFile(join("/sys/block", device, "queue/rotational"))
		self.rotational = True if data is None else int(data)  # Rotational if 0 --> SSD or MMC, 1 --> HDD.
		(self.internal, self.busType) = self.deviceState(device)
		self.dev_path = join("/dev", self.device)
		self.disk_path = self.dev_path
		self.sdmmc = "MMC" in self.busType
		self.console = Console(binary=True)

		if (self.internal or not removable) and not self.sdmmc:
			msg = " (Start Idle)"
			self.startIdle()
		else:
			msg = ""
		print(f"[Harddisk][Init] Device '{self.device}' ({self.bus()} - {self.model()}) -> '{self.dev_path}' -> '{self.disk_path}'{msg}.")

	def __str__(self):
		return f"Harddisk(device={self.device}, devPath={self.dev_path}, diskPath={self.disk_path}, physPath={self.phys_path}, internal={self.internal}, rotational={self.rotational}, removable={self.removable})"

	def __lt__(self, ob):
		return self.device < ob.device

	def sysfsPath(self, filename):
		return join("/sys/block", self.device, filename)

	def partitionPath(self, n):
		if self.dev_path.startswith("/dev/mmcblk"):
			return f"{self.dev_path}p{n}"
		else:
			return f"{self.dev_path}{n}"

	def stop(self):
		if self.timer:
			self.timer.stop()
			self.timer.callback.remove(self.runIdle)

	def bus(self):
		if self.internal:
			busName = _("Internal")
			if self.rotational == 0:
				busName = f"{busName}{' (SSD)'}"
			else:
				busName = f"{busName}{' (HDD)'}"
		else:
			busName = self.port()
			if not busName:
				busName = _("External")
				busName = f"{busName} ({self.busType})"
		return busName

	def port(self):
		# print(f"[Harddisk][port] physicalDevice:{self.phys_path}")
		# print(f"[Harddisk][port] list(getDeviceDB().items() {list(getDeviceDB().items())}")
		portDescription = ""
		for physdevprefix, pdescription in list(getDeviceDB().items()):
			# print(f"[Harddisk][port] physdevprefix:{physdevprefix} pdescription:{pdescription}")
			if self.phys_path.replace("/sys", "").startswith(physdevprefix):
				portDescription = _(pdescription)
		# print(f"[Harddisk][port] portDescription:{portDescription}")
		return portDescription

	def diskSize(self):
		# output in MB
		dev = self.findMount()
		if dev:
			try:
				stat = statvfs(dev)
				# print(f"[Harddisk][diskSize]: stat.f_blocks: {stat.f_blocks} stat.f_bsize: {stat.f_bsize}")
				cap = int((stat.f_blocks * stat.f_bsize) / 1000 / 1000)
			except (IOError, OSError) as err:
				print(f"[Harddisk][diskSize] Error: Failed to get disk size for '{dev}':", err)
				cap = 0
		else:
			data = readFile(self.sysfsPath("size"))
			if data is not None:
				cap = int(int(data) / 1000 * 512 / 1024)
			else:
				cap = 0
		return cap

	def capacity(self):
		cap = self.diskSize()  # cap is in MB
		cap *= 1000000  # convert to MB to bytes
		return bytesToHumanReadable(cap)

	def model(self):
		data = None
		msg = ""
		if self.device[:2] == "hd":
			data = readFile(join("/proc/ide", self.device, "model"))
		elif self.device[:2] == "sd":
			vendor = readFile(join(self.phys_path, "vendor"))
			model = readFile(join(self.phys_path, "model"))
			if vendor or model and vendor != model:
				data = f"{vendor} ({model})"
		elif self.device.startswith("mmcblk"):
			data = readFile(self.sysfsPath("device/name"))
		else:
			msg = "  Device not hdX or sdX or mmcX."
		if data is None:
			print("[Harddisk][model] Error: Failed to get model! msg:", msg)
			return "Unknown model"
		return data

	def free(self, dev=None):
		if dev is None:
			dev = self.findMount()
		# print("[Harddisk][free]dev:", dev)
		if dev:
			try:
				stat = statvfs(dev)
				return (stat.f_bfree / 1000) * (stat.f_bsize / 1000)
			except (IOError, OSError) as err:
				print(f"[Harddisk][free] Error: Failed to get free space for '{dev}' :", err)
		return -1

	def totalFree(self):
		# output in MB
		mediapath = []
		freetot = 0
		# print("[Harddisk][totalFree]self.dev_path:", self.dev_path)
		for parts in getProcMounts():
			if realpath(parts[0]).startswith(self.dev_path):
				mediapath.append(parts[1])
		# print("[Harddisk][totalFree]mediapath:", mediapath)
		for mpath in mediapath:
			# print("[Harddisk][totalFree]mpath:", mpath)
			if mpath == "/" and SystemInfo["HasKexecMultiboot"]:
				continue
			free = self.free(mpath)
			if free > 0:
				freetot += free
		return int(freetot)

	def Totalfree(self):
		return self.totalFree()

	def numPartitions(self):
		numPart = -1
		try:
			for filename in listdir("/dev"):
				if filename.startswith(self.device):
					numPart += 1
		except (IOError, OSError):
			return -1
		return numPart

	def mountDevice(self):
		for parts in getProcMounts():
			if realpath(parts[0]).startswith(self.dev_path):
				self.mount_device = parts[0]
				self.mount_path = parts[1]
				# print("[Harddisk][mountDevice]device, path", parts[0], "   ", parts[1])
				return parts[1]
		return None

	def enumMountDevices(self):
		for parts in getProcMounts():
			if realpath(parts[0]).startswith(self.dev_path):
				yield parts[1]

	def findMount(self):
		if self.mount_path is None:
			return self.mountDevice()
		return self.mount_path

	def unmount(self):
		dev = self.mountDevice()
		if dev is None:
			return 0  # Not mounted, return OK.
		return runCommand(f"umount {dev}")

	def createPartition(self):
		return runCommand("printf \"8,\n;0,0\n;0,0\n;0,0\ny\n\" | sfdisk -f -uS %s" % self.disk_path)

	def mount(self):
		if self.mount_device is None:  # Try mounting through fstab first.
			dev = self.partitionPath("1")
			print("[Harddisk][mount] mounting1:in fstab", dev)
		else:
			dev = self.mount_device  # If previously mounted, use the same spot.
			print("[Harddisk][mount] mounting2: not in fstab", dev)
		mountPoint = fstabMountPoint(dev)
		if mountPoint:
			print("[Harddisk] mounting3:dev, mountPoint", dev, "   ", mountPoint)
			return runCommand(f"mkdir -p '{mountPoint}' && mount '{mountPoint}'")
		print("[Harddisk][mount] mounting4: not in fstab", dev)
		exitCode = runCommand(f"hdparm -z {self.disk_path}")  # Device is not in fstab. We can let udev do the job, re-read the partition table.
		sleep(3)  # Give udev some time to make the mount, which it will do asynchronously.
		return exitCode

	def killPartitionTable(self):
		zero = 512 * b"\0"
		try:
			with open(self.dev_path, "wb") as fd:
				for i in range(9):  # Delete first 9 sectors, which will likely kill the first partition too.
					fd.write(zero)
		except (IOError, OSError) as err:
			print(f"[Harddisk][killPartitionTable] Error: Failed to wipe partition table on '{self.dev_path}':", err)

	def killPartition(self, n):
		zero = 512 * b"\0"
		partition = self.partitionPath(n)
		try:
			with open(partition, "wb") as fd:
				for i in range(3):
					fd.write(zero)
		except (IOError, OSError) as err:
			print(f"[Harddisk][killPartition] Error: Failed to wipe partition on '{partition}':", err)

	def createCheckJob(self):
		print("[Harddisk][createCheckJob] Checking filesystem...")
		job = Job(_("Checking filesystem..."))
		if self.findMount():
			task = UnmountTask(job, self)  # Create unmount task if it was not mounted.
			dev = self.mount_device
		else:
			dev = self.partitionPath("1")  # Otherwise, assume there is one partition.
		partType = None
		for parts in getProcMounts():
			if realpath(parts[0]) == realpath(dev):
				partType = parts[2]
		if partType not in ("ext3", "ext4", "vfat", "nfs"):
			partType = "ext4"
		print(f"[Harddisk][createCheckJob] Filesystem type is '{partType}'.")
		task = LoggingTask(job, _("Checking disk."))  # "fsck"
		task.setTool(f"fsck.{partType}")
		task.args.append("-f")
		task.args.append("-p")
		task.args.append(dev)
		task = MountTask(job, self)
		task.weighting = 3
		task = ConditionTask(job, _("Waiting for mount."))
		task.check = self.mountDevice
		task.weighting = 1
		print("[Harddisk][createCheckJob] Check complete.")
		return job

	def getDeviceDir(self):
		return self.dev_path

	def getDeviceName(self):
		return self.disk_path

	# HDD idle poll daemon.
	# As some harddrives have a buggy standby timer, we are doing this
	# by hand here.  First, we disable the hardware timer. then, we check
	# every now and then if any access has been made to the disc.  If
	# there has been no access over a specifed time, we set the hdd into
	# standby.
	#
	# The /sys/block/<dev>/stat file provides several statistics about the
	# state of block device <dev>.  It consists of a single line of text
	# containing 11 decimal values separated by whitespace:
	#
	# Name            units         description
	# ----            -----         -----------
	# read I/Os       requests      number of read I/Os processed
	# read merges     requests      number of read I/Os merged with in-queue I/O
	# read sectors    sectors       number of sectors read
	# read ticks      milliseconds  total wait time for read requests
	# write I/Os      requests      number of write I/Os processed
	# write merges    requests      number of write I/Os merged with in-queue I/O
	# write sectors   sectors       number of sectors written
	# write ticks     milliseconds  total wait time for write requests
	# in_flight       requests      number of I/Os currently in flight
	# io_ticks        milliseconds  total time this block device has been active
	# time_in_queue   milliseconds  total wait time for all requests
	# These additional values appear in some documentation!
	# discard I/Os    requests      number of discard I/Os processed
	# discard merges  requests      number of discard I/Os merged with in-queue I/O
	# discard sectors sectors       number of sectors discarded
	# discard ticks   milliseconds  total wait time for discard requests
	#
	def readStats(self):
		filename = join("/sys/block", self.device, "stat")
		data = readFile(filename)
		if data is None:
			print(f"[Harddisk][readStats] Error: Failed to read '{filename}' stats!")
			return -1, -1
		data = data.split()
		return int(data[0]), int(data[4])  # Return read I/O's, write I/O's.

	def startIdle(self):
		# Disable HDD standby timer.
		command = f"hdparm -S0 {self.disk_path}"
		if not self.internal:
			command = f"sdparm --set=SCT=0 {self.disk_path} || {command}"
		self.console.ePopen(command, self.startIdleCallback)
		self.timer = eTimer()
		self.timer.callback.append(self.runIdle)
		self.idle_running = True
		self.setIdleTime(self.max_idle_time)  # Kick the idle polling loop.

	def startIdleCallback(self, data, retVal, extraArgs):
		if retVal:
			print(f"[Harddisk][startIdle] Error {retVal}: could not disable the standby timer of '{self.disk_path}'!")

	def runIdle(self):
		if not self.max_idle_time:
			return
		now = time()
		idle_time = now - self.last_access
		stats = sum(self.readStats())
		if stats != self.last_stat and stats >= 0:  # There has been disk access.
			self.last_stat = stats
			self.last_access = now
			idle_time = 0
			self.is_sleeping = False
		if idle_time >= self.max_idle_time and not self.is_sleeping:
			self.setSleep()
			self.is_sleeping = True

	def setSleep(self):
		if self.internal:
			runCommand(f"hdparm -y {self.disk_path}")
		else:
			exitCode = runCommand(f"sdparm --flexible --readonly --command=stop {self.disk_path}")
			if exitCode:
				runCommand(f"hdparm -y {self.disk_path}")

	def setIdleTime(self, idle):
		self.max_idle_time = idle
		if self.idle_running:
			if not idle:
				self.timer.stop()
			else:
				self.timer.start(idle * 100, False)  # Poll 10 times per period.

	def isSleeping(self):
		return self.is_sleeping

	def deviceState(self, device):
		hotplugBuses = ("usb", "mmc", "pcmcia", "ieee1394", "firewire")
		if not self.phys_path.startswith("/sys/devices/"):
			return (False, "ERROR")
		match = None
		for bus in hotplugBuses:
			if f"/{bus}" in self.phys_path:
				match = bus
				break

		if SystemInfo["HasHiSi"] and match == bus and ("usb1/1-1/1-1.1/1-1.1:1.0" in self.phys_path or "usb1/1-1/1-1.4/1-1.4:1.0" in self.phys_path):
			match = None

		if match:
			# print(f"[Harddisk][deviceState] Device is removable.  (device='{device}', match='[match}')")
			return (False, match.upper())
		else:
			# print(f"[Harddisk][deviceState] Device is not removable.  (device='{device}, No bus)")
			return (True, "ATA")


class UnmountTask(LoggingTask):
	def __init__(self, job, hdd):
		LoggingTask.__init__(self, job, _("Unmount."))
		print("[Harddisk] UnMountTask - init")
		self.hdd = hdd
		self.mountpoints = []

	def prepare(self):
		print("[Harddisk] UnMountTask - prepare")
		try:
			dev = self.hdd.disk_path.split(ossep)[-1]
			# print("[Harddisk] [UnMountTask - prepare]", dev)
			open(f"/dev/nomount.{dev}", "wb").close()
		except (IOError, OSError) as err:
			print("[Harddisk] UnmountTask - Error: Failed to create /dev/nomount file:", err)
		self.setTool("umount")
		self.args.append("-f")
		for dev in self.hdd.enumMountDevices():
			self.args.append(dev)
			self.postconditions.append(ReturncodePostcondition())
			self.mountpoints.append(dev)
		if not self.mountpoints:
			print("[Harddisk] UnmountTask - No mountpoints found?")
			self.cmd = "true"
			self.args = [self.cmd]

	def afterRun(self):
		for path in self.mountpoints:
			try:
				rmdir(path)
			except (IOError, OSError) as err:
				print(f"[Harddisk] UnmountTask - Error: Failed to remove path '{path}':", err)


class MountTask(LoggingTask):
	def __init__(self, job, hdd):
		LoggingTask.__init__(self, job, _("Mount."))
		self.hdd = hdd

	def prepare(self):
		print("[Harddisk][ MountTask][prepare] - prepare")
		try:
			dev = self.hdd.disk_path.split(ossep)[-1]
			unlink(f"/dev/nomount.{dev}")
		except (IOError, OSError) as err:
			print("[Harddisk][MountTask][prepare] - Error: Failed to remove '/dev/nomount' file:", err)
		if self.hdd.mount_device is None:
			dev = self.hdd.partitionPath("1")  # Try mounting through fstab first.
			print("[Harddisk][MountTask][prepare] mounting1:in fstab", dev)
		else:
			dev = self.hdd.mount_device  # If previously mounted, use the same spot.
			print("[Harddisk][MountTask][prepare] mounting2: not in fstab", dev)
		mountPoint = fstabMountPoint(dev)
		if mountPoint:
			print("[Harddisk][MountTask][prepare] mounting3:dev, mountPoint", dev, "   ", mountPoint)
			self.setCmdline(f"mkdir -p '{mountPoint}' && mount '{mountPoint}'")  # UnmountTask removed the mount point
			self.postconditions.append(ReturncodePostcondition())
			return
		# Device is not in fstab.
		# We can let udev do the job, re-read the partition table.
		# Sorry for the sleep 2 hack...
		print("[Harddisk][MountTask][prepare] - let udev complete the job")
		self.setCmdline(f"sleep 2; hdparm -z {self.hdd.disk_path}")
		self.postconditions.append(ReturncodePostcondition())


class Partition:
	# For backward compatibility, force_mounted actually means "hotplug".
	def __init__(self, mountpoint, device=None, description="", force_mounted=False):
		self.mountpoint = mountpoint
		self.device = device
		self.description = description
		self.force_mounted = mountpoint and force_mounted
		self.is_hotplug = force_mounted  # So far; this might change.

	def __str__(self):
		return f"Partition(mountpoint = {self.mountpoint}, description = {self.description}, device = {self.device})"

	def stat(self):
		if self.mountpoint:
			return statvfs(self.mountpoint)
		else:
			raise OSError(f"Device '{self.device}' is not mounted!")

	def free(self):
		try:
			status = self.stat()
			return status.f_bavail * status.f_bsize
		except (IOError, OSError):
			return None

	def total(self):
		try:
			status = self.stat()
			return status.f_blocks * status.f_bsize
		except (IOError, OSError):
			return None

	def tabbedDescription(self):
		if self.mountpoint.startswith("/media/net") or self.mountpoint.startswith("/media/autofs"):
			return self.description  # Network devices have a user defined name.
		return "%s\t%s" % (self.description, self.mountpoint)

	def mounted(self, mounts=None):
		# THANK YOU PYTHON FOR STRIPPING AWAY f_fsid.
		# TODO: Can ismount be used?
		if self.force_mounted:
			return True
		if self.mountpoint:
			if mounts is None:
				mounts = getProcMounts()
			for parts in mounts:
				if self.mountpoint.startswith(parts[1]):  # Use startswith so a mount not ending with "/" is also detected.
					return True
		return False

	def filesystem(self, mounts=None):
		if self.mountpoint:
			if mounts is None:
				mounts = getProcMounts()
			for fields in mounts:
				if self.mountpoint.endswith(ossep) and not self.mountpoint == ossep:
					if f"{fields[1]}{ossep}" == self.mountpoint:
						return fields[2]
				else:
					if fields[1] == self.mountpoint:
						return fields[2]
		return ""


class HarddiskManager:
	def __init__(self):
		self.hdd = []
		self.partitions = []
		self.cd = ""
		self.on_partition_list_change = CList()
		self.console = Console()
		self.enumerateHotPlugDevices(self.init)

	def init(self):
		self.enumerateBlockDevices()
		self.enumerateNetworkMounts()

	def enumerateHotPlugDevices(self, callback):
		def parseDeviceData(inputData):
			eventData = {}
			if "\n" in inputData:
				data = inputData[:-1].split("\n")
				eventData["mode"] = 1
			else:
				data = inputData.split("\0")[:-1]
				eventData["mode"] = 0
			for values in data:
				variable, value = values.split("=", 1)
				eventData[variable] = value
			return eventData

		print("[Harddisk] Enumerating hotplug devices.")
		fileNames = glob("/tmp/hotplug_dev_*")
		devices = []
		for fileName in fileNames:
			try:
				with open(fileName) as f:
					data = f.read()
					eventData = parseDeviceData(data)
					print(f"[Harddisk][enumeratehotplug devices] eventData:{eventData}")
					if eventData["DEVTYPE"] == "partition":  # Handle only partitions
						device = eventData["DEVNAME"].replace("/dev/", "")
						shortDevice = device[:7] if device.startswith("mmcblk") else sub(r"[\d]", "", device)
						removable = fileReadLine(f"/sys/block/{shortDevice}/removable")
						eventData["SORT"] = 0 if ("pci" in eventData["DEVPATH"] or "ahci" in eventData["DEVPATH"]) and removable == "0" else 1
						devices.append(eventData)
					remove(fileName)
			except Exception:
				continue
		if devices:
			devices.sort(key=lambda x: (x["SORT"], int(x.get("ID_PART_ENTRY_SIZE") or 0)))
			mounts = getProcMounts()
			devmounts = [x[0] for x in mounts]
			mounts = [x[1] for x in mounts if x[1].startswith("/media/")]
			newFstab = fileReadLines("/etc/fstab")
			fstabReservesMediaHDD = checkFstabReservesMediaHDD(newFstab)
			possibleMountPoints = [f"/media/{x}" for x in ("usb8", "usb7", "usb6", "usb5", "usb4", "usb3", "usb2", "usb", "data", "hdd") if f"/media/{x}" not in mounts and not (x == "hdd" and fstabReservesMediaHDD)]

			for device in devices:
				if device.get("ID_FS_UUID") and possibleMountPoints and (device["DEVNAME"] not in devmounts or "/media/hdd" in possibleMountPoints):
					device["MOUNT"] = possibleMountPoints.pop()

			knownDevices = fileReadLines("/etc/udev/known_devices", default=[])
			commands = []
			for device in devices:
				ID_FS_UUID = device.get("ID_FS_UUID")
				DEVNAME = device.get("DEVNAME")
				if not ID_FS_UUID:
					print(f"[Harddisk] Add hotplug device: {DEVNAME} ignored because it has no file system")
					continue
				if [x for x in newFstab if DEVNAME in x]:
					print(f"[Harddisk] Add hotplug device: {DEVNAME} ignored because device is already in fstab")
					continue
				if [x for x in newFstab if ID_FS_UUID in x]:
					print(f"[Harddisk] Add hotplug device: {DEVNAME} ignored because uuid is already in fstab")
					continue
				mountPoint = device.get("MOUNT")
				if mountPoint == "/media/hdd" and fstabReservesMediaHDD:
					print(f"[Harddisk] Skip auto fstab entry for {DEVNAME}: /media/hdd reserved in fstab")
					continue
				if mountPoint:
					commands.append(f"/bin/umount -lf {DEVNAME.replace("/dev/", "/media/")}")
					ID_FS_TYPE = "auto"  # eventData.get("ID_FS_TYPE")
					knownDevices.append(f"{ID_FS_UUID}:{mountPoint}")
					newFstab.append(f"UUID={ID_FS_UUID} {mountPoint} {ID_FS_TYPE} defaults 0 0")
					if not exists(mountPoint):
						mkdir(mountPoint, 0o755)
					print(f"[Harddisk] Add hotplug device: {DEVNAME} mount: {mountPoint} to fstab")
				else:
					print(f"[Harddisk] Warning! hotplug device: {DEVNAME} has no mountPoint")

			if commands:
				# def enumerateHotPlugDevicesCallback(*args, **kwargs):
				# callback()
				fileWriteLines("/etc/fstab", newFstab)
				commands.append("/bin/mount -a")
				# self.console.eBatch(cmds=commands, callback=enumerateHotPlugDevicesCallback) # eBatch is not working correctly here this needs to be fixed
				# return
				for command in commands:
					self.console.ePopen(command)
		callback()

	def enumerateBlockDevices(self):
		print("[Harddisk][enumerateBlockDevices] Enumerating block devices...")
		self.partitions.append(Partition(mountpoint="/", description=("Internal flash")))  # Add the root device.
		# print(f"[Harddisk][enumerateBlockDevices] : Partition(mountpoint={'/'}, description={_("Internal flash")})")
		try:
			rootDev = stat("/").st_dev
			rootMajor = major(rootDev)
			# rootMinor = minor(rootDev)
		except (IOError, OSError):
			rootMajor = None
			# rootMinor = None
		# print(f"[Harddisk][enumerateBlockDevices] rootMajor = '{rootMajor}'")
		# print(f"[Harddisk][enumerateBlockDevices] Box model:{MACHINEBUILD}")
		for device in sorted(listdir("/sys/block")):
			try:
				physicalDevice = realpath(join("/sys/block", device, "device"))
			except (IOError, OSError) as err:
				print(f"[Harddisk][enumerateBlockDevices] Error: Couldn't determine physicalDevice for device '{device}':", err)
				continue
			devicePath = join("/sys/block/", device)
			data = readFile(join(devicePath, "dev"))  # This is the device's major and minor device numbers.
			# print(f"[Harddisk][enumerateBlockDevices]  boxModel:{MACHINEBUILD} device:{device} data:{data}")
			if data is None:
				print(f"[Harddisk][enumerateBlockDevices] Error: Device '{device}' ({physicalDevice}) does not appear to have valid device numbers!")
				continue
			devMajor = int(data.split(":")[0])
			devMinor = int(data.split(":")[1])
			# print(f"[Harddisk][enumerateBlockDevices]  devMajor:{devMajor} for device '{device,}' blacklisted:{blacklistedDisks}")
			if devMajor in blacklistedDisks:
				# print(f"[Harddisk][enumerateBlockDevices]  Major device number '{devMajor}' for device '{device,}' ({physicalDevice}) is blacklisted.")
				continue
			# print(f"[Harddisk][enumerateBlockDevices]  boxModel:{MACHINEBUILD} device:{device} devMajor = '{devMajor}', devMinor = '{devMinor}'")
			# if devMajor == 179 and MACHINEBUILD in ("dm900", "dm920") and not SystemInfo["HasChkrootMultiboot"]:
			if devMajor == 179 and MACHINEBUILD in ("dm900", "dm920"):
				if devMinor not in dm9x0Minor:  # mmcblk0 is 0 if no SD card else 8
					continue
				if len(device) > 7:  # only want mmcblk0
					continue
			else:
				if devMajor == 179 and not SystemInfo["HasSDnomount"]:		# Lets handle Zgemma SD card mounts - uses SystemInfo to determine SDcard status
					# print(f"[Harddisk][enumerateBlockDevices]  Major device number '{devMajor,}' for device '{device}' ({physicalDevice}) doesn't have 'HasSDnomount' set.")
					continue
				if devMajor == 179 and devMajor == rootMajor and not SystemInfo["HasSDnomount"][0]:
					# print(f"[Harddisk][enumerateBlockDevices]  Major device number '{devMajor} for device '{device} ({physicalDevice}) is the root disk.")
					continue
				if SystemInfo["HasSDnomount"] and device.startswith(f"{SystemInfo['HasSDnomount'][1]}") and SystemInfo["HasSDnomount"][0]:
					# print("f[Harddisk][enumerateBlockDevices]  Major device number '{devMajor} for device '{device}' ({physicalDevice}) starts with 'mmcblk0' and has 'HasSDnomount' set.")
					continue
			description = self.getUserfriendlyDeviceName(device, physicalDevice)
			isCdrom = devMajor in opticalDisks or device.startswith("sr")
			if isCdrom:
				self.cd = join("/dev", device) if device.startswith("sr") else devicePath
				self.partitions.append(Partition(mountpoint=self.getMountpoint(device), description=description, force_mounted=True, device=device))
				# print(f"[Harddisk][enumerateBlockDevices]  Partition(mountpoint={self.getMountpoint(device)}, description={description}, force_mounted=True, device={device})")
				# print(f"[Harddisk][enumerateBlockDevices] Found optical disk '{device}' ({physicalDevice}).")
			data = readFile(join(devicePath, "removable"))
			removable = False if data is None else bool(int(data))
			# if removable:
			# 	# print(f"[Harddisk][enumerateBlockDevices]  Device '{device}' ({physicalDevice}) has removable media.")
			try:
				open(join("/dev", device), "r").close()
				# mediumFound = True  # Check for medium.
			except (IOError, OSError) as err:
				if err.errno in (123, 159):  # ENOMEDIUM - No medium found.  (123 = Common Linux, 159 = MIPS Linux)
					print("[Harddisk][enumerateBlockDevices] Error: No medium found", err)
					# mediumFound = False
				else:
					print(f"[Harddisk][enumerateBlockDevices] Error: Device '{device}' ({physicalDevice}) media availability test failed:", err)
					continue
			# if mediumFound:
			# 	print(f"[Harddisk][enumerateBlockDevices]  Device '{device}' ({physicalDevice}) has media.")
			# 	print(f"[Harddisk][enumerateBlockDevices]  device = '{device}, physicalDevice = '{physicalDevice}', devMajor = '{devMajor}', description = '{description}'")
			if not isCdrom and exists(devicePath):
				partitions = [partition for partition in sorted(listdir(devicePath)) if partition.startswith(device)]  # Add HDD check for partitions.
				if len(partitions) == 0:  # Add HDD check for HDD with no partitions (unformatted).
					print(f"[Harddisk][enumerateBlockDevices]1 Found storage device '{device} (Removable={removable}) NoPartitions = {len(partitions)}.")
					self.hdd.append(Harddisk(device, removable))
					SystemInfo["Harddisk"] = True
				else:
					if SystemInfo["HasHiSi"] and devMajor == 8 and len(partitions) >= 4:
						partitions = [] if len(partitions) > 6 else partitions[4:]
					print(f"[Harddisk][enumerateBlockDevices] len partitions = {len(partitions)}, device = {device}")
					if len(partitions) != 0:
						if removable:
							SystemInfo["HasUsbhdd"][device] = len(partitions)
						print(f"[Harddisk][enumerateBlockDevices]2 Found storage device '{device}' (Removable={removable}) Number of Partitions = {len(partitions)}.")  # [Harddisk][enumerateBlockDevices] Found storage device 'sdb' (Removable=True) NoPartitions = 1.
						print(f"[Harddisk][enumerateBlockDevices]1 SystemInfo['HasUsbhdd']= {SystemInfo['HasUsbhdd']}")
						self.hdd.append(Harddisk(device, removable))
						SystemInfo["Harddisk"] = True
						# self.partitions.append(Partition(mountpoint = self.getMountpoint(device), description = description, force_mounted, device = device))
						# print(f"[Harddisk][enumerateBlockDevices]  Partition(mountpoint={self.getMountpoint(device)}, description={description}, force_mounted=True, device={device}")
						for partition in partitions:
							if devMajor == 179 and MACHINEBUILD in ("dm900", "dm920") and partition != "mmcblk0p3":
								continue
							description = self.getUserfriendlyDeviceName(partition, physicalDevice)
							print(f"[Harddisk][enumerateBlockDevices]### Found partition '{partition}', description='{description}', device='{physicalDevice}' mountpoint={self.getMountpoint(partition)}.")
							if self.getMountpoint(partition) == "/media/hdd/" and partition.startswith("sd") or partition.startswith("mmcblk0"):  # mmcblk0 used in MultiBootSelector
								SystemInfo["MTDBLACK"] = partition
								print(f"[Harddisk][enumerateBlockDevices]### MTDBLACK:{SystemInfo['MTDBLACK']}")
							if MACHINEBUILD in ("dm900", "dm920") and partition == "mmcblk0p3" and (self.getMountpoint(partition) is None or self.getMountpoint(partition) == "/"):
								foundMount = False
								mountpoint = "/media/data/"
								newFstab = fileReadLines("/etc/fstab")
								for mount in newFstab:
									if mount.startswith("/dev/mmcblk0p3"):
										print("[Harddisk][enumerateBlockDevices]### mmcblk0p3 Mountpointfound in fstab")
										foundMount = True
										break
								if not foundMount:
									newFstab.append("/dev/mmcblk0p3 /media/data ext4 rw, relatime,data=ordered 0 0")
									fileWriteLines("/etc/fstab", newFstab)
									if not exists(mountpoint):
										mkdir(mountpoint, 0o755)
									self.console.ePopen("/bin/mount -a")
								part = Partition(mountpoint, description=description, force_mounted=True, device=partition)
							else:
								part = Partition(mountpoint=self.getMountpoint(partition, skiproot=True), description=description, force_mounted=True, device=partition)
							self.partitions.append(part)
							# print(f"[Harddisk][enumerateBlockDevices]  Partition(mountpoint = {self.getMountpoint(partition)}, description = {description}, force_mounted = True, device = {partition})")
							self.on_partition_list_change("add", part)
							# print(f"[Harddisk][enumerateBlockDevices]  on_partition_list_change('add', Partition(mountpoint = {self.getMountpoint(partition)}, description = {description}, force_mounted = True, device = {partition}))")
		self.hdd.sort()
		print("[Harddisk][enumerateBlockDevices] Enumerating block devices complete.")

	def enumerateNetworkMounts(self):
		print("[Harddisk][enumerateNetworkMounts] Enumerating network mounts...")
		for entry in sorted(listdir("/media")):
			mountEntry = join("/media", entry)
			if not isdir(mountEntry):
				continue
			try:  # protect against drive being removed unexpectedly
				mounts = listdir(mountEntry)
			except IOError as err:
				print("[Harddisk][enumerateNetworkMounts] drive not accessible", err)
				continue
			if len(mounts) > 0:
				for mount in mounts:
					mountDir = join(mountEntry, mount, "")
					# print(f"[Harddisk][enumerateNetworkMounts] enumerateNetworkMountsNew  mountDir = '{mountDir}', isMount = '{ismount(mountDir)}'")
					if ismount(mountDir) and mountDir not in [partition.mountpoint for partition in self.partitions]:
						print(f"[Harddisk][enumerateNetworkMounts] Found network mount ({entry}) '{mount}' -> '{mountDir}'.")
						self.partitions.append(Partition(mountpoint=mountDir, description=mount))
						# print(f"[Harddisk][enumerateNetworkMounts]  Partition(mountpoint = {mountDir}, description = {mount})")
					elif "/media/net" in mountEntry and exists(mountDir) and mountDir not in [partition.mountpoint for partition in self.partitions]:
						print(f"[Harddisk][enumerateNetworkMounts] Found network mount ({entry}) '{mount}' -> '{mountDir}'.")
						self.partitions.append(Partition(mountpoint=mountDir, description=mount))
		if ismount("/media/hdd") and "/media/hdd/" not in [partition.mountpoint for partition in self.partitions]:
			print("[Harddisk][enumerateNetworkMounts] new Network Mount being used as HDD replacement -> /media/hdd/")
			self.partitions.append(Partition(mountpoint="/media/hdd/", description="/media/hdd"))
		print("[Harddisk][enumerateNetworkMounts] Enumerating network mounts complete.")

	def getUserfriendlyDeviceName(self, device, physicalDevice):
		print(f"[Harddisk][getUserfriendlyDeviceName] device:{device} physicalDevice:{physicalDevice}")
		dev, part = self.splitDeviceName(device)
		description = readFile(join(physicalDevice, "model"))
		if description is None:
			description = readFile(join(physicalDevice, "name"))
			if description is None:
				# print(f"[Harddisk][getUserfriendlyDeviceName] Error: Couldn't read harddisk model on '{device}' ('{physicalDevice}')!")
				description = _("Device %s") % dev
		if part:  # and part != 1:  # Not wholedisk and not partition 1.
			description = "%s %s" % (description, _("(Partition %d)") % part)
		return description

	def splitDeviceName(self, devName):
		devNameLen = len(devName)
		device = devName
		partition = 0
		pdevice = devName.rstrip("0123456789")
		deviceLen = len(pdevice)
		if devName.startswith("mmcblk"):
			if pdevice.endswith("p") and deviceLen < devNameLen:  # This works for devices in the form: mmcblk0pX
				device = devName[0:deviceLen - 1]
				partition = int(devName[deviceLen:])
		elif devName[:2] != "sr":  # this works for: sr0 (which is in fact dev="sr0", part="")
			device = pdevice  # This works for other devices in the form: sdaX, hdaX, or any device that has a numeric suffix.
			partition = int(devName[deviceLen:]) if deviceLen < devNameLen else 0
		print(f"[Harddisk][splitDeviceName] devName = '{devName}', device = '{device}', partition = '{partition}'")
		return device, partition

	def getAutofsMountpoint(self, device):
		mnt = self.getMountpoint(device)
		if mnt is None:
			return join("/media", device)
		return mnt

	def getMountpoint(self, device, skiproot=None):
		dev = join("/dev", device)
		for item in getProcMounts():
			if (item[0] == dev and skiproot is None) or (item[0] == dev and skiproot is True and item[1] != "/"):
				return join(item[1], "")
		return None

	# device - Hotplug passed partition name, without /dev e.g. mmcblk1p1.
	# physDevice - Hotplug passed incorrect device path e.g. /block/mmcblk1/device - Not much use!
	# physicalDevice is the physical device path e.g. sys/block/mmcblk1/device.
	# devicePath in def is e.g. /sys/block/mmcblk1.
	# hddDev is the hdd device name e.g. mmcblk1.
	#
	def addHotplugPartition(self, device, physDevice=None, model=None):
		print("[Harddsk][addHotplugPartition] Evaluating hotplug connected device...")
		print(f"[Harddsk][addHotplugPartition] : device = '{device}', physDevice = '{physDevice}'")
		device = device.replace("/dev/", "")
		HDDin = error = removable = isCdrom = blacklisted = False
		mediumFound = True
		hddDev, part = self.splitDeviceName(device)
		devicePath = f"/sys/block/{hddDev}"
		try:
			physicalDevice = realpath(join("/sys/block", hddDev, "device"))
		except (IOError, OSError):
			print(f"[Harddsk][addHotplugPartition] Error: Couldn't determine physical device for device '{hddDev}'!")
			physicalDevice = hddDev
		description = self.getUserfriendlyDeviceName(device, physicalDevice)
		# print(f"[Harddsk][addHotplugPartition] : Hotplug description = '{description}', devicePath = '{devicePath}, hddDev = '{hddDev}'.")
		data = readFile(join(devicePath, "dev"))  # This is the device's major and minor device numbers.
		if data is not None:
			devMajor = int(data.split(":")[0])
			isCdrom = devMajor in opticalDisks or device.startswith("sr")
			if isCdrom:
				print(f"[Harddsk][addHotplugPartition] Found optical disk '{device}' ({physicalDevice}).")
				self.cd = join("/dev", device) if device.startswith("sr") else devicePath
				part = Partition(mountpoint=self.getMountpoint(hddDev), description=description, force_mounted=True, device=hddDev)
				self.partitions.append(part)
				if part.mountpoint:  # Plugins won't expect unmounted devices.
					self.on_partition_list_change("add", part)
			else:  # Lets get to work on real HDD.
				data = readFile(join(devicePath, "removable"))
				removable = False if data is None else bool(int(data))
				for hdd in self.hdd:  # Perhaps the disk has not been removed, so don't add it again.
					# print(f"[Harddsk][addHotplugPartition]  hddDev in hddlist. (hdd = '{hdd], hdd.device = '{hdd.device}', hddDev = '{hddDev}')")
					if hdd.device == hddDev:
						HDDin = True
						break
				partitions = [partition for partition in sorted(listdir(devicePath)) if partition.startswith(hddDev)]
				if SystemInfo["HasHiSi"] and devMajor == 8 and len(partitions) >= 4:
					partitions = partitions[4:]
				if HDDin is False and len(partitions) != 0:
					SystemInfo["HasUsbhdd"][device] = len(partitions)
					print(f"[Harddsk][addHotplugPartition]2 HasUsbhdd:{SystemInfo['HasUsbhdd']} device:{device} partitions:{len(partitions)}")
					self.hdd.append(Harddisk(hddDev, removable))
					# print(f"[Harddsk][addHotplugPartition] : Add hotplug HDD device in hddlist. (device = '{device}', hdd.device = '{hdd.device}', hddDev = '{hddDev}')")
					self.hdd.sort()
					SystemInfo["Harddisk"] = True
				# self.partitions.append(Partition(mountpoint = self.getMountpoint(hddDev), description = description, force_mounted = True, device = hddDev))
				# print(f"[Harddsk][addHotplugPartition]  add hddDev: Partition(mountpoint={self.getMountpoint(device)}, description={description,}, force_mounted=True, hddDev={hddDev})")
				for partition in partitions:
					description = self.getUserfriendlyDeviceName(partition, physicalDevice)
					print(f"[Harddsk][addHotplugPartition] Found partition '{partition}', description = '{description}', device = '{physicalDevice}'.")
					part = Partition(mountpoint=self.getMountpoint(partition), description=description, force_mounted=True, device=partition)  # add in partition
					# print(f"[Harddsk][addHotplugPartition]  add partition: Part(mountpoint = {self.getMountpoint(partition)}, description = {description}, force_mounted =  True, device = {partition})")
					self.partitions.append(part)
					if part.mountpoint:  # Plugins won't expect unmounted devices.
						self.on_partition_list_change("add", part)
						# print(f"[Harddsk][addHotplugPartition] : on_partition_list_change('add', Partition(mountpoint = {self.getMountpoint(partition)} description = {description}, force_mounted = True, device = {partition})")
		# print("[Harddsk][addHotplugPartition] Hotplug connection complete.")
		return error, blacklisted, removable, isCdrom, self.partitions, mediumFound  # Return for hotplug legacy code.

	def removeHotplugPartition(self, device):
		print("[Harddsk][removeHotplugPartition] Evaluating hotplug disconnected device...")
		device = device.replace("/dev/", "")
		hddDev, part = self.splitDeviceName(device)  # Separate the device from the partition.
		for partition in self.partitions[:]:
			if partition.device is None:
				continue
			pDevice = partition.device
			# print("f[Harddsk][removeHotplugPartition] : Partition is in self.partitions.  (partition.device = '{pDevice}, device = '{device}')")
			if pDevice.startswith(hddDev):  # This is the disk's partition for which we are looking.
				print(f"[Harddsk][removeHotplugPartition] Unmounting partition '{device}'.")
				self.partitions.remove(partition)  # Remove partition.
				if partition.mountpoint:  # Plugins won't expect unmounted devices.
					self.on_partition_list_change("remove", partition)
		for hdd in self.hdd:
			if hdd.device == hddDev:  # This is the storage device for which we are looking.
				print(f"[Harddsk][removeHotplugPartition] Removing storage device '{hddDev}.")
				# print(f"[Harddsk][removeHotplugPartition] : Storage device is in self.hdd.  (hdd.device = '{hdd.device}', device = '{device}', hddDev = '{hddDev}')")
				hdd.stop()  # Stop the disk.
				self.hdd.remove(hdd)  # Remove the disk.
				break
		SystemInfo["Harddisk"] = len(self.hdd) > 0
		print("[Harddsk][removeHotplugPartition] Hotplug disconnection complete.")

	def HDDCount(self):
		return len(self.hdd)

	def HDDList(self, device=None):
		list = []
		for hd in self.hdd:
			if device == hd.device:
				continue
			print(f"[Harddsk][HDDList] {hd.model()} {hd.bus()} /dev/{hd.device}.")
			hdd = f"{hd.bus()}  {hd.model()}  /dev/{hd.device}"
			cap = hd.capacity()
			if cap != "":
				hdd += f" {cap}"
			list.append((hdd, hd))
		return list

	def getCD(self):
		return self.cd

	def getMountedPartitions(self, onlyhotplug=False, mounts=None):
		if mounts is None:
			mounts = getProcMounts()
		parts = [partition for partition in self.partitions if (partition.is_hotplug or not onlyhotplug) and partition.mounted(mounts)]
		devs = set([partition.device for partition in parts])
		for devname in devs.copy():
			if not devname:
				continue
			dev, part = self.splitDeviceName(devname)
			if part and dev in devs:  # If this is a partition and we still have the wholedisk, remove wholedisk.
				devs.remove(dev)
		# Return all devices which are not removed due to being a wholedisk when a partition exists.
		return [partition for partition in parts if not partition.device or partition.device in devs]

	def addMountedPartition(self, device, desc):
		for partition in self.partitions:
			if partition.mountpoint == device:
				return  # Already_mounted.
		self.partitions.append(Partition(mountpoint=device, description=desc))

	def removeMountedPartition(self, mountpoint):
		for partition in self.partitions[:]:
			if partition.mountpoint == mountpoint:
				self.partitions.remove(partition)
				self.on_partition_list_change("remove", partition)

	def setDVDSpeed(self, device, speed=0):
		if not device.startswith(ossep):
			device = join("/dev", device)
		try:
			with open(device, "wb") as fd:
				ioctl(fd.fileno(), int(0x5322), speed)
		except (IOError, OSError) as err:
			print(f"[Harddsk][setDVDSpeed] Error: Failed to set '{device}' speed to '{speed}':", err)


class StorageDevice():
	def __init__(self, deviceData):
		self.deviceData = {key: value for key, value in deviceData.items()}
		for key, value in self.deviceData.items():
			setattr(self, key, value)

		self.mount_path = None
		self.mount_device = None
		self.dev_path = self.devicePoint
		self.disk_path = self.dev_path

	def getLabelLimit(self, fstype):
		if "ntfs" in fstype:
			return 32
		elif "exfat" == fstype:
			return 15
		elif "ext" in fstype:
			return 16
		else:
			return 11

	def normalizeLabel(self, label, limit):
		label = label.replace(" ", "_")
		return "".join([ch for ch in label if ch in (ascii_letters + digits + "_")])[:limit]

	def createInitializeJob(self):
		options = {"partitionType": "gpt", "partitions": [{"fsType": "ext4"}], "mountDevice": True}
		debug = options.get("debug")
		partitions = options.get("partitions") or []
		uuids = options.get("uuids") or {}
		fsTypes = options.get("fsTypes") or {}
		partitionType = options.get("partitionType")
		mountDevice = options.get("mountDevice")

		job = Job(_("Initializing storage device as ext4..."))
		if debug:
			print(f"[StorageDevice] createInitializeJob partitions: {partitions} uuids: {uuids}")

		UnmountTasks(job, self, debug)

		UnmountSwapTask(job, self, debug)

		task = LoggingTask(job, _("Removing partition table"))
		task.setTool('parted')
		alignment = "min" if self.size < (1024 ** 3) else "opt"  # 1GB -> "min" else "opt"
		task.args += ['-a', alignment, '-s', self.disk_path, 'mklabel', partitionType]
		task.weighting = 1

		task = LoggingTask(job, _("Rereading partition table"))
		task.weighting = 1
		task.setTool('hdparm')
		task.args.append('-z')
		task.args.append(self.disk_path)

		task = ConditionTask(job, _("Waiting for partition"), timeoutCount=5)
		task.check = lambda: not [x for x in glob(f"{self.devicePoint}*") if x != self.devicePoint]
		task.weighting = 1

		task = LoggingTask(job, _("Creating partition"))
		task.weighting = 5
		task.setTool('parted')
		alignment = "min" if self.size < (1024 ** 3) else "opt"  # 1GB -> "min" else "opt"
		# parttype = "gpt" if self.size > (2 * (1024 ** 3)) else "msdos"  # 2GB -> "gpt" else "msdos"
		task.args += ['-a', alignment, '-s', self.disk_path, 'mklabel', partitionType]
		start = 0
		for partition in partitions:
			fsType = partition.get("fsType", "ext4")
			size = partition.get("size", 100)
			end = min(start + size, 100)
			if fsType == "swap":
				task.args += ["mkpart", "primary", "linux-swap", f"{start}%", f"{end}%"]
			else:
				task.args += ["mkpart", "primary", f"{start}%", f"{end}%"]
			start += size

		task = ConditionTask(job, _("Waiting for partition"))
		task.check = lambda: [x for x in glob(f"{self.devicePoint}*") if x != self.devicePoint]
		task.weighting = 1

		for index, partition in enumerate(partitions):
			fsType = partition.get("fsType", "ext4")
			label = partition.get("label", f"DISK_{index + 1}")
			label = self.normalizeLabel(label, self.getLabelLimit(fsType))
			device = f"{self.devicePoint}p{index + 1}" if "mmcblk" in self.devicePoint else f"{self.devicePoint}{index + 1}"
			uuid = uuids.get(device)
			oldFsType = fsTypes.get(device)
			task = MkfsTask(job, debug)
			if fsType == "swap":
				task.setTool("mkswap")
			else:
				task.setTool(f"mkfs.{fsType}")
				if label:
					if fsType in ("vfat", "fat"):
						task.args += ["-n", label]
					else:
						task.args += ["-L", label]
				if fsType == "ntfs":
					task.setTool("mkntfs")
					task.args += ["-Q", "-F"]
					if label:
						task.args += ["-L", label]
				elif fsType.startswith("ext"):
					big_o_options = ["dir_index"]
					if self.size > 250000 * 1024 * 1024:
						# No more than 256k i-nodes (prevent problems with fsck memory requirements)
						task.args += ["-T", "largefile", "-N", "262144"]
						big_o_options.append("sparse_super")
					elif self.size > (16 * (1024 ** 3)):
						# Between 16GB and 250GB: 1 i-node per megabyte
						task.args += ["-T", "largefile"]
						big_o_options.append("sparse_super")
					elif self.size > (2 * (1024 ** 3)):
						# Over 2GB: 32 i-nodes per megabyte
						task.args += ["-T", "largefile", "-N", str(int((self.size / 1024 / 1024) * 32))]
					if uuid and oldFsType and oldFsType == fsType:
						task.args += ["-U", uuid]
					task.args += ["-E", "discard", "-F", "-m0", "-O ^metadata_csum", "-O", ",".join(big_o_options)]
			task.args.append(device)
		task = MountTasks(job, self, mountDevice=mountDevice, debug=debug)
		task.weighting = 3
		return job


class MkfsTask(LoggingTask):
	def __init__(self, job, debug):
		self.debug = debug
		LoggingTask.__init__(self, job, _("Creating file system"))

	def prepare(self):
		self.fsck_state = None

	def processOutput(self, data):
		if isinstance(data, bytes):
			data = data.decode()
		if "Writing inode tables:" in data or "Die Superblöcke" in data:
			self.fsck_state = "inode"
		elif self.fsck_state == "inode" and "/" in data:
			try:
				d = data.strip(" \x08\r\n").split("/", 1)
				if "\x08" in d[1]:
					d[1] = d[1].split("\x08", 1)[0]
				self.setProgress(80 * int(d[0]) // int(d[1]))
			except Exception as err:
				print(f"[{self.__class__.__name__}] Error: {err}!")
			return  # Don't log the progress.
		self.log.append(data)

	def afterRun(self):
		if self.debug:
			print(f"[{self.__class__.__name__}] DEBUG Output:\n")
			print(self.log)


class UnmountTasks(LoggingTask):
	def __init__(self, job, storageDevice, debug):
		self.debug = debug
		LoggingTask.__init__(self, job, _("Unmount"))
		self.storageDevice = storageDevice
		self.nomountFile = f"/dev/nomount.{self.storageDevice.disk}"
		self.mountpoints = []

	def prepare(self):
		try:
			open(self.nomountFile, "wb").close()
		except Exception as e:
			print(f"[{self.__class__.__name__}] ERROR: Failed to create /dev/nomount file:{e}")
		self.setTool('umount')
		self.args.append('-f')
		self.args.append('-l')
		for parts in getProcMountsNew():
			if parts[0].startswith(self.storageDevice.devicePoint):
				self.args.append(parts[0])
				self.mountpoints.append(parts[0])
		if not self.mountpoints:
			print(f"[{self.__class__.__name__}] No mountpoints found?")
			self.cmd = 'true'
			self.args = [self.cmd]
		else:
			self.postconditions.append(ReturncodePostcondition())

	def afterRun(self):
		if self.debug:
			print(f"[{self.__class__.__name__}] DEBUG Output:\n")
			print(self.log)


class UnmountSwapTask(LoggingTask):
	def __init__(self, job, storageDevice, debug):
		self.debug = debug
		LoggingTask.__init__(self, job, _("Unmount"))
		self.storageDevice = storageDevice
		self.mountpoints = []

	def prepare(self):
		self.setTool('swapoff')
		swaps = fileReadLines("/proc/swaps", default=[])
		swaps = [x for x in swaps if x.startswith(f"/dev/{self.storageDevice.disk}")]
		for line in swaps:
			parts = line.split()
			self.args.append(parts[0])
		if not swaps:
			if self.debug:
				print(f"[{self.__class__.__name__}] No mountpoints found!")
			self.cmd = 'true'
			self.args = [self.cmd]

	def afterRun(self):
		if self.debug:
			print(f"[{self.__class__.__name__}] DEBUG Output:\n")
			print(self.log)


class MountTasks(LoggingTask):
	def __init__(self, job, storageDevice, mountDevice="", debug=False):
		self.debug = debug
		LoggingTask.__init__(self, job, _("Mount"))
		self.storageDevice = storageDevice
		self.mountDevice = mountDevice
		self.nomountFile = f"/dev/nomount.{self.storageDevice.disk}"

	def prepare(self):
		try:
			unlink(self.nomountFile)
		except Exception as e:
			print(f"[{self.__class__.__name__}] ERROR: Failed to remove /dev/nomount file: {e}")

		if self.mountDevice:
			part = "p1" if "mmcblk" in self.storageDevice.disk else "1"
			mountPoint = f"/media/{self.storageDevice.disk}{part}"
			devicePoint = f"/dev/{self.storageDevice.disk}{part}"
			if not exists(mountPoint):
				mkdir(mountPoint, 0o755)
			self.setCmdline(f"mount -t auto {devicePoint} {mountPoint}")
		else:
			self.setCmdline("mount -a")

	def afterRun(self):
		if self.debug:
			print(f"[{self.__class__.__name__}] DEBUG Output:\n")
			print(self.log)


harddiskmanager = HarddiskManager()
