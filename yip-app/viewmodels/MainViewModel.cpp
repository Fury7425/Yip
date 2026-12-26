#include "pch.h"
#include "viewmodels/MainViewModel.h"
#include "viewmodels.MainViewModel.g.cpp"
#include "viewmodels.DeviceEntry.g.cpp"
#include "viewmodels.RecordingEntry.g.cpp"

#include "AudioCoreInterop.h"
#include "HotkeyManager.h"
#include "Markers.h"
#include "RecordingFormat.h"
#include "Startup.h"
#include "ThemeColors.h"
#include "WavProbe.h"

#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Windows.ApplicationModel.DataTransfer.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.UI.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <iomanip>
#include <sstream>
#include <unordered_map>
#include <utility>

using namespace std::chrono_literals;

namespace fs = std::filesystem;

namespace {

constexpr wchar_t kMicGlyph[] = L"\uE720";     // microphone
constexpr wchar_t kSpeakerGlyph[] = L"\uE7F5"; // speaker
constexpr wchar_t kPlayGlyph[] = L"\uE768";    // play, on the row being heard
constexpr wchar_t kPauseGlyph[] = L"\uE769";   // pause, on the row being held
constexpr wchar_t kDot[] = L" \u00B7 ";        // separator used in list subtitles

// Bottom of the meter scale, in dBFS. Matches YipMeterFloorDb in App.xaml —
// the tick marks there are drawn on this same curve.
constexpr double kMeterFloorDb = -60.0;

// Below this amplitude there is nothing to show; log10 of it is noise.
constexpr float kSilenceFloor = 1e-7f;

// How fast the peak-hold marker falls, in meter units per second: a full
// sweep in 0.8 s, long enough to read a transient, short enough not to lie
// about the current level. Per second rather than per tick, so the marker
// falls at the same speed whatever rate the window happens to poll at.
constexpr float kHoldFallPerSecond = 1.25f;

// Don't re-raise a binding for movement the eye cannot resolve.
constexpr float kMeterEpsilon = 1.0f / 512.0f;
// The playback level is a 44 DIP bar, so the same idea at its own scale:
// half a DIP of travel. Finer than that redrew the window for nothing.
constexpr float kPlaybackLevelEpsilon = 1.0f / 88.0f;

// How often the PEAK / RMS dB readouts refresh while recording.
constexpr std::chrono::milliseconds kLabelInterval{100};

// How often the take's size and the free space under it refresh.
constexpr std::chrono::milliseconds kTakeSizeInterval{1000};

// How long playback may sit paused before its player is released.
constexpr std::chrono::seconds kPausedReleaseAfter{30};

// Up to this many unread files are probed on the spot, so a take that just
// ended appears complete. More than that (a big folder on first open) goes to a
// pool thread and lands in batches.
constexpr size_t kInlineProbes = 8;
constexpr size_t kProbeBatch = 32;

/// Map an amplitude onto the meter's logarithmic 0..1 travel. A linear bar
/// spends its whole length in the bottom fifth and tells you nothing.
float MeterNorm(float amplitude)
{
    if (!(amplitude > kSilenceFloor)) return 0.0f;
    const double db = 20.0 * std::log10(static_cast<double>(amplitude));
    const double n = (db - kMeterFloorDb) / (0.0 - kMeterFloorDb);
    return static_cast<float>(std::clamp(n, 0.0, 1.0));
}

winrt::hstring FormatDbFromAmplitude(float a)
{
    if (!(a > kSilenceFloor)) return winrt::hstring{L"-\u221E dB"};
    const double db = 20.0 * std::log10(static_cast<double>(a));
    wchar_t buf[24];
    swprintf_s(buf, L"%+.1f dB", db);
    return winrt::hstring{buf};
}

/// "MM:SS.T" under an hour, "H:MM:SS.T" past it. Monospaced at the call site,
/// so the width only changes when the hour rolls over.
std::wstring FormatElapsed(uint64_t ms)
{
    const uint64_t tenths = (ms / 100) % 10;
    const uint64_t totalSecs = ms / 1000;
    const uint64_t secs = totalSecs % 60;
    const uint64_t mins = (totalSecs / 60) % 60;
    const uint64_t hours = totalSecs / 3600;
    wchar_t buf[32];
    if (hours > 0) {
        swprintf_s(buf, L"%llu:%02llu:%02llu.%llu", hours, mins, secs, tenths);
    } else {
        swprintf_s(buf, L"%02llu:%02llu.%llu", mins, secs, tenths);
    }
    return buf;
}

std::wstring FormatDuration(std::chrono::milliseconds ms)
{
    const auto total = ms.count();
    const auto secs = total / 1000;
    const auto mins = secs / 60;
    wchar_t buf[24];
    if (mins >= 60) {
        swprintf_s(buf, L"%lld:%02lld:%02lld", static_cast<long long>(mins / 60),
                   static_cast<long long>(mins % 60), static_cast<long long>(secs % 60));
    } else {
        swprintf_s(buf, L"%02lld:%02lld", static_cast<long long>(mins), static_cast<long long>(secs % 60));
    }
    return buf;
}

std::wstring FormatSize(uint64_t bytes)
{
    constexpr double kKiB = 1024.0;
    const double b = static_cast<double>(bytes);
    wchar_t buf[32];
    if (b < kKiB) {
        swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
    } else if (b < kKiB * kKiB) {
        swprintf_s(buf, L"%.0f KB", b / kKiB);
    } else if (b < kKiB * kKiB * kKiB) {
        swprintf_s(buf, L"%.1f MB", b / (kKiB * kKiB));
    } else {
        swprintf_s(buf, L"%.2f GB", b / (kKiB * kKiB * kKiB));
    }
    return buf;
}

/// Wall-clock age of a file, phrased the way a person would say it. Falls back
/// to an absolute stamp once "N days ago" stops being useful.
std::wstring FormatModified(const fs::file_time_type& t)
{
    using namespace std::chrono;
    const auto sctp =
        time_point_cast<system_clock::duration>(t - fs::file_time_type::clock::now() + system_clock::now());
    const auto age = system_clock::now() - sctp;
    const auto mins = duration_cast<minutes>(age).count();

    wchar_t buf[64];
    if (age < 0s || mins < 1) return L"just now";
    if (mins < 60) {
        swprintf_s(buf, L"%lld min ago", static_cast<long long>(mins));
        return buf;
    }
    const auto hrs = duration_cast<hours>(age).count();
    if (hrs < 24) {
        swprintf_s(buf, L"%lld h ago", static_cast<long long>(hrs));
        return buf;
    }
    if (hrs < 24 * 7) {
        swprintf_s(buf, L"%lld d ago", static_cast<long long>(hrs / 24));
        return buf;
    }

    const auto tt = system_clock::to_time_t(sctp);
    std::tm tm{};
    if (localtime_s(&tm, &tt) != 0) return L"";
    wcsftime(buf, std::size(buf), L"%Y-%m-%d %H:%M", &tm);
    return buf;
}

/// "48 kHz · stereo · WAV 32-bit float · 6.2 MB" — the facts you need before
/// handing a take to a plugin chain.
std::wstring FormatSubtitle(const std::optional<::yip::AudioInfo>& info, uint64_t sizeBytes)
{
    std::wstring out;
    if (info && info->sample_rate > 0) {
        wchar_t buf[32];
        if (info->sample_rate % 1000 == 0) {
            swprintf_s(buf, L"%u kHz", info->sample_rate / 1000);
        } else {
            swprintf_s(buf, L"%.1f kHz", static_cast<double>(info->sample_rate) / 1000.0);
        }
        out += buf;

        out += kDot;
        if (info->channels == 1) {
            out += L"mono";
        } else if (info->channels == 2) {
            out += L"stereo";
        } else {
            swprintf_s(buf, L"%u ch", static_cast<unsigned>(info->channels));
            out += buf;
        }

        if (!info->quality.empty()) {
            out += kDot;
            out += info->quality;
        }
        out += kDot;
    }
    out += FormatSize(sizeBytes);
    return out;
}

std::wstring ToLower(std::wstring s)
{
    std::transform(s.begin(), s.end(), s.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

enum class RecycleResult { Done, Cancelled, Failed };

/// Move `paths` to the Recycle Bin in one shell operation. Where a file cannot
/// be recycled (a network share, a drive with the bin turned off) the shell
/// asks before destroying it rather than deleting it outright.
RecycleResult Recycle(std::vector<fs::path> const& paths)
{
    // SHFileOperation wants NUL-separated paths ending in a second NUL.
    std::wstring from;
    for (const auto& p : paths) {
        from += p.wstring();
        from.push_back(L'\0');
    }
    from.push_back(L'\0');

    SHFILEOPSTRUCTW op{};
    op.wFunc = FO_DELETE;
    op.pFrom = from.c_str();
    op.fFlags = static_cast<FILEOP_FLAGS>(FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_WANTNUKEWARNING |
                                          FOF_SILENT | FOF_NOERRORUI);
    if (::SHFileOperationW(&op) != 0) return RecycleResult::Failed;
    return op.fAnyOperationsAborted ? RecycleResult::Cancelled : RecycleResult::Done;
}

/// Characters Windows refuses in a file name.
constexpr std::wstring_view kInvalidNameChars = L"\\/:*?\"<>|";

/// Total bytes of a take on disk, counting the "(part N)" files a WAV rolls
/// over into before the 4 GiB RIFF limit (audio-core's writer.rs).
uint64_t TakeBytes(const fs::path& first)
{
    std::error_code ec;
    uint64_t total = fs::file_size(first, ec);
    if (ec) return 0;
    const auto stem = first.stem().wstring();
    const auto ext = first.extension().wstring();
    for (int part = 2;; ++part) {
        const auto next = first.parent_path() / (stem + L" (part " + std::to_wstring(part) + L")" + ext);
        const auto size = fs::file_size(next, ec);
        if (ec) break;
        total += size;
    }
    return total;
}

std::wstring Utf8ToWide(const char* utf8)
{
    if (!utf8) return {};
    const int n = ::MultiByteToWideChar(CP_UTF8, 0, utf8, -1, nullptr, 0);
    if (n <= 1) return {};
    std::wstring out;
    out.resize(static_cast<size_t>(n) - 1);
    ::MultiByteToWideChar(CP_UTF8, 0, utf8, -1, out.data(), n);
    return out;
}

} // namespace

namespace winrt::yip::viewmodels::implementation {
// ============================================================ RecordingEntry

void RecordingEntry::IsPlaying(bool v)
{
    if (m_isPlaying == v) return;
    m_isPlaying = v;
    // The glyph is cleared rather than left behind a zero opacity: a row that
    // is not playing has nothing to say, not something invisible to say.
    m_playGlyph = v ? winrt::hstring{kPlayGlyph} : winrt::hstring{L""};
    Raise(L"IsPlaying");
    Raise(L"PlayGlyph");
    Raise(L"PlayingOpacity");
}

void RecordingEntry::SetPlaybackGlyph(bool paused)
{
    if (!m_isPlaying) return;
    const winrt::hstring glyph{paused ? kPauseGlyph : kPlayGlyph};
    if (m_playGlyph == glyph) return;
    m_playGlyph = glyph;
    Raise(L"PlayGlyph");
}

void RecordingEntry::Duration(winrt::hstring const& v)
{
    if (m_duration == v) return;
    m_duration = v;
    Raise(L"Duration");
}

void RecordingEntry::Subtitle(winrt::hstring const& v)
{
    if (m_subtitle == v) return;
    m_subtitle = v;
    Raise(L"Subtitle");
}

void RecordingEntry::Raise(winrt::hstring const& name)
{
    m_propertyChanged(*this, winrt::Microsoft::UI::Xaml::Data::PropertyChangedEventArgs{name});
}

// ============================================================ MainViewModel

MainViewModel::MainViewModel()
{
    // Ensure output folder exists.
    std::error_code ec;
    fs::create_directories(m_settings.output_folder, ec);
}

void MainViewModel::RestoreDeviceIndex(int32_t v)
{
    if (m_selectedDeviceIndex == v) return;
    m_selectedDeviceIndex = v;
    Raise(L"SelectedDeviceIndex");
    Raise(L"CanRecord");
}

void MainViewModel::SelectedDeviceIndex(int32_t v)
{
    if (m_selectedDeviceIndex == v) return;
    RestoreDeviceIndex(v);

    // Only a pick lands here with a device: RefreshDevices moves the index
    // itself, so falling back to the default never overwrites the choice.
    if (v < 0 || static_cast<uint32_t>(v) >= m_devices.Size()) return;
    std::wstring id{m_devices.GetAt(static_cast<uint32_t>(v)).Id()};
    if (id == m_settings.input_device) return;
    m_settings.input_device = std::move(id);
    (void)m_settings.AutoSave();
}

winrt::Microsoft::UI::Xaml::Media::Brush MainViewModel::RecordButtonBrush() const
{
    // Both values live in App.xaml's theme dictionaries, so light and dark each
    // get their own and nothing is written twice. Cached because the button's
    // visual states read this often.
    if (m_isRecording) {
        if (!m_recordBrush) m_recordBrush = ::yip::theme::Brush(L"YipRecordFillLiveBrush");
        return m_recordBrush;
    }
    if (!m_idleBrush) m_idleBrush = ::yip::theme::Brush(L"YipRecordFillIdleBrush");
    return m_idleBrush;
}

void MainViewModel::InvalidateThemeBrushes()
{
    m_idleBrush = nullptr;
    m_recordBrush = nullptr;
    Raise(L"RecordButtonBrush");
}

void MainViewModel::RefreshDevices()
{
    // Keep the user's pick across a device-change notification: re-selecting
    // by identity beats resetting them to the default every time a headset
    // wakes up.
    winrt::hstring previousId;
    if (m_selectedDeviceIndex >= 0 && static_cast<uint32_t>(m_selectedDeviceIndex) < m_devices.Size()) {
        previousId = m_devices.GetAt(static_cast<uint32_t>(m_selectedDeviceIndex)).Id();
    }

    auto devices = ::yip::interop::ListDevices();
    std::vector<winrt::yip::viewmodels::DeviceEntry> entries;
    entries.reserve(devices.size());

    int defaultIdx = -1;
    int restoredIdx = -1;
    int pickedIdx = -1;
    int idx = 0;
    for (auto& d : devices) {
        auto id = winrt::to_hstring(d.id);
        entries.push_back(winrt::make<DeviceEntry>(id, winrt::to_hstring(d.name),
                                                   winrt::hstring{d.isCapture ? kMicGlyph : kSpeakerGlyph},
                                                   d.isCapture, d.isDefault));
        if (d.isDefault && defaultIdx < 0 && d.isCapture) defaultIdx = idx;
        if (!previousId.empty() && id == previousId) restoredIdx = idx;
        if (!m_settings.input_device.empty() && id == m_settings.input_device) pickedIdx = idx;
        ++idx;
    }
    m_devices.ReplaceAll(entries);

    // ReplaceAll makes the ComboBox write -1 back through the two-way binding,
    // so decide from `previousId`, captured before the swap, not from the
    // index. Falling back to the default matters: keeping a stale index would
    // silently point the next take at whichever endpoint slid into that slot.
    // The user's own pick comes first, so it is back the moment it is plugged in.
    int32_t wanted = -1;
    if (pickedIdx >= 0) {
        wanted = pickedIdx;
    } else if (restoredIdx >= 0) {
        wanted = restoredIdx;
    } else if (!previousId.empty() || m_selectedDeviceIndex < 0) {
        wanted = defaultIdx;
    }
    if (wanted != m_selectedDeviceIndex) {
        m_selectedDeviceIndex = wanted;
        Raise(L"SelectedDeviceIndex");
    }
    Raise(L"CanRecord");
    if (devices.empty()) {
        SetStatus(L"No input devices found");
    } else if (!m_isRecording) {
        SetStatus(L"Ready");
    }
}

void MainViewModel::ApplyProbe(Row& row, std::optional<::yip::AudioInfo> const& info)
{
    row.duration = FormatDuration(info ? info->duration : std::chrono::milliseconds{0});
    row.subtitle = FormatSubtitle(info, row.sizeBytes);
    row.probed = info.has_value();
}

void MainViewModel::RefreshRecordings()
{
    // Whatever an earlier refresh is still probing is about to be asked again.
    ++m_probeGen;

    // The last scan doubles as a probe cache. Every open of the window, every
    // stop, delete and settings change rescans the folder, and for FLAC, MP3
    // and M4A a probe is a trip through the shell's property handlers on the
    // UI thread. A file whose size and write time have not moved has the same
    // headers it had last time, so only new or changed files are read.
    std::vector<Row> previous = std::move(m_rows);
    m_rows.clear();
    std::unordered_map<std::wstring, const Row*> known;
    known.reserve(previous.size());
    for (const auto& r : previous) {
        if (r.probed) known.emplace(r.path.native(), &r);
    }

    // error_code overloads throughout: a range-for's ++ throws when the folder
    // goes away mid-scan (a network share, a pulled USB drive). Size and write
    // time come from the directory entry, which already carries them; asking by
    // path opened every file twice more per refresh.
    std::error_code ec;
    for (fs::directory_iterator it{m_settings.output_folder, ec}, end; !ec && it != end; it.increment(ec)) {
        std::error_code fileEc;
        if (!it->is_regular_file(fileEc)) continue;
        const auto& p = it->path();
        if (!::yip::audiofmt::IsRecordingExtension(ToLower(p.extension().wstring()))) continue;

        Row r;
        r.path = p;
        r.fileName = p.filename().wstring();
        r.lowerName = ToLower(r.fileName);
        // Except for a take still being written: its directory entry is only
        // brought up to date when the file is closed.
        r.sizeBytes = static_cast<uint64_t>(IsLiveTake(p) ? fs::file_size(p, fileEc) : it->file_size(fileEc));
        if (fileEc) r.sizeBytes = 0;

        r.modified = it->last_write_time(fileEc);
        r.modifiedAt = fileEc ? std::wstring{} : FormatModified(r.modified);

        // A write time that could not be read proves nothing; probe again.
        const auto hit = known.find(p.native());
        const bool unchanged = !fileEc && hit != known.end() && hit->second->sizeBytes == r.sizeBytes &&
                               hit->second->modified == r.modified;
        if (unchanged) {
            r.duration = hit->second->duration;
            r.subtitle = hit->second->subtitle;
            r.probed = true;
        } else {
            // What is known without opening the file, until it is probed below.
            r.subtitle = FormatSize(r.sizeBytes);
        }
        m_rows.push_back(std::move(r));
    }

    // Newest first, by mtime rather than by name: the folder also holds
    // anything the user dropped in, which does not carry Yip's timestamped
    // naming.
    std::sort(m_rows.begin(), m_rows.end(),
              [](const Row& a, const Row& b) { return a.modified > b.modified; });

    // Read the real headers. Deriving duration from file size and an assumed
    // 48 kHz stereo float32 is wrong for every other format, and the format is
    // user-selectable. Collected after the sort, so the newest fill in first.
    std::vector<fs::path> unread;
    for (const auto& r : m_rows) {
        if (!r.probed) unread.push_back(r.path);
    }
    if (unread.size() <= kInlineProbes) {
        for (auto& r : m_rows) {
            if (!r.probed) ApplyProbe(r, ::yip::ProbeAudio(r.path));
        }
        unread.clear();
    }

    ProjectRecordings();
    if (!unread.empty()) ProbeInBackground(std::move(unread));
}

winrt::fire_and_forget MainViewModel::ProbeInBackground(std::vector<fs::path> paths)
{
    auto strong = get_strong();
    const auto queue = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread();
    const uint32_t gen = m_probeGen;

    co_await winrt::resume_background();

    // The shell's property handlers are COM objects, and a pool thread has no
    // apartment. No suspension from here on, so it is balanced on this thread.
    const HRESULT com = ::CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    Probes found;
    for (size_t i = 0; i < paths.size() && m_probeGen == gen; ++i) {
        found.emplace(paths[i].native(), ::yip::ProbeAudio(paths[i]));
        if (found.size() < kProbeBatch && i + 1 < paths.size()) continue;
        queue.TryEnqueue([strong, gen, batch = std::exchange(found, {})]() {
            if (strong->m_probeGen == gen) strong->ApplyProbes(batch);
        });
    }
    if (SUCCEEDED(com)) ::CoUninitialize();
}

void MainViewModel::ApplyProbes(Probes const& found)
{
    std::unordered_map<std::wstring, const Row*> filled;
    for (auto& r : m_rows) {
        const auto hit = found.find(r.path.native());
        if (hit == found.end()) continue;
        ApplyProbe(r, hit->second);
        filled.emplace(r.path.native(), &r);
    }
    // Into the rows already on screen rather than a rebuilt list, which would
    // drop the scroll position and the selection under the user's hand.
    for (auto const& entry : m_recordings) {
        const auto hit = filled.find(std::wstring{entry.FullPath()});
        if (hit == filled.end()) continue;
        entry.Duration(hit->second->duration);
        entry.Subtitle(hit->second->subtitle);
    }
}

void MainViewModel::ProjectRecordings()
{
    const std::wstring needle = ToLower(std::wstring{m_filterText});

    std::vector<winrt::yip::viewmodels::RecordingEntry> items;
    items.reserve(m_rows.size());
    uint64_t shownBytes = 0;
    for (const auto& r : m_rows) {
        if (!needle.empty() && r.lowerName.find(needle) == std::wstring::npos) continue;
        shownBytes += r.sizeBytes;
        items.push_back(winrt::make<RecordingEntry>(winrt::hstring{r.path.wstring()},
                                                    winrt::hstring{r.fileName}, winrt::hstring{r.duration},
                                                    winrt::hstring{r.modifiedAt},
                                                    winrt::hstring{r.subtitle}));
    }

    // One Reset instead of a VectorChanged per row: the ListView rebuilds once
    // rather than animating an insert for every recording.
    m_recordings.ReplaceAll(items);

    std::wstring summary;
    wchar_t buf[96];
    if (m_rows.empty()) {
        summary = L"";
    } else if (items.size() == m_rows.size()) {
        swprintf_s(buf, L"%zu recording%s", m_rows.size(), m_rows.size() == 1 ? L"" : L"s");
        summary = buf;
        summary += kDot;
        summary += FormatSize(shownBytes);
    } else {
        swprintf_s(buf, L"%zu of %zu", items.size(), m_rows.size());
        summary = buf;
    }
    m_recordingsSummary = winrt::hstring{summary};

    // Fresh entries, so the marker has to be put back on whichever row is
    // loaded — filtering must not silence the list's account of what is
    // playing.
    MarkPlayingRow();

    // Not Raise(L"Recordings"): the observable vector already published one
    // Reset above, and re-setting ItemsSource would rebuild the list twice.
    Raise(L"IsEmpty");
    Raise(L"RecordingsSummary");
}

void MainViewModel::FilterText(winrt::hstring const& v)
{
    if (m_filterText == v) return;
    m_filterText = v;
    Raise(L"FilterText");
    ProjectRecordings();
}

void MainViewModel::Tick()
{
    RecMeter snapshot{};
    if (rec_meter(&snapshot) != REC_STATUS_OK) return;

    const float peak = MeterNorm(snapshot.peak);
    const float rms = MeterNorm(snapshot.rms);

    // Peak hold: jump to a new peak at once, fall back linearly. Without it a
    // transient is a single frame nobody sees. Once capture ends the timer
    // stops, so the marker has to be cleared here or it hangs on screen.
    const auto now = std::chrono::steady_clock::now();
    const float sinceLast = std::chrono::duration<float>(now - m_holdStamp).count();
    m_holdStamp = now;
    float hold = 0.0f;
    if (snapshot.recording != 0) {
        hold = (peak >= m_meterHold) ? peak : std::max(peak, m_meterHold - kHoldFallPerSecond * sinceLast);
    }

    if (std::abs(peak - m_meterPeak) >= kMeterEpsilon) {
        m_meterPeak = peak;
        Raise(L"MeterPeak");
    }
    if (std::abs(rms - m_meterRms) >= kMeterEpsilon) {
        m_meterRms = rms;
        Raise(L"MeterRms");
    }

    // The dB readouts carry a tenth of a decibel, so at the meter rate they
    // re-laid out text almost every tick, faster than anyone can read a
    // number. They move at kLabelInterval instead; the waveform keeps the full
    // rate. A stopped take bypasses the wait so the labels land on the
    // post-stop value.
    if (snapshot.recording == 0 || now - m_labelStamp >= kLabelInterval) {
        m_labelStamp = now;
        if (auto label = FormatDbFromAmplitude(snapshot.peak); label != m_peakLabel) {
            m_peakLabel = label;
            Raise(L"PeakLabel");
        }
        if (auto label = FormatDbFromAmplitude(snapshot.rms); label != m_rmsLabel) {
            m_rmsLabel = label;
            Raise(L"RmsLabel");
        }
    }
    if (std::abs(hold - m_meterHold) >= kMeterEpsilon) {
        m_meterHold = hold;
        Raise(L"MeterHold");
    }

    if (snapshot.clip_count != m_clipCount) {
        const bool was = m_clipCount > 0;
        m_clipCount = snapshot.clip_count;
        if (was != (m_clipCount > 0)) Raise(L"HasClipped");
    }
    if (snapshot.overrun_count != m_dropoutCount) {
        const bool was = m_dropoutCount > 0;
        m_dropoutCount = snapshot.overrun_count;
        Raise(L"DropoutCount");
        if (was != (m_dropoutCount > 0)) Raise(L"HasDropouts");
        if (m_dropoutCount > 0) {
            SetStatus(L"Disk could not keep up \u2014 audio was dropped");
        }
    }

    // The timer only ever moves in tenths; re-formatting every tick would churn
    // the binding nine times out of ten for no visible change.
    auto text = winrt::hstring{FormatElapsed(snapshot.elapsed_ms)};
    if (text != m_elapsedText) {
        m_elapsedText = text;
        Raise(L"ElapsedText");
    }

    // A take can be held from the pill or the tray, and a stopped clock alone
    // does not say so.
    const bool takePaused = snapshot.paused != 0;
    if (snapshot.recording != 0 && takePaused != m_takePaused) {
        m_takePaused = takePaused;
        SetStatus(takePaused ? L"Paused, not recording" : L"Recording");
    }

    // Size on disk and room left. A stat per part and a volume query, so once
    // a second rather than per meter tick — and at once when a take starts.
    if (snapshot.recording == 0) {
        SetTakeSizeText(L"");
    } else if (m_takeSizeText.empty() || now - m_takeSizeStamp >= kTakeSizeInterval) {
        m_takeSizeStamp = now;
        const auto current = Utf8ToWide(rec_current_path());
        if (!current.empty()) {
            const fs::path path{current};
            std::wstring size = FormatSize(TakeBytes(path));
            std::error_code ec;
            const auto space = fs::space(path.parent_path(), ec);
            if (!ec) size += kDot + FormatSize(space.available) + L" free";
            SetTakeSizeText(winrt::hstring{size});
        }
    }
}

void MainViewModel::SetTakeSizeText(winrt::hstring const& s)
{
    if (m_takeSizeText == s) return;
    m_takeSizeText = s;
    Raise(L"TakeSizeText");
}

void MainViewModel::ToggleRecording()
{
    if (m_isRecording) {
        const auto status = rec_stop();
        m_isRecording = false;
        m_activeRecordingPath.reset();
        SetTakeSizeText(L"");
        if (status != REC_STATUS_OK) {
            SetError(LastCoreError(L"Stop failed"));
        } else {
            // "Stop the take first" and the like are answered now.
            DismissError();
            SetStatus(L"Saved");
        }
        Raise(L"IsRecording");
        Raise(L"RecordButtonText");
        Raise(L"RecordButtonBrush");
        RefreshRecordings();
        return;
    }

    if (m_selectedDeviceIndex < 0 || static_cast<uint32_t>(m_selectedDeviceIndex) >= m_devices.Size()) {
        SetError(L"Pick an input device first");
        return;
    }
    // A take being recorded and one playing out loud do not belong in the same
    // room: the microphone would hear it. A take held by a closed window is
    // silent and holds no file, so it stays where the window left it.
    if (IsPlaybackLive()) StopPlayback();
    auto dev = m_devices.GetAt(static_cast<uint32_t>(m_selectedDeviceIndex));
    const auto path = NextRecordingPath();

    const auto idUtf8 = winrt::to_string(dev.Id());
    // Not path.string(): that encodes with the ANSI codepage and hands
    // audio-core bytes it rejects as invalid UTF-8 for any non-ASCII folder.
    const auto pathUtf8 = ::yip::ToUtf8(path.wstring());

    RecConfig cfg{};
    cfg.sample_rate = m_settings.sample_rate;
    cfg.channels = m_settings.channels;
    cfg.format = m_settings.format;
    cfg.bit_depth = m_settings.bit_depth;
    cfg.bitrate_kbps = m_settings.bitrate_kbps;

    const auto status = rec_start(idUtf8.c_str(), pathUtf8.c_str(), cfg);
    if (status != REC_STATUS_OK) {
        SetError(LastCoreError(L"Start failed"));
        return;
    }

    DismissError();
    m_isRecording = true;
    m_activeRecordingPath = path;
    m_takePaused = false;
    m_meterHold = 0.0f;
    m_clipCount = 0;
    m_dropoutCount = 0;
    SetStatus(winrt::hstring{L"Recording to " + path.filename().wstring()});
    Raise(L"IsRecording");
    Raise(L"RecordButtonText");
    Raise(L"RecordButtonBrush");
    Raise(L"HasClipped");
    Raise(L"HasDropouts");
}

void MainViewModel::ApplySettings(winrt::hstring const& folder, uint32_t sampleRate, uint16_t channels,
                                  uint16_t format, uint16_t bitDepth, uint16_t bitrateKbps,
                                  uint32_t hotkeyMods, uint32_t hotkeyVk, bool pillDot, bool pillBottom,
                                  bool showIndicator, bool startAtLogin)
{
    m_settings.output_folder = std::wstring{folder};
    m_settings.sample_rate = sampleRate;
    m_settings.channels = channels;
    ::yip::audiofmt::Normalize(format, bitDepth, bitrateKbps);
    m_settings.format = format;
    m_settings.bit_depth = bitDepth;
    m_settings.bitrate_kbps = bitrateKbps;
    if (::yip::IsValidHotkey(hotkeyMods, hotkeyVk)) {
        m_settings.hotkey_mods = hotkeyMods;
        m_settings.hotkey_vk = hotkeyVk;
    }
    m_settings.pill_dot = pillDot;
    m_settings.pill_bottom = pillBottom;
    m_settings.show_indicator = showIndicator;

    std::error_code ec;
    fs::create_directories(m_settings.output_folder, ec);
    if (m_settings.Save()) {
        m_settings.unreadable = false;
    } else {
        SetError(L"Could not write settings.json");
    }
    if (startAtLogin != ::yip::startup::IsEnabled() && !::yip::startup::SetEnabled(startAtLogin)) {
        SetError(L"Could not change the start-with-Windows setting");
    }

    Raise(L"OutputFolder");
    Raise(L"SampleRate");
    Raise(L"Channels");
    Raise(L"Format");
    Raise(L"BitDepth");
    Raise(L"BitrateKbps");
    Raise(L"FormatLabel");
    Raise(L"HotkeyMods");
    Raise(L"HotkeyVk");
    Raise(L"HotkeyLabel");
    Raise(L"PillDot");
    Raise(L"PillBottom");
    Raise(L"ShowIndicator");
    RefreshRecordings();
    if (!HasError()) SetStatus(L"Settings saved");
}

winrt::hstring MainViewModel::FormatLabel() const
{
    // The rate shown is the one the take will really have: MP3 and M4A record
    // 88.2 and 96 kHz settings at 48 kHz.
    wchar_t const* channels = m_settings.channels == 1   ? L"mono"
                              : m_settings.channels == 2 ? L"stereo"
                                                         : L"multi";
    const auto rate = ::yip::audiofmt::CaptureRate(m_settings.format, m_settings.sample_rate);
    const auto quality =
        ::yip::audiofmt::Describe(m_settings.format, m_settings.bit_depth, m_settings.bitrate_kbps);
    wchar_t buf[96];
    if (rate % 1000 == 0) {
        swprintf_s(buf, L"%u kHz \u00B7 %s \u00B7 %s", rate / 1000, channels, quality.c_str());
    } else {
        swprintf_s(buf, L"%.1f kHz \u00B7 %s \u00B7 %s", static_cast<double>(rate) / 1000.0, channels,
                   quality.c_str());
    }
    return winrt::hstring{buf};
}

winrt::hstring MainViewModel::HotkeyLabel() const
{
    return winrt::hstring{::yip::FormatHotkey(m_settings.hotkey_mods, m_settings.hotkey_vk)};
}

void MainViewModel::SyncRecordingState(bool recording)
{
    // State events are queued; by the time this one runs the session may have
    // moved on (stopped and a new take started). Only the live state counts.
    if (recording != (rec_is_recording() != 0)) return;

    // A take can end by itself — the input device unplugged, the disk full.
    // audio-core then reports "not recording" but still holds the session, and
    // rec_stop is what finalises the file and says why. After an ordinary stop
    // there is no session left and this is a no-op.
    winrt::hstring fault;
    if (!recording && rec_stop() != REC_STATUS_OK) fault = LastCoreError(L"Recording stopped unexpectedly");

    if (m_isRecording == recording) {
        if (!fault.empty()) SetError(fault);
        return;
    }
    m_isRecording = recording;
    if (!recording) {
        m_activeRecordingPath.reset();
        // Ended without a window ticking, the last reading would outlive it.
        SetTakeSizeText(L"");
        RefreshRecordings();
        // Stopped without ToggleRecording: a take that failed by itself, or one
        // closed because Windows is shutting down.
        if (fault.empty()) {
            DismissError();
            SetStatus(L"Saved");
        } else {
            SetError(fault);
        }
    }
    Raise(L"IsRecording");
    Raise(L"RecordButtonText");
    Raise(L"RecordButtonBrush");
    Raise(L"CanRecord");
}

void MainViewModel::ReportHotkeyConflict()
{
    SetError(winrt::hstring{L"Hotkey " + ::yip::FormatHotkey(m_settings.hotkey_mods, m_settings.hotkey_vk) +
                            L" is already taken by another app"});
}

void MainViewModel::DismissError()
{
    if (m_errorText.empty()) return;
    m_errorText = L"";
    Raise(L"ErrorText");
    Raise(L"HasError");
}

void MainViewModel::AcknowledgeClip()
{
    rec_reset_clip();
    if (m_clipCount == 0) return;
    m_clipCount = 0;
    Raise(L"HasClipped");
}

void MainViewModel::RevealRecording(winrt::yip::viewmodels::RecordingEntry const& entry)
{
    if (!entry) return;
    std::wstring args = L"/select,\"";
    args += entry.FullPath().c_str();
    args += L"\"";
    ::ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
}

void MainViewModel::OpenRecordingExternally(winrt::yip::viewmodels::RecordingEntry const& entry)
{
    if (!entry) return;
    ::ShellExecuteW(nullptr, L"open", entry.FullPath().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

bool MainViewModel::DeleteRecording(winrt::yip::viewmodels::RecordingEntry const& entry)
{
    if (!entry) return false;
    const fs::path path{std::wstring{entry.FullPath()}};
    // The writer shares its file for delete, so the shell would happily move a
    // live take to the Recycle Bin while it goes on being written there.
    if (IsLiveTake(path)) {
        SetError(L"Stop the take before deleting it");
        return false;
    }

    // Windows will not delete a file the decoder still has open, and a take
    // that is playing is one the user is deleting on purpose.
    if (m_playingPath && *m_playingPath == path) StopPlayback();

    // To the Recycle Bin, not gone: one wrong click on Delete must not cost a
    // take. The marker sidecar is meaningless without its take, so it goes too.
    std::vector<fs::path> paths{path};
    std::error_code ec;
    if (const auto sidecar = ::yip::markers::SidecarFor(path); fs::exists(sidecar, ec)) {
        paths.push_back(sidecar);
    }
    switch (Recycle(paths)) {
        case RecycleResult::Failed:
            SetError(L"Could not delete that recording");
            return false;
        case RecycleResult::Cancelled:
            SetStatus(L"Kept");
            return false;
        case RecycleResult::Done:
            break;
    }

    std::erase_if(m_rows, [&path](const Row& r) { return r.path == path; });
    ProjectRecordings();
    SetStatus(winrt::hstring{L"Moved " + path.filename().wstring() + L" to the Recycle Bin"});
    return true;
}

bool MainViewModel::RenameRecording(winrt::yip::viewmodels::RecordingEntry const& entry,
                                    winrt::hstring const& newName)
{
    if (!entry) return false;
    const fs::path path{std::wstring{entry.FullPath()}};
    if (IsLiveTake(path)) {
        SetError(L"Stop the take before renaming it");
        return false;
    }

    // The extension is not the user's to change: it is what the file is. A
    // name typed with it on is taken as meant, not as "take.wav.wav". Windows
    // drops trailing dots and spaces itself, so they are trimmed here first.
    const auto ext = path.extension().wstring();
    std::wstring stem{newName};
    if (ToLower(fs::path{stem}.extension().wstring()) == ToLower(ext)) stem.resize(stem.size() - ext.size());
    const auto first = stem.find_first_not_of(L' ');
    const auto last = stem.find_last_not_of(L". ");
    stem = (first == std::wstring::npos || last == std::wstring::npos || last < first)
               ? std::wstring{}
               : stem.substr(first, last - first + 1);
    if (stem.empty()) {
        SetError(L"A recording needs a name");
        return false;
    }
    if (stem.find_first_of(kInvalidNameChars) != std::wstring::npos) {
        SetError(L"A name cannot contain \\ / : * ? \" < > |");
        return false;
    }

    const fs::path target = path.parent_path() / (stem + ext);
    if (target == path) return true;
    // fs::rename replaces an existing file, so a clash has to be caught here.
    // `equivalent` lets a change of case through: on NTFS the "existing" file
    // is the take itself.
    std::error_code ec;
    if (fs::exists(target, ec) && !fs::equivalent(target, path, ec)) {
        SetError(L"A recording with that name already exists");
        return false;
    }

    // Windows will not rename a file the decoder still has open. A take held
    // by a closed window holds no file, so it keeps its place in the transport.
    const bool loaded = m_playingPath && *m_playingPath == path;
    if (loaded && IsPlaybackLive()) StopPlayback();

    fs::rename(path, target, ec);
    if (ec) {
        SetError(L"Could not rename that recording");
        return false;
    }
    // Markers follow their take; a sidecar left behind belongs to nothing.
    std::error_code sidecarEc;
    if (const auto sidecar = ::yip::markers::SidecarFor(path); fs::exists(sidecar, sidecarEc)) {
        fs::rename(sidecar, ::yip::markers::SidecarFor(target), sidecarEc);
    }

    if (m_playingPath && *m_playingPath == path) {
        m_playingPath = target;
        m_playingFileName = winrt::hstring{target.filename().wstring()};
        Raise(L"PlayingFileName");
    }
    // A rename keeps the write time, so the row keeps its place in the order.
    for (auto& r : m_rows) {
        if (r.path != path) continue;
        r.path = target;
        r.fileName = target.filename().wstring();
        r.lowerName = ToLower(r.fileName);
        break;
    }
    ProjectRecordings();
    DismissError();
    SetStatus(winrt::hstring{L"Renamed to " + target.filename().wstring()});
    return true;
}

void MainViewModel::CopyRecordingPath(winrt::yip::viewmodels::RecordingEntry const& entry)
{
    if (!entry) return;
    winrt::Windows::ApplicationModel::DataTransfer::DataPackage package;
    package.RequestedOperation(winrt::Windows::ApplicationModel::DataTransfer::DataPackageOperation::Copy);
    package.SetText(entry.FullPath());
    winrt::Windows::ApplicationModel::DataTransfer::Clipboard::SetContent(package);
    SetStatus(L"Path copied");
}

// ============================================================ Playback

void MainViewModel::ActivateRecording(winrt::yip::viewmodels::RecordingEntry const& entry)
{
    if (!entry) return;
    const fs::path path{std::wstring{entry.FullPath()}};
    // Clicking the row you are already hearing holds it, rather than starting
    // it over: the second click on a thing is never a request to repeat it.
    if (m_playbackLoaded && m_playingPath && *m_playingPath == path) {
        TogglePlayback();
        return;
    }
    PlayRecording(entry);
}

void MainViewModel::PlayRecording(winrt::yip::viewmodels::RecordingEntry const& entry)
{
    if (!entry) return;
    // The other half of the rule that starting a take stops playback: a take
    // in flight owns the room, and a recorder that quietly records its own
    // playback is worse than one that says no.
    if (m_isRecording) {
        SetError(L"Stop the take first \u2014 playing one back would end up in the recording");
        return;
    }
    const fs::path path{std::wstring{entry.FullPath()}};
    if (!StartPlayer(path, 0)) return;

    DismissError();
    m_playingPath = path;
    m_playbackLoaded = true;
    m_playbackPaused = false;
    m_playbackSuspended = false;
    m_positionMs = 0;
    m_durationMs = 0;
    m_playbackLevel = 0.0f;
    m_playingFileName = entry.FileName();
    m_positionText = L"00:00";
    m_durationText = L"00:00";
    SetStatus(winrt::hstring{L"Playing " + path.filename().wstring()});
    MarkPlayingRow();
    RaisePlaybackProps();
}

bool MainViewModel::StartPlayer(fs::path const& path, uint64_t startMs)
{
    // Not path.string(): that encodes with the ANSI codepage and hands
    // audio-core bytes it rejects as invalid UTF-8 for any non-ASCII folder.
    const auto pathUtf8 = ::yip::ToUtf8(path.wstring());
    if (play_start(pathUtf8.c_str(), startMs) == REC_STATUS_OK) return true;

    SetError(LastCoreError(L"Could not play that recording"));
    ClearPlaybackState();
    return false;
}

void MainViewModel::TogglePlayback()
{
    if (!m_playbackLoaded) return;

    if (m_playbackSuspended) {
        // Nothing is open: the window was closed with this take loaded, or it
        // sat paused long enough to be released. Reopen it at the held position
        // rather than from the top — pressing play on a transport that reads
        // 01:23 means 01:23.
        if (m_isRecording) {
            SetError(L"Stop the take first \u2014 playing one back would end up in the recording");
            return;
        }
        // A take held at its very end has nothing left to play; start it over.
        const uint64_t from = (m_durationMs > 0 && m_positionMs >= m_durationMs) ? 0 : m_positionMs;
        if (!StartPlayer(*m_playingPath, from)) return;
        DismissError();
        m_playbackSuspended = false;
        m_playbackPaused = false;
        SetStatus(L"Playing");
        MarkPlayingRow();
        Raise(L"IsPlaybackLive");
        Raise(L"IsPlaybackPlaying");
        return;
    }

    const auto status = m_playbackPaused ? play_resume() : play_pause();
    if (status != REC_STATUS_OK) {
        SetError(LastCoreError(L"Playback could not be held"));
        return;
    }
    m_playbackPaused = !m_playbackPaused;
    SetStatus(m_playbackPaused ? L"Paused" : L"Playing");
    MarkPlayingRow();
    Raise(L"IsPlaybackPlaying");
}

void MainViewModel::StopPlayback()
{
    // Ask audio-core too: a take that ran out has already released its threads
    // on one side and still needs joining on the other.
    if (!m_playbackLoaded && play_is_playing() == 0) return;
    const auto status = play_stop();
    ClearPlaybackState();
    if (status != REC_STATUS_OK) {
        SetError(LastCoreError(L"Playback failed"));
    } else {
        // Otherwise the status line kept saying "Playing" over an empty
        // transport. Callers that go on to do something else (a take starting,
        // a file deleted) set their own line straight after.
        SetStatus(L"Ready");
    }
}

void MainViewModel::SeekPlayback(uint64_t positionMs)
{
    if (!m_playbackLoaded) return;
    if (m_playbackSuspended) {
        // No player to move. The held position is the whole state, and play
        // will open the file there.
        if (m_durationMs > 0) positionMs = std::min(positionMs, m_durationMs);
    } else if (play_seek_ms(positionMs) != REC_STATUS_OK) {
        return;
    }

    // Report the target straight away. audio-core coalesces seeks, so the
    // position it reports lags the drag by a tick or two and the scrubber
    // would fight the thumb.
    m_positionMs = positionMs;
    // Still in use: the paused player is not released under a seek in flight.
    m_lastPlayingStamp = std::chrono::steady_clock::now();
    m_positionText =
        winrt::hstring{FormatDuration(std::chrono::milliseconds{static_cast<long long>(positionMs)})};
    Raise(L"PlaybackPositionMs");
    Raise(L"PlaybackPositionText");
}

void MainViewModel::SuspendPlayback()
{
    if (!m_playbackLoaded || m_playbackSuspended) return;

    // Take the last word on position before the player goes: the tick that
    // would have reported it is not coming.
    PlayState snapshot{};
    if (play_state(&snapshot) == REC_STATUS_OK && snapshot.playing != 0) {
        m_positionMs = snapshot.position_ms;
        if (snapshot.duration_ms > 0) m_durationMs = snapshot.duration_ms;
    }
    // Stop, not pause: a held player keeps the endpoint running on silence and
    // the file open, and neither a closed window nor a long pause needs that.
    (void)play_stop();

    m_playbackSuspended = true;
    m_playbackPaused = true;
    m_playbackLevel = 0.0f;
    m_positionText =
        winrt::hstring{FormatDuration(std::chrono::milliseconds{static_cast<long long>(m_positionMs)})};
    m_durationText =
        winrt::hstring{FormatDuration(std::chrono::milliseconds{static_cast<long long>(m_durationMs)})};
    SetStatus(L"Paused");
    MarkPlayingRow();
    RaisePlaybackProps();
}

void MainViewModel::PlaybackTick()
{
    // A suspended take has no player behind it; a snapshot would read "not
    // playing" and clear the transport the window is meant to come back to.
    if (m_playbackSuspended) return;

    PlayState snapshot{};
    if (play_state(&snapshot) != REC_STATUS_OK) return;

    if (snapshot.playing == 0) {
        // The file ran out, or the endpoint gave up. Either way the threads are
        // done and want joining; `finished` tells the two apart.
        const bool finished = snapshot.finished != 0;
        const auto status = play_stop();
        ClearPlaybackState();
        if (status != REC_STATUS_OK) {
            SetError(LastCoreError(L"Playback stopped"));
        } else if (finished) {
            SetStatus(L"Played to the end");
        }
        return;
    }

    // A held player renders silence on a realtime thread, keeps this poll going
    // and holds the PC awake. Left paused, let it go: the transport stays as it
    // is and play reopens the file at the held position.
    const bool paused = snapshot.paused != 0;
    const auto now = std::chrono::steady_clock::now();
    if (!paused) {
        m_lastPlayingStamp = now;
    } else if (now - m_lastPlayingStamp >= kPausedReleaseAfter) {
        SuspendPlayback();
        return;
    }
    if (paused != m_playbackPaused) {
        m_playbackPaused = paused;
        MarkPlayingRow();
        Raise(L"IsPlaybackPlaying");
    }

    if (snapshot.duration_ms != m_durationMs) {
        m_durationMs = snapshot.duration_ms;
        m_durationText = winrt::hstring{
            FormatDuration(std::chrono::milliseconds{static_cast<long long>(m_durationMs)})};
        Raise(L"PlaybackDurationMs");
        Raise(L"PlaybackDurationText");
    }

    if (snapshot.position_ms != m_positionMs) {
        // The label only moves in whole seconds; re-formatting every tick would
        // churn the binding nine times out of ten for no visible change.
        const bool secondRolled = snapshot.position_ms / 1000 != m_positionMs / 1000;
        m_positionMs = snapshot.position_ms;
        Raise(L"PlaybackPositionMs");
        if (secondRolled) {
            m_positionText = winrt::hstring{
                FormatDuration(std::chrono::milliseconds{static_cast<long long>(m_positionMs)})};
            Raise(L"PlaybackPositionText");
        }
    }

    const float level = MeterNorm(snapshot.level);
    // Silence always lands, so a quiet passage never leaves a sliver lit.
    const bool toSilence = level == 0.0f && m_playbackLevel != 0.0f;
    if (toSilence || std::abs(level - m_playbackLevel) >= kPlaybackLevelEpsilon) {
        m_playbackLevel = level;
        Raise(L"PlaybackLevelPercent");
    }
}

void MainViewModel::MarkPlayingRow()
{
    const bool loaded = m_playbackLoaded && m_playingPath.has_value();
    for (uint32_t i = 0; i < m_recordings.Size(); ++i) {
        auto entry = m_recordings.GetAt(i);
        auto row = winrt::get_self<RecordingEntry>(entry);
        const bool isThisOne = loaded && fs::path{std::wstring{entry.FullPath()}} == *m_playingPath;
        row->IsPlaying(isThisOne);
        if (isThisOne) row->SetPlaybackGlyph(m_playbackPaused);
    }
}

void MainViewModel::ClearPlaybackState()
{
    m_playingPath.reset();
    m_playbackLoaded = false;
    m_playbackPaused = false;
    m_playbackSuspended = false;
    m_positionMs = 0;
    m_durationMs = 0;
    m_playbackLevel = 0.0f;
    m_playingFileName = L"";
    m_positionText = L"00:00";
    m_durationText = L"00:00";
    MarkPlayingRow();
    RaisePlaybackProps();
}

void MainViewModel::RaisePlaybackProps()
{
    Raise(L"IsPlaybackLoaded");
    Raise(L"IsPlaybackLive");
    Raise(L"IsPlaybackPlaying");
    Raise(L"PlayingFileName");
    Raise(L"PlaybackPositionText");
    Raise(L"PlaybackDurationText");
    Raise(L"PlaybackPositionMs");
    Raise(L"PlaybackDurationMs");
    Raise(L"PlaybackLevelPercent");
}

winrt::event_token MainViewModel::PropertyChanged(
    winrt::Microsoft::UI::Xaml::Data::PropertyChangedEventHandler const& handler)
{
    return m_propertyChanged.add(handler);
}

void MainViewModel::PropertyChanged(winrt::event_token const& token) noexcept
{
    m_propertyChanged.remove(token);
}

void MainViewModel::Raise(winrt::hstring const& name)
{
    m_propertyChanged(*this, winrt::Microsoft::UI::Xaml::Data::PropertyChangedEventArgs{name});
}

std::filesystem::path MainViewModel::NextRecordingPath() const
{
    const auto now = std::chrono::system_clock::now();
    const auto tt = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
    localtime_s(&tm, &tt);
    wchar_t name[64];
    wcsftime(name, std::size(name), L"yip-%Y%m%d-%H%M%S", &tm);
    const std::wstring stem{name};
    const std::wstring ext{::yip::audiofmt::Extension(m_settings.format)};
    auto path = m_settings.output_folder / (stem + ext);
    // Names only resolve to the second and the writers truncate, so a take
    // restarted inside the same second would otherwise replace the last one.
    std::error_code ec;
    for (int n = 2; std::filesystem::exists(path, ec); ++n) {
        path = m_settings.output_folder / (stem + L"-" + std::to_wstring(n) + ext);
    }
    return path;
}

bool MainViewModel::IsLiveTake(fs::path const& path) const
{
    if (!m_activeRecordingPath || path.parent_path() != m_activeRecordingPath->parent_path()) return false;
    const auto stem = path.stem().wstring();
    const auto live = m_activeRecordingPath->stem().wstring();
    return stem == live || stem.starts_with(live + L" (part ");
}

void MainViewModel::SetStatus(winrt::hstring const& s)
{
    if (m_statusText == s) return;
    m_statusText = s;
    Raise(L"StatusText");
}

void MainViewModel::SetError(winrt::hstring const& s)
{
    if (m_errorText != s) {
        m_errorText = s;
        Raise(L"ErrorText");
        Raise(L"HasError");
    }
    SetStatus(s);
}

winrt::hstring MainViewModel::LastCoreError(wchar_t const* fallback)
{
    auto msg = Utf8ToWide(rec_last_error());
    if (msg.empty()) msg = fallback;
    return winrt::hstring{msg};
}
} // namespace winrt::yip::viewmodels::implementation
