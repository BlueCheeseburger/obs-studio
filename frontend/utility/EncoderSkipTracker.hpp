#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <vector>

/* Turns the share of frames the encoder skipped in each 2 s poll into a small
 * number of alerts per bad stretch: at most one when it starts, one if it gets
 * much worse, and one when it is over. Plain logic, no OBS or Qt. */
class EncoderSkipTracker {
public:
	enum class Event { None, Started, Worse, Recovered };

	/* A bad stretch, in frames written since the recording started. */
	struct Stretch {
		int64_t begin;
		int64_t end;
	};

	static constexpr double kBadRatio = 0.10;
	static constexpr double kCleanRatio = 0.02;
	static constexpr double kSevereRatio = 0.30;
	static constexpr int kBadPolls = 3;       /* ~6 s */
	static constexpr int kCleanPolls = 10;    /* ~20 s, so one stretch isn't reported as many */
	static constexpr int kQuietPolls = 150;   /* ~5 min from one stretch to the next alert */

	void reset() { *this = EncoderSkipTracker(); }

	/* frame: frames written to the recording so far */
	Event update(double ratio, int64_t frame)
	{
		const int64_t windowStart = lastFrame;
		lastFrame = frame;
		if (pollsSinceNotice < kQuietPolls)
			pollsSinceNotice++;

		recent[recentPos++ % kBadPolls] = ratio;

		if (ratio > kBadRatio) {
			if (badPolls++ == 0)
				badSince = windowStart;
		} else {
			badPolls = 0;
		}

		if (!active) {
			if (badPolls < kBadPolls)
				return Event::None;
			active = true;
			announced = false;
			worsened = false;
			cleanPolls = 0;
			worst = 0.0;
			history.push_back({badSince, frame});
		}

		worst = std::max(worst, ratio);

		if (ratio > kCleanRatio) {
			cleanPolls = 0;
			history.back().end = frame;
		} else if (++cleanPolls >= kCleanPolls) {
			active = false;
			if (!announced)
				return Event::None;
			pollsSinceNotice = 0;
			return Event::Recovered;
		}

		if (badPolls < kBadPolls)
			return Event::None;

		const double level = average();
		if (!announced) {
			if (pollsSinceNotice < kQuietPolls)
				return Event::None;
			announced = true;
			alertedLevel = level;
			return Event::Started;
		}
		if (!worsened && level >= std::max(kSevereRatio, alertedLevel * 2.0)) {
			worsened = true;
			return Event::Worse;
		}
		return Event::None;
	}

	bool inStretch() const { return active; }
	double worstRatio() const { return worst; }
	/* average share skipped over the last few polls */
	double average() const
	{
		double sum = 0.0;
		for (double r : recent)
			sum += r;
		return sum / kBadPolls;
	}
	const std::vector<Stretch> &stretches() const { return history; }

private:
	double recent[kBadPolls] = {};
	size_t recentPos = 0;
	int badPolls = 0;
	int cleanPolls = 0;
	int pollsSinceNotice = kQuietPolls;
	int64_t lastFrame = 0;
	int64_t badSince = 0;
	bool active = false;
	bool announced = false;
	bool worsened = false;
	double alertedLevel = 0.0;
	double worst = 0.0;
	std::vector<Stretch> history;
};

/* Packets this small carry no visible change. Scaled by picture size: 1 KB at
 * 2560x1440. Quiet but real footage can also be this small, so on its own a
 * low count proves nothing; see frozenSecondsWhileSkipping(). */
static inline uint32_t repeatedPacketLimit(int width, int height)
{
	return std::max<uint32_t>(64, (uint32_t)((int64_t)width * height / 3600));
}

struct FrozenSeconds {
	int total = 0;
	int worstRun = 0;
};

/* Counts seconds of a finished file that show (almost) no new pictures AND
 * fall inside a stretch where the encoder was skipping frames.
 *
 * fresh:    per second of the file, packets above repeatedPacketLimit()
 * endFrame: recording position, in frames, at which this file ended. Files are
 *           lined up from their end so split segments work too. */
static inline FrozenSeconds frozenSecondsWhileSkipping(const std::vector<uint32_t> &fresh,
						       const std::vector<EncoderSkipTracker::Stretch> &stretches,
						       int64_t endFrame, double fps)
{
	constexpr double kSlackSeconds = 4.0; /* two polls */
	constexpr double kFrozenFactor = 0.40;

	FrozenSeconds res;
	if (fps <= 0.0)
		return res;

	int run = 0;
	for (size_t i = 0; i < fresh.size(); i++) {
		const double pos = (double)endFrame / fps - (double)fresh.size() + (double)i;
		const bool skipping =
			std::any_of(stretches.begin(), stretches.end(), [&](const EncoderSkipTracker::Stretch &s) {
				return pos >= (double)s.begin / fps - kSlackSeconds &&
				       pos <= (double)s.end / fps + kSlackSeconds;
			});
		if (skipping && (double)fresh[i] < fps * kFrozenFactor) {
			res.total++;
			res.worstRun = std::max(res.worstRun, ++run);
		} else {
			run = 0;
		}
	}
	return res;
}
