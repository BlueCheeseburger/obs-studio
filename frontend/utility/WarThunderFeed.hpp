/******************************************************************************
    Turns War Thunder's own status page (http://127.0.0.1:8111, served by the
    game while it runs) into match events: the kill feed, and when a match
    starts and ends.

    Parsing only: no networking, OBS, Qt or Windows dependencies.
******************************************************************************/

#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

class WarThunderFeed {
public:
	struct Event {
		std::string type;
		std::string text;
		int64_t matchSeconds = -1; /* the game's match clock; -1 if unknown */
	};

	/* Asks for everything after the last line seen. */
	std::string feedPath() const
	{
		return "/hudmsg?lastEvt=0&lastDmg=" + std::to_string(resync ? 0 : lastId);
	}

	/* The game stopped answering. It may come back as a new process, which
	 * counts lines from the start again. */
	void disconnected() { resync = true; }

	/* The game still runs but stopped answering for a while. Whether the
	 * match goes on is unknown until it answers again. */
	void lost() { lapsed = true; }

	/* The game was closed. */
	void closed(std::vector<Event> &events)
	{
		if (inMatch)
			events.push_back({"match_end", {}});
		inMatch = false;
		lapsed = false;
	}

	/* Takes the replies of /mission.json and /map_info.json. Returns false
	 * if they aren't from War Thunder. */
	bool status(const std::string &missionReply, const std::string &mapReply, std::vector<Event> &events)
	{
		nlohmann::json mission = parse(missionReply);
		nlohmann::json map = parse(mapReply);
		if (!mission.is_object() || !map.is_object() || !map.contains("valid") || !map["valid"].is_boolean())
			return false;

		/* In the hangar the mission still reads "running", left over from
		 * the last match. The map is only valid during one. */
		bool now = map["valid"].get<bool>();
		std::string state = text(mission, "status");
		bool decided = state == "success" || state == "fail";

		if (now && (!inMatch || lapsed)) {
			/* Already going when first seen, or seen again after a
			 * gap: its start was missed. */
			events.push_back({known && !lapsed ? "match_start" : "match_running", {}});
			undecidedSeen = false;
		}
		/* The last match's result lingers too, so only a result that
		 * replaces "running" during this match counts. */
		if ((now || inMatch) && decided && undecidedSeen) {
			events.push_back({state == "success" ? "match_won" : "match_lost", {}});
			undecidedSeen = false;
		} else if (now && !decided) {
			undecidedSeen = true;
		}
		if (!now && inMatch)
			events.push_back({"match_end", {}});

		inMatch = now;
		known = true;
		lapsed = false;
		return true;
	}

	/* Takes the reply of feedPath(). */
	bool feed(const std::string &reply, std::vector<Event> &events)
	{
		nlohmann::json root = parse(reply);
		if (!root.is_object() || !root.contains("damage") || !root["damage"].is_array())
			return false;
		const nlohmann::json &lines = root["damage"];

		if (resync) {
			int64_t newest = 0;
			for (const nlohmann::json &line : lines)
				newest = std::max(newest, number(line, "id"));
			/* First contact: what's there already happened before, at
			 * times nobody knows. */
			if (!synced)
				lastId = newest;
			else if (newest < lastId)
				lastId = 0;
			synced = true;
			resync = false;
		}

		int64_t newest = lastId;
		for (const nlohmann::json &line : lines) {
			int64_t id = number(line, "id");
			if (id <= lastId)
				continue;
			newest = std::max(newest, id);

			std::string msg = text(line, "msg");
			/* a garbled twin follows every "has disconnected" line */
			if (msg.empty() || msg.find("NET_PLAYER_DISCONNECT_FROM_GAME") != std::string::npos)
				continue;
			events.push_back({classify(msg), msg, number(line, "time")});
		}
		lastId = newest;
		return true;
	}

private:
	bool known = false;
	bool inMatch = false;
	bool lapsed = false;
	bool undecidedSeen = false;
	bool synced = false;
	bool resync = true;
	int64_t lastId = 0;

	static std::string classify(const std::string &msg)
	{
		auto has = [&msg](const char *words) {
			return msg.find(words) != std::string::npos;
		};
		if (has(" shot down ") || has(" destroyed "))
			return "kill";
		if (has(" has crashed"))
			return "crash";
		if (has(" damaged ") || has(" set afire "))
			return "damage";
		if (has(" has disconnected"))
			return "disconnect";
		return "other";
	}

	static int64_t number(const nlohmann::json &object, const char *key)
	{
		auto it = object.is_object() ? object.find(key) : object.end();
		return object.is_object() && it != object.end() && it->is_number() ? it->get<int64_t>() : 0;
	}

	static std::string text(const nlohmann::json &object, const char *key)
	{
		auto it = object.is_object() ? object.find(key) : object.end();
		return object.is_object() && it != object.end() && it->is_string() ? it->get<std::string>()
										   : std::string();
	}

	/* Player names can hold anything, and one bad byte would make the
	 * parser reject the whole reply, every time it's asked for. */
	static nlohmann::json parse(std::string reply)
	{
		size_t i = 0;
		while (i < reply.size()) {
			unsigned char c = (unsigned char)reply[i];
			size_t len = c < 0x80 ? 1 : c >= 0xC2 && c < 0xE0 ? 2 : c >= 0xE0 && c < 0xF0 ? 3
									      : c >= 0xF0 && c < 0xF5 ? 4
												      : 0;
			bool ok = len && i + len <= reply.size();
			for (size_t k = 1; ok && k < len; k++)
				ok = ((unsigned char)reply[i + k] & 0xC0) == 0x80;
			if (ok && len >= 3) {
				unsigned char d = (unsigned char)reply[i + 1];
				ok = !(c == 0xE0 && d < 0xA0) && !(c == 0xED && d > 0x9F) && !(c == 0xF0 && d < 0x90) &&
				     !(c == 0xF4 && d > 0x8F);
			}
			if (!ok) {
				reply[i++] = '?';
				continue;
			}
			if (c < 0x20)
				reply[i] = ' ';
			i += len;
		}
		return nlohmann::json::parse(reply, nullptr, false);
	}
};

/* Tells a game that was closed from one that runs but stopped answering, which
 * leaves a gap in the match log. */
class WarThunderGapTracker {
public:
	enum class Change {
		None,
		Lost,   /* runs, but hasn't answered for a while */
		Warn,   /* still so, and it's worth telling the user */
		Back,   /* answers again after Lost */
		Closed, /* the game is gone */
	};

	/* Returns the game's process id, or 0 if it isn't running. */
	using FindGame = std::function<uint32_t()>;

	static constexpr uint64_t kSecond = 1000000000ULL;
	static constexpr uint64_t kLostAfter = 10 * kSecond; /* longer than a loading hang */
	static constexpr uint64_t kWarnAfter = 60 * kSecond;
	static constexpr uint64_t kWarnGap = 600 * kSecond;

	/* A new recording. Remembers which game process has answered before. */
	void restart()
	{
		uint32_t pid = answeredPid;
		*this = WarThunderGapTracker();
		answeredPid = pid;
	}

	bool isLost() const { return lostPid != 0; }

	Change update(bool answered, uint64_t ns, const FindGame &findGame)
	{
		if (answered) {
			if (!connected)
				answeredPid = findGame();
			bool wasLost = isLost();
			connected = true;
			gone = false;
			warned = false;
			lostPid = 0;
			return wasLost ? Change::Back : Change::None;
		}

		if (connected || !failing) {
			connected = false;
			failing = true;
			failingSince = ns;
		}
		if (ns - failingSince < kLostAfter)
			return Change::None;

		uint32_t pid = findGame();
		if (!pid || (lostPid && pid != lostPid)) {
			/* a game started later gets the full time to answer */
			failingSince = ns;
			lostPid = 0;
			warned = false;
			bool first = !gone;
			gone = !pid;
			return first ? Change::Closed : Change::None;
		}
		gone = false;

		if (!lostPid) {
			lostPid = pid;
			return Change::Lost;
		}
		/* The page can stay silent from launch until the first match, so
		 * silence only counts as a fault once this game has answered. */
		if (!warned && pid == answeredPid && ns - failingSince >= kWarnAfter &&
		    (!warnedOnce || ns - lastWarning >= kWarnGap)) {
			warned = true;
			warnedOnce = true;
			lastWarning = ns;
			return Change::Warn;
		}
		return Change::None;
	}

private:
	bool connected = false;
	bool failing = false;
	bool gone = false;
	bool warned = false;
	bool warnedOnce = false;
	uint64_t failingSince = 0;
	uint64_t lastWarning = 0;
	uint32_t answeredPid = 0;
	uint32_t lostPid = 0;
};
