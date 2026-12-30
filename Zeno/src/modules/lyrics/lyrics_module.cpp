#include "lyrics_module.hpp"

#include "media/player_source.h"
#include "settings/settings_store.h"
#include "shared/app_paths.hpp"
#include "shared/taskbar_layout_coordinator.hpp"

#include <spdlog/spdlog.h>
#include <tlhelp32.h>

#include <memory>
#include <vector>

namespace zeno::modules
{
	namespace
	{
		std::wstring BundledKugouPluginPath()
		{
			const auto path = zeno::shared::AppPaths::GetExecutableDir() / L"plugins" / L"kugou-timeline.exe";
			std::error_code ec;
			return std::filesystem::exists(path, ec) ? path.wstring() : std::wstring{};
		}

		AudioSessionTarget AudioTargetForSnapshot(const SmtcSnapshot& snap)
		{
			if (const auto* info = player_source::find(snap.player))
			{
				AudioSessionTarget t;
				for (const wchar_t* proc : info->processNames)
					t.processNames.emplace_back(proc);
				return t;
			}
			AudioSessionTarget fallback;
			if (!snap.sourceAppUserModelId.empty())
				fallback.processNames.push_back(snap.sourceAppUserModelId);
			return fallback;
		}

		void ActivatePlayerWindow(SmtcPlayerType player)
		{
			const auto* info = player_source::find(player);
			if (!info || info->processNames.empty())
				return;

			std::vector<DWORD> pids;
			HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
			if (snap != INVALID_HANDLE_VALUE)
			{
				PROCESSENTRY32W pe{};
				pe.dwSize = sizeof(pe);
				if (Process32FirstW(snap, &pe))
				{
					do
					{
						for (const wchar_t* name : info->processNames)
						{
							if (_wcsicmp(pe.szExeFile, name) == 0)
							{
								pids.push_back(pe.th32ProcessID);
								break;
							}
						}
					} while (Process32NextW(snap, &pe));
				}
				CloseHandle(snap);
			}
			if (pids.empty())
				return;

			struct FindCtx
			{
				const std::vector<DWORD>* pids;
				HWND found = nullptr;
			} ctx{ &pids, nullptr };

			EnumWindows(
				[](HWND hwnd, LPARAM lp) -> BOOL {
					auto* c = reinterpret_cast<FindCtx*>(lp);
					if (!IsWindowVisible(hwnd) || GetWindow(hwnd, GW_OWNER) != nullptr)
						return TRUE;
					DWORD pid = 0;
					GetWindowThreadProcessId(hwnd, &pid);
					for (DWORD p : *c->pids)
					{
						if (p == pid)
						{
							RECT rc{};
							if (GetWindowRect(hwnd, &rc) && (rc.right - rc.left) > 200 &&
								(rc.bottom - rc.top) > 150)
							{
								c->found = hwnd;
								return FALSE;
							}
						}
					}
					return TRUE;
				},
				reinterpret_cast<LPARAM>(&ctx));

			if (ctx.found)
			{
				if (IsIconic(ctx.found))
					ShowWindow(ctx.found, SW_RESTORE);
				SetForegroundWindow(ctx.found);
			}
		}
	}

	LyricsModule::LyricsModule()
		: m_playback(
			[this] { return m_monitor.snapshot(); },
			[this](const SmtcSnapshot& snap, bool, bool) { PublishFullFrame(snap); })
	{
	}

	LyricsModule::~LyricsModule()
	{
		Shutdown();
	}

	bool LyricsModule::Initialize(
		HINSTANCE hInst,
		HWND hostHwnd,
		std::function<void()> onExitRequested,
		AutoStartCallbacks autoStartCallbacks)
	{
		m_hInst = hInst;
		m_hostHwnd = hostHwnd;
		m_onExitRequested = std::move(onExitRequested);
		m_autoStart = std::move(autoStartCallbacks);

		m_configDir = zeno::shared::AppPaths::GetLyricsDataDir();
		m_settingsPath = m_configDir / L"settings.json";
		LoadSettings();

		m_playback.setMessageWindow(m_hostHwnd);
		m_playback.lyricProvider().setManualOverrideDir((m_configDir / L"manual_lyrics").wstring());
		m_playback.coverProvider().setCacheDir((m_configDir / L"covers").wstring());

		if (!m_taskbarHost.create(m_hInst))
		{
			spdlog::warn(L"[Lyrics] Failed to create TaskbarHost");
			return false;
		}

		m_taskbarHost.setSpectrumReader([this] { return m_spectrum.bands(); });
		m_taskbarHost.setCoverClickCallback([this] {
			const SmtcSnapshot snap = m_monitor.snapshot();
			if (snap.sessionAlive)
				ActivatePlayerWindow(snap.player);
		});
		m_taskbarHost.setContextMenuCallback([this](POINT pt) { ShowLocalContextMenu(pt); });
		m_taskbarHost.setAnchorChangedCallback([this](TaskbarAnchorSpec anchor) {
			m_settings.taskbarAnchor = anchor;
			SaveSettings();
		});
		m_taskbarHost.applySettings(m_settings);

		// Instant collision avoidance when MonitorModule updates its taskbar RECT
		zeno::shared::TaskbarLayoutCoordinator::Instance().SetOnMonitorRectChanged([this]() {
			if (!m_shuttingDown)
				m_taskbarHost.onMonitorRectChanged();
		});

		m_monitor.setSelectionConfig(m_settings.toSmtcSelectionConfig());
		SyncKugouPlugin();
		m_monitor.start([this] {
			if (!m_smtcPending.exchange(true, std::memory_order_acq_rel) && m_hostHwnd)
			{
				if (!PostMessageW(m_hostHwnd, kMsgSmtcChanged, 0, 0))
					m_smtcPending.store(false, std::memory_order_release);
			}
		});

		spdlog::info(L"[Lyrics] Initialized (enabled={}, config={})",
			m_settings.enabled, m_settingsPath.wstring());
		return true;
	}

	void LyricsModule::Shutdown()
	{
		if (m_shuttingDown)
			return;
		m_shuttingDown = true;

		zeno::shared::TaskbarLayoutCoordinator::Instance().SetOnMonitorRectChanged(nullptr);
		m_spectrumRunning = false;
		m_spectrum.stop();
		m_monitor.stop();
		m_manualSearchDialog.close();
		m_settingsDialog.close();
		m_taskbarHost.destroy();
		m_hostHwnd = nullptr;
		spdlog::info(L"[Lyrics] Shutdown complete");
	}

	bool LyricsModule::HandleHostMessage(UINT msg, WPARAM wp, LPARAM lp, LRESULT& outResult)
	{
		switch (msg)
		{
		case kMsgSmtcChanged:
			OnSmtcChanged();
			outResult = 0;
			return true;

		case PlaybackController::kMsgLyricReady:
			m_playback.onLyricReady(std::unique_ptr<LyricPayload>(reinterpret_cast<LyricPayload*>(lp)));
			outResult = 0;
			return true;

		case PlaybackController::kMsgCoverReady:
			m_playback.onCoverReady(std::unique_ptr<CoverPayload>(reinterpret_cast<CoverPayload*>(lp)));
			outResult = 0;
			return true;

		case PlaybackController::kMsgQqCoverInfoReady:
			m_playback.onQqCoverInfoReady(std::unique_ptr<QqCoverInfoPayload>(reinterpret_cast<QqCoverInfoPayload*>(lp)));
			outResult = 0;
			return true;

		case WM_TIMER:
			if (wp == PlaybackController::kTimerLyricDebounce)
			{
				m_playback.onLyricDebounce();
				outResult = 0;
				return true;
			}
			return false;

		default:
			return false;
		}
	}

	bool LyricsModule::HandleDialogMessage(MSG* msg)
	{
		if (!msg)
			return false;
		if (HWND sh = m_settingsDialog.hwnd(); sh && IsDialogMessageW(sh, msg))
			return true;
		if (HWND mh = m_manualSearchDialog.hwnd(); mh && IsDialogMessageW(mh, msg))
			return true;
		return false;
	}

	void LyricsModule::OnTaskbarCreated()
	{
		spdlog::info(L"[Lyrics] Recovering taskbar attachment after TaskbarCreated");
		m_taskbarHost.onTaskbarCreated();
	}

	void LyricsModule::OnThemeChanged()
	{
		m_taskbarHost.refreshTheme();
	}

	void LyricsModule::OnDisplaySuspendedChanged(bool suspended)
	{
		if (m_displaySuspended == suspended)
			return;
		m_displaySuspended = suspended;
		m_taskbarHost.setDisplaySuspended(suspended);
		SyncSpectrum(m_monitor.snapshot());
		spdlog::info(L"[Lyrics] Display suspended state -> {}", suspended);
	}

	void LyricsModule::ForceReposition()
	{
		m_taskbarHost.onMonitorRectChanged();
	}

	void LyricsModule::SyncAutoStartUi()
	{
		m_settingsDialog.sync(m_settings);
	}

	void LyricsModule::AppendContextMenuItems(HMENU menu) const
	{
		if (!menu)
			return;
		AppendMenuW(menu, MF_STRING | (m_settings.enabled ? MF_CHECKED : 0), kCmdToggleEnabled, L"显示任务栏歌词");
		AppendMenuW(menu, MF_STRING, kCmdManualSearch, L"手动搜索歌词...");
		AppendMenuW(menu, MF_STRING, kCmdSettings, L"歌词设置...");
	}

	bool LyricsModule::HandleExternalMenuCommand(UINT cmdId)
	{
		switch (cmdId)
		{
		case kCmdToggleEnabled:
		{
			AppSettings next = m_settings;
			next.enabled = !next.enabled;
			ApplyNewSettings(next);
			m_settingsDialog.sync(m_settings);
			return true;
		}
		case kCmdManualSearch:
			OpenManualSearch();
			return true;
		case kCmdSettings:
			OpenSettings();
			return true;
		case kCmdExit:
			if (m_onExitRequested)
				m_onExitRequested();
			return true;
		default:
			return false;
		}
	}

	void LyricsModule::ShowLocalContextMenu(POINT screenPt)
	{
		if (!m_hostHwnd)
			return;

		HMENU menu = CreatePopupMenu();
		if (!menu)
			return;

		AppendContextMenuItems(menu);
		AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
		AppendMenuW(menu, MF_STRING, kCmdExit, L"退出");

		SetForegroundWindow(m_hostHwnd);
		const UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
			screenPt.x, screenPt.y, 0, m_hostHwnd, nullptr);
		DestroyMenu(menu);
		PostMessageW(m_hostHwnd, WM_NULL, 0, 0);

		if (cmd != 0)
			HandleExternalMenuCommand(cmd);
	}

	void LyricsModule::LoadSettings()
	{
		const auto res = settings_store::load(m_settingsPath);
		if (res.status == settings_store::LoadStatus::Loaded)
			m_settings.readJson(res.document);
	}

	void LyricsModule::SaveSettings()
	{
		try
		{
			settings_store::save(m_settingsPath, m_settings.toJson());
		}
		catch (...)
		{
		}
	}

	void LyricsModule::SyncKugouPlugin()
	{
		if (m_settings.enableKuGou && m_settings.kugouTimelinePluginEnabled)
			m_monitor.setKugouTimelinePlugin(BundledKugouPluginPath());
		else
			m_monitor.setKugouTimelinePlugin({});
	}

	void LyricsModule::SyncSpectrum(const SmtcSnapshot& snap)
	{
		const bool wantRun = m_settings.enabled && m_settings.spectrumEnabled && !m_displaySuspended &&
			snap.sessionAlive && snap.status == PlaybackStatus::Playing;
		if (!wantRun)
		{
			if (m_spectrumRunning)
			{
				m_spectrum.stop();
				m_spectrumRunning = false;
			}
			return;
		}

		const AudioSessionTarget target = AudioTargetForSnapshot(snap);
		if (!m_spectrumRunning)
		{
			m_spectrum.setTarget(target);
			m_spectrum.start();
			m_spectrumRunning = true;
			m_lastAudioPlayer = snap.player;
			m_lastAudioSource = snap.sourceAppUserModelId;
		}
		else if (m_lastAudioPlayer != snap.player || m_lastAudioSource != snap.sourceAppUserModelId)
		{
			m_spectrum.setTarget(target);
			m_lastAudioPlayer = snap.player;
			m_lastAudioSource = snap.sourceAppUserModelId;
		}
	}

	void LyricsModule::PublishFullFrame(const SmtcSnapshot& snap)
	{
		TaskbarFrame frame;
		frame.sessionAlive = snap.sessionAlive;
		frame.status = snap.status;
		frame.player = snap.player;
		frame.title = snap.title;
		frame.artist = snap.artist;
		frame.durationMs = snap.durationMs;
		frame.positionMs = snap.positionMs;
		frame.sampledAtMs = snap.sampledAtMs;

		const auto& ps = m_playback.state();
		frame.lyricLoading = ps.lyricLoading;
		frame.lyrics = ps.currentLyrics;
		frame.coverBytes = ps.lastCover;
		frame.hasAlbumColor = ps.hasAlbumColor || ps.hasRetainedAlbumColor;
		frame.albumColor = ps.albumColor;

		m_taskbarHost.applyFrame(std::move(frame));
		SyncSpectrum(snap);
	}

	void LyricsModule::OnSmtcChanged()
	{
		m_smtcPending.store(false, std::memory_order_release);
		if (m_shuttingDown)
			return;

		const SmtcSnapshot snap = m_monitor.snapshot();
		if (!snap.sessionAlive)
		{
			if (m_lastSnap.sessionAlive)
			{
				spdlog::info(L"[Lyrics] Media session ended; entering standby");
				m_playback.closeSession();
				m_lastSnap = snap;
				PublishFullFrame(snap);
			}
			return;
		}

		const bool wasAlive = m_lastSnap.sessionAlive;
		const bool onlyTimeline = wasAlive && snap.sameExceptTimeline(m_lastSnap);
		m_lastSnap = snap;
		if (onlyTimeline)
		{
			m_taskbarHost.applyPlaybackPatch({ snap.status, snap.durationMs, snap.positionMs, snap.sampledAtMs });
			return;
		}

		if (!wasAlive)
		{
			spdlog::info(L"[Lyrics] Media session active (source={})", snap.sourceAppUserModelId);
		}
		m_playback.updateTrack(snap);
		PublishFullFrame(snap);
	}

	void LyricsModule::ApplyNewSettings(const AppSettings& next)
	{
		const auto prevSelection = m_settings.toSmtcSelectionConfig();
		const bool prevKugou = m_settings.enableKuGou && m_settings.kugouTimelinePluginEnabled;
		m_settings = next;
		SaveSettings();

		const auto nextSelection = m_settings.toSmtcSelectionConfig();
		if (prevSelection.enabledPlayersMask != nextSelection.enabledPlayersMask ||
			prevSelection.genericFilter.enabled != nextSelection.genericFilter.enabled)
		{
			m_monitor.setSelectionConfig(nextSelection);
		}

		const bool nextKugou = m_settings.enableKuGou && m_settings.kugouTimelinePluginEnabled;
		if (prevKugou != nextKugou)
			SyncKugouPlugin();

		m_taskbarHost.applySettings(m_settings);
		SyncSpectrum(m_monitor.snapshot());
	}

	void LyricsModule::OpenSettings()
	{
		SettingsDialog::Callbacks cbs;
		cbs.onChanged = [this](const AppSettings& updated) { ApplyNewSettings(updated); };
		cbs.getAutoStart = [this]() { return m_autoStart.isEnabled ? m_autoStart.isEnabled() : false; };
		cbs.setAutoStart = [this](bool on) {
			if (m_autoStart.setEnabled)
				m_autoStart.setEnabled(on);
		};
		cbs.onOpenManualSearch = [this] { OpenManualSearch(); };
		m_settingsDialog.show(m_hInst, nullptr, m_settings, std::move(cbs));
	}

	void LyricsModule::OpenManualSearch()
	{
		const SmtcSnapshot snap = m_monitor.snapshot();
		ManualSearchDialog::Services svc;
		svc.searchStream = [this](const std::wstring& title, const std::wstring& artist,
			SmtcPlayerType player, LyricProvider::SearchBatchCallback cb) {
			m_playback.lyricProvider().searchCandidatesStreamAsync(title, artist, std::move(cb), player);
		};
		svc.cancelSearch = [this] { m_playback.lyricProvider().cancelSearchCandidates(); };
		svc.fetchLyric = [this](const SearchCandidate& cand, int64_t durationMs, LyricProvider::FetchCallback cb) {
			m_playback.lyricProvider().fetchLyricAsync(cand, std::move(cb), durationMs);
		};
		svc.getSnapshot = [this] { return m_monitor.snapshot(); };
		svc.onApply = [this](LyricResult res, const SmtcSnapshot& s) {
			m_playback.applyManualLyrics(std::move(res), s);
		};
		m_manualSearchDialog.show(m_hInst, nullptr, snap, std::move(svc));
	}
}
