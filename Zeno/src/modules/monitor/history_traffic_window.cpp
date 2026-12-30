#include "history_traffic_window.hpp"

#include <CommCtrl.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

#include "config.hpp"
#include "format.hpp"
#include "ids.h"

#pragma comment(lib, "comctl32.lib")

namespace tm_lite
{
    namespace
    {
        constexpr wchar_t kHistoryWndClass[] = L"TrafficMonitorLite_HistoryWnd";
        constexpr UINT_PTR kIdViewCombo = 1001;
        constexpr UINT_PTR kIdScaleCombo = 1002;
        constexpr UINT_PTR kIdListView = 1003;

        // TrafficMonitor's 5-tier bar colors
        constexpr COLORREF kColorBlue    = RGB(0, 183, 238);
        constexpr COLORREF kColorGreen   = RGB(128, 194, 105);
        constexpr COLORREF kColorYellow  = RGB(255, 216, 58);
        constexpr COLORREF kColorRed     = RGB(255, 95, 74);
        constexpr COLORREF kColorDarkRed = RGB(166, 19, 0);

        const wchar_t* DayOfWeekZh(int dow) noexcept
        {
            static constexpr const wchar_t* kNames[] = {
                L"\u65e5", L"\u4e00", L"\u4e8c", L"\u4e09", L"\u56db", L"\u4e94", L"\u516d"
            };
            return (dow >= 0 && dow <= 6) ? kNames[dow] : L"";
        }
    }

    HistoryTrafficWindow* HistoryTrafficWindow::s_instance = nullptr;

    void HistoryTrafficWindow::ShowOrActivate(HINSTANCE hInst, HWND owner, std::vector<HistoryTrafficRecord> records)
    {
        if (s_instance && IsWindow(s_instance->m_hwnd))
        {
            s_instance->RefreshData(std::move(records));
            ShowWindow(s_instance->m_hwnd, SW_RESTORE);
            SetForegroundWindow(s_instance->m_hwnd);
            return;
        }

        auto* wnd = new HistoryTrafficWindow(hInst, std::move(records));
        if (!wnd->Create(owner))
        {
            delete wnd;
            return;
        }
        s_instance = wnd;
        ShowWindow(wnd->m_hwnd, SW_SHOW);
        SetForegroundWindow(wnd->m_hwnd);
    }

    void HistoryTrafficWindow::CloseIfOpen()
    {
        if (s_instance && IsWindow(s_instance->m_hwnd))
        {
            DestroyWindow(s_instance->m_hwnd);
        }
    }

    HistoryTrafficWindow::HistoryTrafficWindow(HINSTANCE hInst, std::vector<HistoryTrafficRecord> records)
        : m_hInst(hInst)
        , m_records(std::move(records))
    {
    }

    HistoryTrafficWindow::~HistoryTrafficWindow()
    {
        if (m_font)
        {
            DeleteObject(m_font);
            m_font = nullptr;
        }
        if (s_instance == this)
            s_instance = nullptr;
    }

    bool HistoryTrafficWindow::Create(HWND owner)
    {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = WndProc;
        wc.hInstance = m_hInst;
        wc.hIcon = LoadIconW(m_hInst, MAKEINTRESOURCEW(IDI_MAINICON));
        wc.hIconSm = static_cast<HICON>(LoadImageW(m_hInst, MAKEINTRESOURCEW(IDI_MAINICON), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_WINDOW + 1);
        wc.lpszClassName = kHistoryWndClass;
        RegisterClassExW(&wc);

        HDC screenDc = GetDC(nullptr);
        m_dpi = screenDc ? static_cast<UINT>(GetDeviceCaps(screenDc, LOGPIXELSY)) : 96;
        if (screenDc)
            ReleaseDC(nullptr, screenDc);

        const int w = ScaleDpi(680, m_dpi);
        const int h = ScaleDpi(480, m_dpi);
        const int x = (GetSystemMetrics(SM_CXSCREEN) - w) / 2;
        const int y = (GetSystemMetrics(SM_CYSCREEN) - h) / 2;

        m_hwnd = CreateWindowExW(
            0,
            kHistoryWndClass,
            L"Zeno - \u5386\u53f2\u6d41\u91cf\u7edf\u8ba1",
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
            x, y, w, h,
            owner,
            nullptr,
            m_hInst,
            this);

        return m_hwnd != nullptr;
    }

    void HistoryTrafficWindow::RefreshData(std::vector<HistoryTrafficRecord> records)
    {
        m_records = std::move(records);
        PopulateList();
    }

    COLORREF HistoryTrafficWindow::PickTrafficColor(uint64_t totalKB) noexcept
    {
        if (totalKB < 1024ULL * 1024)
            return kColorBlue;
        if (totalKB < 10ULL * 1024 * 1024)
            return kColorGreen;
        if (totalKB < 100ULL * 1024 * 1024)
            return kColorYellow;
        if (totalKB < 1024ULL * 1024 * 1024)
            return kColorRed;
        return kColorDarkRed;
    }

    void HistoryTrafficWindow::PopulateList()
    {
        if (!m_listView)
            return;

        m_rows.clear();
        uint64_t maxKB = 1;
        uint64_t grandTotalKB = 0;

        if (m_viewMode == ViewMode::Day)
        {
            for (const auto& r : m_records)
            {
                const uint64_t tot = r.TotalKBytes();
                maxKB = std::max(maxKB, tot);
                grandTotalKB += tot;

                wchar_t buf[64]{};
                swprintf_s(buf, L"%.4d/%.2d/%.2d (\u5468%s)", r.year, r.month, r.day, DayOfWeekZh(r.DayOfWeek()));
                RowData row;
                row.label = buf;
                row.up_kb = r.up_kBytes;
                row.down_kb = r.down_kBytes;
                row.mixed = r.mixed;
                m_rows.push_back(std::move(row));
            }
        }
        else
        {
            for (const auto& r : m_records)
            {
                grandTotalKB += r.TotalKBytes();

                wchar_t buf[64]{};
                switch (m_viewMode)
                {
                case ViewMode::Week:
                    swprintf_s(buf, L"%.4d/\u7b2c%d\u5468", r.year, r.WeekOfYear());
                    break;
                case ViewMode::Month:
                    swprintf_s(buf, L"%.4d/%.2d", r.year, r.month);
                    break;
                case ViewMode::Quarter:
                    swprintf_s(buf, L"%.4d/Q%d", r.year, (r.month - 1) / 3 + 1);
                    break;
                case ViewMode::Year:
                    swprintf_s(buf, L"%.4d", r.year);
                    break;
                default:
                    break;
                }

                if (m_rows.empty() || m_rows.back().label != buf)
                {
                    RowData row;
                    row.label = buf;
                    row.up_kb = r.up_kBytes;
                    row.down_kb = r.down_kBytes;
                    row.mixed = r.mixed;
                    m_rows.push_back(std::move(row));
                }
                else
                {
                    m_rows.back().up_kb += r.up_kBytes;
                    m_rows.back().down_kb += r.down_kBytes;
                    m_rows.back().mixed = m_rows.back().mixed && r.mixed;
                }
            }

            for (const auto& row : m_rows)
            {
                maxKB = std::max(maxKB, row.up_kb + row.down_kb);
            }
        }

        const double logMax = std::log10(static_cast<double>(maxKB) + 1.0);
        for (auto& row : m_rows)
        {
            const uint64_t tot = row.up_kb + row.down_kb;
            row.bar_color = PickTrafficColor(tot);
            if (tot == 0)
            {
                row.bar_ratio = 0.0;
            }
            else if (m_useLogScale && logMax > 0.0)
            {
                row.bar_ratio = std::clamp(std::log10(static_cast<double>(tot) + 1.0) / logMax, 0.0, 1.0);
            }
            else
            {
                row.bar_ratio = std::clamp(static_cast<double>(tot) / static_cast<double>(maxKB), 0.0, 1.0);
            }
        }

        SendMessageW(m_listView, WM_SETREDRAW, FALSE, 0);
        ListView_DeleteAllItems(m_listView);

        for (size_t i = 0; i < m_rows.size(); ++i)
        {
            const auto& row = m_rows[i];
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.iItem = static_cast<int>(i);
            item.pszText = const_cast<wchar_t*>(row.label.c_str());
            ListView_InsertItem(m_listView, &item);

            const std::wstring upStr = row.mixed ? L"-" : FormatKBytes(row.up_kb);
            const std::wstring downStr = row.mixed ? L"-" : FormatKBytes(row.down_kb);
            const std::wstring totStr = FormatKBytes(row.up_kb + row.down_kb);

            ListView_SetItemText(m_listView, static_cast<int>(i), 1, const_cast<wchar_t*>(upStr.c_str()));
            ListView_SetItemText(m_listView, static_cast<int>(i), 2, const_cast<wchar_t*>(downStr.c_str()));
            ListView_SetItemText(m_listView, static_cast<int>(i), 3, const_cast<wchar_t*>(totStr.c_str()));
        }

        SendMessageW(m_listView, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(m_listView, nullptr, TRUE);

        if (m_summaryLabel)
        {
            wchar_t sumBuf[128]{};
            swprintf_s(sumBuf, L"\u5171 %zu \u6761\u8bb0\u5f55  |  \u7d2f\u8ba1\u603b\u6d41\u91cf: %s",
                m_rows.size(), FormatKBytes(grandTotalKB).c_str());
            SetWindowTextW(m_summaryLabel, sumBuf);
            InvalidateRect(m_summaryLabel, nullptr, TRUE);
        }
    }

    void HistoryTrafficWindow::UpdateLayout()
    {
        RECT rc{};
        GetClientRect(m_hwnd, &rc);
        const int pad = ScaleDpi(10, m_dpi);
        const int topH = ScaleDpi(26, m_dpi);
        const int comboW = ScaleDpi(105, m_dpi);
        const int scaleW = ScaleDpi(110, m_dpi);

        if (m_viewCombo)
            MoveWindow(m_viewCombo, pad, pad, comboW, ScaleDpi(200, m_dpi), TRUE);
        if (m_scaleCombo)
            MoveWindow(m_scaleCombo, pad * 2 + comboW, pad, scaleW, ScaleDpi(200, m_dpi), TRUE);
        if (m_summaryLabel)
        {
            const int sx = pad * 3 + comboW + scaleW;
            MoveWindow(m_summaryLabel, sx, pad + ScaleDpi(4, m_dpi), std::max(0, static_cast<int>(rc.right) - sx - pad), topH, TRUE);
            InvalidateRect(m_summaryLabel, nullptr, TRUE);
        }

        if (m_listView)
        {
            const int listY = pad * 2 + topH;
            const int listW = std::max(0, static_cast<int>(rc.right) - pad * 2);
            const int listH = std::max(0, static_cast<int>(rc.bottom) - listY - pad);
            MoveWindow(m_listView, pad, listY, listW, listH, TRUE);

            const int colDate = std::min(ScaleDpi(145, m_dpi), listW * 3 / 11);
            const int colNum = std::min(ScaleDpi(100, m_dpi), listW * 2 / 11);
            const int scrollW = GetSystemMetrics(SM_CXVSCROLL) + ScaleDpi(6, m_dpi);
            const int colBar = std::max(ScaleDpi(80, m_dpi), listW - colDate - colNum * 3 - scrollW);

            ListView_SetColumnWidth(m_listView, 0, colDate);
            ListView_SetColumnWidth(m_listView, 1, colNum);
            ListView_SetColumnWidth(m_listView, 2, colNum);
            ListView_SetColumnWidth(m_listView, 3, colNum);
            ListView_SetColumnWidth(m_listView, 4, colBar);
        }
    }

    LRESULT HistoryTrafficWindow::HandleCustomDraw(NMLVCUSTOMDRAW* cd)
    {
        switch (cd->nmcd.dwDrawStage)
        {
        case CDDS_PREPAINT:
            return CDRF_NOTIFYITEMDRAW;
        case CDDS_ITEMPREPAINT:
            return CDRF_NOTIFYSUBITEMDRAW;
        case CDDS_ITEMPREPAINT | CDDS_SUBITEM:
            if (cd->iSubItem == 4)
            {
                const size_t idx = static_cast<size_t>(cd->nmcd.dwItemSpec);
                if (idx < m_rows.size())
                {
                    RECT subRect{};
                    ListView_GetSubItemRect(m_listView, static_cast<int>(idx), 4, LVIR_BOUNDS, &subRect);
                    HDC hdc = cd->nmcd.hdc;

                    // Always use clean window background on the chart column
                    FillRect(hdc, &subRect, GetSysColorBrush(COLOR_WINDOW));

                    // Draw colored proportional bar
                    const int margin = ScaleDpi(4, m_dpi);
                    const int availW = std::max(0, static_cast<int>(subRect.right - subRect.left) - margin * 2);
                    const int barW = static_cast<int>(std::round(availW * m_rows[idx].bar_ratio));
                    if (barW > 0 && subRect.bottom - subRect.top > margin * 2)
                    {
                        RECT barRect{
                            subRect.left + margin,
                            subRect.top + margin,
                            subRect.left + margin + barW,
                            subRect.bottom - margin
                        };
                        HBRUSH barBrush = CreateSolidBrush(m_rows[idx].bar_color);
                        FillRect(hdc, &barRect, barBrush);
                        DeleteObject(barBrush);
                    }
                    return CDRF_SKIPDEFAULT;
                }
            }
            return CDRF_DODEFAULT;
        default:
            return CDRF_DODEFAULT;
        }
    }

    LRESULT HistoryTrafficWindow::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
    {
        switch (msg)
        {
        case WM_CREATE:
        {
            m_font = CreateFontW(
                -MulDiv(9, static_cast<int>(m_dpi), 72),
                0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS,
                L"Microsoft YaHei UI");

            m_viewCombo = CreateWindowExW(
                0, WC_COMBOBOXW, nullptr,
                WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                0, 0, 100, 200, m_hwnd, reinterpret_cast<HMENU>(kIdViewCombo), m_hInst, nullptr);
            SendMessageW(m_viewCombo, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
            SendMessageW(m_viewCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u65e5\u89c6\u56fe"));
            SendMessageW(m_viewCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u5468\u89c6\u56fe"));
            SendMessageW(m_viewCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u6708\u89c6\u56fe"));
            SendMessageW(m_viewCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u5b63\u89c6\u56fe"));
            SendMessageW(m_viewCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u5e74\u89c6\u56fe"));
            SendMessageW(m_viewCombo, CB_SETCURSEL, static_cast<WPARAM>(m_viewMode), 0);

            m_scaleCombo = CreateWindowExW(
                0, WC_COMBOBOXW, nullptr,
                WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                0, 0, 100, 200, m_hwnd, reinterpret_cast<HMENU>(kIdScaleCombo), m_hInst, nullptr);
            SendMessageW(m_scaleCombo, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
            SendMessageW(m_scaleCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u5bf9\u6570\u6bd4\u4f8b"));
            SendMessageW(m_scaleCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"\u7ebf\u6027\u6bd4\u4f8b"));
            SendMessageW(m_scaleCombo, CB_SETCURSEL, m_useLogScale ? 0 : 1, 0);

            m_summaryLabel = CreateWindowExW(
                0, L"STATIC", L"",
                WS_CHILD | WS_VISIBLE | SS_RIGHT | SS_ENDELLIPSIS,
                0, 0, 200, 20, m_hwnd, nullptr, m_hInst, nullptr);
            SendMessageW(m_summaryLabel, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);

            m_listView = CreateWindowExW(
                WS_EX_CLIENTEDGE, WC_LISTVIEWW, nullptr,
                WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS,
                0, 0, 400, 300, m_hwnd, reinterpret_cast<HMENU>(kIdListView), m_hInst, nullptr);
            SendMessageW(m_listView, WM_SETFONT, reinterpret_cast<WPARAM>(m_font), TRUE);
            ListView_SetExtendedListViewStyle(m_listView, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_GRIDLINES);

            auto addCol = [&](int idx, const wchar_t* title, int fmt)
            {
                LVCOLUMNW col{};
                col.mask = LVCF_TEXT | LVCF_FMT | LVCF_WIDTH;
                col.fmt = fmt;
                col.cx = 100;
                col.pszText = const_cast<wchar_t*>(title);
                ListView_InsertColumn(m_listView, idx, &col);
            };
            addCol(0, L"\u65e5\u671f", LVCFMT_LEFT);
            addCol(1, L"\u4e0a\u4f20", LVCFMT_RIGHT);
            addCol(2, L"\u4e0b\u8f7d", LVCFMT_RIGHT);
            addCol(3, L"\u603b\u6d41\u91cf", LVCFMT_RIGHT);
            addCol(4, L"\u56fe\u8868", LVCFMT_LEFT);

            UpdateLayout();
            PopulateList();
            return 0;
        }
        case WM_SIZE:
            UpdateLayout();
            return 0;
        case WM_COMMAND:
            if (HIWORD(wParam) == CBN_SELCHANGE)
            {
                const UINT_PTR id = LOWORD(wParam);
                if (id == kIdViewCombo)
                {
                    int sel = static_cast<int>(SendMessageW(m_viewCombo, CB_GETCURSEL, 0, 0));
                    if (sel >= 0 && sel <= static_cast<int>(ViewMode::Year))
                    {
                        m_viewMode = static_cast<ViewMode>(sel);
                        PopulateList();
                    }
                }
                else if (id == kIdScaleCombo)
                {
                    int sel = static_cast<int>(SendMessageW(m_scaleCombo, CB_GETCURSEL, 0, 0));
                    m_useLogScale = (sel == 0);
                    PopulateList();
                }
            }
            return 0;
        case WM_NOTIFY:
        {
            auto* hdr = reinterpret_cast<NMHDR*>(lParam);
            if (hdr && hdr->idFrom == kIdListView && hdr->code == NM_CUSTOMDRAW)
            {
                return HandleCustomDraw(reinterpret_cast<NMLVCUSTOMDRAW*>(lParam));
            }
            return 0;
        }
        case WM_CTLCOLORSTATIC:
        {
            HDC hdc = reinterpret_cast<HDC>(wParam);
            SetBkMode(hdc, OPAQUE);
            SetBkColor(hdc, GetSysColor(COLOR_WINDOW));
            SetTextColor(hdc, GetSysColor(COLOR_WINDOWTEXT));
            return reinterpret_cast<LRESULT>(GetSysColorBrush(COLOR_WINDOW));
        }
        case WM_DESTROY:
            return 0;
        case WM_NCDESTROY:
        {
            HWND h = m_hwnd;
            m_hwnd = nullptr;
            if (h)
                SetWindowLongPtrW(h, GWLP_USERDATA, 0);
            delete this;
            return 0;
        }
        default:
            return DefWindowProcW(m_hwnd, msg, wParam, lParam);
        }
    }

    LRESULT CALLBACK HistoryTrafficWindow::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        HistoryTrafficWindow* self = nullptr;
        if (msg == WM_NCCREATE)
        {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = static_cast<HistoryTrafficWindow*>(cs->lpCreateParams);
            self->m_hwnd = hwnd;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
        }
        else
        {
            self = reinterpret_cast<HistoryTrafficWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }

        if (self)
            return self->HandleMessage(msg, wParam, lParam);
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}
