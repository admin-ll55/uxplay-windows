#include "borderlessvideo.h"

#include <windowsx.h>

#include <cwchar>
#include <cwctype>
#include <map>

namespace {

// Property that stores the original window procedure of a subclassed window.
constexpr wchar_t kOldProcProp[] = L"UxPlay.BorderlessOldProc";

// Resize grip width in logical pixels (scaled by the window's DPI).
constexpr int kResizeBorderLogical = 8;

// Smallest allowed window size in logical pixels.
constexpr int kMinWidthLogical = 320;
constexpr int kMinHeightLogical = 180;

bool containsCaseInsensitive(const wchar_t *haystack, const wchar_t *needle) {
    if (!haystack || !needle || !*needle) {
        return false;
    }

    for (const wchar_t *p = haystack; *p; ++p) {
        const wchar_t *a = p;
        const wchar_t *b = needle;
        while (*a && *b && towlower(*a) == towlower(*b)) {
            ++a;
            ++b;
        }
        if (!*b) {
            return true;
        }
    }
    return false;
}

UINT dpiForWindow(HWND hwnd) {
    // GetDpiForWindow is only available on Windows 10 1607+, so resolve it
    // dynamically and fall back to 96 DPI on older systems.
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using GetDpiForWindowFn = UINT (WINAPI *)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(
            GetProcAddress(user32, "GetDpiForWindow"));
        if (fn) {
            const UINT dpi = fn(hwnd);
            if (dpi) {
                return dpi;
            }
        }
    }
    return 96;
}

// Remembers the pre-snap rectangle of each vertically maximized window.
std::map<HWND, RECT> &verticalSnapRects() {
    static std::map<HWND, RECT> rects;
    return rects;
}

// Native-style vertical snap: grow the window to the full work-area height
// without changing its width or horizontal position. A second call restores
// the original rectangle.
void toggleVerticalMaximize(HWND hwnd) {
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return;
    }

    auto &saved = verticalSnapRects();
    auto it = saved.find(hwnd);

    if (it != saved.end()) {
        const RECT restored = it->second;
        SetWindowPos(hwnd, nullptr,
                     restored.left, restored.top,
                     restored.right - restored.left,
                     restored.bottom - restored.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        saved.erase(it);
        return;
    }

    RECT current;
    if (!GetWindowRect(hwnd, &current)) {
        return;
    }
    saved[hwnd] = current;

    const RECT work = info.rcWork;
    SetWindowPos(hwnd, nullptr,
                 current.left, work.top,
                 current.right - current.left,
                 work.bottom - work.top,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

bool coversFullMonitor(HWND hwnd) {
    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return false;
    }

    RECT rect;
    if (!GetWindowRect(hwnd, &rect)) {
        return false;
    }

    return rect.left <= info.rcMonitor.left &&
           rect.top <= info.rcMonitor.top &&
           rect.right >= info.rcMonitor.right &&
           rect.bottom >= info.rcMonitor.bottom;
}

LRESULT CALLBACK borderlessWndProc(
    HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {

    WNDPROC oldProc = reinterpret_cast<WNDPROC>(
        GetPropW(hwnd, kOldProcProp));

    switch (message) {
    case WM_NCHITTEST: {
        // While the sink is in fullscreen (e.g. after Alt+Enter), do not
        // intercept the mouse for moving or resizing.
        if (coversFullMonitor(hwnd)) {
            return HTCLIENT;
        }

        const UINT dpi = dpiForWindow(hwnd);
        const int border = MulDiv(kResizeBorderLogical, static_cast<int>(dpi), 96);

        POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        ScreenToClient(hwnd, &point);

        RECT client;
        GetClientRect(hwnd, &client);

        const bool onLeft = point.x >= 0 && point.x < border;
        const bool onRight = point.x < client.right &&
                             point.x >= client.right - border;
        const bool onTop = point.y >= 0 && point.y < border;
        const bool onBottom = point.y < client.bottom &&
                              point.y >= client.bottom - border;

        if (onTop && onLeft) return HTTOPLEFT;
        if (onTop && onRight) return HTTOPRIGHT;
        if (onBottom && onLeft) return HTBOTTOMLEFT;
        if (onBottom && onRight) return HTBOTTOMRIGHT;
        if (onLeft) return HTLEFT;
        if (onRight) return HTRIGHT;
        if (onTop) return HTTOP;
        if (onBottom) return HTBOTTOM;

        // Everywhere else acts like a caption bar: drag to move the window.
        return HTCAPTION;
    }

    case WM_GETMINMAXINFO: {
        const LRESULT result = CallWindowProcW(
            oldProc, hwnd, message, wParam, lParam);

        const UINT dpi = dpiForWindow(hwnd);
        auto *limits = reinterpret_cast<MINMAXINFO *>(lParam);
        const int minWidth = MulDiv(kMinWidthLogical, static_cast<int>(dpi), 96);
        const int minHeight = MulDiv(kMinHeightLogical, static_cast<int>(dpi), 96);
        if (limits->ptMinTrackSize.x < minWidth) {
            limits->ptMinTrackSize.x = minWidth;
        }
        if (limits->ptMinTrackSize.y < minHeight) {
            limits->ptMinTrackSize.y = minHeight;
        }
        return result;
    }

    case WM_NCLBUTTONDBLCLK:
        // Double-clicking the top or bottom resize border snaps the window
        // vertically, like a native window.
        if (wParam == HTTOP || wParam == HTBOTTOM) {
            toggleVerticalMaximize(hwnd);
            return 0;
        }
        return CallWindowProcW(oldProc, hwnd, message, wParam, lParam);

    case WM_DESTROY: {
        const LRESULT result = CallWindowProcW(
            oldProc, hwnd, message, wParam, lParam);
        verticalSnapRects().erase(hwnd);
        RemovePropW(hwnd, kOldProcProp);
        return result;
    }

    default:
        return CallWindowProcW(oldProc, hwnd, message, wParam, lParam);
    }
}

struct EnumContext {
    DWORD processId;
};

BOOL CALLBACK enumVideoWindowsProc(HWND hwnd, LPARAM lParam) {
    const auto *context = reinterpret_cast<const EnumContext *>(lParam);

    DWORD windowPid = 0;
    GetWindowThreadProcessId(hwnd, &windowPid);
    if (windowPid != context->processId || !IsWindowVisible(hwnd)) {
        return TRUE;
    }

    wchar_t className[256] = {};
    wchar_t windowTitle[512] = {};
    GetClassNameW(hwnd, className, ARRAYSIZE(className));
    GetWindowTextW(hwnd, windowTitle, ARRAYSIZE(windowTitle));

    // GStreamer sink windows use classes such as "GstD3D11VideoSink" or
    // "GstD3D12VideoSink". Some builds instead title their window
    // "Direct3D... renderer". Qt windows (class starting with "Qt") and any
    // other window are left untouched.
    bool isVideoWindow = wcsncmp(className, L"Gst", 3) == 0;
    if (!isVideoWindow &&
        containsCaseInsensitive(windowTitle, L"direct") &&
        containsCaseInsensitive(windowTitle, L"renderer")) {
        isVideoWindow = true;
    }

    if (isVideoWindow) {
        applyBorderlessVideoWindow(hwnd);
    }
    return TRUE;
}

} // namespace

void applyBorderlessVideoWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }

    // The presence of the property means this window is already subclassed.
    if (GetPropW(hwnd, kOldProcProp) != nullptr) {
        return;
    }

    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    style &= ~(WS_CAPTION | WS_THICKFRAME | WS_SYSMENU |
               WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_DLGFRAME);
    style |= WS_POPUP;
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);

    LONG_PTR exStyle = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    exStyle &= ~(WS_EX_WINDOWEDGE | WS_EX_CLIENTEDGE |
                 WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, exStyle);

    // Make sure double-click notifications are delivered for the border.
    LONG_PTR classStyle = GetWindowLongPtrW(hwnd, GCL_STYLE);
    if ((classStyle & CS_DBLCLKS) == 0) {
        SetWindowLongPtrW(hwnd, GCL_STYLE, classStyle | CS_DBLCLKS);
    }

    // Recalculate the frame without changing position, size, z-order or focus.
    SetWindowPos(hwnd, nullptr, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER |
                 SWP_NOACTIVATE | SWP_FRAMECHANGED);

    // Store the current procedure before installing the subclass so the new
    // window procedure can never be invoked without the old one being known.
    const LONG_PTR oldProc = GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
    SetPropW(hwnd, kOldProcProp, reinterpret_cast<HANDLE>(oldProc));
    SetWindowLongPtrW(hwnd, GWLP_WNDPROC,
                      reinterpret_cast<LONG_PTR>(borderlessWndProc));
}

void applyBorderlessToProcessVideoWindows(DWORD processId) {
    EnumContext context{processId};
    EnumWindows(enumVideoWindowsProc, reinterpret_cast<LPARAM>(&context));
}
