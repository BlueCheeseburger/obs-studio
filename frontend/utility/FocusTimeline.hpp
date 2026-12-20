/******************************************************************************
    Maps foreground-window changes onto the timeline of the recorded file.

    A change happens at a wall-clock moment, but the file only knows frame
    timestamps. Pauses, encoder lag and file splits all make "seconds since
    recording started" wrong, so each change is instead matched to the first
    recorded frame that was rendered at or after it, and gets that frame's
    position in the file.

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
	/* Text to append to the log belonging to the given video file. */
	struct Output {
		std::string videoPath;
		std::string text;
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
		/* Looking up the app takes a moment, so its frame may already
		 * have gone by. */
		int64_t pts = INT64_MAX;
		for (const Frame &f : recent) {
			if (f.ns >= ns && f.pts < pts)
				pts = f.pts;
		}
		pending.push_back({ns, std::move(target), paused, pts});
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
				if (pkt.renderedNs < c.ns)
					break; /* later changes can't match either */
				if (pkt.pts < c.pts)
					c.pts = pkt.pts;
			}
		}

		/* pts >= dts, so once dts reaches the match nothing earlier can
		 * still arrive. */
		while (!pending.empty() && pending.front().pts != INT64_MAX && pkt.dts >= pending.front().pts) {
			resolved.push_back(std::move(pending.front()));
			pending.pop_front();
		}

		/* A split takes effect a few packets after its keyframe. Hold
		 * entries briefly so they land in the right file. */
		while (!resolved.empty() && toSeconds(pkt.dts - resolved.front().pts) >= kHoldSeconds) {
			writeChange(resolved.front());
			resolved.pop_front();
		}
	}

	/* The output moved on to a new file, which begins at the keyframe seen
	 * last; its timeline restarts from zero there. */
	void fileChanged(std::string nextPath)
	{
		while (!resolved.empty() && resolved.front().pts < lastKeyframePts) {
			writeChange(resolved.front());
			resolved.pop_front();
		}
		path = std::move(nextPath);
		basePts = lastKeyframePts;
		writeStart(lastKeyframeNs);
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
	struct Change {
		uint64_t ns;
		FocusTarget to;
		bool paused;
		int64_t pts;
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

	double toSeconds(int64_t pts) const { return (double)pts * (double)tbNum / (double)tbDen; }

	void writeLine(double seconds, const char *event, const std::string &fromApp, const std::string &fromProcess,
		       const FocusTarget &to, uint64_t ns)
	{
		char secs[32];
		snprintf(secs, sizeof(secs), "%.3f", seconds);

		std::string line = formatPosition(seconds) + "\t" + secs + "\t" + event + "\t" + fromApp + "\t" +
				   to.app + "\t" + to.monitor + "\t" + to.monitorName + "\t" + fromProcess + "\t" +
				   to.process + "\t" + (ns ? clock(ns) : std::string()) + "\r\n";

		if (!outputs.empty() && outputs.back().videoPath == path)
			outputs.back().text += line;
		else
			outputs.push_back({path, std::move(line)});
	}

	void writeStart(uint64_t ns)
	{
		outputs.push_back({path, "time\tseconds\tevent\tfrom\tto\tmonitor\tmonitor_name\tfrom_process\t"
					 "to_process\tclock\r\n"});
		writeLine(0.0, "start", "", "", written, ns);
	}

	void writeChange(const Change &c)
	{
		double seconds = toSeconds(c.pts - basePts);
		writeLine(seconds > 0.0 ? seconds : 0.0, c.paused ? "focus_paused" : "focus", written.app,
			  written.process, c.to, c.ns);
		written = c.to;
	}
};
