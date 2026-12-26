#include "pch.h"
#include "Settings.h"
#include "RecordingFormat.h"

#include <winrt/Windows.Data.Json.h>

#include <fstream>
#include <sstream>
#include <system_error>

namespace fs = std::filesystem;
namespace wdj = winrt::Windows::Data::Json;

namespace {
std::function<void(yip::Settings const&)>& SavedHandler()
{
    static std::function<void(yip::Settings const&)> handler;
    return handler;
}

fs::path LocalAppData()
{
    wchar_t* base = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &base)) && base) {
        fs::path p(base);
        ::CoTaskMemFree(base);
        return p / L"Yip";
    }
    return fs::current_path() / L"yip-data";
}

fs::path DefaultOutputFolder()
{
    wchar_t* base = nullptr;
    if (SUCCEEDED(::SHGetKnownFolderPath(FOLDERID_Music, 0, nullptr, &base)) && base) {
        fs::path p(base);
        ::CoTaskMemFree(base);
        return p / L"Yip";
    }
    return fs::current_path() / L"Recordings";
}
} // namespace

namespace yip {
fs::path Settings::SettingsPath()
{
    const auto root = LocalAppData();
    std::error_code ec;
    fs::create_directories(root, ec);
    return root / L"settings.json";
}

Settings Settings::Defaults()
{
    Settings s;
    s.output_folder = DefaultOutputFolder();
    s.sample_rate = 48000;
    s.channels = 2;
    s.format = audiofmt::kWav;
    s.bit_depth = audiofmt::kDefaultBitDepth;
    s.bitrate_kbps = audiofmt::kDefaultKbps;
    return s;
}

Settings Settings::Load()
{
    const auto path = SettingsPath();
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        std::error_code ec;
        Settings s = Defaults();
        s.unreadable = fs::exists(path, ec);
        return s;
    }

    std::stringstream buf;
    buf << in.rdbuf();
    const auto u8 = buf.str();
    if (u8.empty()) return Defaults();

    const auto wide = winrt::to_hstring(u8);

    wdj::JsonObject obj{nullptr};
    Settings s = Defaults();
    if (!wdj::JsonObject::TryParse(wide, obj)) {
        s.unreadable = true;
        return s;
    }

    if (obj.HasKey(L"output_folder")) {
        const auto folder = obj.GetNamedString(L"output_folder", L"");
        if (!folder.empty()) s.output_folder = std::wstring{folder};
    }
    if (obj.HasKey(L"sample_rate")) {
        s.sample_rate = static_cast<uint32_t>(obj.GetNamedNumber(L"sample_rate", 48000.0));
    }
    if (obj.HasKey(L"channels")) {
        s.channels = static_cast<uint16_t>(obj.GetNamedNumber(L"channels", 2.0));
    }
    if (obj.HasKey(L"format")) {
        s.format = static_cast<uint16_t>(obj.GetNamedNumber(L"format", 0.0));
    }
    if (obj.HasKey(L"bit_depth")) {
        s.bit_depth = static_cast<uint16_t>(obj.GetNamedNumber(L"bit_depth", 32.0));
    }
    if (obj.HasKey(L"bitrate_kbps")) {
        s.bitrate_kbps = static_cast<uint16_t>(obj.GetNamedNumber(L"bitrate_kbps", 192.0));
    }
    audiofmt::Normalize(s.format, s.bit_depth, s.bitrate_kbps);
    if (obj.HasKey(L"hotkey_mods")) {
        s.hotkey_mods = static_cast<uint32_t>(obj.GetNamedNumber(L"hotkey_mods", 3.0));
    }
    if (obj.HasKey(L"hotkey_vk")) {
        s.hotkey_vk = static_cast<uint32_t>(obj.GetNamedNumber(L"hotkey_vk", 82.0));
    }
    // Strings rather than flags, so the file still reads right when a third
    // style or edge turns up.
    if (obj.HasKey(L"pill_style")) {
        s.pill_dot = obj.GetNamedString(L"pill_style", L"pill") == L"dot";
    }
    if (obj.HasKey(L"pill_edge")) {
        s.pill_bottom = obj.GetNamedString(L"pill_edge", L"top") == L"bottom";
    }
    if (obj.HasKey(L"show_indicator")) {
        s.show_indicator = obj.GetNamedBoolean(L"show_indicator", true);
    }
    if (obj.HasKey(L"input_device")) {
        s.input_device = std::wstring{obj.GetNamedString(L"input_device", L"")};
    }
    s.window_x = static_cast<int32_t>(obj.GetNamedNumber(L"window_x", 0.0));
    s.window_y = static_cast<int32_t>(obj.GetNamedNumber(L"window_y", 0.0));
    s.window_w = static_cast<int32_t>(obj.GetNamedNumber(L"window_w", 0.0));
    s.window_h = static_cast<int32_t>(obj.GetNamedNumber(L"window_h", 0.0));
    return s;
}

bool Settings::Save() const
{
    wdj::JsonObject obj;
    obj.SetNamedValue(L"output_folder", wdj::JsonValue::CreateStringValue(output_folder.wstring()));
    obj.SetNamedValue(L"sample_rate", wdj::JsonValue::CreateNumberValue(static_cast<double>(sample_rate)));
    obj.SetNamedValue(L"channels", wdj::JsonValue::CreateNumberValue(static_cast<double>(channels)));
    obj.SetNamedValue(L"format", wdj::JsonValue::CreateNumberValue(static_cast<double>(format)));
    obj.SetNamedValue(L"bit_depth", wdj::JsonValue::CreateNumberValue(static_cast<double>(bit_depth)));
    obj.SetNamedValue(L"bitrate_kbps", wdj::JsonValue::CreateNumberValue(static_cast<double>(bitrate_kbps)));
    obj.SetNamedValue(L"hotkey_mods", wdj::JsonValue::CreateNumberValue(static_cast<double>(hotkey_mods)));
    obj.SetNamedValue(L"hotkey_vk", wdj::JsonValue::CreateNumberValue(static_cast<double>(hotkey_vk)));
    obj.SetNamedValue(L"pill_style", wdj::JsonValue::CreateStringValue(pill_dot ? L"dot" : L"pill"));
    obj.SetNamedValue(L"pill_edge", wdj::JsonValue::CreateStringValue(pill_bottom ? L"bottom" : L"top"));
    obj.SetNamedValue(L"show_indicator", wdj::JsonValue::CreateBooleanValue(show_indicator));
    obj.SetNamedValue(L"input_device", wdj::JsonValue::CreateStringValue(input_device));
    obj.SetNamedValue(L"window_x", wdj::JsonValue::CreateNumberValue(window_x));
    obj.SetNamedValue(L"window_y", wdj::JsonValue::CreateNumberValue(window_y));
    obj.SetNamedValue(L"window_w", wdj::JsonValue::CreateNumberValue(window_w));
    obj.SetNamedValue(L"window_h", wdj::JsonValue::CreateNumberValue(window_h));

    const auto path = SettingsPath();
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);

    const auto wide = obj.Stringify();
    const auto u8 = winrt::to_string(wide);
    const auto tmpPath = path.wstring() + L".tmp";

    {
        std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(u8.data(), static_cast<std::streamsize>(u8.size()));
        if (!out) return false;
    }
    // ReplaceFile-style atomic rename. Falls back to remove+rename.
    if (!::MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        return false;
    }
    if (auto const& handler = SavedHandler()) handler(*this);
    return true;
}

void Settings::SetSavedHandler(std::function<void(Settings const&)> handler)
{
    SavedHandler() = std::move(handler);
}
} // namespace yip
