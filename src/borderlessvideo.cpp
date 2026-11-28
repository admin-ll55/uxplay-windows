#include "borderlessvideo.h"

#include <windowsx.h>

#include <algorithm>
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

// The GStreamer sink window lives on its own thread while this module is
// driven from the GUI thread timer, so every shared container is guarded by
// this critical section.
CRITICAL_SECTION &stateLock() {
    static CRITICAL_SECTION lock = [] {
        CRITICAL_SECTION created;
        InitializeCriticalSection(&created);
        return created;
    }();
    return lock;
}

struct StateLockGuard {
    StateLockGuard() { EnterCriticalSection(&stateLock()); }
    ~StateLockGuard() { LeaveCriticalSection(&stateLock()); }
};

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

// Native video pixel size of each window, used to lock its aspect ratio.
std::map<HWND, SIZE> &videoNativeSizes() {
    static std::map<HWND, SIZE> sizes;
    return sizes;
}

// Windows currently inside an interactive move/resize modal loop.
std::map<HWND, bool> &sizeMoveActive() {
    static std::map<HWND, bool> active;
    return active;
}

bool isSizeMoveActive(HWND hwnd) {
    StateLockGuard guard;
    auto &map = sizeMoveActive();
    auto it = map.find(hwnd);
    return it != map.end() && it->second;
}

bool isVerticallySnapped(HWND hwnd) {
    StateLockGuard guard;
    return verticalSnapRects().count(hwnd) != 0;
}

// Adjusts a window rectangle so its client area matches the video's aspect
// ratio. "edge" is the WMSZ_* drag handle supplied with WM_SIZING.
void constrainRectToVideoAspect(RECT *rect, UINT edge, const SIZE &video) {
    const long width = rect->right - rect->left;
    const long height = rect->bottom - rect->top;
    if (width <= 0 || height <= 0) {
        return;
    }

    long newWidth = width;
    long newHeight = height;

    if (edge == WMSZ_LEFT || edge == WMSZ_RIGHT) {
        // Pure horizontal drag: keep the width and derive the height.
        newHeight = MulDiv(width, video.cy, video.cx);
    } else {
        // Vertical or corner drag: keep the height and derive the width.
        newWidth = MulDiv(height, video.cx, video.cy);
    }

    switch (edge) {
    case WMSZ_TOP:
    case WMSZ_TOPLEFT:
    case WMSZ_TOPRIGHT:
        rect->top = rect->bottom - newHeight;
        break;
    default:
        rect->bottom = rect->top + newHeight;
        break;
    }

    switch (edge) {
    case WMSZ_LEFT:
    case WMSZ_TOPLEFT:
    case WMSZ_BOTTOMLEFT:
        rect->left = rect->right - newWidth;
        break;
    default:
        rect->right = rect->left + newWidth;
        break;
    }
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

    bool restore = false;
    RECT restored{};
    RECT current;
    if (!GetWindowRect(hwnd, &current)) {
        return;
    }

    {
        StateLockGuard guard;
        auto &saved = verticalSnapRects();
        auto it = saved.find(hwnd);
        if (it != saved.end()) {
            restore = true;
            restored = it->second;
            saved.erase(it);
        } else {
            saved[hwnd] = current;
        }
    }

    if (restore) {
        SetWindowPos(hwnd, nullptr,
                     restored.left, restored.top,
                     restored.right - restored.left,
                     restored.bottom - restored.top,
                     SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        return;
    }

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

// Resizes the window so its client area matches the video aspect ratio if
// black bars would otherwise be visible. Never touches a window that is
// fullscreen, vertically snapped, or currently being dragged/resized.
void correctVideoWindowAspect(HWND hwnd) {
    SIZE video{};
    {
        StateLockGuard guard;
        auto it = videoNativeSizes().find(hwnd);
        if (it == videoNativeSizes().end()) {
            return;
        }
        video = it->second;
    }

    if (video.cx <= 0 || video.cy <= 0 ||
        coversFullMonitor(hwnd) ||
        isVerticallySnapped(hwnd) ||
        isSizeMoveActive(hwnd)) {
        return;
    }

    RECT window;
    if (!GetWindowRect(hwnd, &window)) {
        return;
    }
    const int width = window.right - window.left;
    const int height = window.bottom - window.top;

    HMONITOR monitor = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return;
    }
    const RECT work = info.rcWork;
    const int workWidth = work.right - work.left;
    const int workHeight = work.bottom - work.top;

    int targetWidth = MulDiv(height, video.cx, video.cy);
    int targetHeight = height;
    if (targetWidth > workWidth) {
        targetWidth = width;
        targetHeight = MulDiv(width, video.cy, video.cx);
        if (targetHeight > workHeight) {
            targetHeight = workHeight;
            targetWidth = MulDiv(targetHeight, video.cx, video.cy);
        }
    }

    if (targetWidth == width && targetHeight == height) {
        return;
    }

    int left = window.left + (width - targetWidth) / 2;
    int top = window.top + (height - targetHeight) / 2;
    left = (std::max)(left, static_cast<int>(work.left));
    top = (std::max)(top, static_cast<int>(work.top));
    if (left + targetWidth > work.right) {
        left = work.right - targetWidth;
    }
    if (top + targetHeight > work.bottom) {
        top = work.bottom - targetHeight;
    }

    SetWindowPos(hwnd, nullptr, left, top, targetWidth, targetHeight,
                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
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

    case WM_ENTERSIZEMOVE: {
        StateLockGuard guard;
        sizeMoveActive()[hwnd] = true;
        break;
    }

    case WM_EXITSIZEMOVE: {
        StateLockGuard guard;
        sizeMoveActive()[hwnd] = false;
        break;
    }

    case WM_SIZING: {
        SIZE video{};
        bool known = false;
        {
            StateLockGuard guard;
            auto it = videoNativeSizes().find(hwnd);
            if (it != videoNativeSizes().end()) {
                known = true;
                video = it->second;
            }
        }
        if (known) {
            constrainRectToVideoAspect(
                reinterpret_cast<RECT *>(lParam),
                static_cast<UINT>(wParam), video);
            return TRUE;
        }
        break;
    }

    case WM_SIZE: {
        StateLockGuard guard;
        // A programmatic resize (e.g. the sink sizing itself to the video)
        // tells us the native video dimensions. Interactive resizes are
        // already aspect-locked, and vertical snaps are intentional, so
        // both are ignored here.
        if (wParam != SIZE_MINIMIZED &&
            !sizeMoveActive()[hwnd] &&
            !verticalSnapRects().count(hwnd)) {
            videoNativeSizes()[hwnd] = SIZE{
                static_cast<LONG>(LOWORD(lParam)),
                static_cast<LONG>(HIWORD(lParam))};
        }
        break;
    }

    case WM_DESTROY: {
        const LRESULT result = CallWindowProcW(
            oldProc, hwnd, message, wParam, lParam);
        StateLockGuard guard;
        verticalSnapRects().erase(hwnd);
        videoNativeSizes().erase(hwnd);
        sizeMoveActive().erase(hwnd);
        RemovePropW(hwnd, kOldProcProp);
        return result;
    }

    default:
        return CallWindowProcW(oldProc, hwnd, message, wParam, lParam);
    }

    return CallWindowProcW(oldProc, hwnd, message, wParam, lParam);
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

    // GStreamer sink windows use classes such as "GSTD3D11". Some builds
    // instead title their window "Direct3D... renderer". Qt windows (class
    // starting with "Qt") and any other window are left untouched.
    bool isVideoWindow = wcsncmp(className, L"Gst", 3) == 0;
    if (!isVideoWindow &&
        containsCaseInsensitive(windowTitle, L"direct") &&
        containsCaseInsensitive(windowTitle, L"renderer")) {
        isVideoWindow = true;
    }

    if (isVideoWindow) {
        applyBorderlessVideoWindow(hwnd);
        // Remove any letterbox/pillarbox area so only the video is shown.
        correctVideoWindowAspect(hwnd);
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

    // The sink sizes its window to the video dimensions on show, so adopt
    // the current client rect as the initial native video size.
    RECT client;
    if (GetClientRect(hwnd, &client) && client.right > 0 && client.bottom > 0) {
        StateLockGuard guard;
        videoNativeSizes()[hwnd] = SIZE{client.right, client.bottom};
    }
}

void applyBorderlessToProcessVideoWindows(DWORD processId) {
    EnumContext context{processId};
    EnumWindows(enumVideoWindowsProc, reinterpret_cast<LPARAM>(&context));
}
