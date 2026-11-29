/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>
                          Zachary Lund <admin@computerquip.com>
                          Philippe Groarke <philippe.groarke@gmail.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "OBSBasic.hpp"

#include <components/UIValidation.hpp>

#include <qt-wrappers.hpp>

#include <QCheckBox>
#include <QTimer>

#include <memory>

#define REPLAY_BUFFER_START "==== Replay Buffer Start ==========================================="
#define REPLAY_BUFFER_STOP "==== Replay Buffer Stop ============================================"

void OBSBasic::ReplayBufferActionTriggered()
{
	if (outputHandler->ReplayBufferActive()) {
		StopReplayBuffer();
	} else {
		StartReplayBuffer();
	}
};

void OBSBasic::ShowReplayBufferPauseWarning()
{
	auto msgBox = []() {
		QMessageBox msgbox(App()->GetMainWindow());
		msgbox.setWindowTitle(QTStr("Output.ReplayBuffer."
					    "PauseWarning.Title"));
		msgbox.setText(QTStr("Output.ReplayBuffer."
				     "PauseWarning.Text"));
		msgbox.setIcon(QMessageBox::Icon::Information);
		msgbox.addButton(QMessageBox::Ok);

		QCheckBox *cb = new QCheckBox(QTStr("DoNotShowAgain"));
		msgbox.setCheckBox(cb);

		msgbox.exec();

		if (cb->isChecked()) {
			config_set_bool(App()->GetUserConfig(), "General", "WarnedAboutReplayBufferPausing", true);
			config_save_safe(App()->GetUserConfig(), "tmp", nullptr);
		}
	};

	bool warned = config_get_bool(App()->GetUserConfig(), "General", "WarnedAboutReplayBufferPausing");
	if (!warned) {
		QMetaObject::invokeMethod(App(), &OBSApp::Exec, Qt::QueuedConnection, msgBox);
	}
}

void OBSBasic::StartReplayBuffer()
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}
	if (outputHandler->ReplayBufferActive()) {
		return;
	}
	if (disableOutputsRef) {
		return;
	}

	if (!UIValidation::NoSourcesConfirmation(this)) {
		return;
	}

	if (!OutputPathValid()) {
		OutputPathInvalidMessage();
		return;
	}

	if (LowDiskSpace()) {
		DiskSpaceMessage();
		return;
	}

	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTING);

	SaveProject();

	if (outputHandler->StartReplayBuffer() && os_atomic_load_bool(&recording_paused)) {
		ShowReplayBufferPauseWarning();
	}
}

void OBSBasic::ReplayBufferStopping()
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}

	emit ReplayBufStopping();

	if (sysTrayReplayBuffer) {
		sysTrayReplayBuffer->setText(QTStr("Basic.Main.StoppingReplayBuffer"));
	}

	replayBufferStopping = true;
	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_STOPPING);
}

void OBSBasic::StopReplayBuffer()
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}

	SaveProject();

	if (outputHandler->ReplayBufferActive()) {
		outputHandler->StopReplayBuffer(replayBufferStopping);
		if (!replayBufferStopping)
			ForceStopIfStuck(true, obs_output_get_weak_output(outputHandler->replayBuffer));
	}

	OnDeactivate();
}

void OBSBasic::ReplayBufferStart()
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}

	emit ReplayBufStarted();

	WarnIfAudioSourcesExcludedFromRecording(outputHandler->replayBuffer, QStringLiteral("replay buffer"));

	if (sysTrayReplayBuffer) {
		sysTrayReplayBuffer->setText(QTStr("Basic.Main.StopReplayBuffer"));
	}

	replayBufferStopping = false;
	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTED);
	UpdateTaskbarButtons();

	OnActivate();

	blog(LOG_INFO, REPLAY_BUFFER_START);
}

void OBSBasic::ReplayBufferSave()
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}
	if (!outputHandler->ReplayBufferActive()) {
		return;
	}

	/* A save is written once the encoder delivers video from after the
	 * moment Save was pressed. Pressing again while one is pending would
	 * move that moment later and delay the save further, so ignore it. */
	if (replaySavesDone < replaySaveRequests) {
		ShowStatusBarMessage(QStringLiteral("Already saving the replay..."));
		return;
	}

	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_SAVING);

	calldata_t cd = {0};
	proc_handler_t *ph = obs_output_get_proc_handler(outputHandler->replayBuffer);
	proc_handler_call(ph, "save", &cd);
	calldata_free(&cd);

	uint64_t request = ++replaySaveRequests;

	QTimer::singleShot(10000, this, [this, request]() {
		if (replaySavesDone >= request)
			return;
		blog(LOG_WARNING, "Replay save still pending after 10 s: the encoder is running behind real time");
		ShowStatusBarMessage(QStringLiteral("Still saving the replay: the video encoder is running behind, "
						    "so this can take a little while."));
	});

	QTimer::singleShot(90000, this, [this, request]() {
		if (replaySavesDone >= request)
			return;
		replaySavesDone = request; /* let the next press try again */
		blog(LOG_WARNING, "Replay save gave up after 90 s with nothing written");
		QString msg = QStringLiteral("Replay wasn't saved after 90 seconds: the video encoder stopped "
					     "delivering new video. Try stopping and restarting the replay buffer.");
		ShowStatusBarMessage(msg);
		SysTrayNotify(msg, QSystemTrayIcon::Warning, QStringLiteral("Replay not saved"));
	});
}

/* Stopping waits for the encoder to hand over its last frames. If the encoder
 * has frozen it never does, leaving the output "stopping" forever. Force the
 * stop after a few seconds; the file keeps everything written up to the
 * freeze. */
void OBSBasic::ForceStopIfStuck(bool replay, OBSWeakOutputAutoRelease weak)
{
	auto shared = std::make_shared<OBSWeakOutputAutoRelease>(std::move(weak));
	QTimer::singleShot(8000, this, [this, replay, shared]() {
		OBSOutputAutoRelease output = obs_weak_output_get_output(*shared);
		if (!output || !obs_output_active(output))
			return;

		blog(LOG_WARNING, "%s did not stop within 8 s (encoder not responding); forcing it to stop",
		     replay ? "Replay buffer" : "Recording");
		obs_output_force_stop(output);

		QString msg = replay ? QStringLiteral("The replay buffer didn't stop normally, so it was force-stopped. "
						      "The video encoder stopped responding; your graphics card may "
						      "have frozen.")
				     : QStringLiteral("The recording didn't stop normally, so it was force-stopped. "
						      "The file is saved up to the point the video encoder stopped "
						      "responding; your graphics card may have frozen.");
		ShowStatusBarMessage(msg);
		SysTrayNotify(msg, QSystemTrayIcon::Warning,
			      replay ? QStringLiteral("Replay buffer force-stopped")
				     : QStringLiteral("Recording force-stopped"));
	});
}

void OBSBasic::ReplayBufferSaved()
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}
	if (!outputHandler->ReplayBufferActive()) {
		return;
	}

	calldata_t cd = {0};
	proc_handler_t *ph = obs_output_get_proc_handler(outputHandler->replayBuffer);
	proc_handler_call(ph, "get_last_replay", &cd);
	std::string path = calldata_string(&cd, "path");
	ui->statusbar->ShowReplayBufferSavedMessage(QT_UTF8(path.c_str()));
	lastReplay = path;
	replaySavesDone = replaySaveRequests;
	calldata_free(&cd);

	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_SAVED);

	AutoRemux(QT_UTF8(path.c_str()));
}

void OBSBasic::ReplayBufferStop(int code)
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}

	emit ReplayBufStopped();

	if (sysTrayReplayBuffer) {
		sysTrayReplayBuffer->setText(QTStr("Basic.Main.StartReplayBuffer"));
	}

	blog(LOG_INFO, REPLAY_BUFFER_STOP);

	if (code == OBS_OUTPUT_UNSUPPORTED && isVisible()) {
		OBSMessageBox::critical(this, QTStr("Output.RecordFail.Title"), QTStr("Output.RecordFail.Unsupported"));

	} else if (code == OBS_OUTPUT_NO_SPACE && isVisible()) {
		OBSMessageBox::warning(this, QTStr("Output.RecordNoSpace.Title"), QTStr("Output.RecordNoSpace.Msg"));

	} else if (code != OBS_OUTPUT_SUCCESS && isVisible()) {
		OBSMessageBox::critical(this, QTStr("Output.RecordError.Title"), QTStr("Output.RecordError.Msg"));

	} else if (code == OBS_OUTPUT_UNSUPPORTED && !isVisible()) {
		SysTrayNotify(QTStr("Output.RecordFail.Unsupported"), QSystemTrayIcon::Warning);

	} else if (code == OBS_OUTPUT_NO_SPACE && !isVisible()) {
		SysTrayNotify(QTStr("Output.RecordNoSpace.Msg"), QSystemTrayIcon::Warning);

	} else if (code != OBS_OUTPUT_SUCCESS && !isVisible()) {
		SysTrayNotify(QTStr("Output.RecordError.Msg"), QSystemTrayIcon::Warning);
	}

	/* a save can't complete once the buffer has stopped */
	replaySavesDone = replaySaveRequests;

	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_STOPPED);
	UpdateTaskbarButtons();

	OnDeactivate();
}

bool OBSBasic::ReplayBufferActive()
{
	if (!outputHandler) {
		return false;
	}
	return outputHandler->ReplayBufferActive();
}
