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
#include <utility/RecordingFocusLog.hpp>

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
			WatchStopping(true, obs_output_get_weak_output(outputHandler->replayBuffer));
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

	/* The replay buffer shares the recording's encoder, and refuses to save
	 * while that encoder is paused. */
	obs_encoder_t *venc = obs_output_get_video_encoder(outputHandler->replayBuffer);
	if (venc && obs_encoder_paused(venc)) {
		ShowStatusBarMessage(QStringLiteral("Can't save a replay while the recording is paused."));
		return;
	}

	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_SAVING);

	if (recordingFocusLog)
		recordingFocusLog->replayRequested(os_gettime_ns());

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
		if (recordingFocusLog)
			recordingFocusLog->replayFinished({});
		blog(LOG_WARNING, "Replay save gave up after 90 s with nothing written");
		QString msg = QStringLiteral("Replay wasn't saved after 90 seconds: the video encoder stopped "
					     "delivering new video. Try stopping and restarting the replay buffer.");
		ShowStatusBarMessage(msg);
		SysTrayNotify(msg, QSystemTrayIcon::Warning, QStringLiteral("Replay not saved"));
	});
}

/* Stopping waits for the encoder to deliver video up to the moment Stop was
 * pressed, then closes the file. If the encoder is running behind that takes
 * a while; if it has frozen it never happens. Watch the output and say which
 * it is. Never cut it short while video is still arriving: that would drop
 * the end of the recording. */
void OBSBasic::WatchStopping(bool replay, OBSWeakOutputAutoRelease weak)
{
	struct Watch {
		OBSWeakOutputAutoRelease weak;
		int lastFrames = -1;
		int elapsedMs = 0;
		int stalledMs = 0;
		bool toldSlow = false;
		bool toldFrozen = false;
	};
	auto w = std::make_shared<Watch>();
	w->weak = std::move(weak);

	QTimer *timer = new QTimer(this);
	timer->setInterval(2000);
	connect(timer, &QTimer::timeout, this, [this, replay, w, timer]() {
		OBSOutputAutoRelease output = obs_weak_output_get_output(w->weak);
		w->elapsedMs += timer->interval();
		if (!output || !obs_output_active(output) || w->elapsedMs > 10 * 60 * 1000) {
			if (w->toldSlow || w->toldFrozen)
				blog(LOG_INFO, "%s finished stopping after %d s", replay ? "Replay buffer" : "Recording",
				     w->elapsedMs / 1000);
			timer->stop();
			timer->deleteLater();
			return;
		}

		int frames = obs_output_get_total_frames(output);
		if (w->lastFrames >= 0 && frames == w->lastFrames)
			w->stalledMs += timer->interval();
		else
			w->stalledMs = 0;
		w->lastFrames = frames;

		const char *what = replay ? "replay buffer" : "recording";

		if (w->stalledMs >= 16000 && !w->toldFrozen) {
			w->toldFrozen = true;
			blog(LOG_WARNING, "Stopping the %s: no new video from the encoder for %d s; it appears frozen",
			     what, w->stalledMs / 1000);
			/* harmless: lets the file close as soon as anything arrives */
			obs_output_force_stop(output);
			QString msg =
				replay ? QStringLiteral("The replay buffer can't finish stopping: the video encoder has "
							"stopped responding. Your graphics card may have frozen.")
				       : QStringLiteral("The recording can't finish closing: the video encoder has stopped "
							"responding. Everything up to the freeze is in the file. Your "
							"graphics card may have frozen.");
			ShowStatusBarMessage(msg);
			SysTrayNotify(msg, QSystemTrayIcon::Warning, QStringLiteral("Encoder not responding"));
		} else if (w->elapsedMs >= 8000 && w->stalledMs == 0 && !w->toldSlow) {
			w->toldSlow = true;
			blog(LOG_INFO, "Stopping the %s is taking a while: the encoder is running behind", what);
			ShowStatusBarMessage(replay ? QStringLiteral("Stopping the replay buffer: the video encoder is "
								     "running behind, so this can take a moment.")
						    : QStringLiteral("Finishing the recording: the video encoder is "
								     "running behind, so this can take a moment."));
		}
	});
	timer->start();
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
	if (recordingFocusLog)
		recordingFocusLog->replayFinished(path);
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
	if (recordingFocusLog)
		recordingFocusLog->replayFinished({});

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
