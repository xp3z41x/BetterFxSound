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

#pragma once

#include <JuceHeader.h>
#include "FxWindow.h"
#include "FxComboBox.h"

//==============================================================================
/*
* BetterFxSound: the "Sync delays with microphone" dialog. The user picks the microphone, starts the measurement and
* can cancel it; its progress and errors show here, and it closes by itself once the delays are applied without a
* warning (with one, it stays open showing it). It grows to fit the error. It is modal over the main window, and closes
* (cancelling a running measurement) when the window it was opened over is hidden or no longer shows it (Lite view),
* but not when that window is only minimised. While idle it lists the microphones again every few seconds. Owned by
* the view that opens it: its callbacks must not delete it.
*/
class FxSyncDialog : public FxWindow, private Timer
{
public:
	// owner: the component it is centred over and watched (see above). on_applied: called once new delays are applied.
	// on_measuring_changed: called when isMeasuring() changes.
	FxSyncDialog(Component* owner, std::function<void()> on_applied, std::function<void()> on_measuring_changed);
	~FxSyncDialog();

	// A measurement started here is running (false again as soon as it ends or is cancelled).
	bool isMeasuring() const { return measuring_; }

	bool keyPressed(const KeyPress& key) override;
	void closeButtonPressed() override;

private:
	static constexpr int POLL_MS = 200;
	static constexpr int REFRESH_TICKS = 10;	// Microphones listed again every REFRESH_TICKS * POLL_MS while idle

	class Content : public Component
	{
	public:
		Content();

		void resized() override;
		void paint(Graphics& g) override;

		// Shows the error (empty: none) and resizes itself to fit it.
		void setError(const String& error);
		void setMeasuring(bool measuring);

		static constexpr int WIDTH = 400;
		static constexpr int MARGIN = 20;
		static constexpr int GAP = 12;
		static constexpr int COMBO_HEIGHT = 30;
		static constexpr int PROGRESS_HEIGHT = 6;
		static constexpr int MIN_MIDDLE_HEIGHT = 14;	// Between the combo box and the buttons: the progress bar, or the error
		static constexpr int BUTTON_WIDTH = 80;
		static constexpr int BUTTON_HEIGHT = 30;

		double progress_ = 0.0;
		FxComboBox microphones_;
		ProgressBar progress_bar_;
		TextButton start_button_;
		TextButton cancel_button_;

	private:
		void updateSize();

		String error_;
		TextLayout error_layout_;
		int error_height_ = 0;
		bool measuring_ = false;
		juce::Rectangle<int> middle_;

		JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(Content)
	};

	// initial: first listing, which selects the last microphone chosen. Later ones keep the selection if it is still
	// there, and change nothing if the list did not change.
	void loadMicrophones(bool initial);
	void start();
	void cancel();
	void close();
	void setMeasuring(bool measuring);
	void showError(const String& error);
	// The owner is still in a window that is on the desktop and not hidden (minimised counts as there).
	bool ownerAttached() const;
	void timerCallback() override;

	Component::SafePointer<Component> owner_;
	std::function<void()> on_applied_;
	std::function<void()> on_measuring_changed_;
	StringArray microphone_ids_;	// Item id i + 1 of the combo box
	StringArray microphone_names_;
	bool no_microphone_ = false;	// "No microphone found" is the error shown
	bool measuring_ = false;
	bool closed_ = false;
	int refresh_ticks_ = 0;
	Content content_;

	JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(FxSyncDialog)
};
