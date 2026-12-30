#pragma once

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif

#include <Windows.h>
#include <CommCtrl.h>
#include <vector>

#include "history_traffic_store.hpp"

namespace tm_lite
{
    // Pure Win32 singleton modeless window for viewing historical traffic statistics.
    // Supports Day / Week / Month / Quarter / Year views + colored proportional usage bars.
    class HistoryTrafficWindow
    {
    public:
        static void ShowOrActivate(HINSTANCE hInst, HWND owner, std::vector<HistoryTrafficRecord> records);
        static void CloseIfOpen();

    private:
        enum class ViewMode { Day = 0, Week, Month, Quarter, Year };

        struct RowData
        {
            std::wstring label;
            uint64_t up_kb{};
            uint64_t down_kb{};
            bool mixed{ false };
            double bar_ratio{}; // 0..1
            COLORREF bar_color{};
        };

        HistoryTrafficWindow(HINSTANCE hInst, std::vector<HistoryTrafficRecord> records);
        ~HistoryTrafficWindow();

        bool Create(HWND owner);
        void RefreshData(std::vector<HistoryTrafficRecord> records);
        void PopulateList();
        void UpdateLayout();
        LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
        LRESULT HandleCustomDraw(NMLVCUSTOMDRAW* cd);

        static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
        static COLORREF PickTrafficColor(uint64_t totalKB) noexcept;

        static HistoryTrafficWindow* s_instance;

        HINSTANCE m_hInst{ nullptr };
        HWND m_hwnd{ nullptr };
        HWND m_viewCombo{ nullptr };
        HWND m_scaleCombo{ nullptr };
        HWND m_summaryLabel{ nullptr };
        HWND m_listView{ nullptr };
        HFONT m_font{ nullptr };
        UINT m_dpi{ 96 };

        ViewMode m_viewMode{ ViewMode::Day };
        bool m_useLogScale{ true };
        std::vector<HistoryTrafficRecord> m_records;
        std::vector<RowData> m_rows;
    };
}
