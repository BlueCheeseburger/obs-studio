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
#include <components/AudioTracks.hpp>

#include <qt-wrappers.hpp>

#include <QDir>

#include <cstring>
#include <string>
#include <vector>

/* Audio reaches each output only through the tracks a source is on (the
 * Audio Mixer's track buttons), so a source's video Output Visibility never
 * rewrites its tracks. This only migrates settings left by older versions of
 * this fork:
 * - audio-only sources set stream-only / record-only through the old audio
 *   Output Visibility menu get the equivalent tracks;
 * - sources left over from the removed "Subtract from Desktop Audio"
 *   feature get their pre-subtract tracks back, and Desktop Audio stops
 *   excluding an app. */
void OBSBasic::UpdateAudioOutputFilterRouting()
{
	const char *mode = config_get_string(activeConfiguration, "Output", "Mode");
	bool adv = astrcmpi(mode, "Advanced") == 0;

	uint32_t streamTrack = (uint32_t)config_get_int(activeConfiguration, "AdvOut", "TrackIndex");
	if (streamTrack < 1 || streamTrack > MAX_AUDIO_MIXES)
		streamTrack = 1;
	uint32_t streamMask = 1u << (streamTrack - 1);
	uint32_t recTracks = (uint32_t)config_get_int(activeConfiguration, "AdvOut", "RecTracks");
	if (recTracks == 0)
		recTracks = streamMask;

	obs_enum_sources(
		[](void *, obs_source_t *source) {
			OBSDataAutoRelease priv = obs_source_get_private_settings(source);
			if (obs_data_get_bool(priv, "audio_subtract")) {
				if (obs_data_has_user_value(priv, "pre_subtract_mixers"))
					obs_source_set_audio_mixers(
						source, (uint32_t)obs_data_get_int(priv, "pre_subtract_mixers"));
				obs_data_erase(priv, "audio_subtract");
				obs_data_erase(priv, "pre_subtract_mixers");
				obs_source_set_output_filter(source, OBS_SOURCE_OUTPUT_FILTER_ALL);
				blog(LOG_INFO, "Audio tracks: removed old Subtract setting from '%s'",
				     obs_source_get_name(source));
			}

			const char *id = obs_source_get_unversioned_id(source);
			if (id && strcmp(id, "wasapi_output_capture") == 0) {
				OBSDataAutoRelease settings = obs_source_get_settings(source);
				if (obs_data_has_user_value(settings, "window")) {
					obs_data_erase(settings, "window");
					obs_data_erase(settings, "priority");
					obs_source_update(source, nullptr);
				}
			}
			return true;
		},
		nullptr);

	if (!adv)
		return;

	struct MigrateCtx {
		uint32_t streamMask;
		uint32_t recMask;
	} mctx = {streamMask, recTracks};
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			auto *c = static_cast<MigrateCtx *>(param);
			uint32_t flags = obs_source_get_output_flags(source);
			if ((flags & OBS_SOURCE_AUDIO) == 0 || (flags & OBS_SOURCE_VIDEO) != 0)
				return true;

			enum obs_source_output_filter f = obs_source_get_output_filter(source);
			if (f == OBS_SOURCE_OUTPUT_FILTER_ALL)
				return true;

			uint32_t mixers = obs_source_get_audio_mixers(source);
			uint32_t want = mixers;
			if (f == OBS_SOURCE_OUTPUT_FILTER_STREAM) {
				want = c->streamMask;
			} else {
				want = mixers & ~c->streamMask;
				if (!want)
					want = c->recMask & ~c->streamMask;
			}
			obs_source_set_audio_mixers(source, want);
			obs_source_set_output_filter(source, OBS_SOURCE_OUTPUT_FILTER_ALL);
			blog(LOG_INFO, "Audio tracks: migrated '%s' output filter %d to tracks 0x%X",
			     obs_source_get_name(source), (int)f, want);
			return true;
		},
		&mctx);
}

void OBSBasic::ResetOutputs()
{
	ProfileScope("OBSBasic::ResetOutputs");

	UpdateAudioOutputFilterRouting();

	const char *mode = config_get_string(activeConfiguration, "Output", "Mode");
	bool advOut = astrcmpi(mode, "Advanced") == 0;

	if ((!outputHandler || !outputHandler->Active()) &&
	    (!setupStreamingGuard.valid() ||
	     setupStreamingGuard.wait_for(std::chrono::seconds{0}) == std::future_status::ready)) {
		outputHandler.reset();
		outputHandler.reset(advOut ? CreateAdvancedOutputHandler(this) : CreateSimpleOutputHandler(this));

		if (!multiStreamOutput)
			multiStreamOutput = std::make_unique<MultiStreamOutput>(this);

		emit ReplayBufEnabled(outputHandler->replayBuffer);

		if (sysTrayReplayBuffer) {
			sysTrayReplayBuffer->setEnabled(!!outputHandler->replayBuffer);
		}

		UpdateIsRecordingPausable();
	} else {
		outputHandler->Update();
	}

	AudioTracksNotifier::Get()->notify();
}

bool OBSBasic::Active() const
{
	if (!outputHandler) {
		return false;
	}
	return outputHandler->Active();
}

void OBSBasic::ResizeOutputSizeOfSource()
{
	if (obs_video_active()) {
		return;
	}

	QMessageBox resize_output(this);
	resize_output.setText(QTStr("ResizeOutputSizeOfSource.Text") + "\n\n" +
			      QTStr("ResizeOutputSizeOfSource.Continue"));
	QAbstractButton *Yes = resize_output.addButton(QTStr("Yes"), QMessageBox::YesRole);
	resize_output.addButton(QTStr("No"), QMessageBox::NoRole);
	resize_output.setIcon(QMessageBox::Warning);
	resize_output.setWindowTitle(QTStr("ResizeOutputSizeOfSource"));
	resize_output.exec();

	if (resize_output.clickedButton() != Yes) {
		return;
	}

	OBSSource source = obs_sceneitem_get_source(GetCurrentSceneItem());

	int width = obs_source_get_width(source);
	int height = obs_source_get_height(source);

	width = ((width + 3) / 4) * 4;   // Round width up to the nearest multiple of 4
	height = ((height + 1) / 2) * 2; // Round height up to the nearest multiple of 2

	config_set_uint(activeConfiguration, "Video", "BaseCX", width);
	config_set_uint(activeConfiguration, "Video", "BaseCY", height);
	config_set_uint(activeConfiguration, "Video", "OutputCX", width);
	config_set_uint(activeConfiguration, "Video", "OutputCY", height);

	ResetVideo();
	ResetOutputs();
	activeConfiguration.SaveSafe("tmp");
	on_actionFitToScreen_triggered();
}

const char *OBSBasic::GetCurrentOutputPath()
{
	const char *path = nullptr;
	const char *mode = config_get_string(Config(), "Output", "Mode");

	if (strcmp(mode, "Advanced") == 0) {
		const char *advanced_mode = config_get_string(Config(), "AdvOut", "RecType");

		if (strcmp(advanced_mode, "FFmpeg") == 0) {
			path = config_get_string(Config(), "AdvOut", "FFFilePath");
		} else {
			path = config_get_string(Config(), "AdvOut", "RecFilePath");
		}
	} else {
		path = config_get_string(Config(), "SimpleOutput", "FilePath");
	}

	return path;
}

void OBSBasic::OutputPathInvalidMessage()
{
	blog(LOG_ERROR, "Recording stopped because of bad output path");

	OBSMessageBox::critical(this, QTStr("Output.BadPath.Title"), QTStr("Output.BadPath.Text"));
}

bool OBSBasic::IsFFmpegOutputToURL() const
{
	const char *mode = config_get_string(Config(), "Output", "Mode");
	if (strcmp(mode, "Advanced") == 0) {
		const char *advanced_mode = config_get_string(Config(), "AdvOut", "RecType");
		if (strcmp(advanced_mode, "FFmpeg") == 0) {
			bool is_local = config_get_bool(Config(), "AdvOut", "FFOutputToFile");
			if (!is_local) {
				return true;
			}
		}
	}

	return false;
}

bool OBSBasic::OutputPathValid()
{
	if (IsFFmpegOutputToURL()) {
		return true;
	}

	const char *path = GetCurrentOutputPath();
	return path && *path && QDir(path).exists();
}
