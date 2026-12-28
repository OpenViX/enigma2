from fcntl import ioctl
from os import path as ospath
from socket import AF_INET, SOCK_DGRAM, inet_ntoa, socket
from struct import pack
from sys import modules
from time import time
from Tools.Directories import fileExists


def getCPUArch(MODEL):
	Architecture = checkCPUArch()
	CPUArch = Architecture if "ARM" in Architecture else _("Mipsel")
	return [CPUArch, getCPUSpeedString(MODEL), getCpuCoresString()]


def checkCPUArch():
	if fileExists("/proc/cpuinfo"):
		with open("/proc/cpuinfo") as f:
			return next((x.split(": ")[1].split(" ")[0] for x in f if x.startswith(("system type", "model name", "Processor")) and len(x.split(": ")) > 1), _("unavailable"))
	return _("unavailable")


def getCPUSpeedString(MODEL):
	cpu_speed = float(getCPUSpeedMHzInt(MODEL))
	if cpu_speed > 0:
		if cpu_speed >= 1000:
			cpu_speed = f"{str(round(cpu_speed / 1000, 1))} GHz"
		else:
			cpu_speed = f"{str(int(cpu_speed))} MHz"
		return cpu_speed
	return _("unknown")


def getCPUSpeedMHzInt(MODEL):
	cpu_speed = 0
	try:
		with open("/proc/cpuinfo") as f:
			for x in f:
				x = x.split(": ")
				if len(x) > 1 and x[0].startswith("cpu MHz"):
					cpu_speed = float(x[1].split(" ")[0].strip())
					break
	except IOError:
		print("[About] getCPUSpeedMHzInt, /proc/cpuinfo not available")

	if cpu_speed == 0:
		# MODEL is MACHINE. In 6.0-next osmio4k, osmio4kplus and osmini4k all share "ed72604" as their
		# machine name. osmio4k, osmio4kplus and osmini4k can be removed when we stop building from 6.0
		if MODEL in ("h7", "hd51", "sf4008", "osmio4k", "osmio4kplus", "osmini4k", "ed72604"):
			try:
				with open("/sys/firmware/devicetree/base/cpus/cpu@0/clock-frequency", "rb") as f:
					clockfrequency = f.read()
					cpu_speed = int.from_bytes(clockfrequency, "big") // 1000000
			except IOError:
				cpu_speed = 1700
		elif MODEL in ('hzero', 'h8', 'sfx6008', 'sfx6018'):
			cpu_speed = 1200
		else:
			try:  # Solo4K sf8008
				with open("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", "r") as file:
					cpu_speed = float(file.read()) // 1000
			except (IOError, ValueError):
				print("[About] getCPUSpeedMHzInt, /sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq not available")
	return int(cpu_speed)


def getCpuCoresString():
	cores = getCpuCoresInt()
	return {
		0: _("unavailable"),
		1: _("Single core"),
		2: _("Dual core"),
		4: _("Quad core"),
		8: _("Octo core")
	}.get(cores, _("%d cores") % cores)


def getCpuCoresInt():
	try:  # format is e.g. "0", "0-3" or "0-1,4-5"
		with open("/sys/devices/system/cpu/present") as f:
			return int(f.read().strip().split(",")[-1].split("-")[-1]) + 1
	except (IOError, ValueError):
		return 0


def _ifinfo(sock, addr, ifname):
	iface = pack('256s', bytes(ifname[:15], 'utf-8'))
	info = ioctl(sock.fileno(), addr, iface)
	if addr == 0x8927:
		return info[18:24].hex(":").upper()
	return inet_ntoa(info[20:24])


def getIfConfig(ifname):
	ifreq = {"ifname": ifname}
	infos = {}
	# Offsets defined in /usr/include/linux/sockios.h on linux 2.6.
	infos["addr"] = 0x8915  	# SIOCGIFADDR get remote PA address
	infos["brdaddr"] = 0x8919  	# SIOCGIFBRDADDR get broadcast PA address
	infos["hwaddr"] = 0x8927  	# SIOCGIFHWADDR get hardware address
	infos["netmask"] = 0x891b  	# SIOCGIFNETMASK get network PA mask
	with socket(AF_INET, SOCK_DGRAM) as sock:
		for k, v in infos.items():
			try:  # each ioctl on its own, so e.g. no IP address still returns the MAC address
				ifreq[k] = _ifinfo(sock, v, ifname)
			except OSError:  # interface missing or has no address of this type
				pass
	return ifreq


def getIfTransferredData(ifname):
	with open("/proc/net/dev", "r") as f:
		for line in f:
			name, sep, data = line.partition(":")
			if sep and name.strip() == ifname:  # exact match, so "eth0" does not match "veth0"
				data = data.split()
				return data[0], data[8]
	return "0", "0"


def getBoxUptime():
	try:
		with open("/proc/uptime") as f:
			seconds = int(f.readline().split('.')[0])
		return formatUptime(seconds)
	except (IOError, ValueError):
		return ''


def getEnigmaUptime():
	try:
		seconds = int(time() - ospath.getmtime("/etc/enigma2/profile"))
		return formatUptime(seconds)
	except OSError:
		return ''


def formatUptime(seconds):
	days, rest = divmod(seconds, 86400)
	hours, rest = divmod(rest, 3600)
	minutes, seconds = divmod(rest, 60)
	out = []
	if days:
		out.append(ngettext("%d day", "%d days", days) % days)
	if days or hours:
		out.append(ngettext("%d hour", "%d hours", hours) % hours)
	if days or hours or minutes:
		out.append(ngettext("%d minute", "%d minutes", minutes) % minutes)
	else:
		out.append(ngettext("%d second", "%d seconds", seconds) % seconds)
	return ", ".join(out)


# For modules that do "from About import about"
about = modules[__name__]
