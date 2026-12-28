#include "RecordingFocusLog.hpp"

#include <util/platform.h>
#include <util/threading.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include <io.h>

#include <curl/curl.h>

#include <vector>

#pragma comment(lib, "version.lib")
#endif

std::string RecordingFocusLog::LogPathForVideo(const std::string &videoPath, FocusTimeline::Log log)
{
	size_t slash = videoPath.find_last_of("/\\");
	size_t dot = videoPath.find_last_of('.');
	if (dot == std::string::npos || (slash != std::string::npos && dot < slash))
		dot = videoPath.size();
	return videoPath.substr(0, dot) + (log == FocusTimeline::Log::Match ? ".warthunder.tsv" : ".tabouts.tsv");
}

#ifndef _WIN32

void RecordingFocusLog::start(obs_output_t *) {}
void RecordingFocusLog::stop() {}
void RecordingFocusLog::replayRequested(uint64_t) {}
void RecordingFocusLog::replayFinished(const std::string &) {}

#else

namespace {

/* How often to look at which window is in front: under one 60 fps frame. */
constexpr DWORD kPollMs = 8;

/* War Thunder's status page, reachable only while the game runs. */
constexpr const char *kMatchPage = "http://127.0.0.1:8111";
constexpr DWORD kMatchPollMs = 250;
constexpr int kMatchStatusEvery = 2; /* polls */
constexpr DWORD kMatchRetryMs = 1000; /* it can hang briefly while loading */
constexpr DWORD kMatchIdleMs = 5000;
constexpr int kMatchQuickRetries = 10;
constexpr size_t kMatchReplyLimit = 4 * 1024 * 1024;

size_t AppendReply(char *data, size_t size, size_t count, void *param)
{
	auto *reply = static_cast<std::string *>(param);
	if (reply->size() + size * count > kMatchReplyLimit)
		return 0;
	reply->append(data, size * count);
	return size * count;
}

bool Fetch(CURL *curl, const std::string &path, std::string &reply)
{
	reply.clear();
	std::string url = kMatchPage + path;
	curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &reply);
	long code = 0;
	return curl_easy_perform(curl) == CURLE_OK &&
	       curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code) == CURLE_OK && code == 200;
}

std::string ToUtf8(const std::wstring &wide)
{
	if (wide.empty())
		return {};
	int len = WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), (int)wide.size(), nullptr, 0, nullptr, nullptr);
	std::string out(len, '\0');
	WideCharToMultiByte(CP_UTF8, 0, wide.c_str(), (int)wide.size(), out.data(), len, nullptr, nullptr);
	return out;
}

/* Keeps names from breaking the tab-separated layout. */
std::string Clean(std::string text)
{
	for (char &c : text) {
		if ((unsigned char)c < 0x20)
			c = ' ';
	}
	size_t first = text.find_first_not_of(' ');
	if (first == std::string::npos)
		return {};
	return text.substr(first, text.find_last_not_of(' ') - first + 1);
}

/* Full path of the process's exe, or just its file name if access is denied
 * even for limited queries. */
std::wstring ProcessImage(DWORD pid)
{
	HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
	if (process) {
		wchar_t path[1024];
		DWORD len = 1024;
		bool ok = QueryFullProcessImageNameW(process, 0, path, &len);
		CloseHandle(process);
		if (ok)
			return std::wstring(path, len);
	}

	std::wstring name;
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot != INVALID_HANDLE_VALUE) {
		PROCESSENTRY32W entry = {};
		entry.dwSize = sizeof(entry);
		for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
			if (entry.th32ProcessID == pid) {
				name = entry.szExeFile;
				break;
			}
		}
		CloseHandle(snapshot);
	}
	return name;
}

/* War Thunder's process id, or 0. Looks at the process list only. */
uint32_t FindWarThunder()
{
	uint32_t pid = 0;
	HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snapshot == INVALID_HANDLE_VALUE)
		return 0;
	PROCESSENTRY32W entry = {};
	entry.dwSize = sizeof(entry);
	for (BOOL ok = Process32FirstW(snapshot, &entry); ok && !pid; ok = Process32NextW(snapshot, &entry)) {
		if (_wcsicmp(entry.szExeFile, L"aces.exe") == 0)
			pid = entry.th32ProcessID;
	}
	CloseHandle(snapshot);
	return pid;
}

/* The program's own name from its exe file ("Google Chrome"). */
std::string FileDescription(const std::wstring &path)
{
	DWORD ignored = 0;
	DWORD size = GetFileVersionInfoSizeW(path.c_str(), &ignored);
	if (!size)
		return {};
	std::vector<BYTE> info(size);
	if (!GetFileVersionInfoW(path.c_str(), 0, size, info.data()))
		return {};

	struct LangCodepage {
		WORD language;
		WORD codepage;
	} *lang = nullptr;
	UINT langSize = 0;
	if (!VerQueryValueW(info.data(), L"\\VarFileInfo\\Translation", (void **)&lang, &langSize) ||
	    langSize < sizeof(LangCodepage))
		return {};

	wchar_t key[64];
	swprintf(key, 64, L"\\StringFileInfo\\%04x%04x\\FileDescription", lang->language, lang->codepage);
	wchar_t *text = nullptr;
	UINT textLen = 0;
	if (!VerQueryValueW(info.data(), key, (void **)&text, &textLen) || !textLen)
		return {};
	return Clean(ToUtf8(text));
}

/* Store apps are hosted in a frame window owned by ApplicationFrameHost; the
 * app itself owns a child window. */
DWORD HostedAppPid(HWND frame, DWORD framePid)
{
	for (HWND child = FindWindowExW(frame, nullptr, nullptr, nullptr); child;
	     child = FindWindowExW(frame, child, nullptr, nullptr)) {
		DWORD pid = 0;
		GetWindowThreadProcessId(child, &pid);
		if (pid && pid != framePid)
			return pid;
	}
	return framePid;
}

/* Model name of the monitor behind a GDI display name like \\.\DISPLAY1. */
std::string MonitorModel(const wchar_t *gdiName)
{
	UINT32 pathCount = 0, modeCount = 0;
	if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
		return {};
	std::vector<DISPLAYCONFIG_PATH_INFO> paths(pathCount);
	std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
	if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(), &modeCount, modes.data(), nullptr) !=
	    ERROR_SUCCESS)
		return {};

	for (UINT32 i = 0; i < pathCount; i++) {
		DISPLAYCONFIG_SOURCE_DEVICE_NAME source = {};
		source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
		source.header.size = sizeof(source);
		source.header.adapterId = paths[i].sourceInfo.adapterId;
		source.header.id = paths[i].sourceInfo.id;
		if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
		    wcscmp(source.viewGdiDeviceName, gdiName) != 0)
			continue;

		DISPLAYCONFIG_TARGET_DEVICE_NAME target = {};
		target.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
		target.header.size = sizeof(target);
		target.header.adapterId = paths[i].targetInfo.adapterId;
		target.header.id = paths[i].targetInfo.id;
		if (DisplayConfigGetDeviceInfo(&target.header) == ERROR_SUCCESS)
			return Clean(ToUtf8(target.monitorFriendlyDeviceName));
	}
	return {};
}

std::string FormatClock(uint64_t ns)
{
	FILETIME now;
	GetSystemTimePreciseAsFileTime(&now);
	ULARGE_INTEGER value;
	value.LowPart = now.dwLowDateTime;
	value.HighPart = now.dwHighDateTime;
	value.QuadPart -= (os_gettime_ns() - ns) / 100;
	now.dwLowDateTime = value.LowPart;
	now.dwHighDateTime = value.HighPart;

	SYSTEMTIME utc, local;
	FileTimeToSystemTime(&now, &utc);
	SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local);
	char buf[64];
	snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d.%03d", local.wYear, local.wMonth, local.wDay,
		 local.wHour, local.wMinute, local.wSecond, local.wMilliseconds);
	return buf;
}

} // namespace

FocusTarget RecordingFocusLog::describe(const WindowChange &change)
{
	HWND window = (HWND)change.window;
	DWORD pid = change.pid;
	FocusTarget target;

	std::wstring path = pid ? ProcessImage(pid) : std::wstring();
	auto fileName = [](const std::wstring &p) {
		return p.substr(p.find_last_of(L'\\') + 1);
	};
	if (_wcsicmp(fileName(path).c_str(), L"ApplicationFrameHost.exe") == 0) {
		DWORD hosted = HostedAppPid(window, pid);
		if (hosted != pid)
			path = ProcessImage(hosted);
	}

	std::string key = ToUtf8(path);
	target.process = Clean(ToUtf8(fileName(path)));
	if (target.process.empty())
		target.process = "unknown";

	auto known = appNames.find(key);
	if (known != appNames.end()) {
		target.app = known->second;
	} else {
		/* Anti-cheat protected: named here rather than by opening its
		 * exe file. */
		if (_stricmp(target.process.c_str(), "aces.exe") == 0)
			target.app = "War Thunder";
		else if (path.find(L'\\') != std::wstring::npos)
			target.app = FileDescription(path);

		if (target.app.empty())
			target.app = target.process.substr(0, target.process.find_last_of('.'));
		appNames[key] = target.app;
	}

	MONITORINFOEXW info = {};
	info.cbSize = sizeof(info);
	HMONITOR monitor = (HMONITOR)change.monitor;
	if (monitor && GetMonitorInfoW(monitor, &info)) {
		target.monitor = (info.dwFlags & MONITORINFOF_PRIMARY) ? "main" : "second";

		std::string size = std::to_string(info.rcMonitor.right - info.rcMonitor.left) + "x" +
				   std::to_string(info.rcMonitor.bottom - info.rcMonitor.top);
		std::string monitorKey = ToUtf8(info.szDevice) + " " + size;
		auto name = monitorNames.find(monitorKey);
		if (name == monitorNames.end()) {
			std::string model = MonitorModel(info.szDevice);
			name = monitorNames.emplace(monitorKey, model.empty() ? size : model + " " + size).first;
		}
		target.monitorName = name->second;
	} else {
		target.monitor = "unknown";
	}

	return target;
}

void RecordingFocusLog::checkWindow(void *window, uint64_t ns)
{
	/* The pid too: Windows reuses window handles. */
	DWORD pid = 0;
	GetWindowThreadProcessId((HWND)window, &pid);
	if (window == lastWindow && pid == lastWindowPid)
		return;
	lastWindow = window;
	lastWindowPid = pid;
	HMONITOR monitor = MonitorFromWindow((HWND)window, MONITOR_DEFAULTTONEAREST);

	OBSOutputAutoRelease output = obs_weak_output_get_output(weakOutput);
	bool paused = output && obs_output_paused(output);
	queue({window, pid, monitor, ns, paused});
}

void RecordingFocusLog::queue(WindowChange change)
{
	{
		std::lock_guard<std::mutex> lock(mutex);
		changes.push_back(std::move(change));
	}
	wake.notify_one();
}

/* These go through the same queue as window changes, which keeps them all in
 * order. The first entry is always the window in front at the start. */
void RecordingFocusLog::replayRequested(uint64_t ns)
{
	if (watcher.joinable())
		queue({nullptr, 0, nullptr, ns, false, Kind::ReplayRequested});
}

void RecordingFocusLog::replayFinished(const std::string &path)
{
	if (watcher.joinable())
		queue({nullptr, 0, nullptr, 0, false, Kind::ReplayFinished,
		       Clean(path.substr(path.find_last_of("/\\") + 1))});
}

void RecordingFocusLog::writeFiles(const std::vector<FocusTimeline::Output> &outputs)
{
	for (const FocusTimeline::Output &out : outputs) {
		std::string path = LogPathForVideo(out.videoPath, out.log);
		FILE *file = os_fopen(path.c_str(), "ab");
		if (!file) {
			blog(LOG_WARNING, "[tab-out log] could not write '%s'", path.c_str());
			continue;
		}
		fwrite(out.text.data(), 1, out.text.size(), file);
		fflush(file);
		/* push it to the disk itself, so a power cut can't lose it */
		_commit(_fileno(file));
		fclose(file);
	}
}

void RecordingFocusLog::watch(void *readyEvent)
{
	os_set_thread_name("tab-out watcher");

	/* matches no window, so the first check always counts as a change */
	lastWindow = nullptr;
	lastWindowPid = (DWORD)-1;

	/* the first change queued is the window already in front */
	checkWindow(GetForegroundWindow(), os_gettime_ns());
	SetEvent((HANDLE)readyEvent);

	/* Polling on purpose. Windows' EVENT_SYSTEM_FOREGROUND notification
	 * can't be trusted for timing: on alt-tab it names the target app while
	 * the switcher is still up, then says nothing when the app really comes
	 * to the front. Asking costs about a microsecond. */
	while (WaitForSingleObject((HANDLE)stopEvent, kPollMs) == WAIT_TIMEOUT) {
		HWND window = GetForegroundWindow();
		if (window) /* none for a moment while switching */
			checkWindow(window, os_gettime_ns());
	}
}

void RecordingFocusLog::watchMatches()
{
	os_set_thread_name("match log watcher");

	CURL *curl = curl_easy_init();
	if (!curl)
		return;
	curl_easy_setopt(curl, CURLOPT_PROXY, "");
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT_MS, 300L);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT_MS, 1000L);
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, AppendReply);

	WarThunderFeed feed;
	std::string reply, mission, map;
	DWORD wait = 0;
	int poll = 0;
	int failures = kMatchQuickRetries;
	bool found = false;
	uint64_t lastAnswer = 0;
	matchGap.restart();

	while (WaitForSingleObject((HANDLE)stopEvent, wait) == WAIT_TIMEOUT) {
		std::vector<WarThunderFeed::Event> events;
		bool ok = Fetch(curl, feed.feedPath(), reply) && feed.feed(reply, events);
		if (ok && poll++ % kMatchStatusEvery == 0) {
			std::vector<WarThunderFeed::Event> status;
			ok = Fetch(curl, "/mission.json", mission) && Fetch(curl, "/map_info.json", map) &&
			     feed.status(mission, map, status);
			/* a match's start comes before its first kill, and its end
			 * after the last */
			bool started = !status.empty() && status.front().type != "match_end" &&
				       status.front().type != "match_won" && status.front().type != "match_lost";
			events.insert(started ? events.begin() : events.end(), status.begin(), status.end());
		}
		uint64_t ns = os_gettime_ns();

		if (ok && !found) {
			found = true;
			blog(LOG_INFO, "[tab-out log] reading match events from War Thunder");
		}
		if (ok) {
			failures = 0;
			wait = kMatchPollMs;
		} else {
			feed.disconnected();
			poll = 0;
			if (failures < kMatchQuickRetries)
				failures++;
			wait = failures < kMatchQuickRetries ? kMatchRetryMs : kMatchIdleMs;
		}

		bool wasLost = matchGap.isLost();
		switch (matchGap.update(ok, ns, FindWarThunder)) {
		case WarThunderGapTracker::Change::Lost:
			feed.lost();
			events.push_back({"feed_lost",
					  lastAnswer ? "last answer " + FormatClock(lastAnswer) : "no answer yet"});
			blog(LOG_INFO, "[tab-out log] War Thunder is running but not sharing match events (%s)",
			     events.back().text.c_str());
			break;
		case WarThunderGapTracker::Change::Warn:
			blog(LOG_WARNING, "[tab-out log] still no match events from War Thunder, telling the user");
			if (onMatchFeedLost)
				onMatchFeedLost();
			break;
		case WarThunderGapTracker::Change::Back:
			events.insert(events.begin(), WarThunderFeed::Event{"feed_back", {}});
			blog(LOG_INFO, "[tab-out log] War Thunder is sharing match events again");
			break;
		case WarThunderGapTracker::Change::Closed:
			feed.closed(events);
			if (wasLost)
				events.push_back({"game_closed", {}});
			break;
		case WarThunderGapTracker::Change::None:
			break;
		}
		if (ok)
			lastAnswer = ns;
		if (events.empty())
			continue;

		OBSOutputAutoRelease output = obs_weak_output_get_output(weakOutput);
		bool paused = output && obs_output_paused(output);
		for (WarThunderFeed::Event &event : events)
			queue({nullptr, 0, nullptr, ns, paused, Kind::Match, Clean(std::move(event.text)),
			       std::move(event.type), event.matchSeconds});
	}
	curl_easy_cleanup(curl);
}

void RecordingFocusLog::work(std::string videoPath)
{
	os_set_thread_name("tab-out log writer");

	std::unique_lock<std::mutex> lock(mutex);
	for (;;) {
		wake.wait(lock, [this] { return quit || !changes.empty() || (timeline && timeline->hasOutput()); });

		while (!changes.empty()) {
			WindowChange change = std::move(changes.front());
			changes.pop_front();

			if (change.kind != Kind::Window) {
				if (!timeline)
					continue;
				if (change.kind == Kind::ReplayRequested)
					timeline->replayRequested(change.ns);
				else if (change.kind == Kind::ReplayFinished)
					timeline->replayFinished(change.text);
				else
					timeline->matchEvent(change.ns, std::move(change.matchType),
							     std::move(change.text), change.matchSeconds,
							     change.paused);
				continue;
			}

			lock.unlock();
			FocusTarget target = describe(change);
			lock.lock();

			if (timeline)
				timeline->focusChanged(change.ns, std::move(target), change.paused);
			else
				timeline = std::make_unique<FocusTimeline>(videoPath, std::move(target), FormatClock);
		}

		bool last = quit;
		if (last && timeline)
			timeline->finish();

		std::vector<FocusTimeline::Output> outputs;
		if (timeline)
			outputs = timeline->takeOutput();

		lock.unlock();
		writeFiles(outputs);
		if (last)
			return;
		lock.lock();
	}
}

void RecordingFocusLog::PacketCallback(obs_output_t *, struct encoder_packet *pkt, struct encoder_packet_time *pktTime,
				       void *param)
{
	if (pkt->type != OBS_ENCODER_VIDEO || pkt->track_idx != 0)
		return;

	auto *self = static_cast<RecordingFocusLog *>(param);
	FocusPacket packet = {pkt->pts, pkt->dts, pkt->timebase_num, pkt->timebase_den, pktTime ? pktTime->cts : 0,
			      pkt->keyframe};

	/* Runs on the encoder's thread: only bookkeeping here, the worker
	 * writes the file. */
	bool write = false;
	{
		std::lock_guard<std::mutex> lock(self->mutex);
		if (self->timeline) {
			self->timeline->videoPacket(packet);
			write = self->timeline->hasOutput();
		}
	}
	if (write)
		self->wake.notify_one();
}

void RecordingFocusLog::FileChanged(void *param, calldata_t *params)
{
	auto *self = static_cast<RecordingFocusLog *>(param);
	const char *next = calldata_string(params, "next_file");
	if (!next || !*next)
		return;
	{
		std::lock_guard<std::mutex> lock(self->mutex);
		if (self->timeline)
			self->timeline->fileChanged(next);
	}
	self->wake.notify_one();
}

void RecordingFocusLog::start(obs_output_t *output)
{
	stop();
	if (!output)
		return;

	OBSDataAutoRelease settings = obs_output_get_settings(output);
	std::string videoPath = obs_data_get_string(settings, "path");
	if (videoPath.empty())
		return;

	weakOutput = obs_output_get_weak_output(output);

	HANDLE ready = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!ready || !stopEvent) {
		if (ready)
			CloseHandle(ready);
		if (stopEvent)
			CloseHandle((HANDLE)stopEvent);
		stopEvent = nullptr;
		return;
	}
	quit = false;
	watcher = std::thread(&RecordingFocusLog::watch, this, (void *)ready);
	WaitForSingleObject(ready, INFINITE);
	CloseHandle(ready);
	worker = std::thread(&RecordingFocusLog::work, this, videoPath);
	matchWatcher = std::thread(&RecordingFocusLog::watchMatches, this);

	fileChangedSignal.Connect(obs_output_get_signal_handler(output), "file_changed", FileChanged, this);
	obs_output_add_packet_callback(output, PacketCallback, this);

	blog(LOG_INFO, "[tab-out log] writing '%s'", LogPathForVideo(videoPath).c_str());
}

void RecordingFocusLog::stop()
{
	if (!watcher.joinable())
		return;

	OBSOutputAutoRelease output = obs_weak_output_get_output(weakOutput);
	if (output)
		obs_output_remove_packet_callback(output, PacketCallback, this);
	fileChangedSignal.Disconnect();

	SetEvent((HANDLE)stopEvent);
	watcher.join();
	matchWatcher.join();
	CloseHandle((HANDLE)stopEvent);
	stopEvent = nullptr;
	{
		std::lock_guard<std::mutex> lock(mutex);
		quit = true;
	}
	wake.notify_one();
	worker.join();

	timeline.reset();
	changes.clear();
	weakOutput = nullptr;
}

#endif
