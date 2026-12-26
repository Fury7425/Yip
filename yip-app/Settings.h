#pragma once

// Plain C++ settings model. Persisted as JSON at
// %LOCALAPPDATA%\Yip\settings.json. Not a WinRT runtimeclass — the dialog
// reads/writes individual fields directly.

#include <filesystem>
#include <functional>
#include <string>

namespace yip {
struct Settings {
    std::filesystem::path output_folder;
    uint32_t sample_rate{48000};
    uint16_t channels{2};

    // Container, as yip::audiofmt::kWav / kFlac / kMp3 / kM4a.
    uint16_t format{0};
    // WAV: 16, 24 or 32 (float). FLAC: 16 or 24. Unused by MP3 and M4A.
    uint16_t bit_depth{32};
    // MP3 and M4A bitrate. Unused by WAV and FLAC.
    uint16_t bitrate_kbps{192};

    // Global start/stop hotkey. Modifiers are the Win32 MOD_* bitmask
    // (MOD_ALT=0x1, MOD_CONTROL=0x2, MOD_SHIFT=0x4, MOD_WIN=0x8); vk is a
    // virtual-key code. Default: Ctrl+Alt+R.
    uint32_t hotkey_mods{0x2 | 0x1};
    uint32_t hotkey_vk{0x52};  // 'R'

    // Recording indicator. `pill_dot` shrinks the collapsed pill to the
    // recording light alone (a tap still opens the full controls);
    // `pill_bottom` hangs it above the bottom of the work area instead of
    // below the top. Both follow a save live, mid-take included.
    bool pill_dot{false};
    bool pill_bottom{false};
    // Off: no pill at all, takes included. A change lands live, mid-take too.
    bool show_indicator{true};

    // Endpoint id of the input the user last picked. Empty until they pick
    // one; kept while that device is unplugged, so it is chosen again when it
    // comes back.
    std::wstring input_device;

    // Where the main window last was, in physical pixels. A zero size means it
    // has never been saved.
    int32_t window_x{0};
    int32_t window_y{0};
    int32_t window_w{0};
    int32_t window_h{0};

    // Returns the path to the settings file, creating parent dirs.
    static std::filesystem::path SettingsPath();

    // Default-construct a settings object pointing at the user's
    // Music\Yip folder.
    static Settings Defaults();

    // Best-effort load. Falls back to Defaults() on any error.
    static Settings Load();

    // Atomic save (write tmp + rename). Returns false on failure.
    bool Save() const;

    // settings.json is there but could not be read, so this holds defaults.
    bool unreadable{false};

    // For saves the user did not ask for (the window's place, the device):
    // never replaces a file that could not be read with the defaults.
    bool AutoSave() const { return !unreadable && Save(); }

    // One listener, told on the saving thread after every successful Save().
    // The pill follows its settings through this, so MainWindow — which owns
    // the dialog — never has to know the indicator exists. Pass nullptr to
    // drop it.
    static void SetSavedHandler(std::function<void(Settings const&)> handler);
};
} // namespace yip
