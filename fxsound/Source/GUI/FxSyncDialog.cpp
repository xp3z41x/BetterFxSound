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
FxSyncDialog::FxSyncDialog(Component* owner, std::function<void()> on_applied, std::function<void()> on_measuring_changed)
	: FxWindow("Sync"), owner_(owner), on_applied_(std::move(on_applied)), on_measuring_changed_(std::move(on_measuring_changed))
{
	content_.start_button_.onClick = [this]() { start(); };
	content_.cancel_button_.onClick = [this]() { cancel(); };

	loadMicrophones(true);
	setContent(&content_);

	if (owner != nullptr && owner->isShowing())
		setCentrePosition(owner->getScreenBounds().getCentre());	// A window: its position is on the screen
	else
		centreWithSize(getWidth(), getHeight());
	addToDesktop(0);
	toFront(true);
	setAlwaysOnTop(true);

	// Also watches the owner and lists the microphones again while idle.
	startTimer(POLL_MS);
}

FxSyncDialog::~FxSyncDialog()
{
	stopTimer();
	// Closing the window while measuring stops the measurement.
	if (measuring_)
		FxController::getInstance().cancelDelayCalibration();
}

void FxSyncDialog::loadMicrophones(bool initial)
{
	auto& controller = FxController::getInstance();
	String default_id;
	auto microphones = controller.getMicrophones(&default_id);

	StringArray ids;
	StringArray names;
	for (const auto& microphone : microphones)
	{
		ids.add(String(microphone.id.c_str()));
		names.add(String(microphone.name.c_str()));
	}
	if (!initial && ids == microphone_ids_ && names == microphone_names_)
		return;

	// Kept: the microphone selected now if it is still there; first: the last one chosen, or the Windows default one.
	String preferred;
	const int current = content_.microphones_.getSelectedId() - 1;
	if (!initial && current >= 0 && current < microphone_ids_.size())
		preferred = microphone_ids_[current];
	if (!ids.contains(preferred))
		preferred = controller.getSyncMicrophoneId();
	if (!ids.contains(preferred))
		preferred = default_id;

	microphone_ids_ = ids;
	microphone_names_ = names;
	content_.microphones_.clear(NotificationType::dontSendNotification);
	for (int i = 0; i < ids.size(); i++)
		content_.microphones_.addItem(names[i], i + 1);

	if (ids.isEmpty())
	{
		content_.microphones_.setEnabled(false);
		content_.start_button_.setEnabled(false);
		no_microphone_ = true;
		showError(TRANS("No microphone found"));
		return;
	}

	const int index = ids.indexOf(preferred);
	content_.microphones_.setSelectedId(index >= 0 ? index + 1 : 1, NotificationType::dontSendNotification);
	content_.microphones_.setEnabled(true);
	content_.start_button_.setEnabled(true);
	if (no_microphone_ || initial)
		showError({});
}

void FxSyncDialog::start()
{
	if (measuring_ || closed_)
		return;

	const int index = content_.microphones_.getSelectedId() - 1;
	if (index < 0 || index >= microphone_ids_.size())
		return;

	content_.cancel_button_.setButtonText(TRANS("Cancel"));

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
		if (on_measuring_changed_)
			on_measuring_changed_();
	}

	exitModalState(0);
	removeFromDesktop();
	setVisible(false);
}

void FxSyncDialog::setMeasuring(bool measuring)
{
	measuring_ = measuring;
	refresh_ticks_ = 0;

	content_.start_button_.setVisible(!measuring);
	content_.microphones_.setEnabled(!measuring && !microphone_ids_.isEmpty());
	content_.setMeasuring(measuring);
	setContent(&content_);

	if (on_measuring_changed_)
		on_measuring_changed_();
}

void FxSyncDialog::showError(const String& error)
{
	no_microphone_ = no_microphone_ && error.isNotEmpty();
	content_.setError(error);
	// The window takes its size from its content.
	setContent(&content_);
}

bool FxSyncDialog::ownerAttached() const
{
	// Like isShowing(), without its minimised check: Win+D or Win+M must not stop a measurement.
	for (const Component* component = owner_.getComponent(); component != nullptr; component = component->getParentComponent())
	{
		if (!component->isVisible())
			return false;
		if (component->getParentComponent() == nullptr)
			return component->isOnDesktop();
	}
	return false;
}

void FxSyncDialog::timerCallback()
{
	// The main window was hidden or switched to the Lite view.
	if (!ownerAttached())
	{
		close();
		return;
	}

	if (!measuring_)
	{
		if (++refresh_ticks_ >= REFRESH_TICKS && !content_.microphones_.isPopupActive())
		{
			refresh_ticks_ = 0;
			loadMicrophones(false);
		}
		return;
	}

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
		String warnings;
		const auto summary = controller.applyDelayCalibrationResults(&applied, &warnings);
		if (applied)
		{
			if (on_applied_)
				on_applied_();
			if (warnings.isEmpty())
			{
				close();
				return;
			}
			// The delays are set, but some outputs were not measured or a delay was capped: say so.
			content_.cancel_button_.setButtonText(TRANS("Close"));
			showError(warnings);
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
	microphones_.setWantsKeyboardFocus(true);

	progress_bar_.setPercentageDisplay(false);
	progress_bar_.setColour(ProgressBar::ColourIds::backgroundColourId, Colour(FXCOLOR(DefaultFill)).withAlpha(1.0f));
	progress_bar_.setColour(ProgressBar::ColourIds::foregroundColourId, Colour(FXCOLOR(HighlightedFill)).withAlpha(1.0f));

	start_button_.setMouseCursor(MouseCursor::PointingHandCursor);
	cancel_button_.setMouseCursor(MouseCursor::PointingHandCursor);

	addAndMakeVisible(microphones_);
	addChildComponent(progress_bar_);
	addAndMakeVisible(start_button_);
	addAndMakeVisible(cancel_button_);

	updateSize();
}

void FxSyncDialog::Content::setError(const String& error)
{
	error_ = error;
	error_height_ = 0;
	error_layout_ = TextLayout();

	if (error_.isNotEmpty())
	{
		auto& theme = dynamic_cast<FxTheme&>(LookAndFeel::getDefaultLookAndFeel());

		// Wrapped on words to the dialog's width; the dialog grows to its height, so nothing is cut off.
		AttributedString text;
		text.setText(error_);
		text.setFont(theme.getNormalFont());
		text.setColour(Colour(FXCOLOR(DefaultText)).withAlpha(1.0f));
		text.setJustification(Justification::topLeft);
		text.setWordWrap(AttributedString::WordWrap::byWord);
		error_layout_.createLayout(text, (float)(WIDTH - 2 * MARGIN));
		error_height_ = (int)std::ceil(error_layout_.getHeight());
	}

	updateSize();
	repaint();
}

void FxSyncDialog::Content::setMeasuring(bool measuring)
{
	measuring_ = measuring;
	progress_bar_.setVisible(measuring);
	updateSize();
	repaint();
}

void FxSyncDialog::Content::updateSize()
{
	const int middle = jmax(MIN_MIDDLE_HEIGHT, measuring_ ? PROGRESS_HEIGHT : error_height_);
	setSize(WIDTH, MARGIN + COMBO_HEIGHT + GAP + middle + GAP + BUTTON_HEIGHT + MARGIN);
	resized();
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
	middle_ = bounds.reduced(0, GAP);
	progress_bar_.setBounds(middle_.withSizeKeepingCentre(middle_.getWidth(), PROGRESS_HEIGHT));
}

void FxSyncDialog::Content::paint(Graphics& g)
{
	if (!measuring_ && error_height_ > 0)
		error_layout_.draw(g, middle_.toFloat());
}
