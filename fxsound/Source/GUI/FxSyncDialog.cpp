/*
BetterFxSound
Copyright (C) 2026  BetterFxSound contributors

This file is part of BetterFxSound, a modified version of FxSound
(Copyright (C) 2025 FxSound LLC).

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

#include "FxSyncDialog.h"
#include "FxController.h"
#include "FxTheme.h"

//==============================================================================
FxSyncDialog::FxSyncDialog(Component* owner, std::function<void()> on_applied)
	: FxWindow("Sync"), owner_(owner), on_applied_(std::move(on_applied))
{
	content_.start_button_.onClick = [this]() { start(); };
	content_.cancel_button_.onClick = [this]() { cancel(); };

	loadMicrophones();
	setContent(&content_);

	if (owner != nullptr && owner->isShowing())
		setCentrePosition(owner->getScreenBounds().getCentre());	// A window: its position is on the screen
	else
		centreWithSize(getWidth(), getHeight());
	addToDesktop(0);
	toFront(true);
	setAlwaysOnTop(true);

	// Also watches the owner while idle (see closeButtonPressed()).
	startTimer(POLL_MS);
}

FxSyncDialog::~FxSyncDialog()
{
	stopTimer();
	// Closing the window while measuring stops the measurement.
	if (measuring_)
		FxController::getInstance().cancelDelayCalibration();
}

void FxSyncDialog::loadMicrophones()
{
	auto& controller = FxController::getInstance();
	String default_id;
	auto microphones = controller.getMicrophones(&default_id);
	const auto last_id = controller.getSyncMicrophoneId();

	content_.microphones_.clear(NotificationType::dontSendNotification);
	microphone_ids_.clear();

	int selected = 0;
	int default_item = 0;
	for (const auto& microphone : microphones)
	{
		const String id(microphone.id.c_str());
		microphone_ids_.add(id);
		const int item = microphone_ids_.size();
		content_.microphones_.addItem(String(microphone.name.c_str()), item);
		if (id == last_id)
			selected = item;
		if (id == default_id)
			default_item = item;
	}

	if (microphone_ids_.isEmpty())
	{
		content_.microphones_.setEnabled(false);
		content_.start_button_.setEnabled(false);
		showError(TRANS("No microphone found"));
		return;
	}

	// The last microphone chosen, or the Windows default one if it is gone.
	if (selected == 0)
		selected = default_item != 0 ? default_item : 1;
	content_.microphones_.setSelectedId(selected, NotificationType::dontSendNotification);
	content_.microphones_.setEnabled(true);
	content_.start_button_.setEnabled(true);
	showError({});
}

void FxSyncDialog::start()
{
	if (measuring_ || closed_)
		return;

	const int index = content_.microphones_.getSelectedId() - 1;
	if (index < 0 || index >= microphone_ids_.size())
		return;

	if (!FxController::getInstance().startDelayCalibration(microphone_ids_[index]))
	{
		showError(TRANS("Sync could not start. Make sure FxSound is on and at least one output is enabled."));
		return;
	}

	showError({});
	content_.progress_ = 0.0;
	setMeasuring(true);
}

void FxSyncDialog::cancel()
{
	close();
}

void FxSyncDialog::close()
{
	if (closed_)
		return;
	closed_ = true;

	stopTimer();
	if (measuring_)
	{
		measuring_ = false;
		FxController::getInstance().cancelDelayCalibration();
	}

	exitModalState(0);
	removeFromDesktop();
	setVisible(false);
}

void FxSyncDialog::setMeasuring(bool measuring)
{
	measuring_ = measuring;

	content_.start_button_.setVisible(!measuring);
	content_.microphones_.setEnabled(!measuring && !microphone_ids_.isEmpty());
	content_.progress_bar_.setVisible(measuring);
	content_.resized();
}

void FxSyncDialog::showError(const String& error)
{
	content_.error_.setText(error, NotificationType::dontSendNotification);
	content_.error_.setVisible(error.isNotEmpty());
	content_.resized();
}

void FxSyncDialog::timerCallback()
{
	// The main window was hidden or switched to the Lite view.
	if (owner_ == nullptr || !owner_->isShowing())
	{
		close();
		return;
	}

	if (!measuring_)
		return;

	auto& controller = FxController::getInstance();
	int progress = 0;
	const auto state = controller.getDelayCalibrationState(&progress);

	if (state == 1)
	{
		content_.progress_ = jlimit(0, 100, progress) / 100.0;
		return;
	}

	setMeasuring(false);

	if (state == 2)
	{
		bool applied = false;
		const auto summary = controller.applyDelayCalibrationResults(&applied);
		if (applied)
		{
			if (on_applied_)
				on_applied_();
			close();
			return;
		}
		showError(summary);
	}
	else if (state == 3)
	{
		showError(controller.getDelayCalibrationError());
	}
	else
	{
		// Stopped by FxSound itself (turned off, sleep), not by the user, who cancels by closing this dialog.
		const auto interruption = controller.getDelayCalibrationInterruption();
		showError(interruption.isNotEmpty() ? interruption : TRANS("Sync cancelled."));
	}
}

bool FxSyncDialog::keyPressed(const KeyPress& key)
{
	if (key == KeyPress::escapeKey)
	{
		close();
		return true;
	}

	return Component::keyPressed(key);
}

void FxSyncDialog::closeButtonPressed()
{
	close();
}

//==============================================================================
FxSyncDialog::Content::Content() : progress_bar_(progress_), start_button_(TRANS("Start")), cancel_button_(TRANS("Cancel"))
{
	auto& theme = dynamic_cast<FxTheme&>(LookAndFeel::getDefaultLookAndFeel());

	microphones_.setWantsKeyboardFocus(true);

	progress_bar_.setPercentageDisplay(false);
	progress_bar_.setColour(ProgressBar::ColourIds::backgroundColourId, Colour(FXCOLOR(DefaultFill)).withAlpha(1.0f));
	progress_bar_.setColour(ProgressBar::ColourIds::foregroundColourId, Colour(FXCOLOR(HighlightedFill)).withAlpha(1.0f));

	error_.setFont(theme.getNormalFont());
	error_.setColour(Label::ColourIds::textColourId, Colour(FXCOLOR(DefaultText)).withAlpha(1.0f));
	error_.setJustificationType(Justification::topLeft);
	error_.setMinimumHorizontalScale(1.0f);
	error_.setBorderSize(BorderSize<int>(0));
	error_.setInterceptsMouseClicks(false, false);

	start_button_.setMouseCursor(MouseCursor::PointingHandCursor);
	cancel_button_.setMouseCursor(MouseCursor::PointingHandCursor);

	addAndMakeVisible(microphones_);
	addChildComponent(progress_bar_);
	addChildComponent(error_);
	addAndMakeVisible(start_button_);
	addAndMakeVisible(cancel_button_);

	setSize(WIDTH, HEIGHT);
}

void FxSyncDialog::Content::resized()
{
	auto bounds = getLocalBounds().reduced(MARGIN, MARGIN);

	microphones_.setBounds(bounds.removeFromTop(COMBO_HEIGHT));

	auto buttons = bounds.removeFromBottom(BUTTON_HEIGHT);
	cancel_button_.setBounds(buttons.removeFromRight(BUTTON_WIDTH));
	buttons.removeFromRight(10);
	start_button_.setBounds(buttons.removeFromRight(BUTTON_WIDTH));

	// The progress bar (while measuring) and the error (otherwise) share the space between them.
	bounds.reduce(0, 8);
	progress_bar_.setBounds(bounds.withSizeKeepingCentre(bounds.getWidth(), PROGRESS_HEIGHT));
	error_.setBounds(bounds);
}
