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

#pragma once

#include <util/c99defs.h>

#include <string>
#include <vector>

class QWidget;

/* Gets the path of obs-studio specific data files (such as locale) */
bool GetDataFilePath(const char *data, std::string &path);

std::string GetDefaultVideoSavePath();

std::vector<std::string> GetPreferredLocales();

bool IsAlwaysOnTop(QWidget *window);
void SetAlwaysOnTop(QWidget *window, bool enable);

bool SetDisplayAffinitySupported(void);

bool HighContrastEnabled();

enum TaskbarOverlayStatus {
	TaskbarOverlayStatusInactive,
	TaskbarOverlayStatusActive,
	TaskbarOverlayStatusPaused,
};
void TaskbarOverlayInit();
void TaskbarOverlaySetStatus(TaskbarOverlayStatus status);

#ifdef _WIN32
/* Windows taskbar thumbnail toolbar shown on the taskbar live-preview popup,
 * like media players: Start/Stop recording, Save Replay, and Open the last
 * saved video. */
enum TaskbarThumbButton {
	TaskbarThumbRecord = 0xF101,
	TaskbarThumbStop = 0xF102,
	TaskbarThumbSaveReplay = 0xF103,
	TaskbarThumbOpenLast = 0xF104,
};

/* Registered "TaskbarButtonCreated" message; the native event filter listens
 * for it to (re)add the thumb buttons once the taskbar button exists. */
unsigned int GetTaskbarButtonCreatedMsg();

/* Adds (first call after the taskbar button exists) or updates the thumb
 * buttons to reflect the current recording state. While recording, pass the
 * elapsed recording time (in seconds) to show it in the Stop button tooltip;
 * pass a negative value to omit it. */
void TaskbarButtonsSetState(bool recording, int elapsedSeconds = -1, bool replayActive = false);

/* "Launch OBS at login (elevated)" via a Windows Scheduled Task — the only
 * mechanism that can auto-start an elevated app at logon without a UAC prompt.
 * Registering the task requires OBS to currently be running elevated. */
bool IsLaunchAtLoginEnabled();
bool SetLaunchAtLogin(bool enable, std::string &error);

/* Cross-process signal used when a duplicate launch attempt auto-cancels
 * itself (see the "OBS is already running" prompt in obs-main.cpp): tells
 * the already-running instance to stop any flashing tray-icon health alert,
 * since an unattended duplicate-launch attempt usually means the user isn't
 * looking at this machine right now and a flashing tray icon left going
 * indefinitely isn't useful. */
void SignalClearTrayAlert();
bool CheckAndClearTrayAlertSignal();
#endif

#ifdef _WIN32
class RunOnceMutex;
RunOnceMutex
#else
void
#endif
CheckIfAlreadyRunning(bool &already_running);

#ifdef _WIN32
uint32_t GetWindowsVersion();
uint32_t GetWindowsBuild();
void SetProcessPriority(const char *priority);
void SetWin32DropStyle(QWidget *window);
bool DisableAudioDucking(bool disable);

struct RunOnceMutexData;

class RunOnceMutex {
	RunOnceMutexData *data = nullptr;

public:
	RunOnceMutex(RunOnceMutexData *data_) : data(data_) {}
	RunOnceMutex(const RunOnceMutex &rom) = delete;
	RunOnceMutex(RunOnceMutex &&rom);
	~RunOnceMutex();

	RunOnceMutex &operator=(const RunOnceMutex &rom) = delete;
	RunOnceMutex &operator=(RunOnceMutex &&rom);
};

bool IsRunningOnWine();
#endif

#ifdef __APPLE__
typedef enum {
	kAudioDeviceAccess = 0,
	kVideoDeviceAccess = 1,
	kScreenCapture = 2,
	kInputMonitoring = 3
} MacPermissionType;

typedef enum {
	kPermissionNotDetermined = 0,
	kPermissionRestricted = 1,
	kPermissionDenied = 2,
	kPermissionAuthorized = 3,
} MacPermissionStatus;

void EnableOSXVSync(bool enable);
void EnableOSXDockIcon(bool enable);
bool isInBundle();
void InstallNSApplicationSubclass();
void InstallNSThreadLocks();
void disableColorSpaceConversion(QWidget *window);
void SetMacOSDarkMode(bool dark);

MacPermissionStatus CheckPermissionWithPrompt(MacPermissionType type, bool prompt_for_permission);
#define CheckPermission(x) CheckPermissionWithPrompt(x, false)
#define RequestPermission(x) CheckPermissionWithPrompt(x, true)
void OpenMacOSPrivacyPreferences(const char *tab);
#endif
