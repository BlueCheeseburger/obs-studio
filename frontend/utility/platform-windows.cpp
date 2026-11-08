/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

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

#include "platform.hpp"

#include <OBSApp.hpp>

#include <util/windows/ComPtr.hpp>
#include <util/windows/WinHandle.hpp>
#include <util/windows/win-version.h>

#include <QPainter>
#include <QPixmap>

#include <Dwmapi.h>
#include <audiopolicy.h>
#include <mmdeviceapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <sstream>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <comdef.h>
#include <taskschd.h>
#pragma comment(lib, "taskschd.lib")

using namespace std;

extern bool portable_mode;
extern int GetConfigPath(char *path, size_t size, const char *name);

static inline bool check_path(const char *data, const char *path, string &output)
{
	ostringstream str;
	str << path << data;
	output = str.str();

	blog(LOG_DEBUG, "Attempted path: %s", output.c_str());

	return os_file_exists(output.c_str());
}

bool GetDataFilePath(const char *data, string &output)
{
	if (check_path(data, "data/obs-studio/", output)) {
		return true;
	}

	return check_path(data, OBS_DATA_PATH "/obs-studio/", output);
}

string GetDefaultVideoSavePath()
{
	wchar_t path_utf16[MAX_PATH];
	char path_utf8[MAX_PATH] = {};

	SHGetFolderPathW(NULL, CSIDL_MYVIDEO, NULL, SHGFP_TYPE_CURRENT, path_utf16);

	os_wcs_to_utf8(path_utf16, wcslen(path_utf16), path_utf8, MAX_PATH);
	return string(path_utf8);
}

static vector<string> GetUserPreferredLocales()
{
	vector<string> result;

	ULONG num, length = 0;
	if (!GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &num, nullptr, &length)) {
		return result;
	}

	vector<wchar_t> buffer(length);
	if (!GetUserPreferredUILanguages(MUI_LANGUAGE_NAME, &num, &buffer.front(), &length)) {
		return result;
	}

	result.reserve(num);
	auto start = begin(buffer);
	auto end_ = end(buffer);
	decltype(start) separator;
	while ((separator = find(start, end_, 0)) != end_) {
		if (result.size() == num) {
			break;
		}

		char conv[MAX_PATH] = {};
		os_wcs_to_utf8(&*start, separator - start, conv, MAX_PATH);

		result.emplace_back(conv);

		start = separator + 1;
	}

	return result;
}

vector<string> GetPreferredLocales()
{
	vector<string> windows_locales = GetUserPreferredLocales();
	auto obs_locales = GetLocaleNames();
	auto windows_to_obs = [&obs_locales](string windows) {
		string lang_match;

		for (auto &locale_pair : obs_locales) {
			auto &locale = locale_pair.first;
			if (locale == windows.substr(0, locale.size())) {
				return locale;
			}

			if (lang_match.size()) {
				continue;
			}

			if (locale.substr(0, 2) == windows.substr(0, 2)) {
				lang_match = locale;
			}
		}

		return lang_match;
	};

	vector<string> result;
	result.reserve(obs_locales.size());

	for (const string &locale : windows_locales) {
		string match = windows_to_obs(locale);
		if (!match.size()) {
			continue;
		}

		if (find(begin(result), end(result), match) != end(result)) {
			continue;
		}

		result.emplace_back(match);
	}

	return result;
}

uint32_t GetWindowsVersion()
{
	static uint32_t ver = 0;

	if (ver == 0) {
		struct win_version_info ver_info;

		get_win_ver(&ver_info);
		ver = (ver_info.major << 8) | ver_info.minor;
	}

	return ver;
}

uint32_t GetWindowsBuild()
{
	static uint32_t build = 0;

	if (build == 0) {
		struct win_version_info ver_info;

		get_win_ver(&ver_info);
		build = ver_info.build;
	}

	return build;
}

bool IsAlwaysOnTop(QWidget *window)
{
	DWORD exStyle = GetWindowLong((HWND)window->winId(), GWL_EXSTYLE);
	return (exStyle & WS_EX_TOPMOST) != 0;
}

void SetAlwaysOnTop(QWidget *window, bool enable)
{
	HWND hwnd = (HWND)window->winId();
	SetWindowPos(hwnd, enable ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0,
		     SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
}

void SetProcessPriority(const char *priority)
{
	if (!priority) {
		return;
	}

	if (strcmp(priority, "High") == 0) {
		SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
	} else if (strcmp(priority, "AboveNormal") == 0) {
		SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
	} else if (strcmp(priority, "Normal") == 0) {
		SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
	} else if (strcmp(priority, "BelowNormal") == 0) {
		SetPriorityClass(GetCurrentProcess(), BELOW_NORMAL_PRIORITY_CLASS);
	} else if (strcmp(priority, "Idle") == 0) {
		SetPriorityClass(GetCurrentProcess(), IDLE_PRIORITY_CLASS);
	}
}

void SetWin32DropStyle(QWidget *window)
{
	HWND hwnd = (HWND)window->winId();
	LONG_PTR ex_style = GetWindowLongPtr(hwnd, GWL_EXSTYLE);
	ex_style |= WS_EX_ACCEPTFILES;
	SetWindowLongPtr(hwnd, GWL_EXSTYLE, ex_style);
}

bool SetDisplayAffinitySupported(void)
{
	static bool checked = false;
	static bool supported;

	/* this has to be version gated as setting WDA_EXCLUDEFROMCAPTURE on
	   older Windows builds behaves like WDA_MONITOR (black box) */

	if (!checked) {
		if (GetWindowsVersion() > 0x0A00 || GetWindowsVersion() == 0x0A00 && GetWindowsBuild() >= 19041) {
			supported = true;
		} else {
			supported = false;
		}

		checked = true;
	}

	return supported;
}

bool DisableAudioDucking(bool disable)
{
	ComPtr<IMMDeviceEnumerator> devEmum;
	ComPtr<IMMDevice> device;
	ComPtr<IAudioSessionManager2> sessionManager2;
	ComPtr<IAudioSessionControl> sessionControl;
	ComPtr<IAudioSessionControl2> sessionControl2;

	HRESULT result = CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
					  __uuidof(IMMDeviceEnumerator), (void **)&devEmum);
	if (FAILED(result)) {
		return false;
	}

	result = devEmum->GetDefaultAudioEndpoint(eRender, eConsole, &device);
	if (FAILED(result)) {
		return false;
	}

	result = device->Activate(__uuidof(IAudioSessionManager2), CLSCTX_INPROC_SERVER, nullptr,
				  (void **)&sessionManager2);
	if (FAILED(result)) {
		return false;
	}

	result = sessionManager2->GetAudioSessionControl(nullptr, 0, &sessionControl);
	if (FAILED(result)) {
		return false;
	}

	result = sessionControl->QueryInterface(&sessionControl2);
	if (FAILED(result)) {
		return false;
	}

	result = sessionControl2->SetDuckingPreference(disable);
	return SUCCEEDED(result);
}

struct RunOnceMutexData {
	WinHandle handle;

	inline RunOnceMutexData(HANDLE h) : handle(h) {}
};

RunOnceMutex::RunOnceMutex(RunOnceMutex &&rom)
{
	delete data;
	data = rom.data;
	rom.data = nullptr;
}

RunOnceMutex::~RunOnceMutex()
{
	delete data;
}

RunOnceMutex &RunOnceMutex::operator=(RunOnceMutex &&rom)
{
	delete data;
	data = rom.data;
	rom.data = nullptr;
	return *this;
}

RunOnceMutex CheckIfAlreadyRunning(bool &already_running)
{
	string name;

	if (!portable_mode) {
		name = "OBSStudioCore";
	} else {
		char path[500];
		char absPath[512];
		*path = 0;
		*absPath = 0;
		GetAppConfigPath(path, sizeof(path), "");
		os_get_abs_path(path, absPath, sizeof(absPath));
		name = "OBSStudioPortable";
		name += absPath;
	}

	BPtr<wchar_t> wname;
	os_utf8_to_wcs_ptr(name.c_str(), name.size(), &wname);

	if (wname) {
		wchar_t *temp = wname;
		while (*temp) {
			if (!iswalnum(*temp)) {
				*temp = L'_';
			}
			temp++;
		}
	}

	/* Create-and-check in one call so two instances launched at the same
	 * instant can't both pass an open-then-create race. */
	HANDLE h = CreateMutexW(nullptr, false, wname.Get());
	already_running = h && GetLastError() == ERROR_ALREADY_EXISTS;

	RunOnceMutex rom(h ? new RunOnceMutexData(h) : nullptr);
	return rom;
}

/* Same naming scheme as the run-once mutex above (name kept stable per
 * install/portable-path so unrelated OBS installs on the same machine don't
 * cross-signal each other). */
static BPtr<wchar_t> GetTrayAlertEventName()
{
	string name;

	if (!portable_mode) {
		name = "OBSStudioCoreClearTrayAlert";
	} else {
		char path[500];
		char absPath[512];
		*path = 0;
		*absPath = 0;
		GetAppConfigPath(path, sizeof(path), "");
		os_get_abs_path(path, absPath, sizeof(absPath));
		name = "OBSStudioPortableClearTrayAlert";
		name += absPath;
	}

	BPtr<wchar_t> wname;
	os_utf8_to_wcs_ptr(name.c_str(), name.size(), &wname);

	if (wname) {
		wchar_t *temp = wname;
		while (*temp) {
			if (!iswalnum(*temp))
				*temp = L'_';
			temp++;
		}
	}

	return wname;
}

void SignalClearTrayAlert()
{
	BPtr<wchar_t> wname = GetTrayAlertEventName();
	if (!wname)
		return;

	WinHandle h = OpenEventW(EVENT_MODIFY_STATE, false, wname.Get());
	if (h)
		SetEvent(h);
}

bool CheckAndClearTrayAlertSignal()
{
	/* Auto-reset event: WaitForSingleObject consumes the signal, so a poll
	 * returning true fires exactly once per SignalClearTrayAlert() call. */
	static WinHandle event;
	if (!event.Valid()) {
		BPtr<wchar_t> wname = GetTrayAlertEventName();
		if (!wname)
			return false;
		event = CreateEventW(nullptr, false, false, wname.Get());
		if (!event)
			return false;
	}

	return WaitForSingleObject(event, 0) == WAIT_OBJECT_0;
}

struct MonitorData {
	const wchar_t *id;
	MONITORINFOEX info;
	bool found;
};

static BOOL CALLBACK GetMonitorCallback(HMONITOR monitor, HDC, LPRECT, LPARAM param)
{
	MonitorData *data = (MonitorData *)param;

	if (GetMonitorInfoW(monitor, &data->info)) {
		if (wcscmp(data->info.szDevice, data->id) == 0) {
			data->found = true;
			return false;
		}
	}

	return true;
}

/* Based on https://www.winehq.org/pipermail/wine-devel/2008-September/069387.html */
typedef const char *(CDECL *WINEGETVERSION)(void);
bool IsRunningOnWine()
{
	WINEGETVERSION func;
	HMODULE nt;

	nt = GetModuleHandleW(L"ntdll");
	if (!nt) {
		return false;
	}

	func = (WINEGETVERSION)GetProcAddress(nt, "wine_get_version");
	if (func) {
		blog(LOG_WARNING, "Running on Wine version \"%s\"", func());
		return true;
	}

	return false;
}

HWND hwnd;
void TaskbarOverlayInit()
{
	hwnd = (HWND)App()->GetMainWindow()->winId();
}

void TaskbarOverlaySetStatus(TaskbarOverlayStatus status)
{
	ITaskbarList4 *taskbarIcon;
	auto hr = CoCreateInstance(CLSID_TaskbarList, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&taskbarIcon));

	/* On failure CoCreateInstance sets the out pointer to NULL; there is
	 * nothing to release. */
	if (FAILED(hr))
		return;

	hr = taskbarIcon->HrInit();

	if (FAILED(hr)) {
		taskbarIcon->Release();
		return;
	}

	QIcon qicon;
	switch (status) {
	case TaskbarOverlayStatusActive:
		qicon = QIcon::fromTheme("obs-active", QIcon(":/res/images/active.png"));
		break;
	case TaskbarOverlayStatusPaused:
		qicon = QIcon::fromTheme("obs-paused", QIcon(":/res/images/paused.png"));
		break;
	case TaskbarOverlayStatusInactive:
		taskbarIcon->SetOverlayIcon(hwnd, nullptr, nullptr);
		taskbarIcon->Release();
		return;
	}

	HICON hicon = nullptr;
	if (!qicon.isNull()) {
		Q_GUI_EXPORT HICON qt_pixmapToWinHICON(const QPixmap &p);
		hicon = qt_pixmapToWinHICON(qicon.pixmap(GetSystemMetrics(SM_CXSMICON)));
		if (!hicon) {
			taskbarIcon->Release();
			return;
		}
	}

	taskbarIcon->SetOverlayIcon(hwnd, hicon, nullptr);
	DestroyIcon(hicon);
	taskbarIcon->Release();
}

/* ------------------------------------------------------------------------- */
/* Taskbar thumbnail toolbar (record/pause buttons on the taskbar preview)   */

unsigned int GetTaskbarButtonCreatedMsg()
{
	static const UINT msg = RegisterWindowMessageW(L"TaskbarButtonCreated");
	return msg;
}

/* The shipped record/pause SVGs are solid black, which is invisible on the
 * taskbar, so the glyphs are drawn here with explicit, theme-independent
 * colors. Icons are built once and cached for the lifetime of the process. */
static HICON MakeThumbIcon(void (*draw)(QPainter &, int))
{
	int sz = GetSystemMetrics(SM_CXSMICON);
	if (sz <= 0)
		sz = 16;

	QPixmap pm(sz, sz);
	pm.fill(Qt::transparent);

	QPainter p(&pm);
	p.setRenderHint(QPainter::Antialiasing, true);
	p.setPen(Qt::NoPen);
	draw(p, sz);
	p.end();

	Q_GUI_EXPORT HICON qt_pixmapToWinHICON(const QPixmap &p);
	return qt_pixmapToWinHICON(pm);
}

static void DrawRecordGlyph(QPainter &p, int sz)
{
	qreal inset = sz * 0.18;
	p.setBrush(QColor(0xE0, 0x3A, 0x3A));
	p.drawEllipse(QRectF(inset, inset, sz - inset * 2, sz - inset * 2));
}

static void DrawStopGlyph(QPainter &p, int sz)
{
	qreal inset = sz * 0.22;
	p.setBrush(QColor(0xF0, 0xF0, 0xF0));
	p.drawRoundedRect(QRectF(inset, inset, sz - inset * 2, sz - inset * 2), sz * 0.1, sz * 0.1);
}

static void DrawSaveReplayGlyph(QPainter &p, int sz)
{
	/* download arrow over a tray line */
	QPen pen(QColor(0xF0, 0xF0, 0xF0), qMax(1.5, sz * 0.12), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
	p.setPen(pen);
	p.setBrush(Qt::NoBrush);
	qreal cx = sz / 2.0;
	p.drawLine(QPointF(cx, sz * 0.15), QPointF(cx, sz * 0.62));
	p.drawPolyline(QPolygonF({QPointF(sz * 0.28, sz * 0.42), QPointF(cx, sz * 0.66), QPointF(sz * 0.72, sz * 0.42)}));
	p.drawLine(QPointF(sz * 0.18, sz * 0.84), QPointF(sz * 0.82, sz * 0.84));
	p.setPen(Qt::NoPen);
}

static void DrawOpenLastGlyph(QPainter &p, int sz)
{
	/* "open externally": an open box with an arrow leaving its top-right */
	QPen pen(QColor(0xF0, 0xF0, 0xF0), qMax(1.5, sz * 0.11), Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin);
	p.setPen(pen);
	p.setBrush(Qt::NoBrush);
	p.drawPolyline(QPolygonF({QPointF(sz * 0.46, sz * 0.2), QPointF(sz * 0.18, sz * 0.2),
				  QPointF(sz * 0.18, sz * 0.82), QPointF(sz * 0.8, sz * 0.82),
				  QPointF(sz * 0.8, sz * 0.54)}));
	p.drawLine(QPointF(sz * 0.44, sz * 0.56), QPointF(sz * 0.84, sz * 0.16));
	p.drawPolyline(QPolygonF({QPointF(sz * 0.58, sz * 0.16), QPointF(sz * 0.84, sz * 0.16),
				  QPointF(sz * 0.84, sz * 0.42)}));
	p.setPen(Qt::NoPen);
}

static void SetThumbTip(THUMBBUTTON &btn, const QString &text)
{
	btn.dwMask = (THUMBBUTTONMASK)(btn.dwMask | THB_TOOLTIP);
	int len = text.left((int)ARRAYSIZE(btn.szTip) - 1).toWCharArray(btn.szTip);
	btn.szTip[len] = L'\0';
}

static ComPtr<ITaskbarList3> thumbBarList;
static bool thumbButtonsAdded = false;

void TaskbarButtonsSetState(bool recording, int elapsedSeconds, bool replayActive)
{
	if (!hwnd)
		return;

	static HICON iconRecord = MakeThumbIcon(DrawRecordGlyph);
	static HICON iconStop = MakeThumbIcon(DrawStopGlyph);
	static HICON iconSaveReplay = MakeThumbIcon(DrawSaveReplayGlyph);
	static HICON iconOpenLast = MakeThumbIcon(DrawOpenLastGlyph);

	if (!thumbBarList) {
		auto hr = CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
					   IID_PPV_ARGS(&thumbBarList));
		if (FAILED(hr)) {
			thumbBarList = nullptr;
			return;
		}

		hr = thumbBarList->HrInit();
		if (FAILED(hr)) {
			thumbBarList = nullptr;
			return;
		}
	}

	THUMBBUTTON buttons[4] = {};

	/* Start Recording: enabled only while not recording. */
	buttons[0].dwMask = (THUMBBUTTONMASK)(THB_ICON | THB_FLAGS);
	buttons[0].iId = TaskbarThumbRecord;
	buttons[0].hIcon = iconRecord;
	buttons[0].dwFlags = recording ? THBF_DISABLED : THBF_ENABLED;
	SetThumbTip(buttons[0], QTStr("Basic.Main.StartRecording"));

	/* Stop Recording: enabled only while recording; tooltip shows the
	 * elapsed recording time. */
	QString stopTip = QTStr("Basic.Main.StopRecording");
	if (recording && elapsedSeconds >= 0) {
		stopTip += QStringLiteral(" — %1:%2:%3")
				   .arg(elapsedSeconds / 3600, 2, 10, QChar('0'))
				   .arg((elapsedSeconds / 60) % 60, 2, 10, QChar('0'))
				   .arg(elapsedSeconds % 60, 2, 10, QChar('0'));
	}

	buttons[1].dwMask = (THUMBBUTTONMASK)(THB_ICON | THB_FLAGS);
	buttons[1].iId = TaskbarThumbStop;
	buttons[1].hIcon = iconStop;
	buttons[1].dwFlags = recording ? THBF_ENABLED : THBF_DISABLED;
	SetThumbTip(buttons[1], stopTip);

	/* Save Replay: enabled only while the replay buffer is running. */
	buttons[2].dwMask = (THUMBBUTTONMASK)(THB_ICON | THB_FLAGS);
	buttons[2].iId = TaskbarThumbSaveReplay;
	buttons[2].hIcon = iconSaveReplay;
	buttons[2].dwFlags = replayActive ? THBF_ENABLED : THBF_DISABLED;
	SetThumbTip(buttons[2], QTStr("Basic.Main.SaveReplay"));

	/* Open the most recently saved recording or replay. */
	buttons[3].dwMask = (THUMBBUTTONMASK)(THB_ICON | THB_FLAGS);
	buttons[3].iId = TaskbarThumbOpenLast;
	buttons[3].hIcon = iconOpenLast;
	buttons[3].dwFlags = THBF_ENABLED;
	SetThumbTip(buttons[3], QStringLiteral("Open last saved video"));

	if (!thumbButtonsAdded) {
		/* ThumbBarAddButtons only succeeds once the taskbar button has
		 * been created; until then it fails and we retry on the next
		 * state change or TaskbarButtonCreated message. */
		if (SUCCEEDED(thumbBarList->ThumbBarAddButtons(hwnd, ARRAYSIZE(buttons), buttons)))
			thumbButtonsAdded = true;
	} else {
		thumbBarList->ThumbBarUpdateButtons(hwnd, ARRAYSIZE(buttons), buttons);
	}
}

/* ------------------------------------------------------------------------- */
/* "Launch OBS at login (elevated)" via a Windows Scheduled Task              */

static const wchar_t *kLaunchTaskName = L"OBS Studio Elevated Auto-Launch";

static std::wstring GetCurrentUserSam()
{
	wchar_t domain[256] = {};
	wchar_t user[256] = {};
	DWORD dlen = GetEnvironmentVariableW(L"USERDOMAIN", domain, _countof(domain));
	DWORD ulen = GetEnvironmentVariableW(L"USERNAME", user, _countof(user));

	if (dlen && ulen)
		return std::wstring(domain) + L"\\" + user;
	if (ulen)
		return std::wstring(user);
	return std::wstring();
}

static std::string HrToMessage(const char *what, HRESULT hr)
{
	std::ostringstream ss;
	ss << what << " (0x" << std::hex << (unsigned)hr << ")";
	return ss.str();
}

static bool ConnectTaskFolder(ComPtr<ITaskService> &service, ComPtr<ITaskFolder> &folder)
{
	HRESULT hr = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&service));
	if (FAILED(hr))
		return false;

	hr = service->Connect(_variant_t(), _variant_t(), _variant_t(), _variant_t());
	if (FAILED(hr))
		return false;

	hr = service->GetFolder(_bstr_t(L"\\"), &folder);
	return SUCCEEDED(hr);
}

bool IsLaunchAtLoginEnabled()
{
	ComPtr<ITaskService> service;
	ComPtr<ITaskFolder> folder;
	if (!ConnectTaskFolder(service, folder))
		return false;

	ComPtr<IRegisteredTask> task;
	HRESULT hr = folder->GetTask(_bstr_t(kLaunchTaskName), &task);
	if (FAILED(hr) || !task)
		return false;

	VARIANT_BOOL enabled = VARIANT_FALSE;
	task->get_Enabled(&enabled);
	return enabled != VARIANT_FALSE;
}

bool SetLaunchAtLogin(bool enable, std::string &error)
{
	ComPtr<ITaskService> service;
	ComPtr<ITaskFolder> folder;
	if (!ConnectTaskFolder(service, folder)) {
		error = "Could not connect to the Task Scheduler service.";
		return false;
	}

	if (!enable) {
		HRESULT hr = folder->DeleteTask(_bstr_t(kLaunchTaskName), 0);
		if (FAILED(hr) && hr != HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)) {
			error = HrToMessage("Failed to remove the scheduled task", hr);
			return false;
		}
		return true;
	}

	ComPtr<ITaskDefinition> task;
	HRESULT hr = service->NewTask(0, &task);
	if (FAILED(hr)) {
		error = HrToMessage("NewTask failed", hr);
		return false;
	}

	const std::wstring user = GetCurrentUserSam();

	ComPtr<IRegistrationInfo> reg;
	if (SUCCEEDED(task->get_RegistrationInfo(&reg)) && reg) {
		reg->put_Description(_bstr_t(L"Launches OBS Studio with elevated privileges at logon."));
		reg->put_Author(_bstr_t(L"OBS Studio"));
	}

	ComPtr<IPrincipal> principal;
	if (SUCCEEDED(task->get_Principal(&principal)) && principal) {
		principal->put_Id(_bstr_t(L"Principal"));
		principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);
		principal->put_RunLevel(TASK_RUNLEVEL_HIGHEST);
		if (!user.empty())
			principal->put_UserId(_bstr_t(user.c_str()));
	}

	ComPtr<ITaskSettings> settings;
	if (SUCCEEDED(task->get_Settings(&settings)) && settings) {
		settings->put_StartWhenAvailable(VARIANT_FALSE);
		settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
		settings->put_StopIfGoingOnBatteries(VARIANT_FALSE);
		settings->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW);
		settings->put_ExecutionTimeLimit(_bstr_t(L"PT0S"));
		settings->put_Enabled(VARIANT_TRUE);
	}

	/* Logon trigger with a short delay so the shell is ready first. */
	ComPtr<ITriggerCollection> triggers;
	if (SUCCEEDED(task->get_Triggers(&triggers)) && triggers) {
		ComPtr<ITrigger> trigger;
		if (SUCCEEDED(triggers->Create(TASK_TRIGGER_LOGON, &trigger)) && trigger) {
			ComQIPtr<ILogonTrigger> logon(trigger.Get());
			if (logon) {
				logon->put_Id(_bstr_t(L"LogonTrigger"));
				logon->put_Delay(_bstr_t(L"PT8S"));
				if (!user.empty())
					logon->put_UserId(_bstr_t(user.c_str()));
			}
		}
	}

	/* Exec action: this executable, started in its own directory. */
	wchar_t exePath[MAX_PATH] = {};
	GetModuleFileNameW(nullptr, exePath, _countof(exePath));
	std::wstring workDir(exePath);
	size_t slash = workDir.find_last_of(L"\\/");
	workDir = (slash != std::wstring::npos) ? workDir.substr(0, slash) : std::wstring();

	ComPtr<IActionCollection> actions;
	if (SUCCEEDED(task->get_Actions(&actions)) && actions) {
		ComPtr<IAction> action;
		if (SUCCEEDED(actions->Create(TASK_ACTION_EXEC, &action)) && action) {
			ComQIPtr<IExecAction> exec(action.Get());
			if (exec) {
				exec->put_Path(_bstr_t(exePath));
				if (!workDir.empty())
					exec->put_WorkingDirectory(_bstr_t(workDir.c_str()));
			}
		}
	}

	ComPtr<IRegisteredTask> registered;
	hr = folder->RegisterTaskDefinition(_bstr_t(kLaunchTaskName), task.Get(), TASK_CREATE_OR_UPDATE, _variant_t(),
					    _variant_t(), TASK_LOGON_INTERACTIVE_TOKEN, _variant_t(), &registered);
	if (FAILED(hr)) {
		if (hr == E_ACCESSDENIED)
			error = "Access denied — OBS must be running as administrator to register the "
				"startup task.";
		else
			error = HrToMessage("Failed to register the scheduled task", hr);
		return false;
	}

	return true;
}

bool HighContrastEnabled()
{
	HIGHCONTRAST hc = {};
	hc.cbSize = sizeof(HIGHCONTRAST);

	if (SystemParametersInfo(SPI_GETHIGHCONTRAST, hc.cbSize, &hc, 0)) {
		return hc.dwFlags & HCF_HIGHCONTRASTON;
	}

	return false;
}
