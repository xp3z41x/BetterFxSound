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
#include "AudioPassthru.h"
#include "u_AudioPassthru.h"
#include "sndDevices.h"



AudioPassthru::AudioPassthru()
{
	data_ = new AudioPassthruPrivate();
}

AudioPassthru::~AudioPassthru()
{
	// BetterFxSound: a processing thread that could not be stopped (stuck in a WASAPI call on a hung device) still uses
	// the engine on every block: it is left allocated on purpose rather than destroyed under that thread.
	if (data_->shutdown())
		delete data_;
	data_ = nullptr;
}

int AudioPassthru::init()
{
    try 
    {
        return data_->init();
    }
    catch (...)
    {
        return(NOT_OKAY_NO_BREAK);
    }
}

void AudioPassthru::setDspProcessingModule(DfxDsp* p_dfx_dsp)
{
	data_->setDspProcessingModule(p_dfx_dsp);
}


std::vector<SoundDevice> AudioPassthru::getSoundDevices(bool active_devices)
{
	return data_->getSoundDevices(active_devices);
}

void AudioPassthru::setAsPlaybackDevice(const SoundDevice sound_device)
{
	data_->setTargetedRealPlaybackDevice(sound_device.pwszID);
}

/*
* FUNCTION: setBufferLength()
* DESCRIPTION:
*
*  Sets the buffer length.
*
*/
int AudioPassthru::setBufferLength(int i_buffer_length_msecs)
{
	return data_->setBufferLength(i_buffer_length_msecs);
}

/*
* FUNCTION: processTimer()
* DESCRIPTION:
*
*  Process the snd server timer.
*/
int AudioPassthru::processTimer()
{
	auto ret = data_->processTimer();
    if (!data_->isPlaybackDeviceAvailable())
    {
        return(NOT_OKAY_NO_BREAK);
    }
    return ret;
}


void AudioPassthru::mute(bool mute)
{
	data_->mute(mute);
}

void AudioPassthru::registerCallback(AudioPassthruCallback* callback)
{
	data_->registerCallback(callback);
}

bool AudioPassthru::isPlaybackDeviceAvailable()
{
    return data_->isPlaybackDeviceAvailable();
}

bool AudioPassthru::checkDeviceChanges()
{
    return data_->checkDeviceChanges();
}

bool AudioPassthru::isCarrierSwitchPending()
{
    return data_->isCarrierSwitchPending();
}

std::wstring AudioPassthru::getFailedCarrierId()
{
    return data_->getFailedCarrierId();
}

void AudioPassthru::restoreDefaultPlaybackDevice()
{
    data_->restoreDefaultPlaybackDevice();
}
// BetterFxSound: multiple simultaneous outputs.
void AudioPassthru::setOutputs(const std::vector<OutputConfig>& outputs)
{
	data_->setOutputs(outputs);
}

std::vector<AdditionalOutputStatus> AudioPassthru::getAdditionalOutputStatus()
{
	return data_->getAdditionalOutputStatus();
}

EngineStatus AudioPassthru::getEngineStatus()
{
	return data_->getEngineStatus();
}

bool AudioPassthru::startDelayCalibration(const std::wstring& microphone_id)
{
	return data_->startDelayCalibration(microphone_id);
}

std::vector<CaptureDevice> AudioPassthru::getCaptureDevices(std::wstring* default_id)
{
	return DelayCalibration::listMicrophones(default_id);
}

void AudioPassthru::cancelDelayCalibration()
{
	data_->cancelDelayCalibration();
}

int AudioPassthru::getDelayCalibrationState(int* progress_percent)
{
	return data_->getDelayCalibrationState(progress_percent);
}

std::vector<DelayCalibrationResult> AudioPassthru::getDelayCalibrationResults()
{
	return data_->getDelayCalibrationResults();
}

std::wstring AudioPassthru::getDelayCalibrationError()
{
	return data_->getDelayCalibrationError();
}
