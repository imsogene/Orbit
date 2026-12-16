#pragma once

#include "MainWindow.g.h"

namespace winrt::Orbit::implementation
{
    struct MainWindow : MainWindowT<MainWindow>
    {
        MainWindow();

        hstring VersionText();

    private:
        void PlaceWindow();
    };
}

namespace winrt::Orbit::factory_implementation
{
    struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow>
    {
    };
}
