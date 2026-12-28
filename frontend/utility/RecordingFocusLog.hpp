/******************************************************************************
    Logs foreground-window changes ("tab-outs") during a recording to
    "<video name>.tabouts.tsv" next to the video, timed on the video's own
    timeline. One log per file when the recording splits. Also marks when
    replays were saved, with the clip's file name.

    While War Thunder runs, its kill feed and match starts/ends go to
    "<video name>.warthunder.tsv" the same way. They come from the status page
    the game itself serves to this PC; nothing else on that page is logged.
    If the page goes silent while the game runs, the gap is marked: "feed_lost"
    when it stops, then "feed_back" or "game_closed". Lines that share
    feed_back's time happened during the gap and were only received then.

    Watches from outside only: it asks Windows which window is in front
    (nothing is loaded into other processes) and looks up the process name
    with limited query rights. Window titles are never read.
******************************************************************************/

#pragma once

#include <obs.hpp>

#include "FocusTimeline.hpp"
#include "WarThunderFeed.hpp"

#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

class RecordingFocusLog {
public:
	RecordingFocusLog() = default;
	~RecordingFocusLog() { stop(); }

	RecordingFocusLog(const RecordingFocusLog &) = delete;
	RecordingFocusLog &operator=(const RecordingFocusLog &) = delete;

	/* output: the file output, already started */
	void start(obs_output_t *output);
	/* Safe to call when not running. Must run before the output goes away. */
	void stop();

	/* Called from another thread when War Thunder runs but has stopped
	 * sharing match events. Set before start(). */
	std::function<void()> onMatchFeedLost;

	/* Both are ignored when not running. path: the saved clip, or empty if
	 * the save didn't finish. */
	void replayRequested(uint64_t ns);
	void replayFinished(const std::string &path);

	static std::string LogPathForVideo(const std::string &videoPath,
					   FocusTimeline::Log log = FocusTimeline::Log::TabOuts);

#ifdef _WIN32
private:
	OBSWeakOutputAutoRelease weakOutput;
	OBSSignal fileChangedSignal;

	enum class Kind { Window, ReplayRequested, ReplayFinished, Match };

	struct WindowChange {
		void *window;
		/* taken right away: the window may be gone by the lookup */
		unsigned long pid;
		void *monitor;
		uint64_t ns;
		bool paused;
		Kind kind = Kind::Window;
		std::string text;
		std::string matchType;
		int64_t matchSeconds = -1;
	};

	/* Notes when changes happen and nothing else, so that a slow lookup
	 * or disk write can't make the next one look later than it was. */
	std::thread watcher;
	void *stopEvent = nullptr;
	void *lastWindow = nullptr; /* watcher thread only */
	unsigned long lastWindowPid = 0;

	/* Asks War Thunder for match events. On its own so that a slow reply
	 * can't delay the watcher. */
	std::thread matchWatcher;
	WarThunderGapTracker matchGap; /* match thread only, while it runs */

	/* Looks up names and writes the files. */
	std::thread worker;
	std::condition_variable wake;
	std::map<std::string, std::string> appNames; /* worker thread only */
	std::map<std::string, std::string> monitorNames;

	std::mutex mutex; /* guards everything below */
	std::deque<WindowChange> changes;
	std::unique_ptr<FocusTimeline> timeline;
	bool quit = false;

	void watch(void *readyEvent);
	void watchMatches();
	void work(std::string videoPath);
	void queue(WindowChange change);
	void checkWindow(void *window, uint64_t ns);
	FocusTarget describe(const WindowChange &change);
	static void writeFiles(const std::vector<FocusTimeline::Output> &outputs);

	static void PacketCallback(obs_output_t *output, struct encoder_packet *pkt,
				   struct encoder_packet_time *pktTime, void *param);
	static void FileChanged(void *param, calldata_t *params);
#endif
};
