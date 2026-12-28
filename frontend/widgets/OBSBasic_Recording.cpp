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
#include <dialogs/OBSRemux.hpp>
#include <utility/RecordingFocusLog.hpp>
#include <utility/RecordingHealth.hpp>
#include <dialogs/RecordingDiagnosticsDialog.hpp>

#include <qt-wrappers.hpp>

#include <QDir>
#include <QUrl>

#include <QDesktopServices>
#include <QFileInfo>
#include <QMessageBox>
#include <QStringList>

void OBSBasic::on_actionShow_Recordings_triggered()
{
	const char *mode = config_get_string(activeConfiguration, "Output", "Mode");
	const char *type = config_get_string(activeConfiguration, "AdvOut", "RecType");
	const char *adv_path = strcmp(type, "Standard")
				       ? config_get_string(activeConfiguration, "AdvOut", "FFFilePath")
				       : config_get_string(activeConfiguration, "AdvOut", "RecFilePath");
	const char *path = strcmp(mode, "Advanced") ? config_get_string(activeConfiguration, "SimpleOutput", "FilePath")
						    : adv_path;
	QDesktopServices::openUrl(QUrl::fromLocalFile(path));
}

#define RECORDING_START "==== Recording Start ==============================================="
#define RECORDING_STOP "==== Recording Stop ================================================"

extern volatile bool replaybuf_active;

void OBSBasic::AutoRemux(QString input, bool no_show)
{
	auto config = Config();

	bool autoRemux = config_get_bool(config, "Video", "AutoRemux");

	if (!autoRemux) {
		return;
	}

	bool isSimpleMode = false;

	const char *mode = config_get_string(config, "Output", "Mode");
	if (!mode) {
		isSimpleMode = true;
	} else {
		isSimpleMode = strcmp(mode, "Simple") == 0;
	}

	if (!isSimpleMode) {
		const char *recType = config_get_string(config, "AdvOut", "RecType");

		bool ffmpegOutput = astrcmpi(recType, "FFmpeg") == 0;

		if (ffmpegOutput) {
			return;
		}
	}

	if (input.isEmpty()) {
		return;
	}

	QFileInfo fi(input);
	QString suffix = fi.suffix();

	/* do not remux if lossless */
	if (suffix.compare("avi", Qt::CaseInsensitive) == 0) {
		return;
	}

	QString path = fi.path();

	QString output = input;
	output.resize(output.size() - suffix.size());

	const obs_encoder_t *videoEncoder = obs_output_get_video_encoder(outputHandler->fileOutput);
	const char *vCodecName = obs_encoder_get_codec(videoEncoder);
	const char *format = config_get_string(config, isSimpleMode ? "SimpleOutput" : "AdvOut", "RecFormat2");

	/* Retain original container for fMP4/fMOV */
	if (strncmp(format, "fragmented", 10) == 0) {
		output += "remuxed." + suffix;
	} else if (strcmp(vCodecName, "prores") == 0) {
		output += "mov";
	} else {
		output += "mp4";
	}

	OBSRemux *remux = new OBSRemux(QT_TO_UTF8(path), this, true);
	if (!no_show) {
		remux->show();
	}
	remux->AutoRemux(input, output);
}

void OBSBasic::StartRecording()
{
	if (outputHandler->RecordingActive()) {
		return;
	}
	if (disableOutputsRef) {
		return;
	}

	if (!OutputPathValid()) {
		OutputPathInvalidMessage();
		return;
	}

	if (!IsFFmpegOutputToURL() && LowDiskSpace()) {
		DiskSpaceMessage();
		return;
	}

	OnEvent(OBS_FRONTEND_EVENT_RECORDING_STARTING);

	SaveProject();

	outputHandler->StartRecording();

	/* Mirrors the existing stream->replay-buffer coupling, but keyed off
	 * recording. StartReplayBuffer() already no-ops when the buffer is
	 * unavailable or already running, so this is safe to call
	 * unconditionally. */
	if (config_get_bool(App()->GetUserConfig(), "BasicWindow", "ReplayBufferWhileRecording"))
		StartReplayBuffer();
}

void OBSBasic::RecordStopping()
{
	emit RecordingStopping();

	if (sysTrayRecord) {
		sysTrayRecord->setText(QTStr("Basic.Main.StoppingRecording"));
	}

	recordingStopping = true;
	OnEvent(OBS_FRONTEND_EVENT_RECORDING_STOPPING);
}

void OBSBasic::StopRecording()
{
	SaveProject();

	if (outputHandler->RecordingActive()) {
		outputHandler->StopRecording(recordingStopping);
		if (!recordingStopping)
			WatchStopping(false, obs_output_get_weak_output(outputHandler->fileOutput));
	}

	/* Only tears the replay buffer down alongside the recording when the
	 * user has NOT asked to keep it running. Stopping the replay buffer
	 * never stops the recording - that direction stays independent. */
	bool replayBufferWhileRecording =
		config_get_bool(App()->GetUserConfig(), "BasicWindow", "ReplayBufferWhileRecording");
	bool keepReplayBufferRecordingStops =
		config_get_bool(App()->GetUserConfig(), "BasicWindow", "KeepReplayBufferRecordingStops");
	if (replayBufferWhileRecording && !keepReplayBufferRecordingStops)
		StopReplayBuffer();

	OnDeactivate();
}

void OBSBasic::WarnIfAudioSourcesExcludedFromRecording(obs_output_t *out, const QString &context)
{
	if (!out)
		return;

	/* Determine which audio mixes the recording is ACTUALLY encoding by
	 * reading the live output's audio encoders. Reading the real output
	 * (instead of reconstructing the mask from config) keeps this correct
	 * across Simple/Advanced modes and every container format. */
	uint32_t recMask = 0;
	bool haveEncoders = false;
	for (size_t i = 0; i < MAX_AUDIO_MIXES; i++) {
		obs_encoder_t *enc = obs_output_get_audio_encoder(out, i);
		if (enc) {
			haveEncoders = true;
			recMask |= (1u << obs_encoder_get_mixer_index(enc));
		}
	}

	/* FFmpeg/Lossless output records audio via obs_output_set_media and has
	 * no per-track audio encoders, so it captures everything — nothing to
	 * warn about. */
	if (!haveEncoders)
		return;

	struct CheckCtx {
		uint32_t recMask;
		QStringList excluded;
	} ctx{recMask, {}};

	obs_enum_sources(
		[](void *param, obs_source_t *source) -> bool {
			auto *c = static_cast<CheckCtx *>(param);
			uint32_t flags = obs_source_get_output_flags(source);
			if ((flags & OBS_SOURCE_AUDIO) == 0)
				return true;
			/* Only flag sources that are actually producing audio and
			 * not deliberately muted — those the user expects to hear. */
			if (!obs_source_audio_active(source))
				return true;
			if (obs_source_muted(source))
				return true;
			/* Stream-only sources are deliberately excluded from the
			 * recording by Output Visibility, not accidentally missing
			 * a track assignment — nothing to warn about. */
			if (obs_source_get_output_filter(source) == OBS_SOURCE_OUTPUT_FILTER_STREAM)
				return true;
			uint32_t mixers = obs_source_get_audio_mixers(source);
			if ((mixers & c->recMask) == 0)
				c->excluded.append(QT_UTF8(obs_source_get_name(source)));
			return true;
		},
		&ctx);

	if (ctx.excluded.isEmpty())
		return;

	QString names = ctx.excluded.join(QStringLiteral(", "));
	blog(LOG_WARNING,
	     "%s: the following audible audio source(s) are NOT being captured "
	     "(excluded from every %s audio track): %s",
	     QT_TO_UTF8(context), QT_TO_UTF8(context), QT_TO_UTF8(names));

	ShowStatusBarMessage(QTStr("Basic.Recording.AudioExcludedWarning").arg(names).arg(context));

	/* This is data loss in progress, so make it impossible to miss. Shown
	 * non-blocking; the recording/replay buffer keeps running. */
	QMessageBox *box = new QMessageBox(this);
	box->setAttribute(Qt::WA_DeleteOnClose);
	box->setIcon(QMessageBox::Warning);
	box->setWindowTitle(QTStr("Basic.Recording.AudioExcludedWarning.Title").arg(context));
	box->setText(QTStr("Basic.Recording.AudioExcludedWarning.Text").arg(names).arg(context));
	box->setStandardButtons(QMessageBox::Ok);
	box->setModal(false);
	box->show();
}

void OBSBasic::RecordingStart()
{
	ui->statusbar->RecordingStarted(outputHandler->fileOutput);
	emit RecordingStarted(isRecordingPausable);

	if (outputHandler) {
		WarnIfAudioSourcesExcludedFromRecording(outputHandler->fileOutput, QStringLiteral("recording"));
	}

	if (sysTrayRecord) {
		sysTrayRecord->setText(QTStr("Basic.Main.StopRecording"));
	}

	recordingStopping = false;

	/* Tick the elapsed-time display in the taskbar button tooltip. The
	 * count freezes while the recording is paused, matching the status
	 * bar's record timer. */
	taskbarElapsedSeconds = 0;
	if (!taskbarElapsedTimer) {
		taskbarElapsedTimer = new QTimer(this);
		connect(taskbarElapsedTimer, &QTimer::timeout, this, [this]() {
			if (!os_atomic_load_bool(&recording_paused))
				taskbarElapsedSeconds++;
			UpdateTaskbarButtons();
		});
	}
	taskbarElapsedTimer->start(1000);

	if (recordingHealth && outputHandler)
		recordingHealth->recordingStarted(outputHandler->fileOutput);

	if (outputHandler) {
		if (!recordingFocusLog) {
			recordingFocusLog = std::make_shared<RecordingFocusLog>();
			recordingFocusLog->onMatchFeedLost = [this]() {
				QMetaObject::invokeMethod(
					this,
					[this]() {
						SysTrayNotify(QTStr("Basic.RecordingHealth.MatchFeedLost"),
							      QSystemTrayIcon::Warning);
					},
					Qt::QueuedConnection);
			};
		}
		recordingFocusLog->start(outputHandler->fileOutput);
	}

	UpdateTaskbarButtons();
	OnEvent(OBS_FRONTEND_EVENT_RECORDING_STARTED);

	if (!diskFullTimer->isActive()) {
		diskFullTimer->start(1000);
	}

	OnActivate();

	blog(LOG_INFO, RECORDING_START);
}

void OBSBasic::RecordingStop(int code, QString last_error)
{
	ui->statusbar->RecordingStopped();
	emit RecordingStopped();

	if (sysTrayRecord) {
		sysTrayRecord->setText(QTStr("Basic.Main.StartRecording"));
	}

	if (taskbarElapsedTimer)
		taskbarElapsedTimer->stop();
	UpdateTaskbarButtons();

	if (recordingFocusLog)
		recordingFocusLog->stop();

	if (recordingHealth) {
		recordingHealth->recordingStopped();
		if (outputHandler && code == OBS_OUTPUT_SUCCESS)
			recordingHealth->checkFileAsync(QT_UTF8(outputHandler->lastRecordingPath.c_str()));
	}

	blog(LOG_INFO, RECORDING_STOP);

	if (code == OBS_OUTPUT_UNSUPPORTED && isVisible()) {
		OBSMessageBox::critical(this, QTStr("Output.RecordFail.Title"), QTStr("Output.RecordFail.Unsupported"));

	} else if (code == OBS_OUTPUT_ENCODE_ERROR && isVisible()) {
		QString msg = last_error.isEmpty()
				      ? QTStr("Output.RecordError.EncodeErrorMsg")
				      : QTStr("Output.RecordError.EncodeErrorMsg.LastError").arg(last_error);
		OBSMessageBox::warning(this, QTStr("Output.RecordError.Title"), msg);

	} else if (code == OBS_OUTPUT_NO_SPACE && isVisible()) {
		OBSMessageBox::warning(this, QTStr("Output.RecordNoSpace.Title"), QTStr("Output.RecordNoSpace.Msg"));

	} else if (code != OBS_OUTPUT_SUCCESS && isVisible()) {

		const char *errorDescription;
		DStr errorMessage;
		bool use_last_error = true;

		errorDescription = Str("Output.RecordError.Msg");

		if (use_last_error && !last_error.isEmpty()) {
			dstr_printf(errorMessage, "%s<br><br>%s", errorDescription, QT_TO_UTF8(last_error));
		} else {
			dstr_copy(errorMessage, errorDescription);
		}

		OBSMessageBox::critical(this, QTStr("Output.RecordError.Title"), QT_UTF8(errorMessage));

	} else if (code == OBS_OUTPUT_UNSUPPORTED && !isVisible()) {
		SysTrayNotify(QTStr("Output.RecordFail.Unsupported"), QSystemTrayIcon::Warning);

	} else if (code == OBS_OUTPUT_NO_SPACE && !isVisible()) {
		SysTrayNotify(QTStr("Output.RecordNoSpace.Msg"), QSystemTrayIcon::Warning);

	} else if (code != OBS_OUTPUT_SUCCESS && !isVisible()) {
		SysTrayNotify(QTStr("Output.RecordError.Msg"), QSystemTrayIcon::Warning);
	} else if (code == OBS_OUTPUT_SUCCESS) {
		if (outputHandler) {
			std::string path = outputHandler->lastRecordingPath;
			ui->statusbar->ShowRecordingSavedMessage(QT_UTF8(path.c_str()));
		}
	}

	OnEvent(OBS_FRONTEND_EVENT_RECORDING_STOPPED);

	if (diskFullTimer->isActive()) {
		diskFullTimer->stop();
	}

	/* On shutdown the queued "stopped" signal can be delivered after
	 * applicationShutdown() has already destroyed the output handler, so
	 * there is nothing left to remux or deactivate. */
	if (!outputHandler)
		return;

	AutoRemux(outputHandler->lastRecordingPath.c_str());

	OnDeactivate();
}

void OBSBasic::RecordingFileChanged(QString lastRecordingPath)
{
	ui->statusbar->ShowRecordingSavedMessage(lastRecordingPath);
	AutoRemux(lastRecordingPath, true);

	/* completed split-file segment: verify it while the next one records */
	if (recordingHealth)
		recordingHealth->checkFileAsync(lastRecordingPath);
}

void OBSBasic::RecordActionTriggered()
{
	if (outputHandler->RecordingActive()) {
		bool confirm = config_get_bool(App()->GetUserConfig(), "BasicWindow", "WarnBeforeStoppingRecord");

		if (confirm && isVisible()) {
			QMessageBox::StandardButton button = OBSMessageBox::question(
				this, QTStr("ConfirmStopRecord.Title"), QTStr("ConfirmStopRecord.Text"),
				QMessageBox::Yes | QMessageBox::No, QMessageBox::No);

			if (button == QMessageBox::No) {
				return;
			}
		}
		StopRecording();
	} else {
		if (!UIValidation::NoSourcesConfirmation(this)) {
			return;
		}

		StartRecording();
	}
}

bool OBSBasic::RecordingActive()
{
	if (!outputHandler) {
		return false;
	}
	return outputHandler->RecordingActive();
}

void OBSBasic::UpdateTaskbarButtons()
{
#ifdef _WIN32
	bool recording = RecordingActive();
	TaskbarButtonsSetState(recording, recording ? taskbarElapsedSeconds : -1, ReplayBufferActive());
#endif
}

/* Opens the newest recording or replay in the default media player. Scans
 * the recording folder rather than trusting this session's last paths, so it
 * also works right after OBS restarts. The file being recorded right now is
 * skipped since it isn't finished. */
void OBSBasic::OpenLastSavedVideo()
{
	QStringList dirs;
	if (const char *path = GetCurrentOutputPath())
		dirs << QT_UTF8(path);
	if (!lastReplay.empty())
		dirs << QFileInfo(QT_UTF8(lastReplay.c_str())).absolutePath();

	QString inProgress;
	if (RecordingActive() && outputHandler)
		inProgress = QFileInfo(QT_UTF8(outputHandler->lastRecordingPath.c_str())).absoluteFilePath();

	static const QStringList videoExts = {"*.mkv", "*.mp4", "*.mov", "*.flv", "*.ts", "*.m3u8", "*.webm"};
	QFileInfo newest;
	for (const QString &d : dirs) {
		QDir dir(d);
		if (!dir.exists())
			continue;
		for (const QFileInfo &fi : dir.entryInfoList(videoExts, QDir::Files, QDir::Time)) {
			if (!inProgress.isEmpty() && fi.absoluteFilePath().compare(inProgress, Qt::CaseInsensitive) == 0)
				continue;
			if (!newest.exists() || fi.lastModified() > newest.lastModified())
				newest = fi;
			break; /* sorted newest first */
		}
	}

	if (!newest.exists()) {
		ShowStatusBarMessage(QStringLiteral("No saved recordings or replays found"));
		return;
	}

	blog(LOG_INFO, "Opening last saved video: %s", QT_TO_UTF8(newest.absoluteFilePath()));
	QDesktopServices::openUrl(QUrl::fromLocalFile(newest.absoluteFilePath()));
}

void OBSBasic::TriggerRecordButton()
{
	RecordActionTriggered();
}

void OBSBasic::TriggerStopButton()
{
	RecordActionTriggered();
}

/* ------------------------------------------------------------------------- */
/* Recording health alerts (low framerate): desktop notification + flashing
 * red tray icon. */

void OBSBasic::RecordingHealthAlert(const QString &message)
{
	blog(LOG_WARNING, "[recording health] ALERT: %s", QT_TO_UTF8(message));
	SysTrayNotify(message, QSystemTrayIcon::Warning);
	StartTrayAlertFlash();
}

void OBSBasic::RecordingHealthRecovered(const QString &message)
{
	blog(LOG_INFO, "[recording health] %s", QT_TO_UTF8(message));
	SysTrayNotify(message, QSystemTrayIcon::Information);
}

/* Hotkey entry point: runs the diagnostics checklist headlessly and reports
 * via desktop notification, so it can be triggered from inside a fullscreen
 * game without switching to OBS. The dialog is never shown and deletes
 * itself once it has notified. */
void OBSBasic::RunRecordingDiagnosticsNotify()
{
	blog(LOG_INFO, "Recording diagnostics requested by hotkey");
	new RecordingDiagnosticsDialog(this, this, /*notifyOnly=*/true);
}

void OBSBasic::RecordingHealthAlertSilent(const QString &message)
{
	/* Detection/corroboration wiring is unchanged (freeze watchdog, file
	 * probe) - this just logs instead of interrupting the user with a
	 * notification + flashing tray icon. */
	blog(LOG_WARNING, "[recording health] %s", QT_TO_UTF8(message));
}

void OBSBasic::StartTrayAlertFlash()
{
	if (!trayIcon || !trayIcon->isVisible())
		return;

	if (!trayFlashTimer) {
		trayFlashTimer = new QTimer(this);
		connect(trayFlashTimer, &QTimer::timeout, this, [this]() {
			if (!trayIcon)
				return;
			trayFlashOn = !trayFlashOn;
			if (trayFlashOn)
				trayIcon->setIcon(QIcon::fromTheme("obs-tray-active",
								   QIcon(":/res/images/tray_active.png")));
			else
				trayIcon->setIcon(QIcon::fromTheme("obs-tray", QIcon(":/res/images/obs.png")));
		});
	}

	if (!trayFlashTimer->isActive()) {
		trayFlashTimer->start(500);
		/* self-dismiss so an unattended alert doesn't flash forever */
		QTimer::singleShot(60000, this, &OBSBasic::StopTrayAlertFlash);
	}
}

void OBSBasic::StopTrayAlertFlash()
{
	if (!trayFlashTimer || !trayFlashTimer->isActive())
		return;
	trayFlashTimer->stop();
	RestoreTrayIcon();
}

void OBSBasic::RestoreTrayIcon()
{
	if (!trayIcon)
		return;

	QIcon icon;
	if (os_atomic_load_bool(&recording_paused)) {
#ifdef __APPLE__
		QIcon f = QIcon(":/res/images/obs_paused_macos.svg");
		f.setIsMask(true);
		icon = QIcon::fromTheme("obs-tray-paused", f);
#else
		icon = QIcon::fromTheme("obs-tray-paused", QIcon(":/res/images/obs_paused.png"));
#endif
	} else if (outputHandler && outputHandler->Active()) {
#ifdef __APPLE__
		QIcon f = QIcon(":/res/images/tray_active_macos.svg");
		f.setIsMask(true);
		icon = QIcon::fromTheme("obs-tray-active", f);
#else
		icon = QIcon::fromTheme("obs-tray-active", QIcon(":/res/images/tray_active.png"));
#endif
	} else {
#ifdef __APPLE__
		QIcon f = QIcon(":/res/images/obs_macos.svg");
		f.setIsMask(true);
		icon = QIcon::fromTheme("obs-tray", f);
#else
		icon = QIcon::fromTheme("obs-tray", QIcon(":/res/images/obs.png"));
#endif
	}
	trayIcon->setIcon(icon);
}

void OBSBasic::PauseRecording()
{
	if (!isRecordingPausable || !outputHandler || !outputHandler->fileOutput ||
	    os_atomic_load_bool(&recording_paused)) {
		return;
	}

	obs_output_t *output = outputHandler->fileOutput;

	if (obs_output_pause(output, true)) {
		os_atomic_set_bool(&recording_paused, true);

		emit RecordingPaused();

		ui->statusbar->RecordingPaused();

		TaskbarOverlaySetStatus(TaskbarOverlayStatusPaused);
		if (trayIcon && trayIcon->isVisible()) {
#ifdef __APPLE__
			QIcon trayIconFile = QIcon(":/res/images/obs_paused_macos.svg");
			trayIconFile.setIsMask(true);
#else
			QIcon trayIconFile = QIcon(":/res/images/obs_paused.png");
#endif
			trayIcon->setIcon(QIcon::fromTheme("obs-tray-paused", trayIconFile));
		}

		OnEvent(OBS_FRONTEND_EVENT_RECORDING_PAUSED);

		if (os_atomic_load_bool(&replaybuf_active)) {
			ShowReplayBufferPauseWarning();
		}
	}
}

void OBSBasic::UnpauseRecording()
{
	if (!isRecordingPausable || !outputHandler || !outputHandler->fileOutput ||
	    !os_atomic_load_bool(&recording_paused)) {
		return;
	}

	obs_output_t *output = outputHandler->fileOutput;

	if (obs_output_pause(output, false)) {
		os_atomic_set_bool(&recording_paused, false);

		emit RecordingUnpaused();

		ui->statusbar->RecordingUnpaused();

		TaskbarOverlaySetStatus(TaskbarOverlayStatusActive);
		if (trayIcon && trayIcon->isVisible()) {
#ifdef __APPLE__
			QIcon trayIconFile = QIcon(":/res/images/tray_active_macos.svg");
			trayIconFile.setIsMask(true);
#else
			QIcon trayIconFile = QIcon(":/res/images/tray_active.png");
#endif
			trayIcon->setIcon(QIcon::fromTheme("obs-tray-active", trayIconFile));
		}

		OnEvent(OBS_FRONTEND_EVENT_RECORDING_UNPAUSED);
	}
}

void OBSBasic::RecordPauseToggled()
{
	if (!isRecordingPausable || !outputHandler || !outputHandler->fileOutput) {
		return;
	}

	obs_output_t *output = outputHandler->fileOutput;
	bool enable = !obs_output_paused(output);

	if (enable) {
		PauseRecording();
	} else {
		UnpauseRecording();
	}
}

void OBSBasic::UpdateIsRecordingPausable()
{
	const char *mode = config_get_string(activeConfiguration, "Output", "Mode");
	bool adv = astrcmpi(mode, "Advanced") == 0;
	bool shared = true;

	if (adv) {
		const char *recType = config_get_string(activeConfiguration, "AdvOut", "RecType");

		if (astrcmpi(recType, "FFmpeg") == 0) {
			shared = config_get_bool(activeConfiguration, "AdvOut", "FFOutputToFile");
		} else {
			const char *recordEncoder = config_get_string(activeConfiguration, "AdvOut", "RecEncoder");
			shared = astrcmpi(recordEncoder, "none") == 0;
		}
	} else {
		const char *quality = config_get_string(activeConfiguration, "SimpleOutput", "RecQuality");
		shared = strcmp(quality, "Stream") == 0;
	}

	isRecordingPausable = !shared;
}

#define MBYTE (1024ULL * 1024ULL)
#define MBYTES_LEFT_STOP_REC 50ULL
#define MAX_BYTES_LEFT (MBYTES_LEFT_STOP_REC * MBYTE)

void OBSBasic::DiskSpaceMessage()
{
	blog(LOG_ERROR, "Recording stopped because of low disk space");

	OBSMessageBox::critical(this, QTStr("Output.RecordNoSpace.Title"), QTStr("Output.RecordNoSpace.Msg"));
}

bool OBSBasic::LowDiskSpace()
{
	const char *path;

	path = GetCurrentOutputPath();
	if (!path) {
		return false;
	}

	uint64_t num_bytes = os_get_free_disk_space(path);

	if (num_bytes < (MAX_BYTES_LEFT)) {
		return true;
	} else {
		return false;
	}
}

void OBSBasic::CheckDiskSpaceRemaining()
{
	if (LowDiskSpace()) {
		StopRecording();
		StopReplayBuffer();

		DiskSpaceMessage();
	}
}
