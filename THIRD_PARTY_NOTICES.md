# Third-Party Notices

Zeno integrates and adapts components from the following open-source projects and libraries:

## Upstream Taskbar Modules

1. **TranslucentTB**
   - License: GNU General Public License v3.0 (GPL-3.0)
   - Components used: Taskbar appearance controller, `ExplorerTAP`, `ExplorerHooks`, `WindowsUdk`, `ProgramLog`, and tray/message window infrastructure.

2. **TrafficMonitor**
   - Copyright (c) 2019 zhongyang219
   - License: "Anti 996" License Version 1.0
   - Components used: Performance monitor core logic, `history_traffic.dat` binary format compatibility, and taskbar layout concepts.

3. **taskbar-lyrics-displayer (QQMusicLyric / TaskbarLyricsLite)**
   - License: Apache License, Version 2.0
   - Components used: SMTC session monitor, multi-source lyric & cover providers, WASAPI audio spectrum, software Direct2D taskbar lyrics renderer, and `kugou-timeline` helper.

## Static C++ Dependencies

- **libcurl** (curl License, built with Windows Schannel)
- **zlib** (zlib License)
- **spdlog** (MIT License)
- **fmt** (MIT License)
- **nlohmann/json** (MIT License)
- **Windows Implementation Libraries (WIL)** (MIT License)
- **Microsoft Detours** (MIT License)
- **member-thunk** (MIT License)
- **C++/WinRT** (MIT License)
