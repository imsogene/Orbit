#pragma once
// What the shell shows, ported word for word from the Python app (driver_updater.py): the sections
// and their pages (SECTIONS, SUB_LABELS), each page's planet, heading and start label (the scan
// orbs' PLANET / HERO / START_LABEL), its description (PAGE_HINTS), its poem (PLANET_POEMS), the
// section colours (SECTION_TINTS), and the About panel's planets and credits.
#include <array>
#include <cstdint>
#include <string_view>

namespace orbit::app {

struct Rgb8 {
    std::uint8_t r, g, b;
};

struct SectionInfo {
    std::wstring_view name;     // "Clean"
    std::wstring_view glyph;    // Segoe Fluent Icons glyph for the sidebar
    Rgb8 dark, light;           // the page colour in each theme (SECTION_TINTS)
    std::wstring_view summary;  // what it holds (HOLE_PLANETS' lines)
};

struct PageInfo {
    std::wstring_view key;       // the Python app's page name ("Startup Apps")
    std::wstring_view section;   // "Apps"
    std::wstring_view label;     // the tab's label ("Startup")
    std::wstring_view planet;    // renderer id ("moon")
    std::wstring_view hero;      // the line under the planet before a scan (none: the page has its own layout)
    std::wstring_view start;     // the start button (none: Status has no scan)
    std::wstring_view hint;      // what the page is for (PAGE_HINTS)
    std::wstring_view poem;      // PLANET_POEMS (two lines)
};

inline constexpr std::array<SectionInfo, 6> kSections{{
    {L"Clean", L"", {0x1b, 0x23, 0x38}, {0xe8, 0xed, 0xf7}, L"Free up space: caches, temp files and old installers"},
    {L"Apps", L"", {0x2a, 0x1b, 0x1b}, {0xf6, 0xec, 0xea},
     L"Uninstall programs, keep them up to date and choose what starts with Windows"},
    {L"Drivers", L"", {0x11, 0x2a, 0x2c}, {0xe4, 0xf1, 0xf1}, L"Check your hardware's drivers"},
    {L"Optimize", L"", {0x3a, 0x26, 0x18}, {0xf5, 0xec, 0xe3},
     L"See what fills your drives, maintenance and the shutdown timer"},
    {L"Insights", L"", {0x24, 0x1c, 0x36}, {0xee, 0xe9, 0xf6},
     L"Why it crashed, what slows startup, who used your camera, hardware health"},
    {L"Status", L"", {0x2b, 0x26, 0x19}, {0xf4, 0xef, 0xe1},
     L"Your PC live: health, processor, memory, drives and programs"},
}};
// Pages without a section (Settings, the Orbit view): the near-black of the Orbit page, in both themes.
inline constexpr Rgb8 kNoSectionTint{0x06, 0x06, 0x09};

inline constexpr std::array<PageInfo, 17> kPages{{
    {L"Cleanup", L"Clean", L"Cleanup", L"ocean", L"Make some room", L"Scan now",
     L"Free up space: temp files, caches, the Recycle Bin and more.",
     L"The tide draws back across the sand,\nand leaves a clean and open strand."},
    {L"Purge", L"Clean", L"Purge", L"pluto", L"Clear project leftovers", L"Scan projects",
     L"Find build folders (node_modules, bin, obj) left in old projects.",
     L"The house is built, the scaffolds stay;\nlet the frost and wind take them away."},
    {L"Installers", L"Clean", L"Installers", L"rock", L"Clear old installers", L"Find installers",
     L"Find setup files left in Downloads, Desktop and Documents after installing.",
     L"The crates remain long after the move;\nlet them go: there's nothing left to prove."},
    {L"Uninstaller", L"Apps", L"Uninstall", L"rust", L"Your programs", L"Scan",
     L"Remove programs, then clear what they leave behind.",
     L"Red winds sweep the quiet plain;\nwhat you let go won't weigh again."},
    {L"Programs", L"Apps", L"Updates", L"venus", L"Keep it up to date", L"Scan Programs",
     L"Newer versions of your apps, Python, Node.js, .NET and Visual C++.",
     L"Old stone wears and new stone stays;\nkeep each program in step with the days."},
    {L"Startup Apps", L"Apps", L"Startup", L"moon", L"A quicker start", L"Scan",
     L"Choose which apps start when you sign in, or delay them.",
     L"The moon climbs slowly, calm and slight;\nonly the few you choose take flight."},
    {L"Move", L"Apps", L"Move", L"iapetus", L"Moving to a new PC?", L"Start the move",
     L"Moving to a new PC: save your apps here, reinstall them there.",
     L"One face in shadow, one in light;\ncarry your world from old to bright."},
    {L"Drivers", L"Drivers", L"Drivers", L"ice", L"Check your drivers", L"Scan Drivers",
     L"Look for newer drivers for your hardware, with a restore point first.",
     L"Beneath the ice the rivers run;\nwhen every part's in tune, they move as one."},
    {L"Analyze", L"Optimize", L"Analyze", L"jupiter", L"See what fills your drives", L"Analyze",
     L"See what fills your drives, folder by folder.",
     L"The giant's storms are wide and slow;\nfind what has grown, and let it go."},
    {L"Registry", L"Optimize", L"Registry", L"saturn", L"Clear registry leftovers", L"Scan registry",
     L"Clear registry entries left by removed programs, with a backup first.",
     L"Saturn sweeps its rings of stray debris;\nonly what belongs keeps turning free."},
    {L"Maintenance", L"Optimize", L"Maintenance", L"neptune", L"Tune up Windows", L"Optimize",
     L"Refresh Windows' caches, trim your SSDs and free up memory in one go.",
     L"Oil the gears and sweep the floor;\nthe old machine runs as before."},
    {L"Shutdown Scheduler", L"Optimize", L"Shutdown", L"moon", L"", L"Arm Schedule",
     L"Shut down, restart, sleep or hibernate at a time you choose.",
     L"The moon keeps watch across the night;\nat the hour you choose, it dims the light."},
    {L"Crashes", L"Insights", L"Crashes", L"io", L"Why did my PC crash?", L"Investigate",
     L"Why your PC crashed: blue screens, restarts, hardware errors and app crashes, explained.",
     L"Beneath the sulphur, fires break through;\nfollow the smoke and find what's true."},
    {L"Boot", L"Insights", L"Boot", L"europa", L"What slows my startup?", L"Read my boots",
     L"How long your boots take, and exactly what slows them down.",
     L"Under the ice the ocean wakes;\ncount each second the morning takes."},
    {L"Privacy", L"Insights", L"Privacy", L"ganymede", L"Who used my camera?", L"Check",
     L"Which apps used your camera, microphone, location and screen capture, and when.",
     L"The largest moon keeps every trace;\nsee who looked out, and from which place."},
    {L"Health", L"Insights", L"Health", L"callisto", L"How healthy is my hardware?", L"Check health",
     L"Your drives' wear and temperature, and your battery's capacity.",
     L"The oldest face, worn but whole;\nread every scar and know its toll."},
    {L"Status", L"Status", L"Status", L"sun", L"", L"View",
     L"Your PC live: processor, memory, drives, network and programs.",
     L"One steady light that never sleeps;\nit shows the pulse your PC keeps."},
}};

// Extra words the search finds each page by (PAGE_KEYWORDS).
struct PageWords {
    std::wstring_view key, words;
};
inline constexpr std::array<PageWords, 13> kPageWords{{
    {L"Crashes", L"crash crashes blue screen bsod freeze restart stability whea hardware error why detective"},
    {L"Boot", L"boot startup slow start time seconds faster boot story"},
    {L"Privacy", L"privacy camera webcam microphone mic location screen capture spy who used radar"},
    {L"Health", L"health ssd drive disk wear temperature smart battery hardware lifespan"},
    {L"Move", L"move new pc transfer migrate apps reinstall export import backup computer"},
    {L"Drivers", L"driver windows update hardware wifi wi-fi intel nvidia amd realtek bluetooth audio graphics"},
    {L"Programs", L"apps applications software winget update upgrade"},
    {L"Cleanup", L"clean cleaner junk temp cache disk space free recycle bin cookies"},
    {L"Uninstaller", L"uninstall remove delete apps programs"},
    {L"Shutdown Scheduler", L"shutdown timer schedule turn off power"},
    {L"Startup Apps", L"startup boot autostart login"},
    {L"Status", L"cpu memory ram disk network temperature performance usage"},
    {L"Settings", L"theme dark light glass blur appearance about"},
}};

struct AboutPlanet {
    std::wstring_view planet, name;
    Rgb8 colour;
    std::wstring_view poem;
};

inline constexpr std::array<AboutPlanet, 16> kAboutPlanets{{
    {L"ocean", L"Earth", {0x5b, 0x9b, 0xd8}, L"The tide draws back across the sand,\nand leaves a clean and open strand."},
    {L"ice", L"Uranus", {0x7c, 0xc9, 0xd4}, L"Beneath the ice the rivers run;\nwhen every part's in tune, they move as one."},
    {L"rust", L"Mars", {0xcf, 0x64, 0x48}, L"Red winds sweep the quiet plain;\nwhat you let go won't weigh again."},
    {L"venus", L"Venus", {0xe2, 0xbd, 0x7f}, L"Old stone wears and new stone stays;\nkeep each program in step with the days."},
    {L"rock", L"Mercury", {0xa3, 0xa0, 0x9b}, L"The crates remain long after the move;\nlet them go: there's nothing left to prove."},
    {L"moon", L"Moon", {0xc7, 0xc3, 0xbb}, L"The moon climbs slowly, calm and slight;\nonly the few you choose take flight."},
    {L"jupiter", L"Jupiter", {0xd6, 0xa0, 0x6c}, L"The giant's storms are wide and slow;\nfind what has grown, and let it go."},
    {L"saturn", L"Saturn", {0xe0, 0xc4, 0x8c}, L"Saturn sweeps its rings of stray debris;\nonly what belongs keeps turning free."},
    {L"pluto", L"Pluto", {0xd2, 0xa9, 0x8f}, L"The house is built, the scaffolds stay;\nlet the frost and wind take them away."},
    {L"neptune", L"Neptune", {0x6f, 0x8f, 0xf0}, L"Oil the gears and sweep the floor;\nthe old machine runs as before."},
    {L"io", L"Io", {0xd9, 0xb5, 0x4e}, L"Beneath the sulphur, fires break through;\nfollow the smoke and find what's true."},
    {L"europa", L"Europa", {0xd8, 0xc2, 0xb0}, L"Under the ice the ocean wakes;\ncount each second the morning takes."},
    {L"ganymede", L"Ganymede", {0xa5, 0x9c, 0x90}, L"The largest moon keeps every trace;\nsee who looked out, and from which place."},
    {L"callisto", L"Callisto", {0x7d, 0x6e, 0x5e}, L"The oldest face, worn but whole;\nread every scar and know its toll."},
    {L"iapetus", L"Iapetus", {0xb3, 0x9b, 0x84}, L"One face in shadow, one in light;\ncarry your world from old to bright."},
    {L"sun", L"Sun", {0xe8, 0xb5, 0x4a}, L"One steady light that never sleeps;\nit shows the pulse your PC keeps."},
}};

inline constexpr std::wstring_view kAboutTagline = L"A small world turning, calm and true;\na quiet keeper watching over you.";
inline constexpr std::wstring_view kAboutCredits =
    L"Planet maps: Solar System Scope (solarsystemscope.com), CC BY 4.0, from NASA data. "
    L"Earth: NASA Blue Marble. "
    L"Pluto: NASA / Johns Hopkins APL / Southwest Research Institute (New Horizons). "
    L"Mercury: NASA / Johns Hopkins APL / Carnegie Institution of Washington (MESSENGER). "
    L"Moon: NASA's Scientific Visualization Studio, CGI Moon Kit (Lunar Reconnaissance Orbiter). "
    L"Io, Europa, Ganymede, Callisto, Iapetus: NASA / JPL / USGS (Voyager, Galileo, Cassini). "
    L"Black hole: NASA Goddard Space Flight Center / Jeremy Schnittman (recoloured).";

}  // namespace orbit::app
