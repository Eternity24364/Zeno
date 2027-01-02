#pragma once

#include "arch.h"
#include "shared/app_paths.hpp"

#ifndef SECURITY_WIN32
#define SECURITY_WIN32
#endif
#include <Security.h>
#include <ShlObj.h>
#include <comdef.h>
#include <taskschd.h>
#include <winreg.h>
#include <wrl/client.h>

#include "winrt.hpp"
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Foundation.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>

namespace zeno::host
{
	// High-priority instant logon autostart using Windows Task Scheduler (per-user
	// TASK_LOGON_INTERACTIVE_TOKEN, zero UAC, Delay=PT0S, Priority=4 Normal).
	// Bypasses Explorer's ~10s StartupDelayInMSec (HKCU\...\Run) and Windows'
	// ~15-30s delayed MSIX StartupTask activation queue, while keeping 0 KB extra
	// resident memory on normal boots by touching taskschd COM only on-demand.
	class AutoStart
	{
	public:
		static constexpr wchar_t kTaskName[] = L"Zeno";
		static constexpr wchar_t kRunKeyPath[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
		static constexpr wchar_t kValueName[] = L"Zeno";
		static constexpr wchar_t kZenoRegPath[] = L"Software\\Zeno";
		static constexpr wchar_t kMigratedValueName[] = L"FastAutoStartMigrated";

		static bool IsSupported() noexcept
		{
			return true;
		}

		static bool IsEnabled() noexcept
		{
			if (const int cached = s_cachedEnabled.load(std::memory_order_acquire); cached >= 0)
			{
				return cached != 0;
			}

			bool enabled = false;
			if (const auto taskState = QueryScheduledTaskEnabled())
			{
				enabled = *taskState;
			}
			else if (HasLegacyRunKey())
			{
				enabled = true;
			}
			else if (zeno::shared::AppPaths::IsPackaged())
			{
				enabled = IsMsixStartupTaskEnabled();
			}

			s_cachedEnabled.store(enabled ? 1 : 0, std::memory_order_release);
			return enabled;
		}

		static void SetEnabled(bool enable) noexcept
		{
			bool finalState = false;
			if (enable)
			{
				const bool taskOk = RegisterScheduledTask();
				if (taskOk)
				{
					DeleteLegacyRunKey();
					if (zeno::shared::AppPaths::IsPackaged())
					{
						DisableMsixStartupTask();
						MarkMsixMigrated(true);
					}
					finalState = true;
				}
				else if (!zeno::shared::AppPaths::IsPackaged())
				{
					// Graceful fallback if Task Scheduler service is disabled on stripped Windows
					finalState = SetLegacyRunKey(true);
				}
			}
			else
			{
				DeleteScheduledTask();
				DeleteLegacyRunKey();
				if (zeno::shared::AppPaths::IsPackaged())
				{
					DisableMsixStartupTask();
					MarkMsixMigrated(true);
				}
				finalState = false;
			}

			s_cachedEnabled.store(finalState ? 1 : 0, std::memory_order_release);
		}

		// One-time silent upgrade from slow HKCU\...\Run or MSIX StartupTask to instant
		// Task Scheduler logon trigger. Touches ONLY a single registry value on normal
		// subsequent boots (zero taskschd.dll load, zero memory overhead).
		static void UpgradeLegacyIfNeeded() noexcept
		{
			if (zeno::shared::AppPaths::IsPackaged())
			{
				if (IsMsixMigrated())
					return;

				if (IsMsixStartupTaskEnabled())
				{
					if (!RegisterScheduledTask())
					{
						return;
					}
					DisableMsixStartupTask();
					spdlog::info(L"[AutoStart] Upgraded MSIX startup to instant logon scheduled task");
					s_cachedEnabled.store(1, std::memory_order_release);
				}
				MarkMsixMigrated(true);
			}
			else
			{
				if (!HasLegacyRunKey())
					return;

				if (RegisterScheduledTask())
				{
					DeleteLegacyRunKey();
					spdlog::info(L"[AutoStart] Upgraded portable HKCU\\...\\Run to instant logon scheduled task");
					s_cachedEnabled.store(1, std::memory_order_release);
				}
			}
		}

	private:
		inline static std::atomic<int> s_cachedEnabled{ -1 };

		struct ScopedCom
		{
			bool needUninit = false;
			ScopedCom() noexcept
			{
				const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
				needUninit = (hr == S_OK || hr == S_FALSE);
			}
			~ScopedCom() noexcept
			{
				if (needUninit)
					CoUninitialize();
			}
		};

		static std::wstring GetCurrentSamUser() noexcept
		{
			wchar_t buf[256]{};
			ULONG len = static_cast<ULONG>(std::size(buf));
			if (GetUserNameExW(NameSamCompatible, buf, &len) && len > 0)
			{
				return std::wstring(buf);
			}
			DWORD ulen = static_cast<DWORD>(std::size(buf));
			if (GetUserNameW(buf, &ulen) && ulen > 1)
			{
				return std::wstring(buf);
			}
			return {};
		}

		struct LaunchSpec
		{
			std::wstring path;
			std::wstring workDir;
		};

		static LaunchSpec GetLaunchSpec() noexcept
		{
			LaunchSpec spec;
			if (zeno::shared::AppPaths::IsPackaged())
			{
				// Prefer MSIX AppExecutionAlias (%LOCALAPPDATA%\Microsoft\WindowsApps\zeno.exe)
				// so Zeno launches with full MSIX package identity & LocalState immediately.
				wchar_t* localAppData = nullptr;
				if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &localAppData)) && localAppData)
				{
					std::filesystem::path alias = std::filesystem::path(localAppData) / L"Microsoft" / L"WindowsApps" / L"zeno.exe";
					CoTaskMemFree(localAppData);
					std::error_code ec;
					if (std::filesystem::exists(alias, ec))
					{
						spec.path = alias.wstring();
						return spec;
					}
				}
			}

			spec.path = zeno::shared::AppPaths::GetExecutablePath();
			if (!spec.path.empty())
			{
				spec.workDir = zeno::shared::AppPaths::GetExecutableDir().wstring();
			}
			return spec;
		}

		static HRESULT ConnectTaskService(
			Microsoft::WRL::ComPtr<ITaskService>& outService,
			Microsoft::WRL::ComPtr<ITaskFolder>& outRoot) noexcept
		{
			HRESULT hr = CoCreateInstance(
				CLSID_TaskScheduler,
				nullptr,
				CLSCTX_INPROC_SERVER,
				IID_PPV_ARGS(outService.GetAddressOf()));
			if (FAILED(hr) || !outService)
				return FAILED(hr) ? hr : E_FAIL;

			VARIANT empty{};
			VariantInit(&empty);
			hr = outService->Connect(empty, empty, empty, empty);
			if (FAILED(hr))
				return hr;

			_bstr_t rootPath(L"\\");
			hr = outService->GetFolder(rootPath, outRoot.GetAddressOf());
			return hr;
		}

		static std::optional<bool> QueryScheduledTaskEnabled() noexcept
		{
			try
			{
				ScopedCom com;
				Microsoft::WRL::ComPtr<ITaskService> service;
				Microsoft::WRL::ComPtr<ITaskFolder> root;
				if (FAILED(ConnectTaskService(service, root)) || !root)
					return std::nullopt;

				Microsoft::WRL::ComPtr<IRegisteredTask> task;
				if (FAILED(root->GetTask(_bstr_t(kTaskName), task.GetAddressOf())) || !task)
					return std::nullopt;

				VARIANT_BOOL enabled = VARIANT_FALSE;
				if (FAILED(task->get_Enabled(&enabled)))
					return std::nullopt;
				return enabled == VARIANT_TRUE;
			}
			catch (...)
			{
				return std::nullopt;
			}
		}

		static bool RegisterScheduledTask() noexcept
		{
			try
			{
				const LaunchSpec spec = GetLaunchSpec();
				if (spec.path.empty())
					return false;

				const std::wstring samUser = GetCurrentSamUser();
				if (samUser.empty())
					return false;

				ScopedCom com;
				Microsoft::WRL::ComPtr<ITaskService> service;
				Microsoft::WRL::ComPtr<ITaskFolder> root;
				HRESULT hr = ConnectTaskService(service, root);
				if (FAILED(hr) || !service || !root)
				{
					spdlog::warn(L"[AutoStart] Failed to connect Task Scheduler (hr=0x{:08X})", static_cast<unsigned int>(hr));
					return false;
				}

				Microsoft::WRL::ComPtr<ITaskDefinition> taskDef;
				hr = service->NewTask(0, taskDef.GetAddressOf());
				if (FAILED(hr) || !taskDef)
					return false;

				Microsoft::WRL::ComPtr<IRegistrationInfo> regInfo;
				if (SUCCEEDED(taskDef->get_RegistrationInfo(regInfo.GetAddressOf())) && regInfo)
				{
					regInfo->put_Author(_bstr_t(L"Zeno"));
					regInfo->put_Description(_bstr_t(L"Zeno instant logon startup"));
				}

				Microsoft::WRL::ComPtr<IPrincipal> principal;
				if (SUCCEEDED(taskDef->get_Principal(principal.GetAddressOf())) && principal)
				{
					principal->put_UserId(_bstr_t(samUser.c_str()));
					principal->put_LogonType(TASK_LOGON_INTERACTIVE_TOKEN);
					principal->put_RunLevel(TASK_RUNLEVEL_LUA);
				}

				Microsoft::WRL::ComPtr<ITaskSettings> settings;
				if (SUCCEEDED(taskDef->get_Settings(settings.GetAddressOf())) && settings)
				{
					settings->put_Enabled(VARIANT_TRUE);
					settings->put_StartWhenAvailable(VARIANT_TRUE);
					settings->put_DisallowStartIfOnBatteries(VARIANT_FALSE);
					settings->put_StopIfGoingOnBatteries(VARIANT_FALSE);
					settings->put_ExecutionTimeLimit(_bstr_t(L"PT0S"));
					settings->put_MultipleInstances(TASK_INSTANCES_IGNORE_NEW);
					// Task Scheduler default priority is 7 (BelowNormal + low I/O priority).
					// Priority 4 maps to Normal process priority + normal I/O priority for instant launch.
					settings->put_Priority(4);
				}

				Microsoft::WRL::ComPtr<ITriggerCollection> triggers;
				hr = taskDef->get_Triggers(triggers.GetAddressOf());
				if (FAILED(hr) || !triggers)
					return false;

				Microsoft::WRL::ComPtr<ITrigger> baseTrigger;
				hr = triggers->Create(TASK_TRIGGER_LOGON, baseTrigger.GetAddressOf());
				if (FAILED(hr) || !baseTrigger)
					return false;

				Microsoft::WRL::ComPtr<ILogonTrigger> logonTrigger;
				hr = baseTrigger.As(&logonTrigger);
				if (FAILED(hr) || !logonTrigger)
					return false;

				logonTrigger->put_Id(_bstr_t(L"ZenoLogonTrigger"));
				logonTrigger->put_UserId(_bstr_t(samUser.c_str()));
				logonTrigger->put_Delay(_bstr_t(L"PT0S"));
				logonTrigger->put_Enabled(VARIANT_TRUE);

				Microsoft::WRL::ComPtr<IActionCollection> actions;
				hr = taskDef->get_Actions(actions.GetAddressOf());
				if (FAILED(hr) || !actions)
					return false;

				Microsoft::WRL::ComPtr<IAction> baseAction;
				hr = actions->Create(TASK_ACTION_EXEC, baseAction.GetAddressOf());
				if (FAILED(hr) || !baseAction)
					return false;

				Microsoft::WRL::ComPtr<IExecAction> execAction;
				hr = baseAction.As(&execAction);
				if (FAILED(hr) || !execAction)
					return false;

				execAction->put_Path(_bstr_t(spec.path.c_str()));
				if (!spec.workDir.empty())
				{
					execAction->put_WorkingDirectory(_bstr_t(spec.workDir.c_str()));
				}

				VARIANT empty{};
				VariantInit(&empty);
				Microsoft::WRL::ComPtr<IRegisteredTask> registered;
				hr = root->RegisterTaskDefinition(
					_bstr_t(kTaskName),
					taskDef.Get(),
					TASK_CREATE_OR_UPDATE,
					empty,
					empty,
					TASK_LOGON_INTERACTIVE_TOKEN,
					empty,
					registered.GetAddressOf());
				if (FAILED(hr))
				{
					spdlog::warn(L"[AutoStart] RegisterTaskDefinition failed (hr=0x{:08X}, user={})",
						static_cast<unsigned int>(hr), samUser);
					return false;
				}

				spdlog::info(L"[AutoStart] Registered instant logon scheduled task \\Zeno (target={}, priority=4)", spec.path);
				return true;
			}
			catch (...)
			{
				return false;
			}
		}

		static bool DeleteScheduledTask() noexcept
		{
			try
			{
				ScopedCom com;
				Microsoft::WRL::ComPtr<ITaskService> service;
				Microsoft::WRL::ComPtr<ITaskFolder> root;
				if (FAILED(ConnectTaskService(service, root)) || !root)
					return false;

				const HRESULT hr = root->DeleteTask(_bstr_t(kTaskName), 0);
				if (SUCCEEDED(hr))
				{
					spdlog::info(L"[AutoStart] Removed scheduled task \\Zeno");
					return true;
				}
				return false;
			}
			catch (...)
			{
				return false;
			}
		}

		static bool HasLegacyRunKey() noexcept
		{
			HKEY key = nullptr;
			if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_READ, &key) != ERROR_SUCCESS)
				return false;
			DWORD type = 0;
			DWORD size = 0;
			const LONG err = RegQueryValueExW(key, kValueName, nullptr, &type, nullptr, &size);
			RegCloseKey(key);
			return err == ERROR_SUCCESS && type == REG_SZ && size > sizeof(wchar_t);
		}

		static bool SetLegacyRunKey(bool enable) noexcept
		{
			HKEY key = nullptr;
			if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
				return false;
			bool ok = false;
			if (enable)
			{
				const std::wstring exe = zeno::shared::AppPaths::GetExecutablePath();
				if (!exe.empty())
				{
					const std::wstring cmd = L"\"" + exe + L"\"";
					ok = RegSetValueExW(
						key,
						kValueName,
						0,
						REG_SZ,
						reinterpret_cast<const BYTE*>(cmd.c_str()),
						static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
				}
			}
			else
			{
				ok = RegDeleteValueW(key, kValueName) == ERROR_SUCCESS;
			}
			RegCloseKey(key);
			return ok;
		}

		static void DeleteLegacyRunKey() noexcept
		{
			HKEY key = nullptr;
			if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKeyPath, 0, KEY_SET_VALUE, &key) == ERROR_SUCCESS)
			{
				RegDeleteValueW(key, kValueName);
				RegCloseKey(key);
			}
		}

		static bool IsMsixMigrated() noexcept
		{
			HKEY key = nullptr;
			if (RegOpenKeyExW(HKEY_CURRENT_USER, kZenoRegPath, 0, KEY_READ, &key) != ERROR_SUCCESS)
				return false;
			DWORD val = 0;
			DWORD size = sizeof(val);
			DWORD type = 0;
			const LONG err = RegQueryValueExW(key, kMigratedValueName, nullptr, &type, reinterpret_cast<BYTE*>(&val), &size);
			RegCloseKey(key);
			return err == ERROR_SUCCESS && type == REG_DWORD && val != 0;
		}

		static void MarkMsixMigrated(bool migrated) noexcept
		{
			HKEY key = nullptr;
			if (RegCreateKeyExW(HKEY_CURRENT_USER, kZenoRegPath, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) == ERROR_SUCCESS)
			{
				const DWORD val = migrated ? 1u : 0u;
				RegSetValueExW(key, kMigratedValueName, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&val), sizeof(val));
				RegCloseKey(key);
			}
		}

		static bool IsMsixStartupTaskEnabled() noexcept
		{
			std::atomic_bool enabled{ false };
			try
			{
				std::thread worker([&enabled]() noexcept {
					try
					{
						winrt::init_apartment(winrt::apartment_type::multi_threaded);
						try
						{
							{
								auto op = winrt::Windows::ApplicationModel::StartupTask::GetAsync(L"Zeno");
								if (op.wait_for(std::chrono::milliseconds(1500)) == winrt::Windows::Foundation::AsyncStatus::Completed)
								{
									const auto st = op.GetResults().State();
									enabled.store(
										st == winrt::Windows::ApplicationModel::StartupTaskState::Enabled ||
										st == winrt::Windows::ApplicationModel::StartupTaskState::EnabledByPolicy,
										std::memory_order_release);
								}
							}
							winrt::uninit_apartment();
						}
						catch (...)
						{
							winrt::uninit_apartment();
						}
					}
					catch (...)
					{
					}
				});
				worker.join();
			}
			catch (...)
			{
			}
			return enabled.load(std::memory_order_acquire);
		}

		static void DisableMsixStartupTask() noexcept
		{
			try
			{
				std::thread worker([]() noexcept {
					try
					{
						winrt::init_apartment(winrt::apartment_type::multi_threaded);
						try
						{
							{
								auto op = winrt::Windows::ApplicationModel::StartupTask::GetAsync(L"Zeno");
								if (op.wait_for(std::chrono::milliseconds(1500)) == winrt::Windows::Foundation::AsyncStatus::Completed)
								{
									op.GetResults().Disable();
								}
							}
							winrt::uninit_apartment();
						}
						catch (...)
						{
							winrt::uninit_apartment();
						}
					}
					catch (...)
					{
					}
				});
				worker.join();
			}
			catch (...)
			{
			}
		}
	};
}
