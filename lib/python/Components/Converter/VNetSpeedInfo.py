# -*- coding: utf-8 -*-


# This plugin is free software, you are allowed to
# modify it (if you keep the license),
# but you are not allowed to distribute/publish
# it without source code (this version and your modifications).
# This means you also have to distribute
# source code of your modifications.
#
#
#######################################################################
#
# NetSpeedInfo for VU+
# Coded by markusw (c) 2013
# www.vuplus-support.org
#
#######################################################################

from time import monotonic

from Components.Converter.Converter import Converter
from Components.Element import cached
from Components.Converter.Poll import Poll


# /proc/net/dev fields after the interface name
RX_BYTES, RX_ERRORS, RX_DROPPED, TX_BYTES, TX_ERRORS, TX_DROPPED = 0, 2, 3, 8, 10, 11
MB = 1024 * 1024


class VNetSpeedInfo(Poll, Converter):
	# speeds are per second, totals are megabytes since the last restart
	# RC/TM types show LAN if there is LAN traffic, otherwise WLAN
	OUTPUTS = {
		"RCL": ("%3.1fMb/s", "lan", "rx_mbit"),
		"TML": ("%3.1fMb/s", "lan", "tx_mbit"),
		"RCW": ("%3.1fMb/s", "wlan", "rx_mbit"),
		"TMW": ("%3.1fMb/s", "wlan", "tx_mbit"),
		"RCLT": ("%d", "lan", "rx_total"),
		"TMLT": ("%d", "lan", "tx_total"),
		"RCWT": ("%d", "wlan", "rx_total"),
		"TMWT": ("%d", "wlan", "tx_total"),
		"RCL_MB": ("%3.1fMb/s", "lan", "rx_mbyte"),
		"TML_MB": ("%3.1fMb/s", "lan", "tx_mbyte"),
		"RCW_MB": ("%3.1fMb/s", "wlan", "rx_mbyte"),
		"TMW_MB": ("%3.1fMb/s", "wlan", "tx_mbyte"),
		"RC": ("%3.1fMb/s", "net", "rx_mbit"),
		"TM": ("%3.1fMb/s", "net", "tx_mbit"),
		"RCT": ("%d", "net", "rx_total"),
		"TMT": ("%d", "net", "tx_total"),
		"RC_MB": ("%3.1fMb/s", "net", "rx_mbyte"),
		"TM_MB": ("%3.1fMb/s", "net", "tx_mbyte"),
		"ERR_RCL": ("%d", "lan", "rx_errors"),
		"ERR_TML": ("%d", "lan", "tx_errors"),
		"DRO_RCL": ("%d", "lan", "rx_dropped"),
		"DRO_TML": ("%d", "lan", "tx_dropped"),
		"ERR_RCW": ("%d", "wlan", "rx_errors"),
		"ERR_TMW": ("%d", "wlan", "tx_errors"),
		"DRO_RCW": ("%d", "wlan", "rx_dropped"),
		"DRO_TMW": ("%d", "wlan", "tx_dropped"),
	}

	def __init__(self, type, update_interval=1000):
		Poll.__init__(self)
		self.poll_interval = 1500
		self.poll_enabled = True
		Converter.__init__(self, type)
		self.type = type
		self.previous = {}  # "lan"/"wlan": (time, rx bytes, tx bytes)
		self.lastpoll = 0
		self.lasttext = ""

	def readCounters(self):
		counters = {"lan": [0] * 12, "wlan": [0] * 12}
		with open("/proc/net/dev") as f:
			for line in f.readlines()[2:]:
				name, sep, values = line.partition(":")
				name = name.strip()
				if name.startswith("eth"):
					kind = "lan"
				elif name.startswith(("wlan", "ra", "wifi")):
					kind = "wlan"
				else:
					continue
				for i, value in enumerate(values.split()[:12]):
					counters[kind][i] += int(value)
		return counters

	def getStats(self, kind, values, now):
		rx, tx = values[RX_BYTES], values[TX_BYTES]
		rx_rate = tx_rate = 0
		if kind in self.previous:
			then, prev_rx, prev_tx = self.previous[kind]
			if now > then:
				rx_rate = (rx - prev_rx) / (now - then)
				tx_rate = (tx - prev_tx) / (now - then)
		self.previous[kind] = (now, rx, tx)
		return {
			"active": rx + tx > 0,
			"rx_mbit": rx_rate * 8 / MB,
			"tx_mbit": tx_rate * 8 / MB,
			"rx_mbyte": rx_rate / MB,
			"tx_mbyte": tx_rate / MB,
			"rx_total": rx // MB,
			"tx_total": tx // MB,
			"rx_errors": values[RX_ERRORS],
			"tx_errors": values[TX_ERRORS],
			"rx_dropped": values[RX_DROPPED],
			"tx_dropped": values[TX_DROPPED],
		}

	@cached
	def getText(self):
		now = monotonic()
		# a read soon after the last one would work the speeds out over too
		# short a time, so show the last result until the next poll
		if self.lastpoll and now - self.lastpoll < 0.5:
			return self.lasttext
		self.lastpoll = now
		self.lasttext = self.formatText(now)
		return self.lasttext

	def formatText(self, now):
		stats = {kind: self.getStats(kind, values, now) for kind, values in self.readCounters().items()}
		lan, wlan = stats["lan"]["active"], stats["wlan"]["active"]
		if self.type == "NET_TYP":
			return {(True, True): "LAN+WLAN", (True, False): "LAN", (False, True): "WLAN"}.get((lan, wlan), "NONE")
		if self.type not in self.OUTPUTS:
			return ""
		fmt, kind, key = self.OUTPUTS[self.type]
		if kind == "net":
			kind = "wlan" if wlan and not lan else "lan"
		return fmt % stats[kind][key]

	text = property(getText)

	def changed(self, what):
		if what[0] == self.CHANGED_POLL:
			Converter.changed(self, what)
