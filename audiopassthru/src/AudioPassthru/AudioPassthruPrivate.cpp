/*
FxSound
Copyright (C) 2025  FxSound LLC

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU Affero General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU Affero General Public License for more details.

You should have received a copy of the GNU Affero General Public License
along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

//#include "stdafx.h"
#include "u_AudioPassthru.h"
#include "sndDevices.h"
#include "MasterVolume.h"
#include "OwedVolume.h"
#include <algorithm>
#include <cstring>
#include <mmsystem.h>
#include <avrt.h>

#pragma comment(lib, "winmm.lib")
#pragma comment(lib, "avrt.lib")

// BetterFxSound: CreateWaitableTimerExW() flag, Windows 10 1803 and later (older versions refuse it, see processingThread()).
static const DWORD kCreateWaitableTimerHighResolution = 0x00000002;

/*
* BetterFxSound: opts the process out of power throttling (EcoQoS), Windows 10 1709 and later. While FxSound has no
* visible window and plays nothing (the audio paused), Windows may run its threads on efficiency cores at low clock
* speed, and the processing and render threads then woke late when the audio resumed: clicks, mostly on the
* additional outputs. SetProcessInformation() is looked up at run time (Windows 7 has none); ProcessPowerThrottling
* and its state are declared here so this builds whatever the SDK's target version.
*/
static void disableProcessPowerThrottling()
{
	struct PowerThrottlingState
	{
		ULONG Version;
		ULONG ControlMask;
		ULONG StateMask;
	};
	typedef BOOL (WINAPI *SetProcessInformationFn)(HANDLE, int, LPVOID, DWORD);
	const int kProcessPowerThrottling = 4;							// PROCESS_INFORMATION_CLASS
	const ULONG kPowerThrottlingVersion = 1;						// PROCESS_POWER_THROTTLING_CURRENT_VERSION
	const ULONG kPowerThrottlingExecutionSpeed = 0x1;				// PROCESS_POWER_THROTTLING_EXECUTION_SPEED
	const ULONG kPowerThrottlingIgnoreTimerResolution = 0x4;		// PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION (Windows 11)

	HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
	if (kernel32 == NULL)
		return;
	SetProcessInformationFn set_process_information = reinterpret_cast<SetProcessInformationFn>(GetProcAddress(kernel32, "SetProcessInformation"));
	if (set_process_information == nullptr)
		return;

	// The timer resolution part is refused before Windows 11: then the execution speed alone.
	PowerThrottlingState state = { kPowerThrottlingVersion, kPowerThrottlingExecutionSpeed | kPowerThrottlingIgnoreTimerResolution, 0 };
	if (!set_process_information(GetCurrentProcess(), kProcessPowerThrottling, &state, sizeof(state)))
	{
		state.ControlMask = kPowerThrottlingExecutionSpeed;
		set_process_information(GetCurrentProcess(), kProcessPowerThrottling, &state, sizeof(state));
	}
}

#define DFXG_SND_SERVER_KILL_THREAD_TIMEOUT_MSECS		  3000
#define DFXG_SND_SERVER_KILL_THREAD_WAIT_PER_LOOP_MSECS   50
#define DFXG_TRUNCATED_DRIVER_TEXT_LENGTH			      50

// See https://stackoverflow.com/questions/6472948/converting-member-function-pointer-to-timerproc
//std::map<UINT_PTR, AudioPassthru*> AudioPassthru::m_AudioPassthruClassMap;  //definition

// According to Paul's note, sndDevice handle must be declared statically.
// He didn't explain fully why (something to do with device event callbacks) 
// but without doing this I was getting access violiation excpeiotn in MMDevApi.dll so 
// there is some truth to it.
sndDevicesHdlType AudioPassthruPrivate::s_sndDevices_;
AudioPassthruCallback* AudioPassthruPrivate::s_callback_ = nullptr;
std::atomic<LONG> AudioPassthruPrivate::s_device_change_count_{ 0 };

AudioPassthruPrivate::AudioPassthruPrivate()
{
	hp_sndDevices_ = (PT_HANDLE *)&(s_sndDevices_);
	main_delay_buffer_.assign((size_t)kMainDelayFrames * kMainDelayChannels, 0.0f);
	//hp_sndDevices_ = hp_sndDevices;
	hProcessingThread_ = NULL;
	ProcessingThreadID_ = (DWORD)0;
	i_kill_processing_thread_ = IS_FALSE;
	swprintf(wcp_playback_device_guid_, PT_MAX_GENERIC_STRLEN, L"");
	b_no_valid_snd_device_dialog_shown_ = false;
	debug_ = IS_TRUE;

	disableProcessPowerThrottling();
}

AudioPassthruPrivate::~AudioPassthruPrivate()
{
	if (!shut_down_)
		(void)shutdown();
}

/*
* FUNCTION: shutdown()
* DESCRIPTION: BetterFxSound. What the destructor did: stops the delay measurement, the additional outputs and the
* processing thread, hands the devices back. Runs once. Returns false if the processing thread may still be running (it
* did not stop within its timeout, stuck in a WASAPI call on a hung device): it uses this object on every block
* (the router, the carrier's delay line, the atomics), so the object must then be left allocated (~AudioPassthru()).
* Its members used to be destroyed under it, and the crash at exit relaunched FxSound after the user had quit it.
*/
bool AudioPassthruPrivate::shutdown()
{
	int i_result_flag;
	int i_timed_out;

	if (shut_down_)
		return shutdown_safe_;
	shut_down_ = true;

	/* BetterFxSound: stop a running delay measurement first, before anything it uses goes. Waited for with a bound: a
	   stream call that a device driver never returns from hung FxSound's exit (and the installer's updates) for good.
	   Such a thread then no longer touches this object (DelayCalibration::shutdown()), and its own is left allocated. */
	if (!calibration_->shutdown(kCalibrationExitWaitMs))
		(void)calibration_.release();	// Left allocated on purpose

	if (hp_sndDevices_ == NULL)
		return true;

	/* BetterFxSound: close the additional outputs first. The router stops driving
	   them before they are removed: an output whose render thread outlives the wait for it then hands its device back itself when it
	   exits, after this sweep's chance (it left that to a sweep of processTimer(), which no longer runs). */
	multi_output_.setDriven(false);
	multi_output_.stopAll();

	/* If the processing thread is running, kill it. BetterFxSound: it could not be stopped (the capture could not be
	   stopped, or it did not end in time): it may still run, so this object is left allocated (see above). */
	if (killProcessingThread(&i_timed_out) != OKAY)
	{
		// BetterFxSound: the DSP belongs to the controller, which is destroyed after this returns (this object is not):
		// the thread stops at its next block instead of using it (threadWorker()).
		dsp_released_.store(true);
		shutdown_safe_ = false;
		return false;
	}

	/* If the killing of processing attempt timed out, then we can't do anything else */
	if (i_timed_out)
	{
		dsp_released_.store(true);
		shutdown_safe_ = false;
		return false;
	}

	/* Disable volume callbacks before switching devices to prevent the DFX driver's
	   volume state reset from propagating to the real speakers during shutdown. */
	s_sndDevices_.ignoreVolumeCallbacks = TRUE;

	/*
	* Change the default soundcard to not be the DFX virtual one but instead the proper real one.
	* BetterFxSound: when the devices were already handed back (FxSound off), only if the virtual device is the Windows
	* default again: the user may have picked another default since, which must not be replaced by the old carrier
	* at exit (the rule FxController::powerOn(false) follows). A failure no longer skips the hand-back below.
	*/
	bool handed_back;
	{
		std::lock_guard<std::mutex> lock(config_mutex_);
		handed_back = handed_back_;
	}
	BOOL virtual_is_default = TRUE;
	if (handed_back && sndDevicesGetVirtualDeviceIsDefault(hp_sndDevices_, &virtual_is_default) != OKAY)
		virtual_is_default = FALSE;
	if (!handed_back || virtual_is_default)
		(void)sndDevicesRestoreDefaultDevice(hp_sndDevices_, &i_result_flag);

	/* BetterFxSound: anything still owed to a present device goes back on it at exit */
	handBackUnusedDevices(std::vector<std::wstring>());

	/*
	* Disable the virtual soundcard
	* NOTE: FOR NOW WE DON'T DO THE DISABLE BECAUSE THIS CAN CAUSE PROBLEMS
	*/
	/*
	if (sndDevicesSetDeviceEnabledStatus(cast_handle->snd_server.hp_sndDevices,
	SND_DEVICES_VIRTUAL_PLAYBACK_DFX, FALSE,  &i_result_flag) != OKAY)
	return(NOT_OKAY);
	*/

	/* Free the data allocated inside the sndDevices_hdl (NOTE: Does not free up structure) */
	if (sndDevicesFree(hp_sndDevices_) != OKAY)
		return true;

	hp_sndDevices_ = NULL;
	return true;
}

int AudioPassthruPrivate::init()
{
	int status_flag;
	
	/* Initialize the handle */
	if (sndDevicesInit(this->hp_sndDevices_, NULL, SND_DEVICES_INIT_FOR_PROCESSING, debug_, &status_flag) != OKAY)
		return(NOT_OKAY);

	s_sndDevices_.deviceChangeCallback = onDeviceChange;

	if (status_flag != SND_DEVICES_DEVICE_OPERATION_COMPLETED)
	{
		// Its possible that the audio system was in transition and returned a not ready status that caused us to arrive here.
		// The timer will force a call to sndDevicesReInit on first play attempt so there is no need to call it here, this section should only deal with fatal errors.
		if (debug_)
		{
			//swprintf(cast_handle->wcp_msg1, 2048, L"dfxg_SndServerInit(): sndDevicesInit failed, status_flag = %d", status_flag);
			//(cast_handle->slout1)->Message_Wide(FIRST_LINE, cast_handle->wcp_msg1);
		}

		// Fatal errors.
		if (status_flag == SND_DEVICES_MP3_DLL_LOAD_FAILED)
		{
			// We were unable to load the MP3 decoding dll (only applies to MR), in addition to putting trace statement here we may want to add message box to user here.
		}
	}

	/* Initialize code for fixing the case of HDMI monitors being plugged in */
	//if (dfxg_SndServerHdmiFixInit(hp_dfxg) != OKAY)
		//return(NOT_OKAY);

	//pDspProcessingModule_->init();

	return(OKAY);
}

void AudioPassthruPrivate::setDspProcessingModule(DfxDsp* p_dfx_dsp)
{
	p_dfx_dsp_ = p_dfx_dsp;
}


std::vector<SoundDevice> AudioPassthruPrivate::getSoundDevices(bool active_devices)
{
	if (checkDeviceChanges())
	{
		sndDevices_GetAll(hp_sndDevices_, &(s_sndDevices_.totalNumDevices));
	}

	sndDeviceHandleToSoundDevices(active_devices);
	return sound_devices_;
}

int AudioPassthruPrivate::sndDeviceHandleToSoundDevices(bool active_devices)
{
	int i_resultFlag;
	// BetterFxSound: start empty. The user selected device is never read, and was compared uninitialized.
	wchar_t wcp_user_seleted_playback_device_guid[PT_MAX_GENERIC_STRLEN] = { 0 };
	wchar_t wcp_targeted_real_playback_device_guid[PT_MAX_GENERIC_STRLEN] = { 0 };
	wchar_t wcp_capture_device_guid[PT_MAX_GENERIC_STRLEN] = { 0 };
	wchar_t wcp_dfx_device_guid[PT_MAX_GENERIC_STRLEN] = { 0 };
	wchar_t wcp_default_device_guid[PT_MAX_GENERIC_STRLEN] = { 0 };

	// Cast the handle so we can access its data.
	struct sndDevicesHdlType *cast_handle;
	cast_handle = (struct sndDevicesHdlType *)hp_sndDevices_;

	// Clear SoundDevices
	sound_devices_.clear();

	// Get the guid of the currently selected real playback device
	if (sndDevicesGetID(hp_sndDevices_, SND_DEVICES_TARGETED_REAL_PLAYBACK, wcp_targeted_real_playback_device_guid, &i_resultFlag) != OKAY ||
		sndDevicesGetID(hp_sndDevices_, SND_DEVICES_CAPTURE, wcp_capture_device_guid, &i_resultFlag) != OKAY ||
		sndDevicesGetID(hp_sndDevices_, SND_DEVICES_VIRTUAL_PLAYBACK_DFX, wcp_dfx_device_guid, &i_resultFlag) != OKAY ||
		sndDevicesGetID(hp_sndDevices_, SND_DEVICES_DEFAULT, wcp_default_device_guid, &i_resultFlag) != OKAY)
	{
		return(NOT_OKAY);
	}

	for (int index = 0; index < cast_handle->totalNumDevices; index++) 
	{
		if (cast_handle->pwszID[index][0] == L'\0' || cast_handle->deviceFriendlyName[index] == NULL)
		{
			continue;
		}

		if (active_devices && cast_handle->deviceState[index] != DEVICE_STATE_ACTIVE)
		{
			continue;
		}

		SoundDevice sound_device;
		sound_device.pwszID = std::wstring(cast_handle->pwszID[index]);
		sound_device.deviceFriendlyName = std::wstring(cast_handle->deviceFriendlyName[index]);
		sound_device.deviceDescription = std::wstring(cast_handle->deviceDescription[index] != NULL ? cast_handle->deviceDescription[index] : L"");
		sound_device.deviceNumChannel = cast_handle->deviceNumChannel[index];
		sound_device.deviceFormFactor = std::wstring(cast_handle->deviceFormFactor[index]);
		if (cast_handle->deviceState[index] == DEVICE_STATE_ACTIVE)
		{
			sound_device.isActive = true;
		}
		else
		{
			sound_device.isActive = false;
        }

		// Skip mono devices if SND_DEVICES_MONO_BUG_SKIP_MONO_DEVICES is IS_TRUE
		if (SND_DEVICES_MONO_BUG_SKIP_MONO_DEVICES && sound_device.deviceNumChannel == 1)
		{
			continue;
		}

		// Figure out if this is a real device or not
		sound_device.isRealDevice = false;
		for (int index2 = 0; index2 < cast_handle->numRealDevices; index2++) 
		{
			if (sound_device.pwszID == cast_handle->pwszIDRealDevices[index2]) 
			{
				sound_device.isRealDevice = true;
			}
		}

		if (sound_device.pwszID == wcp_user_seleted_playback_device_guid)
		{
			sound_device.isUserSelectedPlaybackDevice = true;
		}
		if (sound_device.pwszID == wcp_targeted_real_playback_device_guid &&
			sound_device.pwszID != wcp_dfx_device_guid)
		{
			sound_device.isTargetedRealPlaybackDevice = true;
		}
		if (sound_device.pwszID == wcp_capture_device_guid)
		{
			sound_device.isCaptureDevice = true;
		}
		if (sound_device.pwszID == wcp_dfx_device_guid)
		{
			sound_device.isDFXDevice = true;
		}
		if (sound_device.pwszID == wcp_default_device_guid)
		{
			sound_device.isDefaultDevice = true;
		}

		sound_devices_.push_back(sound_device);
	}	

	return(OKAY);
}

void AudioPassthruPrivate::onDeviceChange()
{
	// BetterFxSound: counted, so a notification that arrives during a reinit still wakes the engine if that reinit
	// parks it (the reinit sets playbackDeviceIsUnavailable again after this clears it).
	s_device_change_count_.fetch_add(1);

	// Clear the unavailability flag so processTimer() can retry after this device change.
	s_sndDevices_.playbackDeviceIsUnavailable = FALSE;

	if (s_callback_ != nullptr)
	{
		s_callback_->onSoundDeviceChange(false);
	}
}

/*
* FUNCTION: killProcessingThread()
* DESCRIPTION:
*
*  If the processing thread is running, kill it.
*  This function does not return until the thread has been killed or it times out
*  trying to kill the thread.
*
*/
int AudioPassthruPrivate::killProcessingThread(int *ip_timed_out)
{
	BOOL b_need_to_kill_thread;
	BOOL bReturn;
	DWORD d_ExitCode;
	int i_thread_has_died;
	long l_total_msecs_waited;

	*ip_timed_out = IS_FALSE;

	/* Check if we should kill the processing thread */
	b_need_to_kill_thread = FALSE;

	if (hProcessingThread_ != NULL && hProcessingThread_ != INVALID_HANDLE_VALUE)
	{
		bReturn = GetExitCodeThread(hProcessingThread_, &d_ExitCode);
		if (d_ExitCode == STILL_ACTIVE)
		{
			b_need_to_kill_thread = TRUE;
		}
	}
	else if (hProcessingThread_ == INVALID_HANDLE_VALUE)
	{
		hProcessingThread_ = NULL;  // clear sentinel — no thread is running
	}

	/* Kill the thread */
	if (b_need_to_kill_thread)
	{
		// Stop capture.  This will cause sndDevicesDoCapture() to exit and then the thread will die.
		if (sndDevicesStartStopCapture(hp_sndDevices_, SND_DEVICES_STOP_CAPTURE) != OKAY)
			return(NOT_OKAY);

		i_kill_processing_thread_ = IS_TRUE;

		/* Wait until thread has died or we have timed out */
		i_thread_has_died = IS_FALSE;
		l_total_msecs_waited = 0L;

		while ((!i_thread_has_died) && (!(*ip_timed_out)))
		{
			bReturn = GetExitCodeThread(hProcessingThread_, &d_ExitCode);
			if (d_ExitCode != STILL_ACTIVE)
			{
				i_thread_has_died = IS_TRUE;
				CloseHandle(hProcessingThread_);
				hProcessingThread_ = NULL;
			}
			else
			{
				Sleep(DFXG_SND_SERVER_KILL_THREAD_WAIT_PER_LOOP_MSECS);
				l_total_msecs_waited = l_total_msecs_waited + DFXG_SND_SERVER_KILL_THREAD_WAIT_PER_LOOP_MSECS;
				if (l_total_msecs_waited >= DFXG_SND_SERVER_KILL_THREAD_TIMEOUT_MSECS)
					*ip_timed_out = IS_TRUE;
			}
		}
	}

	return(OKAY);
}

/*
* FUNCTION: setBufferLength()
* DESCRIPTION:
*
*  Sets the buffer length.
*
*/
int AudioPassthruPrivate::setBufferLength(int i_buffer_length_msecs)
{
	int i_timed_out;

	/*
	* Set the new buffer setting.
	* This just sets registry value which will be picked up during reinit.
	*/
	if (sndDevicesSetBufferSizeMilliSecs(hp_sndDevices_, i_buffer_length_msecs) != OKAY)
		return(NOT_OKAY);

	/* Kill the processing thread, so that the timer will then restart it with the new buffer setting */
	if (killProcessingThread(&i_timed_out) != OKAY)
		return(NOT_OKAY);

	/* If the killing of processing attempt timed out, then we can't do anything else */
	if (i_timed_out)
		return(OKAY);

	return(OKAY);
}

/*
* FUNCTION: processTimer()
* DESCRIPTION:
*
*  Process the snd server timer.
*/
int AudioPassthruPrivate::processTimer()
{
	BOOL bReturn;
	BOOL b_need_to_start_thread;
	DWORD d_ExitCode;
	int numRealDevices;
	int DfxDeviceEnabledFlag;
	int statusFlag;

	b_need_to_start_thread = FALSE;

	/*
	* Check if we need to start the thread for the first time or restart it.
	* Keep in mind that the main thread will kill itself if anything changes in terms of active soundcards.
	* This is kind of a brute force way of reinitializing and taking care of changes.
	*/
	if (hProcessingThread_ == NULL)
		b_need_to_start_thread = TRUE;
	else if (hProcessingThread_ == INVALID_HANDLE_VALUE)
	{
		// Playback device was unavailable on the last attempt. Wait for onDeviceChange() to
		// clear playbackDeviceIsUnavailable before retrying, to avoid hammering sndDevicesReInit.
		// BetterFxSound: also retry after a device notification that came during the failed reinit (its clear of
		// the flag was overwritten), and, when the devices were there but could not be set up, after a growing delay:
		// nothing notifies when an exclusive-mode app lets the device go or a device becomes ready after a resume.
		bool retry = !s_sndDevices_.playbackDeviceIsUnavailable;
		if (s_device_change_count_.load() != parked_change_count_)
			retry = true;
		if (park_retry_timed_ && (GetTickCount() - park_start_tick_) >= park_retry_delay_ms_)
			retry = true;
		if (retry)
			hProcessingThread_ = NULL;  // allow retry on next tick
	}
	else
	{
		bReturn = GetExitCodeThread(hProcessingThread_, &d_ExitCode);
		if (d_ExitCode != STILL_ACTIVE)
		{
			b_need_to_start_thread = TRUE;
			CloseHandle(hProcessingThread_);
			hProcessingThread_ = NULL;
		}
	}

	/* BetterFxSound: an owed device the last sweep left because a hand-back of it was already running elsewhere
	   (handBackUnusedDevices()) is looked at again, once a second at most, whatever the engine's state */
	if (hand_back_retry_ && (GetTickCount() - hand_back_retry_tick_) >= kHandBackRetryMs)
	{
		hand_back_retry_ = false;
		applyAdditionalOutputs();
	}

	/* BetterFxSound: an output change that arrived during a delay measurement is applied once its sweeps are recorded
	   (its analysis no longer needs the outputs, see DelayCalibration::holdsOutputs()) */
	if (!b_need_to_start_thread && !calibration_->holdsOutputs())
	{
		bool apply_pending;
		{
			std::lock_guard<std::mutex> lock(config_mutex_);
			apply_pending = apply_pending_;
		}
		if (apply_pending)
			applyAdditionalOutputs();

		/* BetterFxSound: an additional output whose render thread could not be created is created again (at most once a second) */
		multi_output_.retryFailedOutputs();
	}

	if (!b_need_to_start_thread)
	{
		/*
		* BetterFxSound: setting the carrier to 100% failed, it is tried again (applyAdditionalOutputs() bounds the
		* attempts). And a removed additional output whose render thread outlived the wait for it no longer hands its
		* device back late, on that thread, where it undid a newer take-over of the device (the output enabled again, or
		* the device made the carrier): the engine's sweep, with the devices in use now, does it here instead.
		*/
		bool apply = false;
		{
			std::lock_guard<std::mutex> lock(config_mutex_);
			if (carrier_volume_retry_ && (GetTickCount() - carrier_volume_retry_tick_) >= kCarrierVolumeRetryMs)
			{
				carrier_volume_retry_ = false;
				apply = true;
			}
		}
		if (multi_output_.takeLateExits())
			apply = true;
		if (apply)
			applyAdditionalOutputs();

		/* BetterFxSound: the additional outputs' device volume work (a failed 100% tried again, a change of the device's own
		   level), here rather than on their render threads */
		multi_output_.serviceVolume();

		/* BetterFxSound: the carrier's device changed its own level right after the take-over, see reassertCarrierFullVolume() */
		if (s_sndDevices_.playbackFullVolumeReassert.exchange(FALSE) != FALSE)
			reassertCarrierFullVolume();
	}

	/*
	* BetterFxSound: an active device whose channel count could not be read at the last enumeration (it was being
	* reconfigured) is read again shortly, by the refresh below: no notification follows once it can be read.
	*/
	if (!b_need_to_start_thread && (hProcessingThread_ != NULL) && (hProcessingThread_ != INVALID_HANDLE_VALUE))
	{
		BOOL probe_is_due = FALSE;
		if ((sndDevicesGetChannelProbeIsDue(hp_sndDevices_, &probe_is_due) == OKAY) && probe_is_due)
			InterlockedExchange(&(s_sndDevices_.deviceListIsStale), 1);
	}

	/*
	* BetterFxSound: a playback device other than the virtual device and the carrier changed (an additional output
	* plugged in or gone, an unused HDMI monitor going to sleep). That no longer stops the processing, which interrupted
	* every output, so the reinit no longer reads the device list again and tells the controller. It is done here: the
	* list is read again, the additional outputs follow it, and the controller updates its outputs (it may still switch
	* the carrier, which requests a reinit).
	*/
	if (!b_need_to_start_thread && (hProcessingThread_ != NULL) && (hProcessingThread_ != INVALID_HANDLE_VALUE) &&
		(InterlockedExchange(&(s_sndDevices_.deviceListIsStale), 0) != 0))
	{
		/*
		* BetterFxSound: sndCheckDeviceChanges() marks the list stale again for the difference this refresh is about to
		* read, which made every change refresh twice. The flag is cleared once more, only when the list is about to be
		* read: a change notified from here on (during the read) still marks it, and is refreshed on a later tick. When
		* the comparison found no difference it marked nothing, and a change notified during the comparison is kept.
		*/
		bool list_changed = checkDeviceChanges();
		if (list_changed)
		{
			InterlockedExchange(&(s_sndDevices_.deviceListIsStale), 0);
			sndDevices_GetAll(hp_sndDevices_, &(s_sndDevices_.totalNumDevices));
		}

		applyAdditionalOutputs();

		if (s_callback_ != nullptr)
			s_callback_->onSoundDeviceChange(true);
	}

	if (b_need_to_start_thread)
	{
		/*
		* BetterFxSound: the processing stopped, so the capture and every output were interrupted (and restart muted,
		* then faded in). A delay measurement that spans it records gaps or partial sweeps, whether or not the carrier
		* changes: it is stopped, and applyAdditionalOutputs() below then applies the outputs at once. Not once its sweeps are
		* recorded (holdsOutputs() false): its analysis stays valid, unless the carrier changes (applyAdditionalOutputs()).
		*/
		if (calibration_->holdsOutputs())
			calibration_->abort(L"The audio devices changed during the measurement. Synchronize again.");

		/* Initialize flag which can be set by the outside telling thread to end */
		i_kill_processing_thread_ = IS_FALSE;

		/* BetterFxSound: a device notification from here on wakes the engine if this reinit parks it */
		const LONG change_count_before_reinit = s_device_change_count_.load();

		/*
		* BetterFxSound: the reinit registers the carrier's volume callback, and applyAdditionalOutputs() below sets the
		* carrier to 100% only later: a level the device sends in between (a Bluetooth device's stored absolute volume) is
		* not the user's (sndDevicesHdlType::playbackTakeOversPending), until the end of this block.
		*/
		struct TakeOverPending
		{
			explicit TakeOverPending(std::atomic<LONG>& count) : count_(count) { count_++; }
			~TakeOverPending() { count_--; }
			std::atomic<LONG>& count_;
		};
		TakeOverPending take_over_pending(s_sndDevices_.playbackTakeOversPending);

		/* BetterFxSound: until the processing thread runs again, a real device made the Windows default is left to the
		   reinit, as before (sndDevicesHdlType::virtualDefaultMutex) */
		sndDevicesSetVirtualDefaultGuard(hp_sndDevices_, FALSE);

		/* Reinit the sndDevices module */
		if (sndDevicesReInit(hp_sndDevices_, SND_DEVICES_INIT_FOR_PROCESSING, &numRealDevices, &DfxDeviceEnabledFlag, &statusFlag) != OKAY)
			return(NOT_OKAY);

		/*
		* BetterFxSound: the reinit settled which device is the carrier, a requested switch is no longer pending.
		* The carrier's stream was opened again, so the engine starts using its device again: its volume is set
		* to 100% and unmuted once more by applyAdditionalOutputs() below.
		* The engine's request ends with it: a reinit that returned before the device rules ran (virtual device not
		* found, no real device) left it in place, and a later reinit would take that stale carrier over a newer choice.
		*/
		s_sndDevices_.requestedPlaybackID[0] = L'\0';
		{
			std::lock_guard<std::mutex> lock(config_mutex_);
			pending_carrier_id_.clear();
			carrier_full_volume_id_.clear();
			deferred_carrier_enable_id_.clear();
			carrier_volume_retry_ = false;
			carrier_volume_failures_ = 0;
		}
		/* BetterFxSound: applyAdditionalOutputs() below starts the take-over window again when it sets the carrier to 100% */
		s_sndDevices_.engineTookOverPlaybackTick = 0;
		s_sndDevices_.playbackFullVolumeReassert = FALSE;

		if (statusFlag != SND_DEVICES_DEVICE_OPERATION_COMPLETED)
		{
			/*
			if (cast_handle->trace.mode)
			{
				swprintf(cast_handle->wcp_msg1, 2048, L"dfxg_ProcessSndServerTimer(): sndDevicesReInit failed, statusFlag = %d", statusFlag);
				(cast_handle->slout1)->Message_Wide(FIRST_LINE, cast_handle->wcp_msg1);
			}

			if (statusFlag == SND_DEVICES_NO_VALID_PLAYBACK_DEVICE)
			{
				if (dfxg_GetTranslatedString(hp_dfxg, IDS_DFX_MSG_ASK_EXIT_DFX_TO_HEAR_SOUNDS,
					cast_handle->wcp_translated_string) != OKAY)
					return(NOT_OKAY);
			}

			if (statusFlag == SND_DEVICES_ASK_USER_SELECT_PLAYBACK_DEVICE)
			{
				if (dfxg_GetTranslatedString(hp_dfxg, IDS_DFX_MSG_SELECT_AUDIO_PLAYBACK_FROM_MENU,
					cast_handle->wcp_translated_string) != OKAY)
					return(NOT_OKAY);
			}

			if (cast_handle->snd_server.b_no_valid_snd_device_dialog_shown == false)
			{
				cast_handle->snd_server.b_no_valid_snd_device_dialog_shown = true;
				if (dfxg_BringUpMsgModelessDlg(hp_dfxg, cast_handle->wcp_translated_string, IS_FALSE, NULL, IS_FALSE, 0) != OKAY)
					return(NOT_OKAY);
			}
			*/
		}
		else
		{
			b_no_valid_snd_device_dialog_shown_ = false;
		}

		/* PTNOTE - added check on DfxDeviceEnabledFlag status, may need to take additional steps if no DFX device is preset. */
		if ((numRealDevices > 0) && (DfxDeviceEnabledFlag == IS_TRUE))
		{
			/*
			* BetterFxSound: the reinit may have changed the carrier, and its own settings are only published by
			* applyAdditionalOutputs() below. Until then the new thread plays the carrier silent (then fades it in),
			* instead of with the previous carrier's channel mode, delay and trim. Its delay line starts empty, so
			* it does not replay audio from before the reinit either. The previous thread has exited, so these
			* processing thread variables are not in use.
			*/
			carrier_enabled_.store(false, std::memory_order_relaxed);
			carrier_gain_ = 0.0f;
			main_delay_format_ = 0;
			s_sndDevices_.carrierDelayTailFrames = 0;

			/*
			* BetterFxSound: a format change (a carrier switch across channel count or rate family) reinitializes the DSP:
			* it reallocates its tables and reads every setting from the registry. Applied here, while no processing thread
			* runs, with exactly what threadWorker passes to setSignalFormat() (the processing format sndDevicesDoCapture()
			* returns, valid bits = bits per sample), so that thread finds the format unchanged and does none of it.
			*/
			if (p_dfx_dsp_ != nullptr)
				p_dfx_dsp_->prepareSignalFormat(s_sndDevices_.wfxDfxProcessing.wBitsPerSample, s_sndDevices_.wfxDfxProcessing.nChannels,
					s_sndDevices_.wfxDfxProcessing.nSamplesPerSec, s_sndDevices_.wfxDfxProcessing.wBitsPerSample);

			hProcessingThread_ = CreateThread(NULL, 0, processingThread, (LPVOID)this, 0L, &ProcessingThreadID_);

			/* BetterFxSound: processing, with the virtual device as the default: a real device made the default from here
			   on is undone at once (sndDevicesHdlType::virtualDefaultMutex) */
			if (hProcessingThread_ != NULL)
				sndDevicesSetVirtualDefaultGuard(hp_sndDevices_, TRUE);

			/* BetterFxSound: the devices could be set up, a later failure retries quickly again */
			park_retry_timed_ = false;
			park_retry_delay_ms_ = 0;
			carrier_failure_id_.clear();
			carrier_failure_count_ = 0;

			/* BetterFxSound: processing runs again, the real devices are FxSound's again */
			{
				std::lock_guard<std::mutex> lock(config_mutex_);
				handed_back_ = false;
				parked_ = false;
				failed_carrier_id_.clear();
			}
			multi_output_.setDriven(true);

			/* BetterFxSound: the carrier may have changed, recompute the carrier settings and the additional outputs */
			applyAdditionalOutputs();
		}
		else
		{
			// No usable playback path right now:
			//  - No real (physical) playback device is present (numRealDevices == 0), or
			//  - The DFX virtual device is not enabled/found, or
			//  - The playback device is unavailable (e.g. AUDCLNT_E_UNSUPPORTED_FORMAT /
			//    AUDCLNT_E_DEVICE_IN_USE, signaled by playbackDeviceIsUnavailable).
			// In every case there is nothing to be gained from re-running sndDevicesReInit
			// every 100ms, which would both burn CPU and leak COM objects on every retry
			// (each reinit re-enumerates all devices and re-activates the audio clients).
			// Use INVALID_HANDLE_VALUE as a sentinel to pause retries; onDeviceChange()
			// clears playbackDeviceIsUnavailable when the device situation changes, which
			// then allows a retry.
			if ((numRealDevices <= 0) || (DfxDeviceEnabledFlag != IS_TRUE))
				s_sndDevices_.playbackDeviceIsUnavailable = TRUE;
			hProcessingThread_ = INVALID_HANDLE_VALUE;

			/*
			* BetterFxSound: parking used to wait for a notification only, which may never come: every output stayed
			* silent. A notification since the reinit started still wakes it (see the INVALID_HANDLE_VALUE case above).
			* When the real and the virtual devices are there but a later step failed (the device rules, opening the
			* carrier or the capture: statusFlag says why), it is also retried after 0.5, 1, 2, 4 then every 5 s.
			* With real devices but the virtual device's name unreadable for a second (statusFlag left completed: its
			* property store not ready yet, after a resume, and no notification follows once it is), it is retried
			* too, up to every 30 s, as each attempt blocks this thread for that second. With no real device only a
			* notification can help.
			*/
			parked_change_count_ = change_count_before_reinit;
			const bool virtual_not_ready = (numRealDevices > 0) && (statusFlag == SND_DEVICES_DEVICE_OPERATION_COMPLETED);
			const DWORD retry_max_ms = virtual_not_ready ? kParkRetryVirtualMaxMs : kParkRetryMaxMs;
			park_retry_timed_ = (numRealDevices > 0);
			if (park_retry_timed_)
			{
				if (park_retry_delay_ms_ == 0)
					park_retry_delay_ms_ = kParkRetryFirstMs;
				else if (park_retry_delay_ms_ * 2 > retry_max_ms)
					park_retry_delay_ms_ = retry_max_ms;
				else
					park_retry_delay_ms_ = park_retry_delay_ms_ * 2;
				park_start_tick_ = GetTickCount();
			}

			/*
			* BetterFxSound: retrying alone kept a carrier that cannot be opened (held by an exclusive-mode app, a
			* format it does not take) silent for as long as that lasts, with every secondary output silent too: no
			* processing thread feeds them. After a few consecutive failures on the carrier itself, it is reported
			* (getFailedCarrierId()), and the controller elects the next enabled output, through a carrier request
			* that wakes this parked engine at once. Failures of the virtual device or the capture are not the
			* carrier's: another carrier would not help.
			*/
			std::wstring failed_carrier;
			if ((numRealDevices > 0) && s_sndDevices_.playbackSetupFailed)
			{
				wchar_t wcp_targeted_guid[PT_MAX_GENERIC_STRLEN];
				int i_resultFlag;
				if ((sndDevicesGetID(hp_sndDevices_, SND_DEVICES_TARGETED_REAL_PLAYBACK, wcp_targeted_guid, &i_resultFlag) == OKAY) &&
					(i_resultFlag == SND_DEVICES_DEVICE_OPERATION_COMPLETED))
					failed_carrier = wcp_targeted_guid;
			}
			if (!failed_carrier.empty() && failed_carrier == carrier_failure_id_)
			{
				carrier_failure_count_++;
			}
			else
			{
				carrier_failure_id_ = failed_carrier;
				carrier_failure_count_ = failed_carrier.empty() ? 0 : 1;
			}

			/*
			* BetterFxSound: while parked nothing is captured, so the devices are not FxSound's: the carrier and the
			* additional outputs get their own level and mute back (applyAdditionalOutputs() leaves the carrier out of
			* the devices in use). Keeping them at 100% let apps play to them directly at that level once Windows made
			* one of them the default (the virtual device gone, or a reinit that failed before taking the default).
			* The next reinit that succeeds takes them over again.
			*/
			{
				std::lock_guard<std::mutex> lock(config_mutex_);
				parked_ = true;
				if (carrier_failure_count_ >= kCarrierFailuresToReport)
					failed_carrier_id_ = carrier_failure_id_;
			}
			multi_output_.setDriven(false);
			applyAdditionalOutputs();
		}

		if (s_callback_ != nullptr)
			s_callback_->onSoundDeviceChange(true);

		/* Check if a new playback device has been selected */
		/*
		if (dfxg_SndServerHdmiFixCheckForNewPlaybackDevice(hp_dfxg) != OKAY)
			return(NOT_OKAY);
		*/
	}

	return(OKAY);
}

/*
* FUNCTION: threadWorker()
* DESCRIPTION:
*/
DWORD AudioPassthruPrivate::threadWorker(HANDLE h_wait_timer)
{
	float *fp_buffer;
	int numSampleSets;
	WAVEFORMATEX *pwfx;
	int i_check_for_duplicate_buffers;
	int i_valid_bits;
	int resultFlag;
	DWORD setReturn;

	// Raise the priority of this tread to improve performance. GetCurrentThread() is a call that
	// returns the current thread ID from within the thread itself.
	// A return of 0 means set failed. Not sure what option to use, MS doc is confusing, THREAD_PRIORITY_HIGHEST is another option.
	setReturn = SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);

	// Start capture.
	if (sndDevicesStartStopCapture(hp_sndDevices_, SND_DEVICES_START_CAPTURE) != OKAY)
		return(NOT_OKAY);

	/*
	* Keep looping until a goto statement is reached to kill the thread
	* Also, constantly check to see the kill_thread flag has been set from the outside.
	*/
	while (1)
	{
		/* Check if thread has been signaled to end */
		if (i_kill_processing_thread_)
			goto KillProcessingThread;

		// Does the data capture and returns a pointer to the data and signal info to be used for in place audio processing.
		// NOT_OKAY is only returned for catastrophic errors but if resultFlag != SND_DEVICES_CAPTURE_PLAYBACK_SUCCESS
		// then typically a change in a device property has caused the capture or playback operation to fail, in this
		// case we need to exit this thread so a reinitialization can be done.
		if (sndDevicesDoCapture(hp_sndDevices_, &fp_buffer, &numSampleSets, &pwfx, &resultFlag, h_wait_timer) != OKAY)
			return(NOT_OKAY);

		// A non-successful flag will typically be due to a change in the playback devices properties.
		if (resultFlag != SND_DEVICES_CAPTURE_PLAYBACK_SUCCESS)
			goto KillProcessingThread;

		/* Check if thread has been signaled to end. BetterFxSound: or shutdown() gave up waiting for it, and the DSP it
		   uses may already be destroyed. */
		if (i_kill_processing_thread_ || dsp_released_.load())
			goto KillProcessingThread;

		if (numSampleSets > 0)
		{
			/*
			* BetterFxSound: silence handed over during a pause in the loopback, only to play out what the carrier's
			* delay line still holds (see carrierDelayTailFrames): not processed, nor given to the additional outputs.
			*/
			const bool silence_fill = (s_sndDevices_.capturedBlockIsSilenceFill != FALSE);

			/* Set additional processing settings */
			i_valid_bits = pwfx->wBitsPerSample;
			i_check_for_duplicate_buffers = IS_FALSE;

			/* Make sure processing module has the current format settings */
			//if (dfxpUniversalSetSignalFormat(cast_handle->dfxp_hdl, pwfx->wBitsPerSample, pwfx->nChannels, pwfx->nSamplesPerSec, i_valid_bits) != OKAY)
				//return(NOT_OKAY);
			if (p_dfx_dsp_->setSignalFormat(pwfx->wBitsPerSample, pwfx->nChannels, pwfx->nSamplesPerSec, i_valid_bits) != OKAY)
			{
				// In Release build, initially setSignalFormat() will return NOT OKAY so execution will hit here and throws up message box due to return NOT_OAKY.
				// However, it doesn't happen in Debug build. Workaround is just comment out return(NOT_OKAY) so it won't throw up message boxes in Release build
				// and eventually it will start to return OKAY.
				//return(NOT_OKAY);
			}
				
			

			// 2016-08-25: Workaround for crashing when playback device has only one channel (mono). For example, a Bleutooth headset is mono. When such
			// device is selected as the playback device, we do not apply DFX/DSP processing to the buffer for now. Otherwise it will crash.
			// NOTE: There will also be no sound with a mono playback device until we add code to fill mono playback buffer in sndDevicesDoCapture.cpp, line 279.
			if (!silence_fill && (pwfx->nChannels != 1 || (pwfx->nChannels == 1 && !SND_DEVICES_MONO_BUG_DO_NOT_PROCESS)))
			{
				// Apply DFX processing here using data and format vars above. Format will always be 32 bit floating point.
			//	if (dfxpUniversalModifySamples(cast_handle->dfxp_hdl, (short int *)fp_buffer, (short int *)fp_buffer, numSampleSets, i_check_for_duplicate_buffers) != OKAY)
				//	return(NOT_OKAY);
				p_dfx_dsp_->processAudio((short int *)fp_buffer, (short int *)fp_buffer, numSampleSets, i_check_for_duplicate_buffers);
			}

			/*
			* BetterFxSound: queue the processed block for the additional outputs. This copies the
			* data and never blocks, so it has to happen here, before sndDevicesDoPlayback() reuses
			* the buffer for upsampling.
			*/
			const int solo = solo_.load(std::memory_order_relaxed);

			/*
			* BetterFxSound: the carrier and the additional outputs get the same latency from here to their device, so an
			* output's delay (set by hand or synchronized) holds whichever device is the carrier. The carrier holds its queue
			* at half the capture buffer (sndDevicesDoPlayback()); MultiOutputRouter::alignPaths() delays the shorter path(s).
			*/
			{
				int carrier_latency_ms = 0;
				if (s_sndDevices_.wfxCapture.nSamplesPerSec > 0)
					carrier_latency_ms = (int)((UINT64)(s_sndDevices_.bufferFrameSizeCapture / 2) * 1000 / s_sndDevices_.wfxCapture.nSamplesPerSec);
				// BetterFxSound: a lower offset waits until what the carrier's delay line holds is silent (alignPaths()).
				const bool carrier_silent = (main_delay_silent_frames_ > main_delay_applied_frames_);
				carrier_path_offset_ms_ = multi_output_.alignPaths(carrier_latency_ms, carrier_silent);
			}

			if (!mute_ && !silence_fill)
			{
				multi_output_.write(fp_buffer, (UINT32)numSampleSets, pwfx->nChannels, pwfx->nSamplesPerSec, solo);
			}

			/*
			* BetterFxSound: the carrier output's settings, read once for the whole block. carrier_enabled_ is
			* read first (acquire) and published last (release) by applyAdditionalOutputs(), and every new
			* processing thread starts with it off. So an enabled carrier is always played with its own
			* channel mode, never with the one of the previous carrier.
			*/
			const bool carrier_enabled = carrier_enabled_.load(std::memory_order_acquire);
			const OutputChannelMode carrier_channel_mode = static_cast<OutputChannelMode>(main_channel_mode_.load(std::memory_order_relaxed));

			/* BetterFxSound: optional delay for the carrier. It keeps every channel, so a new channel mode is heard at once. */
			applyMainDelay(fp_buffer, (UINT32)numSampleSets, pwfx->nChannels, pwfx->nSamplesPerSec, silence_fill);

			/* BetterFxSound: optional channel mode for the carrier (left only, right only or mono), on what is played now */
			applyOutputChannelMode(fp_buffer, (UINT32)numSampleSets, pwfx->nChannels, carrier_channel_mode);

			/*
			* BetterFxSound: while an additional output is being measured, the carrier is silent. It fades out and back
			* in through its gain (about 10 ms), as when it is disabled; the mute used to start and end abruptly. Once
			* faded out the gain is 0, which silences the block exactly.
			*/
			const bool solo_muted = (solo >= 0);

			/* BetterFxSound: Windows master volume x this output's trim, or silence if the carrier output is disabled */
			applyCarrierGain(fp_buffer, (UINT32)numSampleSets, pwfx->nChannels, pwfx->nSamplesPerSec, carrier_enabled && !solo_muted);

			/* Check if thread has been signaled to end */
			if (i_kill_processing_thread_)
				goto KillProcessingThread;

			/* A non-successful flag will typically be due to a change in the playback devices properties. */
			if (resultFlag != SND_DEVICES_CAPTURE_PLAYBACK_SUCCESS)
				goto KillProcessingThread;
		}

		/*
		* Plays processed buffer.
		* NOTE: This needs to outside of the if block so that unplayed buffers can still be played.
		*       It is okay to call this even when all buffers have already been played.
		*/
		if (!mute_)
		{
			if (sndDevicesDoPlayback(hp_sndDevices_, &resultFlag) != OKAY)
				return(NOT_OKAY);
		}
		

		/* Make sure the playback succeeded */
		if (resultFlag != SND_DEVICES_CAPTURE_PLAYBACK_SUCCESS)
			goto KillProcessingThread;
	}

KillProcessingThread:

	// Stop capture.
	if (sndDevicesStartStopCapture(hp_sndDevices_, SND_DEVICES_STOP_CAPTURE) != OKAY)
		return(NOT_OKAY);

	/* Simply returning from this function stops the thread */
	return(OKAY);
}

/*
* FUNCTION: processingThread()
* DESCRIPTION:
*/
DWORD WINAPI AudioPassthruPrivate::processingThread(LPVOID lpParam)
{
	// Make sure COM is initialized
	HRESULT hr;
	hr = CoInitialize(NULL);

	AudioPassthruPrivate * callerClass = (AudioPassthruPrivate*)lpParam;

	/*
	* BetterFxSound: the capture loop polls every millisecond while audio flows (sndDevicesDoCapture()). A high resolution waitable timer
	* (Windows 10 1803 and later) keeps that interval whatever the process timer resolution, which Windows 11 may
	* ignore for a hidden window. Without one (Windows 7, older Windows 10) the capture loop raises the timer resolution
	* to 1 ms while audio flows, instead of relying on JUCE having done it, and ends it when idle and when this thread
	* ends. The thread is also registered with MMCSS (Pro Audio), so other work holds it off less often; if that service
	* is not available it keeps its own priority.
	*/
	HANDLE wait_timer = CreateWaitableTimerExW(NULL, NULL, kCreateWaitableTimerHighResolution, TIMER_ALL_ACCESS);
	DWORD mmcss_task_index = 0;
	HANDLE mmcss_handle = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcss_task_index);

	auto ret = callerClass->threadWorker(wait_timer);

	if (mmcss_handle != NULL)
		AvRevertMmThreadCharacteristics(mmcss_handle);
	sndDevicesReleaseTimerPeriod(callerClass->hp_sndDevices_);
	if (wait_timer != NULL)
		CloseHandle(wait_timer);

	/* BetterFxSound: the audio of every output was interrupted, see stream_generation_ */
	callerClass->stream_generation_.fetch_add(1);

	CoUninitialize();

	return ret;
}

void AudioPassthruPrivate::mute(bool mute)
{
	mute_ = mute;
}

void AudioPassthruPrivate::registerCallback(AudioPassthruCallback* callback)
{
	s_callback_ = callback;
}

bool AudioPassthruPrivate::isPlaybackDeviceAvailable()
{
    BOOL availability;

    sndDevicesGetPlaybackDeviceAvialblility(hp_sndDevices_, &availability);
    if (availability == TRUE)
        return true;
    else
        return false;
}

bool AudioPassthruPrivate::checkDeviceChanges()
{
    BOOL deviceChanged;

	sndCheckDeviceChanges(hp_sndDevices_, &deviceChanged);
	if (deviceChanged == TRUE)
		return true;
	else
        return false;
}

/*
* FUNCTION: isCarrierSwitchPending()
* DESCRIPTION: BetterFxSound. True from setTargetedRealPlaybackDevice() asking for another carrier until the next reinit
* (which takes the request, or fails). The device list can be read and reported to the controller in between (a refresh
* by the timer), still naming the old carrier: the controller must not take that as the request being refused.
*/
bool AudioPassthruPrivate::isCarrierSwitchPending()
{
	std::lock_guard<std::mutex> lock(config_mutex_);
	return !pending_carrier_id_.empty();
}

std::wstring AudioPassthruPrivate::getFailedCarrierId()
{
	std::lock_guard<std::mutex> lock(config_mutex_);
	return failed_carrier_id_;
}

void AudioPassthruPrivate::restoreDefaultPlaybackDevice()
{
	int i_resultFlag;
	int i_timed_out = IS_FALSE;

	/*
	* BetterFxSound: processing stops here. It used to rely on the notification of the new Windows default to stop
	* the processing thread; when that did not come (setting the default failed, the default did not change, or a
	* just-started thread missed it) the thread kept running, and power on never reinitialized: the devices stayed
	* handed back and the Windows default stayed the real device. With no thread (or a parked engine, whose sentinel
	* is cleared here) the next processTimer() after power on always reinitializes.
	*/
	killProcessingThread(&i_timed_out);
	park_retry_timed_ = false;
	park_retry_delay_ms_ = 0;
	carrier_failure_id_.clear();
	carrier_failure_count_ = 0;

	/*
	* BetterFxSound: the real device becomes the Windows default again and plays the apps' sound directly at
	* its own level. Until processing starts again, the engine must not set any device to 100%.
	*/
	{
		std::lock_guard<std::mutex> lock(config_mutex_);
		handed_back_ = true;
		parked_ = false;
		failed_carrier_id_.clear();
	}
	multi_output_.setDriven(false);

	/* BetterFxSound: a carrier request not yet taken by a reinit no longer applies once the devices are handed back */
	s_sndDevices_.requestedPlaybackID[0] = L'\0';

	/* Change the default soundcard to not be the DFX virtual one but instead the proper real one */
	if (sndDevicesRestoreDefaultDevice(hp_sndDevices_, &i_resultFlag) != OKAY)
		return;

	/* BetterFxSound: anything still owed (a device that was away when it was handed back, or left by a crash) */
	handBackUnusedDevices(std::vector<std::wstring>());
}

int AudioPassthruPrivate::setTargetedRealPlaybackDevice(const std::wstring sound_device_guid)
{
	int i_resultFlag;
	wchar_t wcp_new_targeted_real_playback_guid[PT_MAX_GENERIC_STRLEN];
	
	/* Set the guid of the newly selected playback device */
	swprintf(wcp_new_targeted_real_playback_guid, PT_MAX_GENERIC_STRLEN, L"%s", sound_device_guid.c_str());

	/*
	* BetterFxSound: while processing, with the FxSound virtual device as the Windows default, the switch goes through
	* the device rules (sndDevicesRequestTargetedPlaybackDevice()) and the Windows default is left alone. Making the
	* real device the default for the switch let every app play straight to it, unprocessed and at its own level,
	* until the reinit made the virtual device the default again (a third of a second per carrier switch).
	* Otherwise (FxSound off, or starting): set the newly targeted playback device as the default. It will then
	* automatically become the targeted device.
	*/
	bool handed_back;
	{
		std::lock_guard<std::mutex> lock(config_mutex_);
		handed_back = handed_back_;
	}
	/*
	* BetterFxSound: Windows is asked which device is the default now. The cached defaultDeviceNum only follows the
	* device notifications, which arrive some time after a change.
	*/
	BOOL virtual_is_default = FALSE;
	if (sndDevicesGetVirtualDeviceIsDefault(hp_sndDevices_, &virtual_is_default) != OKAY)
		virtual_is_default = FALSE;
	/*
	* BetterFxSound: not only while the processing thread runs. When the last reinit failed (the carrier went away) the
	* engine is parked: making a real device the Windows default then let the apps play to it unprocessed until the
	* next reinit. The request also lets the parked engine retry at once.
	*/
	if (!handed_back && virtual_is_default)
	{
		if (sndDevicesRequestTargetedPlaybackDevice(hp_sndDevices_, wcp_new_targeted_real_playback_guid, &i_resultFlag) != OKAY)
			return(NOT_OKAY);
	}
	else
	{
		if (sndDevicesSetDeviceType(hp_sndDevices_, SND_DEVICES_DEFAULT, wcp_new_targeted_real_playback_guid, &i_resultFlag) != OKAY)
			return(NOT_OKAY);

		/*
		* BetterFxSound: while processing, the switch only takes effect at a reinit. It used to rely on the notification
		* of the new Windows default to stop the processing thread, and nothing happened when that notification did
		* not come (the default did not change, or setting it failed), leaving the new carrier pending and silent.
		* Whenever FxSound is on, not only while the processing thread runs: between two reinits, or parked, the request
		* is what the next reinit takes (and it lets a parked engine retry at once).
		*/
		if (i_resultFlag != SND_DEVICES_DEVICE_NOT_PRESENT && !handed_back)
		{
			if (sndDevicesRequestTargetedPlaybackDevice(hp_sndDevices_, wcp_new_targeted_real_playback_guid, &i_resultFlag) != OKAY)
				return(NOT_OKAY);
		}
	}

	/*
	* BetterFxSound: the device is not in the device list, so no switch was requested and no reinit will follow to
	* clear a pending carrier. Marking it pending would keep it out of the additional outputs for good.
	*/
	if (i_resultFlag == SND_DEVICES_DEVICE_NOT_PRESENT)
		return(OKAY);

	/*
	* BetterFxSound: the switch takes effect at the next reinit. Until then the new carrier is kept out of the
	* additional outputs, so it is not opened twice (once there, once as the carrier) for a moment.
	*/
	{
		wchar_t wcp_targeted_guid[PT_MAX_GENERIC_STRLEN];
		if (sndDevicesGetID(hp_sndDevices_, SND_DEVICES_TARGETED_REAL_PLAYBACK, wcp_targeted_guid, &i_resultFlag) != OKAY)
			wcp_targeted_guid[0] = L'\0';

		bool changed = false;
		{
			std::lock_guard<std::mutex> lock(config_mutex_);
			if (!sound_device_guid.empty() && sound_device_guid != wcp_targeted_guid && sound_device_guid != pending_carrier_id_)
			{
				pending_carrier_id_ = sound_device_guid;
				changed = true;
			}
			/*
			* BetterFxSound: the newest request wins. A switch back to the current carrier before the reinit took the
			* previous request left that previous device pending, kept out of the additional outputs.
			*/
			else if (!sound_device_guid.empty() && sound_device_guid == wcp_targeted_guid && !pending_carrier_id_.empty())
			{
				pending_carrier_id_.clear();
				changed = true;
			}
		}
		if (changed)
			applyAdditionalOutputs();
	}

	return(OKAY);
}
/*
* FUNCTION: setOutputs()
* DESCRIPTION: BetterFxSound. Stores the whole requested set of outputs, carrier included, and applies it.
*/
void AudioPassthruPrivate::setOutputs(const std::vector<OutputConfig>& outputs)
{
	{
		std::lock_guard<std::mutex> lock(config_mutex_);
		outputs_ = outputs;
	}
	/* BetterFxSound: the controller elects the carrier from here on, the device rules no longer pick a new device */
	s_sndDevices_.outputsAreManaged = TRUE;
	applyAdditionalOutputs();

	/* BetterFxSound: the devices of the enabled outputs, which the engine holds at 100% while processing: the
	   communications default is moved to the virtual device only when it is one of them (sndDevicesSetDrivenOutputs()) */
	std::vector<std::wstring> driven_ids;
	for (const auto& output : outputs)
	{
		if (output.enabled && !output.device_id.empty())
			driven_ids.push_back(output.device_id);
	}
	sndDevicesSetDrivenOutputs(hp_sndDevices_, driven_ids);
}

/*
* FUNCTION: isDevicePresent()
* DESCRIPTION: BetterFxSound. True if the device is an active playback device in the list read at the last
* device enumeration. A device arrival or removal either causes a reinit or, for a device other than the virtual
* device and the carrier, a list refresh in processTimer(); both re-read that list and then call
* applyAdditionalOutputs(), so an output that is plugged in later is picked up then.
*/
bool AudioPassthruPrivate::isDevicePresent(const std::wstring& device_id) const
{
	if (device_id.empty())
		return false;

	for (int index = 0; index < s_sndDevices_.totalNumDevices && index < SND_DEVICES_MAX_NUM_DEVICES; index++)
	{
		if (s_sndDevices_.deviceState[index] == DEVICE_STATE_ACTIVE && device_id == s_sndDevices_.pwszID[index])
			return true;
	}
	return false;
}

/*
* FUNCTION: isOutputPresent()
* DESCRIPTION: BetterFxSound. True if the device is present (isDevicePresent()) and can be one of the outputs: its
* channel count is known and is 2 or more. This is the test FxController::refreshActiveOutputs() makes, so a device
* the UI shows as disconnected (a mono device, or one whose format has not been read yet) is not played to either.
*/
bool AudioPassthruPrivate::isOutputPresent(const std::wstring& device_id) const
{
	if (device_id.empty())
		return false;

	for (int index = 0; index < s_sndDevices_.totalNumDevices && index < SND_DEVICES_MAX_NUM_DEVICES; index++)
	{
		if (s_sndDevices_.deviceState[index] == DEVICE_STATE_ACTIVE && device_id == s_sndDevices_.pwszID[index])
			return s_sndDevices_.deviceNumChannel[index] >= 2;
	}
	return false;
}

/*
* FUNCTION: applyAdditionalOutputs()
* DESCRIPTION: BetterFxSound. Works out, for the current carrier (the targeted real playback device):
*  - whether the carrier plays, and with which delay, channel mode and trim (published as atomics that the
*    processing thread reads);
*  - which other outputs play through the MultiOutputRouter. The carrier (it already plays the audio), a
*    carrier switch that is pending, the FxSound virtual device (playing into it would feed the output back
*    into the capture), disabled outputs and devices that are not present are left out.
* Called after every change of the requested outputs and after every reinit, since the carrier may change.
*/
void AudioPassthruPrivate::applyAdditionalOutputs()
{
	int i_resultFlag;
	wchar_t wcp_targeted_guid[PT_MAX_GENERIC_STRLEN];
	wchar_t wcp_dfx_guid[PT_MAX_GENERIC_STRLEN];

	wcp_targeted_guid[0] = L'\0';
	wcp_dfx_guid[0] = L'\0';

	if (sndDevicesGetID(hp_sndDevices_, SND_DEVICES_TARGETED_REAL_PLAYBACK, wcp_targeted_guid, &i_resultFlag) != OKAY)
		wcp_targeted_guid[0] = L'\0';
	if (sndDevicesGetID(hp_sndDevices_, SND_DEVICES_VIRTUAL_PLAYBACK_DFX, wcp_dfx_guid, &i_resultFlag) != OKAY)
		wcp_dfx_guid[0] = L'\0';

	const std::wstring carrier_id(wcp_targeted_guid);
	const std::wstring dfx_id(wcp_dfx_guid);
	const bool processing = isProcessing();
	std::wstring set_full_volume_id;	// Carrier device to set to 100% and unmute, after the lock is released
	float carrier_own_level = 1.0f;		// And its own setting, recorded as owed before that
	BOOL carrier_own_mute = FALSE;
	bool carrier_keeps_users_level = false;	// BetterFxSound: the user set the carrier's own level meanwhile, it is kept
	std::vector<std::wstring> in_use;	// Devices the engine drives now: what is owed to them stays owed

	/* BetterFxSound: the router is given its new list after config_mutex_ is released (below), so this keeps the changes
	   in order: the router always ends with the list effective_outputs_ holds (the delay measurement relies on it). */
	std::unique_lock<std::mutex> router_lock(router_mutex_);
	bool configure_router = false;
	std::vector<AdditionalOutputConfig> router_outputs;

	{
		std::lock_guard<std::mutex> lock(config_mutex_);

		std::vector<AdditionalOutputConfig> effective;

		// Whether a requested output stays out of the router. Duplicates are dropped here as well, so the
		// indexes in effective_outputs_ match the router's own list (the delay measurement relies on it).
		auto excluded = [&](const std::wstring& id) -> bool
		{
			if (id.empty() || id == carrier_id || id == dfx_id || id == pending_carrier_id_)
				return true;
			for (const auto& added : effective)
			{
				if (added.device_id == id)
					return true;
			}
			return !isOutputPresent(id);
		};

		// The carrier's own entry decides whether it plays. Missing or disabled: it plays silence.
		bool carrier_enabled = false;
		int carrier_delay_ms = 0;
		OutputChannelMode carrier_channel_mode = OutputChannelMode::Both;
		int carrier_volume_percent = 100;

		for (const auto& output : outputs_)
		{
			if (!carrier_id.empty() && output.device_id == carrier_id && carrier_id != dfx_id)
			{
				carrier_enabled = output.enabled;
				carrier_delay_ms = output.delay_ms;
				carrier_channel_mode = output.channel_mode;
				carrier_volume_percent = output.volume_percent;
				break;
			}
		}

		for (const auto& output : outputs_)
		{
			if (!output.enabled || excluded(output.device_id))
				continue;

			AdditionalOutputConfig config;
			config.device_id = output.device_id;
			config.delay_ms = output.delay_ms;
			config.channel_mode = output.channel_mode;
			config.volume_percent = output.volume_percent;
			effective.push_back(config);
		}

		if (carrier_delay_ms < 0) carrier_delay_ms = 0;
		if (carrier_delay_ms > 500) carrier_delay_ms = 500;

		const bool carrier_plays = carrier_enabled && !carrier_id.empty();

		// The device's own level and mute are saved by the reinit (sndDevicesInitialSetupPlaybackDevice()) and
		// put back on power off, exit or a switch to another carrier. Without them the device is left alone.
		const bool carrier_setting_saved = s_sndDevices_.playbackSettingsAreSaved && s_sndDevices_.savedPlaybackLevelIsSaved &&
			carrier_id == s_sndDevices_.savedPlaybackDeviceID;

		// carrier_enabled_ last, with release: the processing thread reads it first (acquire), so once it
		// sees this carrier enabled it also sees this carrier's delay, channel mode and trim. BetterFxSound: a carrier
		// that stops playing is silenced at once; one that plays is published at the end of this block (see there).
		main_delay_ms_.store(carrier_delay_ms, std::memory_order_relaxed);
		main_channel_mode_.store(static_cast<int>(carrier_channel_mode), std::memory_order_relaxed);
		carrier_trim_.store(outputTrimGain(carrier_volume_percent), std::memory_order_relaxed);
		if (!carrier_plays)
		{
			deferred_carrier_enable_id_.clear();
			carrier_enabled_.store(false, std::memory_order_release);
		}

		/* BetterFxSound: the user changed the carrier's own level while the engine held it at 100%: it keeps it (the
		   reinits used to set it to 100% again each time), see sndDevicesHdlType::playbackLevelIsUsers. */
		carrier_keeps_users_level = carrier_setting_saved && (s_sndDevices_.playbackLevelIsUsers.load() != FALSE);

		/*
		* The real device of an enabled carrier is set to 100% and unmuted when the engine starts using it: after
		* every reinit (start, power on, carrier switch) and when the carrier output gets enabled. Once only, no
		* callback keeps forcing it. Only while processing: when FxSound is off, the real device is the Windows
		* default and plays the apps' sound directly at its own level. Only once its own setting is saved, so it
		* can be handed back. carrier_plays already excludes the FxSound virtual device.
		*/
		if (!carrier_plays)
		{
			carrier_full_volume_id_.clear();
		}
		else if (processing && !handed_back_ && carrier_setting_saved && carrier_full_volume_id_ != carrier_id)
		{
			carrier_full_volume_id_ = carrier_id;
			set_full_volume_id = carrier_id;
			carrier_own_level = s_sndDevices_.savedPlaybackLevel;
			carrier_own_mute = s_sndDevices_.savedPlaybackMute;
		}

		/* The measurement relies on the output order, keep it stable while it runs. processTimer() applies the
		   change once the measurement is over. */
		const bool measuring = calibration_->getState(NULL) == DelayCalibration::State::Running;

		// A carrier switch cannot wait: the carrier's sweeps (solo -1) would now play on another device and be
		// reported for the old one, which stays silent because it cannot join the router before the end.
		if (measuring && carrier_id != calibration_carrier_id_)
			calibration_->abort(L"The outputs changed during the measurement. Synchronize again.");
		// BetterFxSound: also once it has ended, while its results were not taken yet: the switch came during its analysis
		// (after its last look at the abort) or before the view picked the results up, which then applied them as valid.
		if (carrier_id != calibration_carrier_id_)
			calibration_->invalidate(L"The outputs changed during the measurement. Synchronize again.");

		/*
		* BetterFxSound: a measurement that is being stopped (aborted or cancelled) stays Running until its thread
		* notices, a few ms later. Its results are thrown away, so the order no longer matters: the change is applied
		* now. Waiting left a new carrier that was a router output playing twice (as the carrier and through the
		* router) and the previous carrier silent until a later timer tick. BetterFxSound: once the sweeps are recorded
		* (the analysis, holdsOutputs() false) the order no longer matters either, and the outputs are all back on.
		*/
		if (calibration_->holdsOutputs() && !calibration_->isStopping())
		{
			apply_pending_ = true;
		}
		else
		{
			// The outputs are renumbered: no output may stay soloed by the measurement that is being stopped.
			if (measuring)
				solo_.store(DelayCalibration::kSoloNone, std::memory_order_relaxed);

			// The carrier can still be one of the router's outputs here: a carrier switch during a measurement is
			// left out of the router only now, after the reinit took the device over as the carrier. Removing that
			// output may hand the device's own level back, so the carrier takes it over again below, after the router
			// change (the COM calls run after this block). BetterFxSound: a removed output whose render thread exits
			// later leaves the device to the engine's sweep, which keeps the carrier's device (in use).
			bool carrier_was_routed = false;
			for (const auto& output : effective_outputs_)
			{
				if (!carrier_id.empty() && output.device_id == carrier_id)
					carrier_was_routed = true;
			}

			apply_pending_ = false;
			effective_outputs_ = effective;
			routed_carrier_id_ = carrier_id;
			/* BetterFxSound: the router is changed after the lock is released: it creates the new outputs' rings and
			   threads, and config_mutex_ is taken by the timer and the controller's calls meanwhile */
			configure_router = true;
			router_outputs = effective;

			if (carrier_was_routed && carrier_plays && processing && !handed_back_ && carrier_setting_saved)
			{
				carrier_full_volume_id_ = carrier_id;
				set_full_volume_id = carrier_id;
				carrier_own_level = s_sndDevices_.savedPlaybackLevel;
				carrier_own_mute = s_sndDevices_.savedPlaybackMute;
			}
		}

		/* The carrier while it plays (its device is FxSound's), and the router's outputs while the router drives
		   them: each of those takes its device over and hands it back itself. While FxSound is off the router's
		   outputs don't (their streams only open when audio is written), so what is owed to their devices is put
		   back here, for example to Bluetooth headphones that left while in use and came back while FxSound is off. */
		/* BetterFxSound: the carrier stays FxSound's whenever FxSound is on, also between two reinits (the thread
		   stopped for a carrier switch or a device change): handing it back there only to take it over again at the
		   reinit made its own volume jump. Not while parked (the last reinit failed): nothing is captured, and the
		   carrier may well be the Windows default then, playing the apps directly. */
		if (carrier_plays && !handed_back_ && !parked_)
			in_use.push_back(carrier_id);
		if (multi_output_.isDriven())
		{
			for (const auto& output : effective_outputs_)
				in_use.push_back(output.device_id);
		}

		/*
		* BetterFxSound: a carrier that starts playing while its device is still to be set to 100% (it was handed back
		* when it was disabled, or the reinit just saved its own level) is held silent until that is done, after the
		* lock: it faded in at its own level times the app's gain, then jumped up when the device got to 100% (after the
		* router change). One that already plays keeps playing.
		*/
		if (carrier_plays)
		{
			const bool hold_carrier = !set_full_volume_id.empty() && !carrier_keeps_users_level &&
				!carrier_enabled_.load(std::memory_order_relaxed);
			if (hold_carrier)
			{
				deferred_carrier_enable_id_ = carrier_id;
			}
			else
			{
				deferred_carrier_enable_id_.clear();
				carrier_enabled_.store(true, std::memory_order_release);
			}
		}

		/* BetterFxSound: from the decision on, a level the device sends is not the user's, until 100% is set (below) and the
		   take-over window takes over (sndDevicesHdlType::playbackTakeOversPending) */
		if (!set_full_volume_id.empty() && !carrier_keeps_users_level)
			s_sndDevices_.playbackTakeOversPending++;
	}

	/* BetterFxSound: never waits for removed outputs (their render threads stop and hand their devices back on their own,
	   see MultiOutputRouter::configure()), so a removal no longer holds up the caller (the UI and the timer) */
	if (configure_router)
		multi_output_.configure(router_outputs);
	router_lock.unlock();

	/*
	* COM calls, outside the lock. The change is tagged with this app's GUID, so the playback volume callback
	* does not take it for the user's own mute setting (the one handed back when FxSound stops driving the device).
	* The device's own setting is recorded as owed first (kept if one is owed already: the reinit then saved it
	* from the record, see sndDevicesInitialSetupPlaybackDevice()), so it survives an unplug or a crash. BetterFxSound:
	* when 100% is set, the take-over records it itself (setDeviceFullVolumeById()): a hand-back of the device between a
	* record written here and the take-over erased it, and the device was left at 100% with nothing owed.
	*/
	if (!set_full_volume_id.empty())
	{
		if (carrier_keeps_users_level)
			owedVolumeRecord(set_full_volume_id, carrier_own_level, carrier_own_mute);
		bool full_volume_set = true;
		if (!carrier_keeps_users_level)
		{
			sndDevicesNoteEngineSetPlayback(&s_sndDevices_, 1.0f, FALSE, carrier_own_mute);
			full_volume_set = setDeviceFullVolumeById(set_full_volume_id, &kEngineVolumeEventContext, true, carrier_own_level,
				carrier_own_mute);
			if (full_volume_set)
			{
				/* BetterFxSound: the device may still send its own stored level shortly (see engineTookOverPlaybackTick) */
				DWORD took_over_tick = GetTickCount();
				if (took_over_tick == 0)
					took_over_tick = 1;
				s_sndDevices_.engineTookOverPlaybackTick = took_over_tick;
				carrier_reasserts_ = 0;
			}
			else
			{
				/* BetterFxSound: the device is not held at 100% */
				s_sndDevices_.engineTookOverPlaybackTick = 0;
			}
			s_sndDevices_.playbackTakeOversPending--;
		}

		{
			std::lock_guard<std::mutex> lock(config_mutex_);
			/*
			* BetterFxSound: a failed take-over (the endpoint not ready yet after a connect or a resume) was marked done all
			* the same, and the carrier played at its own level times the app's gain until the next reinit. It is tried
			* again shortly (processTimer()), a few times.
			*/
			if (full_volume_set)
			{
				carrier_volume_failures_ = 0;
			}
			else
			{
				if (carrier_full_volume_id_ == set_full_volume_id)
					carrier_full_volume_id_.clear();
				if (carrier_volume_failures_ < kCarrierVolumeRetries)
				{
					carrier_volume_failures_++;
					carrier_volume_retry_ = true;
					carrier_volume_retry_tick_ = GetTickCount();
				}
			}

			/* A carrier held silent for this plays from here on, unless a later change stopped or replaced it meanwhile */
			if (deferred_carrier_enable_id_ == set_full_volume_id)
			{
				deferred_carrier_enable_id_.clear();
				carrier_enabled_.store(true, std::memory_order_release);
			}
		}
	}

	/* A device the engine no longer uses (output turned off while it is the carrier, back after an unplug, left at
	   100% by a crash) gets its own setting back. */
	handBackUnusedDevices(in_use);
}

/*
* FUNCTION: reassertCarrierFullVolume()
* DESCRIPTION: BetterFxSound. The carrier's device changed its own level within a few seconds of the engine setting it to
* 100% (a Bluetooth headset with absolute volume sends its stored level once connected): it is set to 100% again, a few
* times at most per take-over. A change the user makes later is kept (sndDevicesHdlType::playbackLevelIsUsers).
*/
void AudioPassthruPrivate::reassertCarrierFullVolume()
{
	std::wstring carrier_id;
	{
		std::lock_guard<std::mutex> lock(config_mutex_);
		if (handed_back_ || parked_ || carrier_full_volume_id_.empty())
			return;
		carrier_id = carrier_full_volume_id_;
	}
	if (s_sndDevices_.playbackLevelIsUsers.load() != FALSE)
	{
		s_sndDevices_.engineTookOverPlaybackTick = 0;
		return;
	}
	const bool settings_saved = s_sndDevices_.playbackSettingsAreSaved && carrier_id == s_sndDevices_.savedPlaybackDeviceID;
	if (carrier_reasserts_ >= kCarrierReasserts)
	{
		/*
		* The device keeps changing it: the window ends. BetterFxSound: the change that raised this request was not recorded
		* by the callback (it only asked for 100% again), so the device's setting now is recorded here as the user's, as
		* the callback does for a later change (and as the additional outputs do): it stayed on the device unrecorded, the
		* carrier played at that level times the app's gain, and the old setting was put back at the hand-back.
		*/
		s_sndDevices_.engineTookOverPlaybackTick = 0;
		float level = 1.0f;
		BOOL mute = FALSE;
		if (settings_saved && getDeviceVolumeById(carrier_id, &level, &mute) && !((level >= 0.99f) && (mute == FALSE)))
		{
			s_sndDevices_.savedPlaybackMute = mute;
			s_sndDevices_.savedPlaybackLevel = level;
			s_sndDevices_.savedPlaybackLevelIsSaved = TRUE;
			float owed_level;
			BOOL owed_mute;
			if (owedVolumeGet(carrier_id, &owed_level, &owed_mute))
			{
				owedVolumeUpdate(carrier_id, level, mute);
				s_sndDevices_.playbackLevelIsUsers = TRUE;
			}
		}
		return;
	}
	if (!settings_saved)
		return;

	carrier_reasserts_++;
	sndDevicesNoteEngineSetPlayback(&s_sndDevices_, 1.0f, FALSE, s_sndDevices_.savedPlaybackMute);
	setDeviceFullVolumeById(carrier_id, &kEngineVolumeEventContext, false, 1.0f, FALSE);
}

/*
* FUNCTION: handBackUnusedDevices()
* DESCRIPTION: BetterFxSound. Puts the own level and mute back on every present device that is owed them and that
* the engine does not drive now. Cheap when nothing is owed: one registry read.
*/
void AudioPassthruPrivate::handBackUnusedDevices(const std::vector<std::wstring>& in_use)
{
	/* An additional output still opening its stream hands its device back itself once it is done (setDriven() did not
	   wait for it): a take-over it is still running would undo this sweep's hand-back and the record would be gone. */
	const std::vector<std::wstring> pending = multi_output_.pendingVolumeDevices();

	bool handed_back;
	bool parked;
	{
		std::lock_guard<std::mutex> lock(config_mutex_);
		handed_back = handed_back_;
		parked = parked_;
	}

	for (const auto& id : owedVolumeDevices())
	{
		if (std::find(in_use.begin(), in_use.end(), id) != in_use.end())
			continue;
		if (std::find(pending.begin(), pending.end(), id) != pending.end())
			continue;
		if (!isDevicePresent(id))
			continue;
		/* BetterFxSound: a hand-back of the device that is already running (a render thread's, possibly stuck in a driver
		   call) is not waited for here: the device stays owed and the sweep runs again shortly (processTimer()) */
		bool busy = false;
		const bool done = handBackOwedVolumeById(id, &busy);
		if (busy)
		{
			hand_back_retry_ = true;
			hand_back_retry_tick_ = GetTickCount();
		}
		/* BetterFxSound: the carrier's device handed back here (parked, or the carrier output turned off) is no longer
		   held at 100%, nor at a level the user set meanwhile: the next take-over sets 100% again */
		if (done && s_sndDevices_.playbackSettingsAreSaved && id == s_sndDevices_.savedPlaybackDeviceID)
		{
			s_sndDevices_.engineTookOverPlaybackTick = 0;
			s_sndDevices_.playbackLevelIsUsers = FALSE;
			/* BetterFxSound: while FxSound is off (the carrier could not be handed back at power off, and is back now) the
			   setting is no longer kept as saved either, as after a hand-back at power off: the next power on reads the
			   device's own setting afresh, instead of putting this one back over what the user sets meanwhile.
			   BetterFxSound: also while parked (the last reinit failed): the device plays the apps directly at its own
			   level, which the user may change, possibly with no callback tracking it (the failed reinit may have released
			   it). The next successful reinit kept the stale setting and recorded it as owed (a later hand-back put the
			   pre-park level back), or, on another carrier, put it back on this device a second time. */
			if (handed_back || parked)
			{
				s_sndDevices_.playbackSettingsAreSaved = FALSE;
				s_sndDevices_.playbackCallbackIsOnSavedDevice = FALSE;
			}
		}
	}
}

/*
* FUNCTION: isProcessing()
* DESCRIPTION: BetterFxSound. True while the processing thread runs, that is while FxSound drives the devices and
* the FxSound virtual device is the Windows default.
*/
bool AudioPassthruPrivate::isProcessing() const
{
	HANDLE thread = hProcessingThread_;
	if (thread == NULL || thread == INVALID_HANDLE_VALUE || i_kill_processing_thread_)
		return false;

	DWORD exit_code = 0;
	return GetExitCodeThread(thread, &exit_code) && exit_code == STILL_ACTIVE;
}

/*
* FUNCTION: applyCarrierGain()
* DESCRIPTION: BetterFxSound. Applies the Windows master volume (level and mute) times the carrier's own trim
* to the carrier in place, or fades it to silence when the carrier output is disabled. Changes are ramped
* over about 10 ms so they do not click. Processing thread only: atomics and arithmetic, no allocation,
* no lock, no COM call.
*
* Loopback capture is taken before the virtual device's endpoint volume, so the buffer is full scale and
* this is the only place the master volume is applied to the carrier: there is no double attenuation.
*/
void AudioPassthruPrivate::applyCarrierGain(float* buffer, UINT32 frames, UINT32 channels, UINT32 sample_rate, bool enabled)
{
	if (buffer == NULL || frames == 0 || channels == 0)
		return;

	const float target = enabled
		? carrier_trim_.load(std::memory_order_relaxed) * masterVolumeGain()
		: 0.0f;

	const size_t samples = (size_t)frames * channels;

	if (carrier_gain_ == target)
	{
		// Steady state.
		if (target == 1.0f)
			return;
		if (target == 0.0f)
		{
			memset(buffer, 0, sizeof(float) * samples);
			return;
		}
		for (size_t i = 0; i < samples; i++)
			buffer[i] *= target;
		return;
	}

	const float step = (float)(1.0 / (0.01 * (double)(sample_rate > 0 ? sample_rate : 48000)));
	float gain = carrier_gain_;
	for (UINT32 i = 0; i < frames; i++)
	{
		gain = rampGain(gain, target, step);
		float* frame = buffer + (size_t)i * channels;
		for (UINT32 c = 0; c < channels; c++)
			frame[c] *= gain;
	}
	carrier_gain_ = gain;
}

/*
* FUNCTION: applyMainDelay()
* DESCRIPTION: BetterFxSound. Delays the carrier in place. Processing thread only, no allocation.
* With a delay of 0 the audio passes through unchanged.
* A new delay is moved to the way the additional outputs do it: the line's output fades out (~2 ms), the read position
* moves, and it fades back in. On a longer delay, what the line would play again (already played) is cleared first, so
* the change plays silence instead. The read position used to jump at once, which clicked and played up to 500 ms of
* audio twice (or skipped it).
* silence_fill: the block is silence handed over during a pause in the loopback (see carrierDelayTailFrames), which plays
* out what the line still holds. s_sndDevices_.carrierDelayTailFrames is kept up to date for sndDevicesDoCapture().
*/
void AudioPassthruPrivate::applyMainDelay(float* buffer, UINT32 frames, UINT32 channels, UINT32 sample_rate, bool silence_fill)
{
	if (buffer == NULL || channels == 0 || channels > kMainDelayChannels || sample_rate == 0 || main_delay_buffer_.empty())
	{
		s_sndDevices_.carrierDelayTailFrames = 0;
		return;
	}

	// BetterFxSound: plus the offset that lines the carrier's path up with the additional outputs' (threadWorker()). The
	// carrier's own delay is capped first, leaving room in the line for the largest offset (MultiOutputRouter::kMaxPathOffsetMs):
	// capping the sum cut the carrier's own delay short by whatever offset the paths had at the time, so the carrier fell
	// out of the alignment the offset is for, and a measurement subtracted a delay larger than the one played. The
	// controller caps a measured carrier delay the same way (FxController::startDelayCalibration()).
	const UINT64 offset_reserve_frames = (UINT64)MultiOutputRouter::kMaxPathOffsetMs * sample_rate / 1000;
	const UINT64 own_cap_frames = ((UINT64)kMainDelayFrames - 1 > offset_reserve_frames) ? (UINT64)kMainDelayFrames - 1 - offset_reserve_frames : 0;
	const int own_delay_ms = main_delay_ms_.load(std::memory_order_relaxed);
	UINT64 own_frames = (UINT64)(own_delay_ms > 0 ? own_delay_ms : 0) * sample_rate / 1000;
	if (own_frames > own_cap_frames)
		own_frames = own_cap_frames;
	UINT64 total_frames = own_frames + (UINT64)(carrier_path_offset_ms_ > 0 ? carrier_path_offset_ms_ : 0) * sample_rate / 1000;
	if (total_frames >= kMainDelayFrames)
		total_frames = kMainDelayFrames - 1;
	UINT32 delay_frames = (UINT32)total_frames;

	// A new format invalidates what is stored, start over with silence.
	UINT32 format = (sample_rate << 4) | channels;
	if (format != main_delay_format_)
	{
		std::fill(main_delay_buffer_.begin(), main_delay_buffer_.end(), 0.0f);
		main_delay_write_ = 0;
		main_delay_format_ = format;
		main_delay_applied_frames_ = delay_frames;
		main_delay_silent_frames_ = kMainDelayFrames;
		main_delay_fade_ = 1.0f;
		main_delay_switching_ = false;
		s_sndDevices_.carrierDelayTailFrames = 0;
	}

	UINT32 tail_frames = s_sndDevices_.carrierDelayTailFrames;
	const UINT32 mask = kMainDelayFrames - 1;
	const float fade_step = (float)(1.0 / (0.002 * (double)sample_rate));
	for (UINT32 i = 0; i < frames; i++)
	{
		if (!main_delay_switching_ && delay_frames != main_delay_applied_frames_)
			main_delay_switching_ = true;

		if (main_delay_switching_ && main_delay_fade_ <= 0.0f)
		{
			// Faded out: move the read position. The frame read now under the old delay is the oldest not played
			// yet, so on a longer delay the frames between the new and the old read positions were played already.
			const UINT32 old_frames = main_delay_applied_frames_;
			if (delay_frames > old_frames)
			{
				for (UINT32 k = old_frames + 1; k <= delay_frames; k++)
					memset(&main_delay_buffer_[(size_t)((main_delay_write_ - k) & mask) * kMainDelayChannels], 0, sizeof(float) * channels);
				if (tail_frames > 0)
					tail_frames += delay_frames - old_frames;
			}
			else
			{
				tail_frames = (tail_frames > old_frames - delay_frames) ? tail_frames - (old_frames - delay_frames) : 0;
			}
			main_delay_applied_frames_ = delay_frames;
			main_delay_switching_ = false;
		}

		if (main_delay_switching_)
			main_delay_fade_ = (main_delay_fade_ > fade_step) ? main_delay_fade_ - fade_step : 0.0f;
		else if (main_delay_fade_ < 1.0f)
			main_delay_fade_ = (main_delay_fade_ + fade_step < 1.0f) ? main_delay_fade_ + fade_step : 1.0f;

		float* frame = buffer + (size_t)i * channels;

		// BetterFxSound: how long the line has been fed silence (about -100 dB or less), see alignPaths()
		bool frame_silent = true;
		for (UINT32 c = 0; c < channels; c++)
		{
			if (frame[c] > 1.0e-5f || frame[c] < -1.0e-5f)
				frame_silent = false;
		}
		if (!frame_silent)
			main_delay_silent_frames_ = 0;
		else if (main_delay_silent_frames_ < kMainDelayFrames)
			main_delay_silent_frames_++;

		float* slot_in = &main_delay_buffer_[(size_t)(main_delay_write_ & mask) * kMainDelayChannels];
		memcpy(slot_in, frame, sizeof(float) * channels);
		const float* slot_out = &main_delay_buffer_[(size_t)((main_delay_write_ - main_delay_applied_frames_) & mask) * kMainDelayChannels];
		if (main_delay_fade_ >= 1.0f)
		{
			memcpy(frame, slot_out, sizeof(float) * channels);
		}
		else
		{
			for (UINT32 c = 0; c < channels; c++)
				frame[c] = slot_out[c] * main_delay_fade_;
		}
		main_delay_write_++;
	}

	// What the line holds that is not played yet: after captured audio, a whole delay's worth; silence handed over
	// for a pause pushes that much of it out.
	if (!silence_fill)
		tail_frames = main_delay_applied_frames_;
	else
		tail_frames = (tail_frames > frames) ? tail_frames - frames : 0;
	s_sndDevices_.carrierDelayTailFrames = tail_frames;
}

/*
* FUNCTION: startDelayCalibration()
* DESCRIPTION: BetterFxSound. Starts measuring the delay of every enabled output that is present with the
* microphone microphone_id (empty: the Windows default one): the carrier if it is enabled, and every output currently playing through the router (those are
* already limited to enabled, present devices). With nothing to measure it fails at once, with an error that
* says whether no output is turned on or none of those turned on is connected. It also fails at once when the
* sweeps could not be heard (processing stopped or muted, Windows volume muted or at 0) or a carrier switch is
* pending. A carrier switch while it runs aborts it (applyAdditionalOutputs()).
*/
bool AudioPassthruPrivate::startDelayCalibration(const std::wstring& microphone_id)
{
	int i_resultFlag;
	wchar_t wcp_targeted_guid[PT_MAX_GENERIC_STRLEN];
	wchar_t wcp_dfx_guid[PT_MAX_GENERIC_STRLEN];

	// BetterFxSound: read before isProcessing() is checked below, so a processing thread that ends from here on
	// (a reinit, which interrupts every output) stops the measurement.
	const unsigned int stream_generation = stream_generation_.load();

	if (sndDevicesGetID(hp_sndDevices_, SND_DEVICES_TARGETED_REAL_PLAYBACK, wcp_targeted_guid, &i_resultFlag) != OKAY)
		wcp_targeted_guid[0] = L'\0';
	if (sndDevicesGetID(hp_sndDevices_, SND_DEVICES_VIRTUAL_PLAYBACK_DFX, wcp_dfx_guid, &i_resultFlag) != OKAY)
		wcp_dfx_guid[0] = L'\0';

	// A change that is still waiting for the end of a previous measurement goes in first, so the targets
	// below match what the router really plays.
	{
		bool apply_pending;
		{
			std::lock_guard<std::mutex> lock(config_mutex_);
			apply_pending = apply_pending_;
		}
		if (apply_pending && calibration_->getState(NULL) != DelayCalibration::State::Running)
			applyAdditionalOutputs();
	}

	std::vector<DelayCalibration::Target> targets;
	std::wstring no_targets_error;
	// BetterFxSound: built here and stored only once this request has really started a measurement, so a second
	// request while one runs (refused by calibration_->start()) cannot replace the running one's list.
	std::vector<std::wstring> unavailable;
	{
		// BetterFxSound: router_mutex_ too, so the router's list is the one effective_outputs_ holds (applyAdditionalOutputs()).
		std::lock_guard<std::mutex> router_lock(router_mutex_);
		std::lock_guard<std::mutex> lock(config_mutex_);

		// The carrier is measured only if it is enabled, and is not necessarily the first result. Each target
		// carries its current delay: its sweep arrives that much later and is listened for that much longer.
		if (wcp_targeted_guid[0] != L'\0' && carrier_enabled_.load(std::memory_order_relaxed))
		{
			DelayCalibration::Target carrier_target = { std::wstring(wcp_targeted_guid), -1, main_delay_ms_.load(std::memory_order_relaxed) };
			targets.push_back(carrier_target);
		}
		// BetterFxSound: an output whose device could not be opened (held by an exclusive-mode app, a driver failing) is
		// not measured: its sweeps could not be heard, and it was reported as not heard. It gets an entry that says so
		// (getDelayCalibrationResults()). Its index stays its own.
		const std::vector<AdditionalOutputStatus> router_status = multi_output_.getStatus();
		for (size_t i = 0; i < effective_outputs_.size(); i++)
		{
			bool failed = false;
			for (const auto& status : router_status)
			{
				if (status.device_id == effective_outputs_[i].device_id && status.failed)
					failed = true;
			}
			if (failed)
			{
				unavailable.push_back(effective_outputs_[i].device_id);
				continue;
			}
			DelayCalibration::Target target = { effective_outputs_[i].device_id, (int)i, effective_outputs_[i].delay_ms };
			targets.push_back(target);
		}

		// A carrier switch during the measurement aborts it, see applyAdditionalOutputs().
		if (calibration_->getState(NULL) != DelayCalibration::State::Running)
			calibration_carrier_id_ = wcp_targeted_guid;

		// The sweeps could not be heard anywhere, or would be played to a carrier that is about to change:
		// fail at once with the reason rather than play them for nothing.
		std::wstring cannot_run_error;
		if (!pending_carrier_id_.empty())
			cannot_run_error = L"The outputs are not ready yet. Wait a moment, then synchronize again.";
		else if (mute_ || !isProcessing())
			cannot_run_error = L"FxSound is not playing sound right now. Make sure it is on, wait a moment, then synchronize again.";
		else if (masterVolumeGain() <= 0.0f)
			cannot_run_error = L"The Windows volume is muted or at 0, so the test sound cannot be heard. Turn it up, then synchronize again.";

		if (!targets.empty() && !cannot_run_error.empty())
		{
			targets.clear();
			no_targets_error = cannot_run_error;
		}
		// Nothing to measure: say why. No output turned on, or none of those turned on is connected, or
		// (rarely) the outputs are still being set up, for example during a switch of the carrier.
		else if (targets.empty())
		{
			bool any_enabled = false;
			bool any_connected = false;
			for (const auto& output : outputs_)
			{
				if (!output.enabled || output.device_id.empty() || output.device_id == wcp_dfx_guid)
					continue;
				any_enabled = true;
				if (isOutputPresent(output.device_id))
					any_connected = true;
			}

			if (!any_enabled)
				no_targets_error = L"No output is turned on. Turn on at least one output, then synchronize again.";
			else if (!unavailable.empty())
				no_targets_error = L"The outputs that are turned on could not be opened. Another app may be using them exclusively. Close it, then synchronize again.";
			else if (!any_connected)
				no_targets_error = L"None of the outputs that are turned on is connected. Connect one of them, then synchronize again.";
			else
				no_targets_error = L"The outputs are not ready yet. Wait a moment, then synchronize again.";
		}
	}

	// With no target the measurement fails at once with the error above. The virtual device is only needed
	// to play the test sound, so it is required only when there is something to measure.
	if (!targets.empty() && wcp_dfx_guid[0] == L'\0')
		return false;

	// solo_ and multi_output_ are declared before calibration_, which ~AudioPassthruPrivate() shuts down first.
	std::atomic<int>* solo = &solo_;
	MultiOutputRouter* router = &multi_output_;
	if (!calibration_->start(std::wstring(wcp_dfx_guid), microphone_id, targets, [solo](int index) { solo->store(index, std::memory_order_relaxed); },
		[router]() { router->requestExactAlignment(); }, [router]() { return router->exactAlignmentPending(); },
		no_targets_error, &stream_generation_, stream_generation))
		return false;

	{
		std::lock_guard<std::mutex> lock(config_mutex_);
		calibration_unavailable_.swap(unavailable);
	}
	return true;
}

void AudioPassthruPrivate::cancelDelayCalibration()
{
	calibration_->cancel();
}

int AudioPassthruPrivate::getDelayCalibrationState(int* progress_percent)
{
	return (int)calibration_->getState(progress_percent);
}

std::vector<DelayCalibrationResult> AudioPassthruPrivate::getDelayCalibrationResults()
{
	std::vector<DelayCalibrationResult> results = calibration_->getResults();

	// BetterFxSound: the outputs left out because their device could not be opened (startDelayCalibration()).
	if (!results.empty())
	{
		std::lock_guard<std::mutex> lock(config_mutex_);
		for (const auto& device_id : calibration_unavailable_)
		{
			DelayCalibrationResult result;
			result.device_id = device_id;
			result.measured = false;
			result.unavailable = true;
			results.push_back(result);
		}
	}
	return results;
}

std::vector<AdditionalOutputStatus> AudioPassthruPrivate::getAdditionalOutputStatus()
{
	return multi_output_.getStatus();
}

/*
* FUNCTION: getEngineStatus()
* DESCRIPTION: BetterFxSound. The engine's runtime state of the outputs, for diagnostics (status.json). UI/timer thread:
* config_mutex_ is never taken by the audio threads, and the router's status is read from relaxed atomics.
*/
EngineStatus AudioPassthruPrivate::getEngineStatus()
{
	EngineStatus status;
	status.processing = isProcessing();
	status.muted = mute_;
	status.driven = multi_output_.isDriven();
	status.carrier_enabled = carrier_enabled_.load(std::memory_order_relaxed);
	{
		std::lock_guard<std::mutex> lock(config_mutex_);
		status.parked = parked_;
		status.handed_back = handed_back_;
		status.carrier_id = routed_carrier_id_;
		status.pending_carrier_id = pending_carrier_id_;
		status.failed_carrier_id = failed_carrier_id_;
	}
	status.outputs = multi_output_.getStatus();
	return status;
}

std::wstring AudioPassthruPrivate::getDelayCalibrationError()
{
	return calibration_->getError();
}
