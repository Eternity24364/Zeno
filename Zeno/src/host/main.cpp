#include "arch.h"
#include <Windows.h>
#include <CommCtrl.h>
#include <commdlg.h>
#include <objbase.h>
#include <errhandlingapi.h>
#include <heapapi.h>
#include <processthreadsapi.h>
#include <synchapi.h>
#include <spdlog/spdlog.h>
#include <wil/resource.h>
#include "winrt.hpp"
#include <winrt/Windows.ApplicationModel.Activation.h>

#include "appinfo.hpp"
#include "constants.hpp"
#include "host_application.hpp"
#include "host_window.hpp"
#include "modules/monitor/config.hpp"
#include "modules/translucent/uwp/uwp.hpp"
#include "ProgramLog/error/win32.hpp"
#include "ProgramLog/error/winrt.hpp"
#include "ProgramLog/log.hpp"
#include "shared/app_paths.hpp"
#include "win32.hpp"

namespace
{
	void HardenProcess()
	{
		static constexpr spdlog::level::level_enum level =
#ifdef _DEBUG
			spdlog::level::warn;
#else
			spdlog::level::trace;
#endif

		if (!SetSearchPathMode(BASE_SEARCH_PATH_ENABLE_SAFE_SEARCHMODE | BASE_SEARCH_PATH_PERMANENT))
		{
			LastErrorHandle(level, L"Couldn't enable safe DLL search mode.");
		}

		if (!HeapSetInformation(nullptr, HeapEnableTerminationOnCorruption, nullptr, 0))
		{
			LastErrorHandle(level, L"Couldn't enable termination on heap corruption.");
		}

#ifdef _DEBUG
		// Strict handle checks are enabled only in Debug so third-party shell extensions
		// loaded by GetOpenFileNameW or third-party PDH providers cannot crash Release builds.
		PROCESS_MITIGATION_STRICT_HANDLE_CHECK_POLICY handle_policy{};
		handle_policy.RaiseExceptionOnInvalidHandleReference = true;
		handle_policy.HandleExceptionsPermanentlyEnabled = true;
		if (!SetProcessMitigationPolicy(ProcessStrictHandleCheckPolicy, &handle_policy, sizeof(handle_policy)))
		{
			LastErrorHandle(level, L"Couldn't enable strict handle checks.");
		}
#endif

		PROCESS_MITIGATION_ASLR_POLICY aslr_policy{};
		if (GetProcessMitigationPolicy(GetCurrentProcess(), ProcessASLRPolicy, &aslr_policy, sizeof(aslr_policy)))
		{
			aslr_policy.EnableForceRelocateImages = true;
			aslr_policy.DisallowStrippedImages = true;
			if (!SetProcessMitigationPolicy(ProcessASLRPolicy, &aslr_policy, sizeof(aslr_policy)))
			{
				LastErrorHandle(level, L"Couldn't enable image force relocation.");
			}
		}
		else
		{
			LastErrorHandle(level, L"Couldn't get current ASLR policy.");
		}

		// Intentionally omitted for compatibility with GetOpenFileNameW shell extensions,
		// third-party IMEs in ManualSearchDialog, pdh.dll providers, and WIC codecs:
		// - ProcessSignaturePolicy (MitigationOptIn)
		// - ProcessExtensionPointDisablePolicy

		PROCESS_MITIGATION_IMAGE_LOAD_POLICY load_policy{};
		load_policy.PreferSystem32Images = true;
		if (!SetProcessMitigationPolicy(ProcessImageLoadPolicy, &load_policy, sizeof(load_policy)))
		{
			LastErrorHandle(level, L"Couldn't set image load policy.");
		}

		BOOL suppressExceptions = FALSE;
		if (!SetUserObjectInformationW(GetCurrentProcess(), UOI_TIMERPROC_EXCEPTION_SUPPRESSION, &suppressExceptions, sizeof(suppressExceptions)))
		{
			LastErrorHandle(level, L"Couldn't disable timer exception suppression.");
		}
	}
	int RunOutOfProcessExePicker()
	{
		SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
		auto storageFolder = UWP::GetAppStorageFolder();
		zeno::shared::AppPaths::SetPackagedStorageFolder(storageFolder);

		const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

		tm_lite::RuntimeConfig cfg;
		cfg.Load();

		wchar_t fileBuf[1024]{};
		if (!cfg.double_click_exe.empty() && cfg.double_click_exe.size() < std::size(fileBuf))
		{
			wcscpy_s(fileBuf, cfg.double_click_exe.c_str());
		}

		OPENFILENAMEW ofn{};
		ofn.lStructSize = sizeof(ofn);
		ofn.hwndOwner = nullptr;
		ofn.lpstrFilter = L"\u53ef\u6267\u884c\u7a0b\u5e8f (*.exe)\0*.exe\0\u6240\u6709\u6587\u4ef6 (*.*)\0*.*\0";
		ofn.lpstrFile = fileBuf;
		ofn.nMaxFile = static_cast<DWORD>(std::size(fileBuf));
		ofn.lpstrTitle = L"\u9009\u62e9\u53cc\u51fb\u4efb\u52a1\u680f\u65f6\u6253\u5f00\u7684\u7a0b\u5e8f";
		ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;

		if (GetOpenFileNameW(&ofn))
		{
			tm_lite::RuntimeConfig::SaveDoubleClickExe(fileBuf);
			if (const auto msg = Window::RegisterMessage(WM_ZENO_RELOAD_MONITOR_CONFIG))
			{
				if (const auto running = Window::Find(TRAY_WINDOW, APP_NAME))
				{
					running.post_message(*msg);
				}
			}
		}

		if (SUCCEEDED(hr))
			CoUninitialize();
		return 0;
	}
}

_Use_decl_annotations_ int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, wchar_t* lpCmdLine, int)
{
	if (lpCmdLine && wcsstr(lpCmdLine, L"--pick-exe") != nullptr)
	{
		return RunOutOfProcessExePicker();
	}
#ifdef _DEBUG
	SetThreadDescription(GetCurrentThread(), APP_NAME L" Main Thread");
#endif

	SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

	auto storageFolder = UWP::GetAppStorageFolder();
	zeno::shared::AppPaths::SetPackagedStorageFolder(storageFolder);
	Log::Initialize(storageFolder);
	HardenProcess();

	wil::unique_mutex instanceMutex;
	bool instanceAlreadyExists = false;
	try
	{
		instanceMutex.create(MUTEX_GUID.c_str(), 0, MAXIMUM_ALLOWED, nullptr, &instanceAlreadyExists);
	}
	ResultExceptionCatch(spdlog::level::critical, L"Failed to create or open single-instance mutex.");

	if (instanceAlreadyExists)
	{
		bool suppressNotification = false;
		if (storageFolder)
		{
			const auto eventArgs = wam::AppInstance::GetActivatedEventArgs();
			if (eventArgs)
			{
				suppressNotification = eventArgs.Kind() == wam::Activation::ActivationKind::StartupTask;
			}
		}

		if (!suppressNotification)
		{
			zeno::host::HostWindow::PostNewInstanceNotification();
		}

		Log::Shutdown();
		return 0;
	}

	INITCOMMONCONTROLSEX icc{};
	icc.dwSize = sizeof(icc);
	icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_BAR_CLASSES;
	InitCommonControlsEx(&icc);

	try
	{
		winrt::init_apartment(winrt::apartment_type::single_threaded);
	}
	HresultErrorCatch(spdlog::level::critical, L"Initialization of Windows Runtime failed.");

	const auto [buildVer, buildHr] = win32::GetWindowsBuild();
	(void)buildHr;
	spdlog::info(L"=== {} v{} starting (Win build {}, mode={}, log={}) ===",
		APP_DISPLAY_NAME,
		APP_VERSION,
		buildVer.Build,
		storageFolder ? L"MSIX" : L"Portable",
		zeno::shared::AppPaths::GetLogFilePath().wstring());

	int exitCode = 0;
	{
		zeno::host::HostApplication app(hInstance, std::move(storageFolder));
		exitCode = app.Run();
	}

	spdlog::info(L"=== {} exited cleanly (code={}) ===", APP_DISPLAY_NAME, exitCode);
	Log::Shutdown();
	winrt::uninit_apartment();
	return exitCode;
}
