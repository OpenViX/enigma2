from enigma import ext3TakeOverServiceMP3

from Components.config import ConfigSelectionNumber, ConfigYesNo, ConfigSubsection, ConfigSelection, config
from Components.SystemInfo import SystemInfo


def InitRecordingConfig():
	config.recording = ConfigSubsection()
	# actually this is "recordings always have priority". "Yes" does mean: don't ask. The RecordTimer will ask when value is 0.
	config.recording.asktozap = ConfigYesNo(default=True)
	config.recording.setstreamto1 = ConfigSelection(default=(), choices=[
		((), _("don't convert")),
		(("4097",), _("4097 only")),
		(("4097", "5001"), _("4097 + 5001")),
		(("4097", "5001", "5002"), _("4097 + 5001 + 5002")),
		(("4097", "5002"), _("4097 + 5002")),
		(("5001",), _("5001 only")),
		(("5001", "5002"), _("5001 + 5002")),
		(("5002",), _("5002 only"))])
	config.recording.iptv_single_connection = ConfigYesNo(default=False)
	# 4097 services are played by the built in 5002 (ffmpeg) player
	config.misc.ext3_4097 = ConfigYesNo(default=SystemInfo["FFPlayerFor4097Default"])

	def ext3For4097Changed(configElement):
		SystemInfo["FFPlayerFor4097"] = configElement.value and SystemInfo["Ext3Service"]
		if SystemInfo["Ext3Service"]:
			ext3TakeOverServiceMP3(configElement.value)

	config.misc.ext3_4097.addNotifier(ext3For4097Changed, immediate_feedback=False)
	# built in 5002 (ffmpeg) player, software decoding of audio formats the box cannot decode itself
	config.misc.ext3_mp3_swdec = ConfigYesNo(default=False)
	config.misc.ext3_wma_swdec = ConfigYesNo(default=False)
	config.misc.ext3_lpcm_injection = ConfigYesNo(default=False)
	config.misc.ext3_hisi_avplay = ConfigYesNo(default=False)
	config.misc.ext3_no_pcm_resampling = ConfigYesNo(default=False)
	# HE-AAC to AAC-LC: Must be enabled otherwise HE-AAC audio will always be silent
	config.misc.ext3_heaac_aaclc = ConfigYesNo(default=True)
	# seconds behind the live edge a live DASH stream starts, 0: chosen by FFmpeg, at least 12
	config.misc.ext3_dash_live_delay = ConfigSelection(default="0", choices=[("0", _("Automatic"))] + [(str(x), _("%d seconds") % x) for x in (4, 5, 6, 7, 8, 9, 10, 12, 15, 20, 30)])
	# writes the timeline of the FFPlayer to /tmp/ffplayer.log
	config.misc.ext3_debug = ConfigYesNo(default=False)
	config.recording.margin_before = ConfigSelectionNumber(min=0, max=120, stepwidth=1, default=3, wraparound=True)
	config.recording.margin_after = ConfigSelectionNumber(min=0, max=120, stepwidth=1, default=5, wraparound=True)
	config.recording.split_programme_minutes = ConfigSelectionNumber(min=0, max=30, stepwidth=1, default=15, wraparound=True)
	config.recording.ascii_filenames = ConfigYesNo(default=False)
	config.recording.keep_timers = ConfigSelectionNumber(min=1, max=120, stepwidth=1, default=7, wraparound=True)
	choicelist = [(0, _("Keep logs"))] + [(i, str(i)) for i in range(1, 14)]
	config.recording.keep_finished_timer_logs = ConfigSelection(default=0, choices=choicelist)
	config.recording.filename_composition = ConfigSelection(default="standard", choices=[
		("standard", _("Date first")),
		("event", _("Event name first")),
		("short", _("Short filenames")),
		("long", _("Long filenames"))])
	config.recording.offline_decode_delay = ConfigSelectionNumber(min=1, max=10000, stepwidth=10, default=1000, wraparound=True)
	config.recording.ecm_data = ConfigSelection(choices=[("normal", _("normal")), ("descrambled+ecm", _("descramble and record ecm")), ("scrambled+ecm", _("don't descramble, record ecm"))], default="normal")
	config.recording.record_icon_match = ConfigSelection(default="Sref + stream url", choices=[("Sref only", _("Sref only")), ("Sref + stream url", _("Sref + stream url"))])
