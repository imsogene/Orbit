#pragma once
// A hidden message-only window owned by the UI thread. It
//   - keeps the notification-area (tray) icon: click opens Orbit, right-click shows Open / Quit;
//   - makes Orbit single-instance: the first copy publishes this window's handle; a second copy
//     asks it to come forward (a message), then exits.
#include <functional>
#include <string>

namespace orbit::app {

class AppMessageWindow {
public:
    struct Callbacks {
        std::function<void()> open;   // bring the window back (tray click, second launch)
        std::function<void()> quit;   // the tray menu's Quit
    };

    // Returns false if another Orbit is already running (it was asked to come forward): exit then.
    static bool claim_single_instance();
    // Whether an Orbit window is open now (without asking it to come forward).
    static bool another_running();

    explicit AppMessageWindow(Callbacks callbacks);   // UI thread
    ~AppMessageWindow();
    AppMessageWindow(const AppMessageWindow&) = delete;
    AppMessageWindow& operator=(const AppMessageWindow&) = delete;

    void show_tray(bool show);
    // A Windows notification from Orbit's tray icon (shown for it when it was hidden). UI thread.
    void notify(const std::wstring& title, const std::wstring& text);
    bool tray_shown() const { return tray_shown_; }

private:
    static LRESULT CALLBACK proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);
    void menu();

    Callbacks cb_;
    HWND hwnd_ = nullptr;
    bool tray_shown_ = false;
    UINT taskbar_created_ = 0;
};

}  // namespace orbit::app
