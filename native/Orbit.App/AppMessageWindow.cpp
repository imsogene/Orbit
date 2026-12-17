#include "pch.h"
#include "AppMessageWindow.h"

#include <shellapi.h>

#include "resource.h"

#pragma comment(lib, "shell32.lib")

namespace orbit::app {
namespace {

constexpr wchar_t kClass[] = L"Orbit.Native.AppMessageWindow";
constexpr wchar_t kMutex[] = L"Local\\Orbit.Native.SingleInstance";
constexpr wchar_t kShared[] = L"Local\\Orbit.Native.MessageWindow";
constexpr UINT WM_TRAY = WM_APP + 1;
constexpr UINT WM_SHOW_ORBIT = WM_APP + 2;
constexpr UINT kTrayId = 1;
enum : UINT { kMenuOpen = 1, kMenuQuit = 3 };

HANDLE g_mutex = nullptr;    // held for the life of the process
HANDLE g_mapping = nullptr;  // holds the message window's handle for a second copy to find

void publish(HWND hwnd) {
    g_mapping = ::CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, sizeof(UINT64), kShared);
    if (!g_mapping) return;
    if (auto* p = static_cast<UINT64*>(::MapViewOfFile(g_mapping, FILE_MAP_WRITE, 0, 0, sizeof(UINT64)))) {
        *p = reinterpret_cast<UINT64>(hwnd);
        ::UnmapViewOfFile(p);
    }
}

}  // namespace

bool AppMessageWindow::claim_single_instance() {
    g_mutex = ::CreateMutexW(nullptr, TRUE, kMutex);
    if (g_mutex && ::GetLastError() != ERROR_ALREADY_EXISTS) {
        return true;
    }
    // Another copy is running: ask its message window to bring Orbit forward.
    if (HANDLE m = ::OpenFileMappingW(FILE_MAP_READ, FALSE, kShared)) {
        if (auto* p = static_cast<const UINT64*>(::MapViewOfFile(m, FILE_MAP_READ, 0, 0, sizeof(UINT64)))) {
            const HWND other = reinterpret_cast<HWND>(*p);
            ::UnmapViewOfFile(p);
            if (other && ::IsWindow(other)) {
                DWORD pid = 0;
                ::GetWindowThreadProcessId(other, &pid);
                ::AllowSetForegroundWindow(pid);   // (we were just started by the user, so we may pass it on)
                ::PostMessageW(other, WM_SHOW_ORBIT, 0, 0);
            }
        }
        ::CloseHandle(m);
    }
    return false;
}

bool AppMessageWindow::another_running() {
    if (HANDLE m = ::OpenMutexW(SYNCHRONIZE, FALSE, kMutex)) {
        ::CloseHandle(m);
        return true;
    }
    return false;
}

AppMessageWindow::AppMessageWindow(Callbacks callbacks) : cb_(std::move(callbacks)) {
    WNDCLASSEXW wc{sizeof wc};
    wc.lpfnWndProc = &AppMessageWindow::proc;
    wc.hInstance = ::GetModuleHandleW(nullptr);
    wc.lpszClassName = kClass;
    ::RegisterClassExW(&wc);
    // A top-level hidden window, not HWND_MESSAGE: Explorer's "TaskbarCreated" broadcast (to put the
    // tray icon back after Explorer restarts) only reaches top-level windows.
    hwnd_ = ::CreateWindowExW(WS_EX_TOOLWINDOW, kClass, L"Orbit", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr,
                              wc.hInstance, this);
    winrt::check_bool(hwnd_ != nullptr);
    taskbar_created_ = ::RegisterWindowMessageW(L"TaskbarCreated");
    publish(hwnd_);
}

AppMessageWindow::~AppMessageWindow() {
    show_tray(false);
    if (hwnd_) ::DestroyWindow(hwnd_);
    if (g_mapping) ::CloseHandle(g_mapping);
    g_mapping = nullptr;
}

void AppMessageWindow::show_tray(bool show) {
    NOTIFYICONDATAW nid{sizeof nid};
    nid.hWnd = hwnd_;
    nid.uID = kTrayId;
    if (!show) {
        if (tray_shown_) ::Shell_NotifyIconW(NIM_DELETE, &nid);
        tray_shown_ = false;
        return;
    }
    if (tray_shown_) return;
    nid.uFlags = NIF_ICON | NIF_TIP | NIF_MESSAGE | NIF_SHOWTIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = static_cast<HICON>(::LoadImageW(::GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_ORBIT), IMAGE_ICON,
                                                ::GetSystemMetrics(SM_CXSMICON), ::GetSystemMetrics(SM_CYSMICON),
                                                LR_DEFAULTCOLOR | LR_SHARED));
    wcscpy_s(nid.szTip, L"Orbit");
    if (::Shell_NotifyIconW(NIM_ADD, &nid)) {
        nid.uVersion = NOTIFYICON_VERSION_4;
        ::Shell_NotifyIconW(NIM_SETVERSION, &nid);
        tray_shown_ = true;
    }
}

void AppMessageWindow::notify(const std::wstring& title, const std::wstring& text) {
    show_tray(true);
    if (!tray_shown_) return;
    NOTIFYICONDATAW nid{sizeof nid};
    nid.hWnd = hwnd_;
    nid.uID = kTrayId;
    nid.uFlags = NIF_INFO;
    wcsncpy_s(nid.szInfoTitle, title.c_str(), _TRUNCATE);
    wcsncpy_s(nid.szInfo, text.c_str(), _TRUNCATE);
    nid.dwInfoFlags = NIIF_INFO | NIIF_RESPECT_QUIET_TIME;
    ::Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void AppMessageWindow::menu() {
    HMENU m = ::CreatePopupMenu();
    ::AppendMenuW(m, MF_STRING, kMenuOpen, L"Open Orbit");
    ::AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    ::AppendMenuW(m, MF_STRING, kMenuQuit, L"Quit");
    ::SetMenuDefaultItem(m, kMenuOpen, FALSE);
    POINT pt{};
    ::GetCursorPos(&pt);
    ::SetForegroundWindow(hwnd_);   // (so the menu closes when you click elsewhere)
    const UINT cmd = ::TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON, pt.x, pt.y, hwnd_, nullptr);
    ::DestroyMenu(m);
    if (cmd == kMenuOpen && cb_.open) cb_.open();
    if (cmd == kMenuQuit && cb_.quit) cb_.quit();
}

LRESULT CALLBACK AppMessageWindow::proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        ::SetWindowLongPtrW(hwnd, GWLP_USERDATA,
                            reinterpret_cast<LONG_PTR>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams));
    }
    auto* self = reinterpret_cast<AppMessageWindow*>(::GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (self) {
        if (msg == WM_SHOW_ORBIT) {
            if (self->cb_.open) self->cb_.open();
            return 0;
        }
        if (msg == WM_TRAY) {
            switch (LOWORD(lp)) {   // (NOTIFYICON_VERSION_4: the event is in the low word)
                case NIN_SELECT:
                case NIN_KEYSELECT:
                    if (self->cb_.open) self->cb_.open();
                    break;
                case WM_CONTEXTMENU:
                    self->menu();
                    break;
                default:
                    break;
            }
            return 0;
        }
        if (msg == self->taskbar_created_ && self->tray_shown_) {   // Explorer restarted: add the icon again
            self->tray_shown_ = false;
            self->show_tray(true);
            return 0;
        }
    }
    return ::DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace orbit::app
