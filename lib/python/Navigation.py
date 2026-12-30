from os.path import exists
from time import time

from enigma import eServiceCenter, eServiceReference, eTimer, pNavigation, getBestPlayableServiceReference, iPlayableService, setPreferredTuner, eDVBLocalTimeHandler, iRecordableServicePtr

from Components.config import config
from Components.ParentalControl import parentalControl
from Components.Sources.StreamService import StreamServiceList
from Components.SystemInfo import SystemInfo
from Screens.InfoBar import InfoBar
from Screens.InfoBarGenerics import streamrelay
from Components.ServicePlayer import serviceplayer
import Screens.Standby
from ServiceReference import ServiceReference  # noqa: F401
from Tools.BoundFunction import boundFunction
from Tools.StbHardware import getFPWasTimerWakeup
import NavigationInstance
import PowerTimer
import RecordTimer

# TODO: remove pNavgation, eNavigation and rewrite this stuff in python.


class Navigation:
	playServiceExtensions = []
	recordServiceExtensions = []

	def __init__(self, nextRecordTimerAfterEventActionAuto=False, nextPowerManagerAfterEventActionAuto=False):
		if NavigationInstance.instance is not None:
			raise NavigationInstance.instance

		NavigationInstance.instance = self
		self.ServiceHandler = eServiceCenter.getInstance()

		self.pnav = pNavigation()
		self.pnav.m_event.get().append(self.dispatchEvent)
		self.pnav.m_record_event.get().append(self.dispatchRecordEvent)
		self.event = []
		self.record_event = []
		self.currentlyPlayingServiceReference = None
		self.currentlyPlayingServiceOrGroup = None
		self.currentlyPlayingService = None
		self.originalPlayingServiceReference = None
		self.currentServiceIsStreamRelay = False
		self.skipServiceReferenceReset = False
		self.retryServicePlayCount = 0
		self.retryServicePlayTimer = eTimer()
		self._playRestTimer = eTimer()
		self._playRestTimer.callback.append(self._playServiceRestDeferred)
		self._playRestArgs = None
		self._deferredRealPlay = None
		self.RecordTimer = RecordTimer.RecordTimer()
		self.PowerTimer = PowerTimer.PowerTimer()
		self.__wasTimerWakeup = False
		self.__nextRecordTimerAfterEventActionAuto = nextRecordTimerAfterEventActionAuto
		self.__nextPowerManagerAfterEventActionAuto = nextPowerManagerAfterEventActionAuto
		if getFPWasTimerWakeup():
			self.__wasTimerWakeup = True
			self._processTimerWakeup()

	def _processTimerWakeup(self):
		now = time()
		wakeup = ""
		timeHandlerCallbacks = eDVBLocalTimeHandler.getInstance().m_timeUpdated.get()
		if self.__nextRecordTimerAfterEventActionAuto and now < eDVBLocalTimeHandler.timeOK:  # 01.01.2004
			print("[Navigation] RECTIMER: wakeup to standby but system time not set.")
			if self._processTimerWakeup not in timeHandlerCallbacks:
				timeHandlerCallbacks.append(self._processTimerWakeup)
			return
		if self._processTimerWakeup in timeHandlerCallbacks:
			timeHandlerCallbacks.remove(self._processTimerWakeup)

		if self.__nextRecordTimerAfterEventActionAuto and abs(self.RecordTimer.getNextRecordingTime() - now) <= 360:
			wakeup = "/tmp/was_rectimer_wakeup"  # set wakeup flags as RecordTimer woke the box to record, place the box in standby.
		elif self.__nextPowerManagerAfterEventActionAuto:
			wakeup = "/tmp/was_powertimer_wakeup"  # set wakeup flags as a PowerTimer WakeToStandby was actioned.
		if wakeup:
			open(f"{wakeup}", "w").write("1")  # set wakeup timer type
			if exists(f"{wakeup}"):
				print(f"[Navigation] TIMER: wakeup to standby detected, flag set: {wakeup}.")
			open("/tmp/was_cectimer_wakeup", "w").write("1")  # tell Cec was timer wakeup, so don't issue Standby to TV
			self.standbytimer = eTimer()
			self.standbytimer.callback.append(self.gotostandby)
			self.standbytimer.start(15000, True)

	def wasTimerWakeup(self):
		return self.__wasTimerWakeup

	def pluginTimerWakeupName(self):
		return self.wasTimerWakeup() and config.misc.pluginWakeupName.value or None

	def clearPluginTimerWakeupName(self):
		config.misc.pluginWakeupName.value = ""

	def gotostandby(self):
		print("[Navigation] TIMER: now entering standby")
		import Tools.Notifications
		Tools.Notifications.AddNotification(Screens.Standby.Standby)

	def dispatchEvent(self, i):
		for x in self.event:
			x(i)
		if i == iPlayableService.evEnd:
			if not self.skipServiceReferenceReset:
				self.currentlyPlayingServiceReference = None
				self.currentlyPlayingServiceOrGroup = None
			self.currentlyPlayingService = None

	def dispatchRecordEvent(self, rec_service, event):
		# print "record_event", rec_service, event
		for x in self.record_event:
			try:
				x(rec_service, event)
			except:
				pass

	def restartService(self):
		self.playService(self.currentlyPlayingServiceOrGroup, forceRestart=True)

	def _cancelRetryTimer(self):
		# Ensure any previous timer is cancelled irrespective of code path through
		# playService(). Also, remove any pending timer on calling stopService().
		self.retryServicePlayTimer.stop()
		self.retryServicePlayTimer.callback.clear()

	def _armRetryTimer(self, delay_ms, ref, checkParentalControl, forceRestart, adjust):
		self._cancelRetryTimer()
		self.retryServicePlayTimer.callback.append(boundFunction(self.playService, ref, checkParentalControl, forceRestart, adjust))
		self.retryServicePlayTimer.start(delay_ms, True)

	def playService(self, ref, checkParentalControl=True, forceRestart=False, adjust=True, event=None):
		self._cancelRetryTimer()
		self._playRestArgs = None

		if exists("/proc/stb/lcd/symbol_signal") and hasattr(config.lcd, "mode"):
			open("/proc/stb/lcd/symbol_signal", "w").write("1" if ref and "0:0:0:0:0:0:0:0:0" not in ref.toString() and config.lcd.mode.value else "0")

		# Some plugins send None as ref becasue want to shutdown enigma play system.
		# So we have to stop current service if someone send None.
		if ref is None:
			self.stopService()
			return 0

		InfoBarInstance = InfoBar.instance

		current_service_source = None
		if InfoBarInstance:
			current_service_source = InfoBarInstance.session.screen["CurrentService"]

		oldref = self.currentlyPlayingServiceOrGroup
		if oldref is not None:
			if InfoBarInstance and current_service_source:
				current_service_source.newService(False)
			self.retryServicePlayCount = 0

		is_async_play = False

		if ref and oldref and ref == oldref and not forceRestart:
			print("[Navigation] ignore request to play already running service(1)")
			return 1
		print("[Navigation] playing ref", ref and ref.toString())

		self.currentlyPlayingServiceReference = ref
		self.currentlyPlayingServiceOrGroup = ref
		self.originalPlayingServiceReference = ref

		if InfoBarInstance and current_service_source:
			current_service_source.newService(ref)
			InfoBarInstance.session.screen["Event_Now"].updateSource(self.currentlyPlayingServiceReference)
			InfoBarInstance.session.screen["Event_Next"].updateSource(self.currentlyPlayingServiceReference)
			InfoBarInstance.serviceStarted()

		# Let the InfoBar paint first: the work below (parental check, extensions, servicelist
		# setCurrent, ...) is synchronous and would otherwise delay the initial infobar show.
		if InfoBarInstance and current_service_source and InfoBarInstance.execing and InfoBarInstance.shown is False and config.usage.show_infobar_on_zap.value:
			self._playRestArgs = (ref, oldref, InfoBarInstance, checkParentalControl, forceRestart, adjust, event)
			self._playRestTimer.start(1, True)
			return 0
		return self._playServiceRest(ref, oldref, InfoBarInstance, checkParentalControl, forceRestart, adjust, event)

	def _playServiceRestDeferred(self):
		args = self._playRestArgs
		self._playRestArgs = None
		if args is not None:
			self._playServiceRest(*args)

	def _playServiceRest(self, ref, oldref, InfoBarInstance, checkParentalControl, forceRestart, adjust, event):
		is_async_play = False
		if not checkParentalControl or parentalControl.isServicePlayable(ref, boundFunction(self.playService, checkParentalControl=False, forceRestart=forceRestart, adjust=adjust)):
			if ref.flags & eServiceReference.isGroup:
				oldref = self.currentlyPlayingServiceReference or eServiceReference()
				playref = getBestPlayableServiceReference(ref, oldref)
				print("[Navigation] playref", playref)
				if playref and oldref and playref == oldref and not forceRestart:
					print("[Navigation] ignore request to play already running service(2)")
					return 1
				if not playref:
					alternativeref = getBestPlayableServiceReference(ref, eServiceReference(), True)
					self.stopService()
					if alternativeref and self.pnav:
						self.currentlyPlayingServiceReference = alternativeref
						self.currentlyPlayingServiceOrGroup = ref
						if self.pnav.playService(alternativeref):
							print("[Navigation] Failed to start: ", alternativeref.toString())
							self.currentlyPlayingServiceReference = None
							self.currentlyPlayingServiceOrGroup = None
							if oldref and "://" in oldref.getPath():
								print("[Navigation] Streaming was active -> try again")  # use timer to give the streamserver the time to deallocate the tuner
								self._armRetryTimer(500, ref, checkParentalControl, forceRestart, adjust)
						else:
							print("[Navigation] alternative ref as simulate: ", alternativeref.toString())
					return 0
				elif checkParentalControl and not parentalControl.isServicePlayable(playref, boundFunction(self.playService, checkParentalControl=False)):
					if self.currentlyPlayingServiceOrGroup and InfoBarInstance and InfoBarInstance.servicelist.servicelist.setCurrent(self.currentlyPlayingServiceOrGroup, adjust):
						self.currentlyPlayingServiceOrGroup = InfoBarInstance.servicelist.servicelist.getCurrent()
					return 1
			else:
				playref = ref
			if self.pnav:
				if SystemInfo["FCCactive"]:
					self.skipServiceReferenceReset = True

				self.currentlyPlayingServiceReference = playref
				playref, is_stream_relay = streamrelay.streamrelayChecker(playref)

				playref_str_orig = playref.toString()
				for f in Navigation.playServiceExtensions:
					ret = f(self, playref, event, InfoBarInstance)
					if isinstance(ret, (ServiceReference, eServiceReference)):
						playref = ret
					else:
						playref, is_async_play = ret
					if is_async_play or playref.toString() != playref_str_orig:
						break
				serviceplayer.follow(self.currentlyPlayingServiceReference, playref)

				self.currentlyPlayingServiceOrGroup = ref

				if InfoBarInstance and InfoBarInstance.servicelist.servicelist.setCurrent(ref, adjust):
					self.currentlyPlayingServiceOrGroup = InfoBarInstance.servicelist.servicelist.getCurrent()
				setPriorityFrontend = False
				if SystemInfo["DVB-T_priority_tuner_available"] or SystemInfo["DVB-C_priority_tuner_available"] or SystemInfo["DVB-S_priority_tuner_available"] or SystemInfo["ATSC_priority_tuner_available"]:
					str_service = playref.toString()
					if "%3a//" not in str_service and not str_service.rsplit(":", 1)[1].startswith("/"):
						type_service = playref.getUnsignedData(4) >> 16
						if type_service == 0xEEEE:
							if SystemInfo["DVB-T_priority_tuner_available"] and config.usage.frontend_priority_dvbt.value != "-2":
								if config.usage.frontend_priority_dvbt.value != config.usage.frontend_priority.value:
									setPreferredTuner(int(config.usage.frontend_priority_dvbt.value))
									setPriorityFrontend = True
							if SystemInfo["ATSC_priority_tuner_available"] and config.usage.frontend_priority_atsc.value != "-2":
								if config.usage.frontend_priority_atsc.value != config.usage.frontend_priority.value:
									setPreferredTuner(int(config.usage.frontend_priority_atsc.value))
									setPriorityFrontend = True
						elif type_service == 0xFFFF:
							if SystemInfo["DVB-C_priority_tuner_available"] and config.usage.frontend_priority_dvbc.value != "-2":
								if config.usage.frontend_priority_dvbc.value != config.usage.frontend_priority.value:
									setPreferredTuner(int(config.usage.frontend_priority_dvbc.value))
									setPriorityFrontend = True
							if SystemInfo["ATSC_priority_tuner_available"] and config.usage.frontend_priority_atsc.value != "-2":
								if config.usage.frontend_priority_atsc.value != config.usage.frontend_priority.value:
									setPreferredTuner(int(config.usage.frontend_priority_atsc.value))
									setPriorityFrontend = True
						else:
							if SystemInfo["DVB-S_priority_tuner_available"] and config.usage.frontend_priority_dvbs.value != "-2":
								if config.usage.frontend_priority_dvbs.value != config.usage.frontend_priority.value:
									setPreferredTuner(int(config.usage.frontend_priority_dvbs.value))
									setPriorityFrontend = True

				# Defer the actual stop+play to the next event-loop iteration so the
				# InfoBar repaint (triggered by the early newService/updateSource calls
				# above) can execute before the synchronous evEnd/evStart chains fire.
				self._pendingPlay = {
					"playref": playref, "ref": ref, "is_async_play": is_async_play,
					"is_stream_relay": is_stream_relay, "setPriorityFrontend": setPriorityFrontend,
					"InfoBarInstance": InfoBarInstance, "oldref": oldref,
					"checkParentalControl": checkParentalControl, "forceRestart": forceRestart,
					"adjust": adjust, "event": event,
					# Save the post-setCurrent value so _executePendingPlay can restore it
					# after evEnd (fired by pnav.stopService) clears currentlyPlaying*.
					"serviceOrGroup": self.currentlyPlayingServiceOrGroup,
				}
				if not hasattr(self, "_pendingPlayTimer"):
					self._pendingPlayTimer = eTimer()
					self._pendingPlayTimer.callback.append(self._executePendingPlay)
				else:
					self._pendingPlayTimer.stop()
				# A 0 ms timer can fire before the pending InfoBar repaint is processed, so the
				# blocking stop/play chain delays the infobar. Give the repaint a short head start.
				self._pendingPlayTimer.start(25, True)
				return 0
		elif oldref and InfoBarInstance and InfoBarInstance.servicelist.servicelist.setCurrent(ref, adjust):
			self.currentlyPlayingServiceOrGroup = InfoBarInstance.servicelist.servicelist.getCurrent()
		return 1

	def _executePendingPlay(self):
		p = getattr(self, "_pendingPlay", None)
		if p is None or not self.pnav:
			return
		del self._pendingPlay

		playref = p["playref"]
		ref = p["ref"]
		is_async_play = p["is_async_play"]
		is_stream_relay = p["is_stream_relay"]
		setPriorityFrontend = p["setPriorityFrontend"]
		InfoBarInstance = p["InfoBarInstance"]
		oldref = p["oldref"]
		checkParentalControl = p["checkParentalControl"]
		forceRestart = p["forceRestart"]
		adjust = p["adjust"]

		if not SystemInfo["FCCactive"]:
			self.pnav.stopService()

		# Restore the service references that evEnd (fired inside stopService) just
		# cleared.  This mirrors the original synchronous code where these were
		# assigned *after* pnav.stopService() so that callers such as movieSelected()
		# always find a valid getCurrentlyPlayingServiceOrGroup() value.
		self.currentlyPlayingServiceReference = p["playref"]
		self.currentlyPlayingServiceOrGroup = p["serviceOrGroup"]

		if SystemInfo["FCCactive"] and "%3a//" in ref.toString() and not is_stream_relay:
			self.pnav.stopService()

		if config.misc.softcam_streamrelay_delay.value and self.currentServiceIsStreamRelay:
			self.currentServiceIsStreamRelay = False
			self.currentlyPlayingServiceReference = None
			self.currentlyPlayingServiceOrGroup = None
			self.retryServicePlayCount = 1  # Pre-arm retry cycle in case play fails after delay.
			print("[Navigation] Streamrelay was active -> delay the zap till tuner is freed")
			self._armRetryTimer(config.misc.softcam_streamrelay_delay.value, ref, checkParentalControl, forceRestart, adjust)
		elif not is_async_play and self.pnav.playService(playref):
			self.currentlyPlayingServiceReference = None
			self.originalPlayingServiceReference = None
			self.currentlyPlayingServiceOrGroup = None
			if oldref and "://" in oldref.getPath():
				self.retryServicePlayCount = 1  # Start retry cycle for stream relay tuner deallocation.
			if 0 < self.retryServicePlayCount <= 20:
				print(f"[Navigation] Streaming was active -> try again (attempt {self.retryServicePlayCount}).")  # Use timer to give the stream server the time to deallocate the tuner.
				self._armRetryTimer(500, ref, checkParentalControl, forceRestart, adjust)
				self.retryServicePlayCount += 1
			elif self.retryServicePlayCount > 20:
				print(f"[Navigation] Gave up retrying after {self.retryServicePlayCount - 1} attempts.")
				self.retryServicePlayCount = 0
		else:
			self.retryServicePlayCount = 0

		self.skipServiceReferenceReset = False
		if setPriorityFrontend:
			setPreferredTuner(int(config.usage.frontend_priority.value))
		if self.currentlyPlayingServiceReference and self.currentlyPlayingServiceReference.toString() in streamrelay.data:
			self.currentServiceIsStreamRelay = True
		if InfoBarInstance and "%3a//" in playref.toString() and not is_async_play:
			self.originalPlayingServiceReference = None
			InfoBarInstance.serviceStarted()

		# A dynamic (async) service resolver may have answered before this deferred play ran
		# (see playRealService in the IPTV plugin); start the resolved ref now.
		deferred = self._deferredRealPlay
		self._deferredRealPlay = None
		if deferred is not None and is_async_play and hasattr(self, "playRealService"):
			self.playRealService(deferred)

	def getCurrentlyPlayingServiceReference(self):
		return self.currentlyPlayingServiceReference

	def getCurrentlyPlayingServiceOrGroup(self):
		return self.currentlyPlayingServiceOrGroup

	def getCurrentServiceReferenceOriginal(self):
		return self.originalPlayingServiceReference or self.currentlyPlayingServiceOrGroup

	def recordService(self, ref, simulate=False):
		service = None
		if not simulate:
			print("[Navigation] recording service:", (ref and ref.toString()))
		if ref:
			if ref.flags & eServiceReference.isGroup:
				ref = getBestPlayableServiceReference(ref, eServiceReference(), simulate)
			ref = streamrelay.streamrelayChecker(ref)[0]
			source_ref = ref
			for f in Navigation.recordServiceExtensions:
				ref = f(self, ref)
			serviceplayer.follow(source_ref, ref)
			service = ref and self.pnav and self.pnav.recordService(ref, simulate)
			if service is None:
				print("[Navigation] record returned non-zero")
		return service

	def stopRecordService(self, service):
		ret = -1
		if service and isinstance(service, iRecordableServicePtr):
			ret = self.pnav and self.pnav.stopRecordService(service)
		return ret

	def getRecordings(self, simulate=False):
		recs = self.pnav and self.pnav.getRecordings(simulate)
		if not simulate and StreamServiceList:
			for rec in recs[:]:
				if rec.__deref__() in StreamServiceList:
					recs.remove(rec)
		return recs

	def getCurrentService(self):
		if not self.currentlyPlayingService:
			self.currentlyPlayingService = self.pnav and self.pnav.getCurrentService()
		return self.currentlyPlayingService

	def stopService(self):
		# Cancel any deferred play so it cannot restart the service after an
		# explicit stop (e.g. when Movie Selection or another screen stops live TV).
		self._deferredRealPlay = None
		self._playRestArgs = None
		self._playRestTimer.stop()
		if hasattr(self, "_pendingPlayTimer"):
			self._pendingPlayTimer.stop()
		self.__dict__.pop("_pendingPlay", None)
		self._cancelRetryTimer()
		if self.pnav:
			self.pnav.stopService()
		self.currentlyPlayingServiceReference = None
		self.currentlyPlayingServiceOrGroup = None
		if exists("/proc/stb/lcd/symbol_signal"):
			open("/proc/stb/lcd/symbol_signal", "w").write("0")

	def pause(self, p):
		return self.pnav and self.pnav.pause(p)

	def shutdown(self):
		self.RecordTimer.shutdown()
		self.PowerTimer.shutdown()
		self.ServiceHandler = None
		self.pnav = None

	def stopUserServices(self):
		self.stopService()
