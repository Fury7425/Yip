#include "pch.h"
#include "App.xaml.h"

#include "AudioCoreInterop.h"
#include "HotkeyManager.h"
#include "MainWindow.xaml.h"
#include "IndicatorWindow.xaml.h"
#include "Startup.h"
#include "TrayIcon.h"

#include <DispatcherQueue.h>
#include <microsoft.ui.xaml.window.h>

#include <winrt/Microsoft.UI.Composition.SystemBackdrops.h>
#include <winrt/Microsoft.UI.Windowing.h>

#include <utility>

namespace winrt {
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Composition::SystemBackdrops;
} // namespace winrt

namespace muw = winrt::Microsoft::UI::Windowing;
namespace muxd = winrt::Microsoft::UI::Dispatching;

namespace {
// Long enough for the pill to finish its Saving hold and fade-out after a take
// ends, and for XAML to let go of a closed window before the working set is
// trimmed.
constexpr auto kIdleDelay = std::chrono::milliseconds(2000);

// Enough of the title bar to grab, in pixels. A saved window whose strip is on
// no display (a monitor since unplugged) opens at the default place instead.
constexpr int kTitleStripPx = 40;

/// The pill behind the Window it is held as. Null when there is none.
winrt::yip::implementation::IndicatorWindow* PillOf(winrt::Microsoft::UI::Xaml::Window const& window)
{
    if (!window) return nullptr;
    return winrt::get_self<winrt::yip::implementation::IndicatorWindow>(window.as<winrt::yip::IndicatorWindow>());
}
} // namespace

namespace winrt::yip::implementation {
App::App()
{
    InitializeComponent();

    UnhandledException(
        [](IInspectable const&, winrt::Microsoft::UI::Xaml::UnhandledExceptionEventArgs const& e) {
            const auto msg = e.Message();
            ::OutputDebugStringW(L"Yip unhandled: ");
            ::OutputDebugStringW(msg.c_str());
            ::OutputDebugStringW(L"\n");
        });
}

void App::OnLaunched(winrt::Microsoft::UI::Xaml::LaunchActivatedEventArgs const& /*args*/)
{
    // By default the XAML dispatcher shuts down, and the process with it, when
    // the last window closes. Yip closes its windows while it keeps running in
    // the tray, so only Quit() ends it.
    winrt::Microsoft::UI::Xaml::Application::Current().DispatcherShutdownMode(
        winrt::Microsoft::UI::Xaml::DispatcherShutdownMode::OnExplicitShutdown);

    EnsureSystemDispatcherQueue();

    auto dispatcher = muxd::DispatcherQueue::GetForCurrentThread();
    m_idleTimer = dispatcher.CreateTimer();
    m_idleTimer.Interval(kIdleDelay);
    m_idleTimer.IsRepeating(false);
    m_idleTimer.Tick([this](auto&&, auto&&) { OnIdle(); });

    m_viewModel = winrt::make<winrt::yip::viewmodels::implementation::MainViewModel>();
    m_vmToken = m_viewModel.PropertyChanged({this, &App::OnViewModelPropertyChanged});

    // Live device updates via IMMNotificationClient. The callback fires on a
    // WASAPI worker thread, so it is marshalled here before touching the view
    // model. Kept windowless, so a hotkey take never aims at a device that
    // has gone.
    //
    // Plugging in one headset raises a burst of notifications, and each refresh
    // enumerates every endpoint and rebuilds the picker, so a refresh already
    // queued covers the ones that arrive before it runs.
    m_deviceWatcher = std::make_unique<::yip::interop::DeviceWatcher>([this, dispatcher]() {
        if (m_deviceRefreshQueued.exchange(true)) return;
        const bool queued = dispatcher.TryEnqueue([this]() {
            // Cleared first: a change during the refresh queues another.
            m_deviceRefreshQueued = false;
            if (m_viewModel && !m_quitting) m_viewModel.RefreshDevices();
        });
        if (!queued) m_deviceRefreshQueued = false;
    });

    // Subscribed before any window, so the view model is reconciled before a
    // window reacts to the same event.
    m_stateToken = ::yip::RecordingStateBus::Subscribe(dispatcher, [this](bool recording) {
        OnRecordingStateChanged(recording);
    });

    SetupTray();
    SetupHotkey();

    // Started at sign-in: stay in the notification area, no window.
    if (std::wstring_view{::GetCommandLineW()}.find(::yip::startup::kBackgroundArg) !=
        std::wstring_view::npos) {
        // The window's constructor normally fills the device list. Without one
        // the hotkey and the tray had no input device to record from.
        m_viewModel.RefreshDevices();
        NotifyIfHidden(L"Yip needs attention");
        RestartIdleTimer();
        return;
    }

    CreateMainWindow();
    m_window.Activate();
}

App::~App()
{
    m_hotkey.reset();
    TeardownTray();
}

void App::EnsureSystemDispatcherQueue()
{
    if (winrt::Windows::System::DispatcherQueue::GetForCurrentThread()) return;
    DispatcherQueueOptions options{sizeof(DispatcherQueueOptions), DQTYPE_THREAD_CURRENT, DQTAT_COM_NONE};
    // A failure leaves each window to try on its own, as it always did.
    (void)::CreateDispatcherQueueController(
        options, reinterpret_cast<ABI::Windows::System::IDispatcherQueueController**>(
                     winrt::put_abi(m_systemQueue)));
}

// ============================================================ Notification area

void App::SetupTray()
{
    ::yip::TrayIcon::Callbacks callbacks;
    callbacks.onShow = [this]() { ShowMainWindow(); };
    callbacks.onToggleRecording = [this]() { ToggleRecording(); };
    callbacks.onExit = [this]() { Quit(false); };
    callbacks.onEndSession = [this]() {
        // The take first: nothing after it is worth losing it for.
        (void)::rec_stop();
        RememberWindowRect();
    };
    callbacks.isClickThrough = [this]() {
        auto const* pill = PillOf(m_indicator);
        return pill ? pill->ClickThrough() : ::yip::IndicatorPersistence::Load().click_through;
    };
    callbacks.onToggleClickThrough = [this]() {
        if (auto* pill = PillOf(m_indicator)) {
            pill->ToggleClickThrough();
            return;
        }
        // No pill between takes; the next one reads this.
        auto state = ::yip::IndicatorPersistence::Load();
        state.click_through = !state.click_through;
        (void)state.Save();
    };
    m_tray = std::make_unique<::yip::TrayIcon>(std::move(callbacks));
    m_tray->SetRecording(::yip::RecordingStateBus::IsRecording());
}

void App::TeardownTray()
{
    m_tray.reset();
}

// ============================================================ Hotkey

void App::SetupHotkey()
{
    // WM_HOTKEY needs a window that is always there. The tray's hidden host is
    // exactly that; the main window no longer is.
    if (!m_tray || !m_tray->HostWindow()) return;
    m_hotkey = std::make_unique<::yip::HotkeyManager>(m_tray->HostWindow(), [this]() { ToggleRecording(); });
    ApplyHotkey();
}

void App::ApplyHotkey()
{
    if (!m_hotkey || !m_viewModel) return;
    if (!m_hotkey->Register(m_viewModel.HotkeyMods(), m_viewModel.HotkeyVk())) {
        m_viewModel.ReportHotkeyConflict();
    }
}

void App::OnViewModelPropertyChanged(winrt::Windows::Foundation::IInspectable const& /*sender*/,
                                     winrt::Microsoft::UI::Xaml::Data::PropertyChangedEventArgs const& args)
{
    // ApplySettings raises HotkeyMods then HotkeyVk; re-registering once, on
    // the second, sees both. Register() drops the old combo first.
    if (args.PropertyName() == L"HotkeyVk") ApplyHotkey();

    if (args.PropertyName() == L"ShowIndicator") {
        if (!m_viewModel.ShowIndicator()) {
            // Mid-take included: closing it hands its memory back at once.
            if (m_indicator) {
                m_indicator.Close();
                m_indicator = nullptr;
            }
        } else if (::rec_is_recording()) {
            EnsureIndicator();
        }
    }
}

// ============================================================ Capture state

void App::OnRecordingStateChanged(bool recording)
{
    if (m_quitting) return;
    if (m_tray) m_tray->SetRecording(recording);
    // Also where a take that failed on its own is finalised and reported.
    if (m_viewModel) m_viewModel.SyncRecordingState(recording);

    if (recording) {
        if (m_idleTimer) m_idleTimer.Stop();
        EnsureIndicator();
        return;
    }
    // A clean stop clears the error, so one still standing is this take's.
    NotifyIfHidden(L"Recording problem");
    RestartIdleTimer();
}

void App::EnsureIndicator()
{
    if (m_indicator || m_quitting || !m_viewModel.ShowIndicator()) return;
    // Its constructor reads the live state and transitions straight into
    // Recording; it never needs Activate(), since visibility is driven by
    // AppWindow.Show()/Hide() inside it.
    m_indicator = winrt::make<winrt::yip::implementation::IndicatorWindow>();
    // Only ever a stop: a second click on a pill already fading out must not
    // start a new take.
    PillOf(m_indicator)->StopHandler([this]() {
        if (::rec_is_recording()) ToggleRecording();
    });
}

void App::RestartIdleTimer()
{
    if (!m_idleTimer || m_quitting) return;
    m_idleTimer.Stop();
    m_idleTimer.Start();
}

void App::OnIdle()
{
    if (m_quitting || ::rec_is_recording()) return;
    if (m_indicator) {
        // Faded out by now. Closing it gives back its XAML tree, composition
        // device and backdrop; the next take builds a fresh one.
        m_indicator.Close();
        m_indicator = nullptr;
        // Trim on the next pass, once XAML has actually released it.
        RestartIdleTimer();
        return;
    }
    if (!m_window) TrimWorkingSet();
}

void App::TrimWorkingSet()
{
    // Only with nothing running: pages trimmed here come back as faults, and
    // neither the capture nor the render thread should be the one taking them.
    if (::rec_is_recording() || ::play_is_playing()) return;
    // Hands the pages XAML no longer touches back to the system. They are
    // faulted back in on demand if a window opens again.
    (void)::SetProcessWorkingSetSize(::GetCurrentProcess(), static_cast<SIZE_T>(-1),
                                     static_cast<SIZE_T>(-1));
}

// ============================================================ Window lifetime

void App::CreateMainWindow()
{
    auto window = winrt::make<winrt::yip::implementation::MainWindow>(m_viewModel);
    window.Title(L"Yip");
    m_window = window;
    auto const& s = winrt::get_self<winrt::yip::viewmodels::implementation::MainViewModel>(m_viewModel)->Store();
    const RECT strip{s.window_x, s.window_y, s.window_x + s.window_w, s.window_y + kTitleStripPx};
    if (s.window_w > 0 && s.window_h > 0 && ::MonitorFromRect(&strip, MONITOR_DEFAULTTONULL)) {
        if (auto appWindow = m_window.AppWindow()) {
            // Two steps: moving onto a display with another DPI rescales the
            // window, and the saved size has to be what stands afterwards.
            appWindow.Move({s.window_x, s.window_y});
            appWindow.Resize({s.window_w, s.window_h});
        }
    }
    WireMainWindow();
}

void App::RememberWindowRect()
{
    if (!m_window || !m_viewModel) return;
    auto appWindow = m_window.AppWindow();
    if (!appWindow) return;
    auto presenter = appWindow.Presenter().try_as<muw::OverlappedPresenter>();
    if (presenter && presenter.State() != muw::OverlappedPresenterState::Restored) return;

    const auto pos = appWindow.Position();
    const auto size = appWindow.Size();
    auto& s = winrt::get_self<winrt::yip::viewmodels::implementation::MainViewModel>(m_viewModel)->Store();
    if (s.window_x == pos.X && s.window_y == pos.Y && s.window_w == size.Width && s.window_h == size.Height) {
        return;
    }
    s.window_x = pos.X;
    s.window_y = pos.Y;
    s.window_w = size.Width;
    s.window_h = size.Height;
    (void)s.AutoSave();
}

void App::WireMainWindow()
{
    if (!m_window) return;
    auto appWindow = m_window.AppWindow();
    if (!appWindow) return;

    appWindow.Closing([this](muw::AppWindow const& /*sender*/, muw::AppWindowClosingEventArgs const& /*args*/) {
        if (m_quitting) return;
        RememberWindowRect();

        // Without a registered icon there would be nothing left to click:
        // closing then would strand the process exactly as it used to, alive
        // with no window and no way back. So that close is a real quit.
        if (!m_tray || !m_tray->IsLive()) {
            Quit(true);
            return;
        }

        // A take being recorded carries on without the window — that is the
        // point of closing to the tray. Playback does not: it is something you
        // are listening to in the window, and it stops with it. The view model
        // keeps the take and position, so the next window comes back as this
        // one left.
        if (m_viewModel) m_viewModel.SuspendPlayback();

        // Windows 11 files a new notification icon into the overflow flyout
        // rather than onto the taskbar, and no API promotes it out of there.
        // The balloon is what points at the chevron the first time the window
        // disappears.
        if (m_tray && !m_hintShown) {
            m_tray->ShowHint(L"Yip is still running",
                             L"The window is closed, not the app - recording and the hotkey carry on. "
                             L"Click this icon to bring the window back, or right-click it for Exit.");
            m_hintShown = true;
        }
    });

    m_window.Closed([this](auto&&, auto&&) {
        // Not released inside the window's own event: the last reference goes
        // on the next turn of the queue, once the event has unwound.
        auto closing = std::exchange(m_window, nullptr);
        muxd::DispatcherQueue::GetForCurrentThread().TryEnqueue([closing]() {});
        RestartIdleTimer();
    });
}

void App::ShowMainWindow()
{
    if (m_quitting) return;
    if (!m_window) CreateMainWindow();
    if (!m_window) return;

    // AppWindow::Show is what undoes Hide; ShowWindow alone leaves the window
    // out of the taskbar and Alt-Tab.
    if (auto appWindow = m_window.AppWindow()) {
        appWindow.Show();
    }

    HWND hwnd = nullptr;
    if (auto native = m_window.try_as<::IWindowNative>()) {
        native->get_WindowHandle(&hwnd);
    }
    if (!hwnd) {
        m_window.Activate();
        return;
    }

    if (::IsIconic(hwnd)) {
        ::ShowWindow(hwnd, SW_RESTORE);
    }
    m_window.Activate();
    ::SetForegroundWindow(hwnd);
}

void App::Quit(bool windowAlreadyClosing)
{
    if (m_quitting) return;
    m_quitting = true;
    // The Closing handler has already done this when the window is closing.
    if (!windowAlreadyClosing) RememberWindowRect();

    // A take in flight is finalised rather than truncated.
    if (::rec_is_recording()) {
        (void)::rec_stop();
    }
    // And playback lets go of its file, for the same reason.
    (void)::play_stop();

    if (m_idleTimer) m_idleTimer.Stop();
    ::yip::RecordingStateBus::Unsubscribe(m_stateToken);
    m_stateToken = 0;
    if (m_viewModel && m_vmToken) {
        m_viewModel.PropertyChanged(m_vmToken);
        m_vmToken = {};
    }
    m_deviceWatcher.reset();
    // The hotkey is subclassed onto the tray's host window: it goes first.
    m_hotkey.reset();
    TeardownTray();

    if (m_indicator) {
        m_indicator.Close();
        m_indicator = nullptr;
    }
    // With the dispatcher on explicit shutdown, closing windows ends nothing
    // by itself; Exit() below is the exit.
    if (!windowAlreadyClosing && m_window) {
        m_window.Close();
    }
    Exit();
}

void App::ToggleRecording()
{
    if (!m_viewModel || m_quitting) return;
    const bool wasRecording = m_viewModel.IsRecording();
    m_viewModel.ToggleRecording();
    if (!wasRecording && !m_viewModel.IsRecording()) NotifyIfHidden(L"Recording did not start");
}

void App::NotifyIfHidden(const wchar_t* title)
{
    if (m_window || !m_tray || !m_viewModel || !m_viewModel.HasError()) return;
    m_tray->ShowHint(title, m_viewModel.ErrorText().c_str());
}
} // namespace winrt::yip::implementation
