from Components.config import ConfigSelectionNumber, ConfigYesNo, ConfigSubsection, ConfigSelection, config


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
	# built in 5002 (ffmpeg) player, software decoding of audio formats the box cannot decode itself
	config.misc.ext3_aac_swdec = ConfigSelection(default=0, choices=[(0, _("Hardware")), (1, _("Software (LATM/ADTS)")), (2, _("Software (all AAC)"))])
	config.misc.ext3_ac3_swdec = ConfigYesNo(default=False)
	config.misc.ext3_eac3_swdec = ConfigYesNo(default=False)
	config.misc.ext3_dts_swdec = ConfigYesNo(default=False)
	config.misc.ext3_mp3_swdec = ConfigYesNo(default=False)
	config.misc.ext3_wma_swdec = ConfigYesNo(default=False)
	config.misc.ext3_downmix = ConfigYesNo(default=False)
	config.misc.ext3_lpcm_injection = ConfigYesNo(default=False)
	config.misc.ext3_no_pcm_resampling = ConfigYesNo(default=False)
	# HD audio the box can neither pass through nor decode: transcoded to Dolby Digital (+)
	config.misc.ext3_dts_ac3 = ConfigYesNo(default=False)
	config.misc.ext3_truehd_ac3 = ConfigYesNo(default=False)
	config.misc.ext3_dts_eac3 = ConfigYesNo(default=False)
	config.misc.ext3_truehd_eac3 = ConfigYesNo(default=False)
	config.misc.ext3_heaac_aaclc = ConfigYesNo(default=False)
	# Vu+ Ultimo4K / Duo4KSE: AC3+ passthrough fix (btaudio toggle after the start), as in serviceapp
	config.misc.ext3_passthrough_fix = ConfigYesNo(default=False)
	config.misc.ext3_passthrough_fix_delay = ConfigSelection(default=0, choices=[(i, "%d ms" % i) for i in range(0, 3100, 100)])
	# writes the timeline of the built in player to /tmp/ext3player.log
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
