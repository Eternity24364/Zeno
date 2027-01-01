# Zeno

轻量、单进程的 Windows 任务栏聚合工具，将任务栏透明、任务栏性能监控与任务栏歌词融合成单个原生 Win32 进程与单个系统托盘入口。

## 功能概览

- **任务栏外观**：透明任务栏、最大化亚克力、任务视图透明、隐藏任务栏底线；支持 Win10 1809+（`ExplorerHooks.dll`）与 Win11 22621+ 含 26H2（`ExplorerTAP.dll`），支持 `Ctrl+Alt+Shift+F1` 重置任务栏状态。
- **任务栏性能监控**：固定 `Consolas Bold 9pt` 双行实时网速（`↑/↓`）与 CPU/内存占用，悬停 Tooltip 按需采集 GPU / 磁盘 / CPU 频率并在移开 5 秒后自动释放 PDH 句柄；内置纯 Win32 历史流量统计窗口、网卡选择与双击启动指定程序；完整兼容 `history_traffic.dat`（含 `.bak` 恢复）。
- **任务栏歌词与封面**：基于 SMTC 监听与多源在线歌词/封面抓取（QQ 音乐 / 酷狗 / 网易云 / 汽水 / LRCLIB / MusicBrainz），支持逐字液态填充、圆形呼吸光晕封面、底缘音频频谱、暂停自动收起、拖动换位、手动搜索歌词与独立设置窗口。
- **极致轻量化设计**：
  - 零 MFC、零 GDI+、零 WinUI/XAML、零 D3D11/DXGI/DirectComposition 硬件显卡驱动加载、零 OpenSSL（HTTPS 走 Windows 原生 Schannel）；
  - 单实例、单托盘图标、统一系统事件分发（`TaskbarCreated` 重启 Explorer 自动恢复、深浅色主题切换、DPI/显示器变更、休眠唤醒、关机前保存历史数据）；
  - 静态链接 `libcurl` + `zlib` + `spdlog` + `fmt`，延迟加载 `d2d1.dll` / `MMDevAPI.DLL` / `pdh.dll` / `COMDLG32.dll`。

## 系统要求

- Windows 10 1809+ 或 Windows 11 22621+（x64）
- Microsoft Visual C++ Redistributable（x64，Windows 常见系统已内置）

## 快速使用

### 方式一：便携版（推荐，免安装）

1. 从 Releases 下载 `Zeno-1.0.1.0-portable-x64.zip` 并解压到任意本地目录。
2. 运行 `Zeno.exe` 即可（便携目录保持 `Zeno.exe`、`ExplorerTAP.dll`、`ExplorerHooks.dll`、`plugins\kugou-timeline.exe` 同级结构）。
3. 需彻底清理时，直接运行同目录的 `Uninstall.exe`（支持静默参数 `/S`），将自动清理进程、Explorer 注入缓存、配置、日志、注册表、快捷方式并自删除。

### 方式二：MSIX 安装包

1. 从 Releases 下载 `Zeno-1.0.1.0-x64.msix` 与配套公钥证书 `Zeno-SelfSign.cer`。
2. 首次安装前右键 `Zeno-SelfSign.cer` → **安装证书** → **本地计算机** → **将所有的证书都放入下列存储** → 选择 **受信任的根证书颁发机构**（或 **受信任人**）。
3. 双击 `Zeno-1.0.1.0-x64.msix` 即可完成安装（支持开始菜单入口、系统原生启动项管理，并内置开始菜单「卸载 Zeno」彻底无残留卸载入口，可连同歌词缓存与自签名证书一并清除）。

### 数据与日志位置

- 性能监控配置与历史流量：便携版在 `Zeno.exe` 同目录（`TrafficMonitorLite.ini`、`history_traffic.dat`，可直接复制旧版记录延续）；MSIX 版自动存放在应用包 `LocalState` 目录。
- 歌词设置、手动歌词与封面缓存：`%APPDATA%\TaskbarLyricsLite\`。
- 运行日志：便携版在 `logs\zeno.log`，MSIX 版在应用包 `TempState\zeno.log`（自动轮转，上限 512 KB）。

## 从源码构建

环境要求：Visual Studio 2022/2026（含 C++ 桌面开发与 Windows 10/11 SDK `10.0.26100.0`）、vcpkg。

1. 安装依赖（仓库已自带 `vcpkg/ports` 覆盖端口）：

```powershell
# 主程序静态 MD 依赖
vcpkg install --x-manifest-root=Zeno --triplet=x64-windows-static-md --x-install-root=vcpkg_installed_md

# 注入 DLL 静态 MT 依赖
vcpkg install --x-manifest-root=ExplorerTAP --triplet=x64-windows-static --x-install-root=vcpkg_installed_static
```

2. 使用 Visual Studio 打开 `Zeno.slnx` 构建 `Release | x64`，或直接运行打包脚本：

```powershell
# 仅打包便携版
powershell -ExecutionPolicy Bypass -File scripts/publish.ps1

# 同时生成便携版与自签名 MSIX 安装包
powershell -ExecutionPolicy Bypass -File scripts/publish.ps1 -IncludeMsix -SelfSign
```

产物输出在 `dist/` 目录（包含便携版 `.zip`、`.msix`、`Zeno-SelfSign.cer` 与 `SHA256SUMS.txt`）。

## 致谢与开源协议

本项目基于以下优秀开源项目精简融合构建，详见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) 与 [LICENSE](LICENSE)：

- [TranslucentTB](https://github.com/TranslucentTB/TranslucentTB)（GPL-3.0）
- [TrafficMonitor](https://github.com/zhongyang219/TrafficMonitor)（Anti-996 License 1.0）
- [taskbar-lyrics-displayer](https://github.com/H0308/qq-music-lyrics-displayer)（Apache-2.0）
