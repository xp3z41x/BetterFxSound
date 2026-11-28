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
* can cancel it; its progress and errors show here, and it closes by itself once the delays are applied. It is modal
* over the main window, and closes (cancelling a running measurement) when the window it was opened over is no longer
* showing. Owned by the view that opens it: its callbacks must not delete it.
*/
class FxSyncDialog : public FxWindow, private Timer
{
public:
	// owner: the component it is centred over and watched (see above). on_applied: called once new delays are applied.
	FxSyncDialog(Component* owner, std::function<void()> on_applied);
	~FxSyncDialog();

	bool keyPressed(const KeyPress& key) override;
	void closeButtonPressed() override;

private:
	static constexpr int POLL_MS = 200;

	class Content : public Component
	{
	public:
		Content();

		void resized() override;

		static constexpr int WIDTH = 400;
		static constexpr int HEIGHT = 170;
		static constexpr int MARGIN = 20;
		static constexpr int COMBO_HEIGHT = 30;
		static constexpr int PROGRESS_HEIGHT = 6;
		static constexpr int BUTTON_WIDTH = 80;
		static constexpr int BUTTON_HEIGHT = 30;

		double progress_ = 0.0;
		FxComboBox microphones_;
		ProgressBar progress_bar_;
		Label error_;
		TextButton start_button_;
		TextButton cancel_button_;

		JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(Content)
	};

	void loadMicrophones();
	void start();
	void cancel();
	void close();
	void setMeasuring(bool measuring);
	void showError(const String& error);
	void timerCallback() override;

	Component::SafePointer<Component> owner_;
	std::function<void()> on_applied_;
	StringArray microphone_ids_;	// Item id i + 1 of the combo box
	bool measuring_ = false;
	bool closed_ = false;
	Content content_;

	JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(FxSyncDialog)
};
