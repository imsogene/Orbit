#pragma once

#include "MainWindow.g.h"

#include <memory>
#include <string>
#include <vector>

#include "PlanetHost.h"

namespace winrt::Orbit::implementation
{
    struct MainWindow : MainWindowT<MainWindow>
    {
        MainWindow();
        void InitializeComponent();

        hstring VersionText();
        void PlanetPicker_SelectionChanged(winrt::Windows::Foundation::IInspectable const& sender,
                                           winrt::Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);

    private:
        void PlaceWindow();
        void StartPlanets();

        std::unique_ptr<::orbit::app::PlanetHost> m_planets;
        std::vector<std::wstring> m_planetIds;
    };
}

namespace winrt::Orbit::factory_implementation
{
    struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow>
    {
    };
}
