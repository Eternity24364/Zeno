#pragma once

#include "media/smtc_events.h"
#include <memory>
#include <string>

namespace smtc_host {

// 运行在单进程独立 MTA 后台线程中的 SMTC 访问层：
// 全部 WinRT 异步调用均带超时取消与 try/catch 异常隔离，并通过纯值回调通知 SmtcMonitor。
class InProcessHost {
public:
    InProcessHost();
    ~InProcessHost();

    InProcessHost(const InProcessHost&) = delete;
    InProcessHost& operator=(const InProcessHost&) = delete;

    void start(smtc_events::HostCallbacks callbacks);
    void stop();

    void setSelectionConfig(SmtcSelectionConfig config);
    void selectSource(std::wstring appUserModelId);
    void enqueueControl(smtc_events::ControlCommand command);
    void requestThumbnail(smtc_events::ThumbnailRequest request);
    void setKugouTimelinePath(std::wstring path);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace smtc_host
