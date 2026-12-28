/******************************************************************************
    Maps foreground-window changes onto the timeline of the recorded file.

    A change happens at a wall-clock moment, but the file only knows frame
    timestamps. Pauses, encoder lag and file splits all make "seconds since
    recording started" wrong, so each change is instead matched to the first
    recorded frame that was rendered at or after it, and gets that frame's
    position in the file. Replay saves and game match events are placed the
    same way; match events go to a log of their own.

    No OBS, Qt or Windows dependencies, and no locking: the owner
    (RecordingFocusLog) serializes access.
******************************************************************************/

#pragma once

#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <string>
#include <vector>

struct FocusTarget {
	std::string app;
	std::string process;
	std::string monitor;     /* "main" or "second" */
	std::string monitorName; /* e.g. "XG27ACS 2560x1440" */
};

struct FocusPacket {
	int64_t pts;
	int64_t dts;
	int64_t timebaseNum;
	int64_t timebaseDen;
	uint64_t renderedNs; /* when the frame was rendered; 0 if unknown */
	bool keyframe;
};

class FocusTimeline {
public:
	enum class Log { TabOuts, Match };

	/* Text to append to a log belonging to the given video file. */
	struct Output {
		std::string videoPath;
		std::string text;
		Log log = Log::TabOuts;
	};

	/* Formats a monotonic time as local wall-clock time. */
	using ClockFormatter = std::function<std::string(uint64_t ns)>;

	FocusTimeline(std::string videoPath, FocusTarget initial, ClockFormatter formatter)
		: path(std::move(videoPath)),
		  written(std::move(initial)),
		  clock(std::move(formatter))
	{
	}

	void focusChanged(uint64_t ns, FocusTarget target, bool paused)
	{
		pending.push_back({ns, std::move(target), paused, matchRecent(ns)});
	}

	/* Save Replay was pressed. The line waits for replayFinished(), and
	 * later changes wait behind it, so the log stays in time order. */
	void replayRequested(uint64_t ns)
	{
		Change c = {ns, {}, false, matchRecent(ns)};
		c.replay = ReplayState::Waiting;
		pending.push_back(std::move(c));
	}

	/* file: name of the saved clip, or empty if nothing was saved */
	void replayFinished(const std::string &file)
	{
		for (std::deque<Change> *queue : {&resolved, &pending}) {
			for (Change &c : *queue) {
				if (c.replay != ReplayState::Waiting)
					continue;
				c.replay = file.empty() ? ReplayState::Unconfirmed : ReplayState::Saved;
				c.text = file;
				writeReady();
				return;
			}
		}
	}

	/* matchSeconds: the game's own match clock, or -1 */
	void matchEvent(uint64_t ns, std::string type, std::string text, int64_t matchSeconds, bool paused)
	{
		Change c = {ns, {}, paused, matchRecent(ns)};
		c.matchType = std::move(type);
		c.text = std::move(text);
		c.matchSeconds = matchSeconds;
		pending.push_back(std::move(c));
	}

	void videoPacket(const FocusPacket &pkt)
	{
		tbNum = pkt.timebaseNum;
		tbDen = pkt.timebaseDen;

		if (pkt.keyframe) {
			lastKeyframePts = pkt.pts;
			lastKeyframeNs = pkt.renderedNs;
		}

		if (pkt.renderedNs) {
			if (!started) {
				started = true;
				uint64_t posNs = (uint64_t)(toSeconds(pkt.pts > 0 ? pkt.pts : 0) * 1e9);
				writeStart(pkt.renderedNs > posNs ? pkt.renderedNs - posNs : pkt.renderedNs);
			}

			recent.push_back({pkt.renderedNs, pkt.pts});
			if (recent.size() > kRecentFrames)
				recent.pop_front();

			/* Packets arrive in decode order, so the first match isn't
			 * necessarily the earliest frame: keep the lowest pts. */
			for (Change &c : pending) {
				if (pkt.renderedNs >= c.ns && pkt.pts < c.pts)
					c.pts = pkt.pts;
			}
		}

		/* pts >= dts, so once dts reaches the match nothing earlier can
		 * still arrive. */
		while (!pending.empty() && pending.front().pts != INT64_MAX && pkt.dts >= pending.front().pts) {
			resolved.push_back(std::move(pending.front()));
			pending.pop_front();
		}

		lastDts = pkt.dts;
		writeReady();
	}

	/* The output moved on to a new file, which begins at the keyframe seen
	 * last; its timeline restarts from zero there. A replay still being
	 * saved is written as unconfirmed rather than holding up the split. */
	void fileChanged(std::string nextPath)
	{
		while (!resolved.empty() && resolved.front().pts < lastKeyframePts) {
			writeChange(resolved.front());
			resolved.pop_front();
		}
		path = std::move(nextPath);
		basePts = lastKeyframePts;
		writeStart(lastKeyframeNs);

		matchHeader = false;
		if (feedLost)
			writeMatchLine(0.0, "feed_lost", lostText, -1, lastKeyframeNs);
		else if (inMatch)
			writeMatchLine(0.0, "match_running", {}, -1, lastKeyframeNs);
	}

	/* Recording ended: write what matched a recorded frame. Changes after
	 * the last frame aren't in the video and are dropped. */
	void finish()
	{
		for (const Change &c : resolved)
			writeChange(c);
		for (const Change &c : pending) {
			if (c.pts != INT64_MAX)
				writeChange(c);
		}
		resolved.clear();
		pending.clear();
	}

	bool hasOutput() const { return !outputs.empty(); }

	std::vector<Output> takeOutput()
	{
		std::vector<Output> out;
		out.swap(outputs);
		return out;
	}

	static std::string formatPosition(double seconds)
	{
		int64_t ms = (int64_t)(seconds * 1000.0 + 0.5);
		char buf[64];
		snprintf(buf, sizeof(buf), "%02lld:%02d:%02d.%03d", (long long)(ms / 3600000),
			 (int)(ms / 60000 % 60), (int)(ms / 1000 % 60), (int)(ms % 1000));
		return buf;
	}

private:
	enum class ReplayState { None, Waiting, Saved, Unconfirmed };

	struct Change {
		uint64_t ns;
		FocusTarget to;
		bool paused;
		int64_t pts;
		ReplayState replay = ReplayState::None;
		std::string text; /* replay: the clip's file name */
		std::string matchType; /* set for match events only */
		int64_t matchSeconds = -1;
	};

	struct Frame {
		uint64_t ns;
		int64_t pts;
	};

	static constexpr double kHoldSeconds = 0.5;
	static constexpr size_t kRecentFrames = 240;

	std::string path;
	FocusTarget written; /* focus as of the last line written */
	ClockFormatter clock;

	std::deque<Change> pending;  /* no frame matched for certain yet */
	std::deque<Change> resolved; /* matched, held until no split can intervene */
	std::vector<Output> outputs;
	std::deque<Frame> recent;

	bool started = false;
	int64_t tbNum = 1;
	int64_t tbDen = 60;
	int64_t basePts = 0;
	int64_t lastKeyframePts = 0;
	uint64_t lastKeyframeNs = 0;
	int64_t lastDts = 0;
	bool matchHeader = false; /* this file's match log has been started */
	bool inMatch = false;
	bool feedLost = false; /* the game runs but sends no events */
	std::string lostText;

	double toSeconds(int64_t pts) const { return (double)pts * (double)tbNum / (double)tbDen; }

	/* The lookup or the request may arrive after its frame has gone by. */
	int64_t matchRecent(uint64_t ns) const
	{
		int64_t pts = INT64_MAX;
		for (const Frame &f : recent) {
			if (f.ns >= ns && f.pts < pts)
				pts = f.pts;
		}
		return pts;
	}

	/* A split takes effect a few packets after its keyframe. Hold entries
	 * briefly so they land in the right file. */
	void writeReady()
	{
		while (!resolved.empty() && resolved.front().replay != ReplayState::Waiting &&
		       toSeconds(lastDts - resolved.front().pts) >= kHoldSeconds) {
			writeChange(resolved.front());
			resolved.pop_front();
		}
	}

	void writeLine(double seconds, const char *event, const std::string &fromApp, const std::string &fromProcess,
		       const FocusTarget &to, uint64_t ns, const std::string &file = {})
	{
		append(Log::TabOuts, positionColumns(seconds) + event + "\t" + fromApp + "\t" + to.app + "\t" +
					     to.monitor + "\t" + to.monitorName + "\t" + fromProcess + "\t" +
					     to.process + "\t" + (ns ? clock(ns) : std::string()) + "\t" + file +
					     "\r\n");
	}

	/* The match log is only created once there is something to put in it. */
	void writeMatchLine(double seconds, const std::string &event, const std::string &text, int64_t matchSeconds,
			    uint64_t ns)
	{
		if (!matchHeader) {
			append(Log::Match, "time\tseconds\tevent\ttext\tmatch_time\tclock\r\n");
			matchHeader = true;
		}
		append(Log::Match, positionColumns(seconds) + event + "\t" + text + "\t" +
					   (matchSeconds >= 0 ? std::to_string(matchSeconds) : std::string()) + "\t" +
					   (ns ? clock(ns) : std::string()) + "\r\n");
	}

	static std::string positionColumns(double seconds)
	{
		char secs[32];
		snprintf(secs, sizeof(secs), "%.3f", seconds);
		return formatPosition(seconds) + "\t" + secs + "\t";
	}

	void append(Log log, std::string line)
	{
		if (!outputs.empty() && outputs.back().videoPath == path && outputs.back().log == log)
			outputs.back().text += line;
		else
			outputs.push_back({path, std::move(line), log});
	}

	void writeStart(uint64_t ns)
	{
		append(Log::TabOuts, "time\tseconds\tevent\tfrom\tto\tmonitor\tmonitor_name\tfrom_process\t"
				     "to_process\tclock\tfile\r\n");
		writeLine(0.0, "start", "", "", written, ns);
	}

	void writeChange(const Change &c)
	{
		double seconds = toSeconds(c.pts - basePts);
		if (c.replay != ReplayState::None) {
			/* from and to are both the app in front at the time */
			writeLine(seconds > 0.0 ? seconds : 0.0,
				  c.replay == ReplayState::Saved ? "replay_saved" : "replay_requested", written.app,
				  written.process, written, c.ns, c.text);
			return;
		}
		if (!c.matchType.empty()) {
			if (c.matchType == "match_start" || c.matchType == "match_running")
				inMatch = true;
			else if (c.matchType == "match_end")
				inMatch = false;
			else if (c.matchType == "feed_lost") {
				feedLost = true;
				lostText = c.text;
			} else if (c.matchType == "feed_back" || c.matchType == "game_closed")
				feedLost = false;
			writeMatchLine(seconds > 0.0 ? seconds : 0.0, c.paused ? c.matchType + "_paused" : c.matchType,
				       c.text, c.matchSeconds, c.ns);
			return;
		}
		writeLine(seconds > 0.0 ? seconds : 0.0, c.paused ? "focus_paused" : "focus", written.app,
			  written.process, c.to, c.ns);
		written = c.to;
	}
};
