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

#ifdef _WIN32
#include <util/windows/window-helpers.h>
#endif

/* A subtractive audio source is an Application Audio Capture that the user has
 * marked (via the mixer right-click menu) to be removed from Desktop Audio on
 * one or more outputs, instead of adding its own audio. See
 * UpdateAudioOutputFilterRouting(). */
static bool source_is_subtractive_audio(obs_source_t *source)
{
	const char *id = obs_source_get_unversioned_id(source);
	if (!id || strcmp(id, "wasapi_process_output_capture") != 0)
		return false;
	OBSDataAutoRelease priv = obs_source_get_private_settings(source);
	return obs_data_get_bool(priv, "audio_subtract");
}

/* Whether a subtractive source's saved window target currently resolves to a
 * live window. Windows can only exclude ONE process tree from a Desktop Audio
 * capture, so the single exclusion slot must not be wasted on an app that
 * isn't running — otherwise the capture silently falls back to full-system
 * audio and NOTHING gets subtracted. */
static bool subtractive_target_resolves(const std::string &window, int priority)
{
#ifdef _WIN32
	if (window.empty())
		return false;

	char *window_class = nullptr;
	char *title = nullptr;
	char *executable = nullptr;
	ms_build_window_strings(window.c_str(), &window_class, &title, &executable);

	HWND hwnd = ms_find_window(INCLUDE_MINIMIZED, (enum window_priority)priority, window_class ? window_class : "",
				   title ? title : "", executable ? executable : "");

	bfree(window_class);
	bfree(title);
	bfree(executable);
	return hwnd != NULL;
#else
	UNUSED_PARAMETER(window);
	UNUSED_PARAMETER(priority);
	return false;
#endif
}

/* Point every Desktop Audio (wasapi_output_capture) source at the given app
 * window so its capture excludes that app's process tree. An empty window
 * clears the exclusion, restoring full-system capture. Only updates sources
 * whose target actually changed, to avoid needless capture restarts. */
static void apply_desktop_audio_exclusion(const std::string &window, int priority)
{
	struct Ctx {
		const std::string *window;
		int priority;
	} ctx{&window, priority};

	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			auto *c = static_cast<Ctx *>(param);
			const char *id = obs_source_get_unversioned_id(source);
			if (!id || strcmp(id, "wasapi_output_capture") != 0)
				return true;

			OBSDataAutoRelease settings = obs_source_get_settings(source);
			const char *cur = obs_data_get_string(settings, "window");
			if (c->window->compare(cur ? cur : "") == 0)
				return true;

			OBSDataAutoRelease update = obs_data_create();
			obs_data_set_string(update, "window", c->window->c_str());
			obs_data_set_int(update, "priority", c->priority);
			obs_source_update(source, update);
			blog(LOG_INFO, "Subtractive audio: Desktop Audio '%s' now excludes '%s'",
			     obs_source_get_name(source), c->window->empty() ? "(none)" : c->window->c_str());
			return true;
		},
		&ctx);
}

/* Audio counterpart of the per-source Output Visibility feature. The video
 * side renders separate stream/record mixes; audio separation works through
 * mixer tracks instead: the stream output consumes its configured track and
 * the recording is moved onto its own track, then each source's track mask
 * is set from its filter. Without this, "stream only" / "record only"
 * silently did nothing for audio — e.g. Desktop Audio (record-only) and a
 * game capture's audio (stream-only) both landed in the recording, doubling
 * the game sound with a capture-latency echo. */
void OBSBasic::UpdateAudioOutputFilterRouting()
{
	/* First, reconcile which app (if any) Desktop Audio should exclude,
	 * based on subtractive audio sources. Run unconditionally so that
	 * un-marking the last subtractive source restores full Desktop Audio. */
	struct Candidate {
		std::string name;
		std::string window;
		int priority;
	};
	std::vector<Candidate> candidates;

	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			auto *list = static_cast<std::vector<Candidate> *>(param);
			if (!source_is_subtractive_audio(source))
				return true;
			OBSDataAutoRelease st = obs_source_get_settings(source);
			const char *w = obs_data_get_string(st, "window");
			const char *n = obs_source_get_name(source);
			list->push_back({n ? n : "", w ? w : "", (int)obs_data_get_int(st, "priority")});
			return true;
		},
		&candidates);

	/* Only one process tree can be excluded, so pick a target whose app is
	 * actually running; a stale target would otherwise disable subtraction
	 * entirely. */
	std::string excludeWindow;
	int excludePriority = 0;
	size_t chosen = candidates.size();
	for (size_t i = 0; i < candidates.size(); i++) {
		if (subtractive_target_resolves(candidates[i].window, candidates[i].priority)) {
			chosen = i;
			break;
		}
	}

	if (chosen < candidates.size()) {
		excludeWindow = candidates[chosen].window;
		excludePriority = candidates[chosen].priority;
	} else if (!candidates.empty()) {
		/* none are running right now: keep the first as the target so
		 * the exclusion engages once that app launches */
		chosen = 0;
		excludeWindow = candidates[0].window;
		excludePriority = candidates[0].priority;
		blog(LOG_WARNING,
		     "Subtractive audio: no subtractive source's app is currently running; "
		     "Desktop Audio is capturing everything until '%s' appears",
		     candidates[0].name.c_str());
	}

	apply_desktop_audio_exclusion(excludeWindow, excludePriority);

	if (candidates.size() > 1) {
		std::string ignored;
		for (size_t i = 0; i < candidates.size(); i++) {
			if (i == chosen)
				continue;
			if (!ignored.empty())
				ignored += ", ";
			ignored += candidates[i].name;
		}
		blog(LOG_WARNING,
		     "Subtractive audio: Windows can exclude only ONE app tree from Desktop Audio. "
		     "Excluding '%s'; NOT excluded (their audio still reaches every output via Desktop "
		     "Audio): %s",
		     chosen < candidates.size() ? candidates[chosen].name.c_str() : "(none)", ignored.c_str());
	}

	/* Audio reaches each output only through the tracks a source is on
	 * (the Audio Mixer's track buttons), so a source's video Output
	 * Visibility no longer rewrites its tracks. The only routing still done
	 * here is for subtractive sources, whose filter names where the app is
	 * subtracted from. */
	const char *mode = config_get_string(activeConfiguration, "Output", "Mode");
	bool adv = astrcmpi(mode, "Advanced") == 0;

	uint32_t streamTrack = (uint32_t)config_get_int(activeConfiguration, "AdvOut", "TrackIndex");
	if (streamTrack < 1 || streamTrack > MAX_AUDIO_MIXES)
		streamTrack = 1;
	uint32_t streamMask = 1u << (streamTrack - 1);
	uint32_t recTracks = (uint32_t)config_get_int(activeConfiguration, "AdvOut", "RecTracks");
	if (recTracks == 0)
		recTracks = streamMask;

	/* One-time migration: an audio-only source (no picture, so the filter
	 * did nothing else) that was set stream-only / record-only through the
	 * old menu gets the equivalent tracks and its filter cleared. */
	if (adv) {
		struct MigrateCtx {
			uint32_t streamMask;
			uint32_t recMask;
		} mctx = {streamMask, recTracks};
		obs_enum_sources(
			[](void *param, obs_source_t *source) {
				auto *c = static_cast<MigrateCtx *>(param);
				uint32_t flags = obs_source_get_output_flags(source);
				if ((flags & OBS_SOURCE_AUDIO) == 0 || (flags & OBS_SOURCE_VIDEO) != 0 ||
				    source_is_subtractive_audio(source))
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

	if (candidates.empty())
		return;

	if (!adv) {
		/* Simple output mode shares one audio track. Subtractive sources
		 * still work as "subtract from both": Desktop Audio already
		 * excludes the app, and we mute the app source from the single
		 * output track so it is not re-added. */
		obs_enum_sources(
			[](void *, obs_source_t *source) {
				if (source_is_subtractive_audio(source) && obs_source_get_audio_mixers(source) != 0) {
					obs_source_set_audio_mixers(source, 0);
					blog(LOG_INFO,
					     "Subtractive audio (Simple mode): '%s' muted from output "
					     "(subtracted from both)",
					     obs_source_get_name(source));
				}
				return true;
			},
			nullptr);
		return;
	}

	/* Subtracting from only one output needs the stream and recordings on
	 * different tracks. Drop just the stream track from the recording
	 * rather than replacing the user's whole track layout. */
	bool needsSplit = false;
	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			if (source_is_subtractive_audio(source) &&
			    obs_source_get_output_filter(source) != OBS_SOURCE_OUTPUT_FILTER_ALL) {
				*static_cast<bool *>(param) = true;
				return false;
			}
			return true;
		},
		&needsSplit);

	if (needsSplit && (recTracks & streamMask) != 0) {
		uint32_t rest = recTracks & ~streamMask;
		recTracks = rest ? rest : (1u << ((streamTrack == 1) ? 1 : 0));
		config_set_int(activeConfiguration, "AdvOut", "RecTracks", recTracks);
		config_save_safe(activeConfiguration, "tmp", nullptr);
		blog(LOG_INFO, "Subtractive audio: recording tracks set to 0x%X so they differ from the stream track %u",
		     recTracks, streamTrack);
	}

	struct RouteCtx {
		uint32_t streamMask;
		uint32_t recMask;
	} ctx = {streamMask, recTracks};

	obs_enum_sources(
		[](void *param, obs_source_t *source) {
			auto *c = static_cast<RouteCtx *>(param);
			if (!source_is_subtractive_audio(source))
				return true;

			/* A subtractive source's output filter names WHERE the app
			 * is subtracted; its own audio is routed to the complement
			 * (the outputs where the app should remain). Desktop Audio
			 * excludes the app on every track, so the app is present
			 * only where this source re-adds it. */
			uint32_t mixers = obs_source_get_audio_mixers(source);
			uint32_t want;
			switch (obs_source_get_output_filter(source)) {
			case OBS_SOURCE_OUTPUT_FILTER_STREAM:
				want = c->recMask;
				break;
			case OBS_SOURCE_OUTPUT_FILTER_RECORD:
				want = c->streamMask;
				break;
			default:
				want = 0;
				break;
			}

			if (want != mixers) {
				obs_source_set_audio_mixers(source, want);
				blog(LOG_INFO, "Subtractive audio: '%s' tracks 0x%X -> 0x%X",
				     obs_source_get_name(source), mixers, want);
			}
			return true;
		},
		&ctx);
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
