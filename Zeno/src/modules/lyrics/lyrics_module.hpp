#pragma once

#include "media/audio_spectrum.h"
#include "media/playback_controller.h"
#include "media/smtc_monitor.h"
#include "settings/app_settings.h"
#include "ui/manual_search_dialog.h"
#include "ui/settings_dialog.h"
#include "ui/taskbar_host.h"

#include <windows.h>
#include <atomic>
#include <filesystem>
#include <functional>
#include <string>

namespace zeno::modules
{
	class LyricsModule
	{
	public:
		static constexpr UINT kMsgSmtcChanged = WM_APP + 201;

		enum MenuCmd : UINT
		{
			kCmdToggleEnabled = 41001,
			kCmdManualSearch  = 41002,
			kCmdSettings      = 41003,
			kCmdExit          = 41005,
		};

		struct AutoStartCallbacks
		{
			std::function<bool()> isSupported;
			std::function<bool()> isEnabled;
			std::function<void(bool)> setEnabled;
		};

		LyricsModule();
		~LyricsModule();

		LyricsModule(const LyricsModule&) = delete;
		LyricsModule& operator=(const LyricsModule&) = delete;

		bool Initialize(
			HINSTANCE hInst,
			HWND hostHwnd,
			std::function<void()> onExitRequested,
			AutoStartCallbacks autoStartCallbacks);
		void Shutdown();

		bool HandleHostMessage(UINT msg, WPARAM wp, LPARAM lp, LRESULT& outResult);
		bool HandleDialogMessage(MSG* msg);

		void OnTaskbarCreated();
		void OnThemeChanged();
		void OnDisplaySuspendedChanged(bool suspended);
		void ForceReposition();
		void SyncAutoStartUi();

		void AppendContextMenuItems(HMENU menu) const;
		bool HandleExternalMenuCommand(UINT cmdId);
		void ShowLocalContextMenu(POINT screenPt);

	private:
		void LoadSettings();
		void SaveSettings();
		void SyncKugouPlugin();
		void SyncSpectrum(const SmtcSnapshot& snap);
		void PublishFullFrame(const SmtcSnapshot& snap);
		void OnSmtcChanged();
		void ApplyNewSettings(const AppSettings& next);
		void OpenSettings();
		void OpenManualSearch();

		HINSTANCE m_hInst{ nullptr };
		HWND m_hostHwnd{ nullptr };
		std::function<void()> m_onExitRequested;
		AutoStartCallbacks m_autoStart;

		std::filesystem::path m_configDir;
		std::filesystem::path m_settingsPath;
		AppSettings m_settings;

		SmtcMonitor m_monitor;
		PlaybackController m_playback;
		AudioSpectrum m_spectrum;
		TaskbarHost m_taskbarHost;
		SettingsDialog m_settingsDialog;
		ManualSearchDialog m_manualSearchDialog;

		std::atomic_bool m_smtcPending{ false };
		bool m_shuttingDown{ false };
		bool m_displaySuspended{ false };
		bool m_spectrumRunning{ false };
		SmtcPlayerType m_lastAudioPlayer{ SmtcPlayerType::Unknown };
		std::wstring m_lastAudioSource;
		SmtcSnapshot m_lastSnap;
	};
}
