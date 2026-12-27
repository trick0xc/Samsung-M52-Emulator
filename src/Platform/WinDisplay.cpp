#include "HostDisplay.hpp"
#include "Clock.hpp"
#include "FrameStats.hpp"
#include "HostOs.hpp"
#include "Mdss.hpp"
#include "Png.hpp"
#include "ResetGate.hpp"
#include "Scanout.hpp"
#include "Spmi.hpp"
#include "Touchscreen.hpp"

#include <windows.h>
#include <windowsx.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// The Windows counterpart of MacDisplay.mm and MacInput.mm: a GDI window that shows the frames
// the display controller composes, with the mouse as the touchscreen and the keyboard as the
// side keys.

static constexpr wchar_t WINDOW_CLASS[] = L"Dm2qEmulatorWindow";
static constexpr wchar_t WINDOW_TITLE[] = L"Android";
static constexpr UINT FRAME_READY_MESSAGE = WM_APP + 1;
static constexpr Types::U64 CAPTURE_INTERVAL_NANOS = 16666666ULL;
static constexpr Types::U64 COMPOSITOR_WAIT_NANOS = 4000000ULL;
static constexpr DWORD EVENT_WAIT_MILLISECONDS = 50;
static constexpr int DEFAULT_CLIENT_WIDTH = 360;
static constexpr int DEFAULT_CLIENT_HEIGHT = 780;
static constexpr int DEFAULT_DPI = 96;
static constexpr float DISPLAY_GAMMA = 2.2f;
static constexpr Types::U32 BRIGHTNESS_ONE = 256;
static constexpr double TOUCH_RANGE = 4095.0;
static constexpr WPARAM POWER_KEY = 'P';
static constexpr WPARAM VOLUME_UP_KEY = VK_PRIOR;
static constexpr WPARAM VOLUME_DOWN_KEY = VK_NEXT;

static HWND gWindow;
static std::atomic<bool> gClosed{false};
// gFrameMutex guards the last composed RGBA frame; gDisplayMutex guards the BGRA copy the window
// paints, so a slow paint never holds up the compositor for longer than a buffer swap. Take
// gFrameMutex first when holding both.
static std::mutex gFrameMutex;
static std::vector<Types::U8> gPending;
static unsigned gWidth, gHeight;
static std::mutex gDisplayMutex;
static std::vector<Types::U8> gBgra;
static unsigned gShownWidth, gShownHeight;
static Types::U64 gCommit;
static Types::U64 gLastCapture;
static std::mutex gSnapshotMutex;
static std::string gSnapshotPath;
static std::atomic<bool> gSnapshotRequested{false};
static Types::U64 gCaptureCount;
static Types::U64 gCaptureNanos;
static Types::U64 gCaptureMaxNanos;
static std::thread gCompositor;
static std::mutex gJobMutex;
static Mdss::Composition gJob;
static bool gJobPending;
static std::atomic<bool> gCompositorStop{false};
static float gLuminance = -1.0f;
static std::atomic<Types::U32> gBrightness{BRIGHTNESS_ONE};

static bool gPressed;
static double gContactX, gContactY;
static bool gPowerPressed, gVolumeUpPressed, gVolumeDownPressed;

struct Placement
{
    int x;
    int y;
    int width;
    int height;
};

// The largest rectangle with the frame's aspect ratio that fits the client area, centred.
static Placement Fit(int clientWidth, int clientHeight, unsigned imageWidth, unsigned imageHeight)
{
    Placement placement = {};
    if (clientWidth <= 0 || clientHeight <= 0 || imageWidth == 0 || imageHeight == 0) return placement;
    const double scale = std::min(static_cast<double>(clientWidth) / imageWidth, static_cast<double>(clientHeight) / imageHeight);
    placement.width = static_cast<int>(imageWidth * scale + 0.5);
    placement.height = static_cast<int>(imageHeight * scale + 0.5);
    placement.x = (clientWidth - placement.width) / 2;
    placement.y = (clientHeight - placement.height) / 2;
    return placement;
}

static void GatedContact(double x, double y, bool down)
{
    if (!ResetGate::TryEnter()) return;
    Touchscreen::Contact(static_cast<Types::U32>(x), static_cast<Types::U32>(y), down);
    ResetGate::Leave();
}

static void GatedKey(void (*setKey)(bool), bool pressed)
{
    if (!ResetGate::TryEnter()) return;
    setKey(pressed);
    ResetGate::Leave();
}

static void SendContact(HWND window, int pointX, int pointY, bool down)
{
    unsigned imageWidth = 0;
    unsigned imageHeight = 0;
    {
        std::lock_guard<std::mutex> lock(gDisplayMutex);
        imageWidth = gShownWidth;
        imageHeight = gShownHeight;
    }
    RECT client = {};
    GetClientRect(window, &client);
    const Placement placement = Fit(client.right, client.bottom, imageWidth, imageHeight);
    if (placement.width <= 0 || placement.height <= 0) return;

    const double x = static_cast<double>(pointX - placement.x) / placement.width;
    const double y = static_cast<double>(pointY - placement.y) / placement.height;
    if (!gPressed && (x < 0 || x >= 1 || y < 0 || y >= 1)) return;

    gContactX = std::clamp(x, 0.0, 1.0) * TOUCH_RANGE;
    gContactY = std::clamp(y, 0.0, 1.0) * TOUCH_RANGE;
    GatedContact(gContactX, gContactY, down);
    gPressed = down;
}

static void ReleaseContact()
{
    if (gPressed) GatedContact(gContactX, gContactY, false);
    gPressed = false;
    if (gPowerPressed) GatedKey(Spmi::SetPowerKey, false);
    if (gVolumeUpPressed) GatedKey(Spmi::SetVolumeUpKey, false);
    if (gVolumeDownPressed) GatedKey(Spmi::SetVolumeDownKey, false);
    gPowerPressed = gVolumeUpPressed = gVolumeDownPressed = false;
}

// Returns true when the key is one of the phone's side keys.
static bool SideKey(WPARAM key, bool down, bool repeat)
{
    struct Binding
    {
        WPARAM key;
        void (*setKey)(bool);
        bool* pressed;
    };
    const Binding bindings[] = {
        { POWER_KEY, Spmi::SetPowerKey, &gPowerPressed },
        { VOLUME_UP_KEY, Spmi::SetVolumeUpKey, &gVolumeUpPressed },
        { VOLUME_DOWN_KEY, Spmi::SetVolumeDownKey, &gVolumeDownPressed },
    };
    for (const Binding& binding : bindings)
    {
        if (binding.key != key) continue;
        if (down && (repeat || *binding.pressed)) return true;
        if (!down && !*binding.pressed) return true;
        GatedKey(binding.setKey, down);
        *binding.pressed = down;
        return true;
    }
    return false;
}

// Converts the RGBA frame to the BGRA rows GDI expects, applying the panel brightness. The caller
// holds gFrameMutex.
static bool ConvertPending(std::vector<Types::U8>& bgra)
{
    const size_t pixels = static_cast<size_t>(gWidth) * gHeight;
    if (pixels == 0 || gPending.size() < pixels * 4u) return false;
    bgra.resize(pixels * 4u);
    const Types::U32 scale = gBrightness.load();
    const Types::U8* source = gPending.data();
    Types::U8* target = bgra.data();
    for (size_t pixel = 0; pixel < pixels; ++pixel, source += 4, target += 4)
    {
        target[0] = static_cast<Types::U8>((source[2] * scale) >> 8);
        target[1] = static_cast<Types::U8>((source[1] * scale) >> 8);
        target[2] = static_cast<Types::U8>((source[0] * scale) >> 8);
        target[3] = 0xFF;
    }
    return true;
}

// Hands a converted frame to the window; the previous one comes back in bgra for reuse. The
// caller holds gFrameMutex, so frames reach the window in the order they were composed.
static void Show(std::vector<Types::U8>& bgra, unsigned width, unsigned height)
{
    std::lock_guard<std::mutex> lock(gDisplayMutex);
    gBgra.swap(bgra);
    gShownWidth = width;
    gShownHeight = height;
}

static void FollowPanelLuminance()
{
    if (!ResetGate::TryEnter()) return;
    const float luminance = Mdss::PanelLuminance();
    ResetGate::Leave();
    if (!gWindow || luminance == gLuminance) return;
    gLuminance = luminance;
    const float level = std::pow(std::clamp(luminance, 0.0f, 1.0f), 1.0f / DISPLAY_GAMMA);
    gBrightness.store(static_cast<Types::U32>(level * BRIGHTNESS_ONE + 0.5f));
    {
        std::lock_guard<std::mutex> lock(gFrameMutex);
        std::vector<Types::U8> bgra;
        if (!ConvertPending(bgra)) return;
        Show(bgra, gWidth, gHeight);
    }
    InvalidateRect(gWindow, nullptr, FALSE);
}

static void ComposeFrame(const Mdss::Composition& composition)
{
    // Only the compositor thread uses this; Show swaps the window's previous buffer into it.
    static std::vector<Types::U8> back;
    const auto bytes = Scanout::FrameBytes(composition);
    if (bytes == 0) return;
    const Types::U64 captureStart = Clock::HostNanos();
    Scanout::Report report = {};
    Mdss::Composition shown = composition;
    {
        std::lock_guard<std::mutex> lock(gFrameMutex);
        if (gPending.size() != bytes) gPending.assign(static_cast<size_t>(bytes), 0);
        Types::U64 sequence = 0;
        auto status = Mdss::ReadComposed(shown, gPending.data(), bytes, report, sequence);
        if (status == Types::Status::NotFound || status == Types::Status::InvalidArgument)
        {
            shown = composition;
            status = Mdss::ReadDisplay(composition, gPending.data(), bytes, report);
        }
        if (status != Types::Status::Ok && status != Types::Status::Unsupported && status != Types::Status::Unmapped) return;
        gWidth = composition.width;
        gHeight = composition.height;
        if (ConvertPending(back)) Show(back, gWidth, gHeight);
    }
    FrameStats::NoteCapture(shown.commitCount < composition.commitCount);
    const Types::U64 captureNanos = Clock::HostNanos() - captureStart;
    ++gCaptureCount;
    gCaptureNanos += captureNanos;
    if (captureNanos > gCaptureMaxNanos) gCaptureMaxNanos = captureNanos;
    PostMessageW(gWindow, FRAME_READY_MESSAGE, 0, static_cast<LPARAM>(shown.commitCount));
}

static void CompositorLoop()
{
    HostOs::ConfigureThread("display-compositor", HostOs::ThreadClass::UserInteractive);
    Types::U64 seen = 0;
    while (!gCompositorStop.load())
    {
        const Types::U64 sequence = Mdss::WaitComposed(seen, COMPOSITOR_WAIT_NANOS);
        if (!ResetGate::TryEnter()) continue;
        Mdss::Composition composition = {};
        bool compose = false;
        {
            std::lock_guard<std::mutex> lock(gJobMutex);
            if (gJobPending)
            {
                composition = gJob;
                gJobPending = false;
                compose = true;
            }
        }
        if (sequence != seen)
        {
            seen = sequence;
            Mdss::DisplayComposition(composition);
            compose = true;
        }
        if (compose && !gCompositorStop.load()) ComposeFrame(composition);
        ResetGate::Leave();
    }
}

static void Paint(HWND window)
{
    PAINTSTRUCT paint = {};
    const HDC context = BeginPaint(window, &paint);
    RECT client = {};
    GetClientRect(window, &client);
    {
        std::lock_guard<std::mutex> lock(gDisplayMutex);
        const size_t pixels = static_cast<size_t>(gShownWidth) * gShownHeight;
        if (pixels != 0 && gBgra.size() >= pixels * 4u)
        {
            const Placement placement = Fit(client.right, client.bottom, gShownWidth, gShownHeight);
            BITMAPINFO bitmap = {};
            bitmap.bmiHeader.biSize = sizeof(bitmap.bmiHeader);
            bitmap.bmiHeader.biWidth = static_cast<LONG>(gShownWidth);
            bitmap.bmiHeader.biHeight = -static_cast<LONG>(gShownHeight);
            bitmap.bmiHeader.biPlanes = 1;
            bitmap.bmiHeader.biBitCount = 32;
            bitmap.bmiHeader.biCompression = BI_RGB;
            SetStretchBltMode(context, HALFTONE);
            SetBrushOrgEx(context, 0, 0, nullptr);
            StretchDIBits(context, placement.x, placement.y, placement.width, placement.height, 0, 0, static_cast<int>(gShownWidth),
                          static_cast<int>(gShownHeight), gBgra.data(), &bitmap, DIB_RGB_COLORS, SRCCOPY);
            ExcludeClipRect(context, placement.x, placement.y, placement.x + placement.width, placement.y + placement.height);
        }
    }
    FillRect(context, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
    EndPaint(window, &paint);
}

static LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam)
{
    switch (message)
    {
    case WM_PAINT:
        Paint(window);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    case WM_SIZE:
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    case FRAME_READY_MESSAGE:
        InvalidateRect(window, nullptr, FALSE);
        FrameStats::NotePresent(static_cast<Types::U64>(lParam));
        return 0;
    case WM_LBUTTONDOWN:
        SetFocus(window);
        SetCapture(window);
        SendContact(window, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), true);
        return 0;
    case WM_MOUSEMOVE:
        if (gPressed) SendContact(window, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), true);
        return 0;
    case WM_LBUTTONUP:
        if (gPressed) SendContact(window, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), false);
        ReleaseCapture();
        return 0;
    case WM_KEYDOWN:
    case WM_KEYUP:
    {
        const bool down = message == WM_KEYDOWN;
        // Bit 30 of lParam is set when the key was already down: an auto-repeat.
        const bool repeat = down && (lParam & (1L << 30)) != 0;
        if (SideKey(wParam, down, repeat)) return 0;
        break;
    }
    case WM_CAPTURECHANGED:
        if (gPressed && reinterpret_cast<HWND>(lParam) != window) ReleaseContact();
        return 0;
    case WM_KILLFOCUS:
        ReleaseContact();
        return 0;
    case WM_CLOSE:
        ReleaseContact();
        gClosed.store(true);
        ShowWindow(window, SW_HIDE);
        return 0;
    default:
        break;
    }
    return DefWindowProcW(window, message, wParam, lParam);
}

bool HostDisplay::Available() { return true; }
bool HostDisplay::Active() { return gWindow != nullptr; }

bool HostDisplay::Start()
{
    SetProcessDPIAware();
    const HINSTANCE instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW windowClass = {};
    windowClass.cbSize = sizeof(windowClass);
    windowClass.lpfnWndProc = WindowProcedure;
    windowClass.hInstance = instance;
    windowClass.hCursor = LoadCursorW(nullptr, reinterpret_cast<LPCWSTR>(IDC_ARROW));
    windowClass.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    windowClass.lpszClassName = WINDOW_CLASS;
    if (!RegisterClassExW(&windowClass) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return false;

    // The Mac window opens at 360x780 points; scale that by the screen DPI and keep it on screen.
    const HDC screen = GetDC(nullptr);
    const int dpi = screen ? GetDeviceCaps(screen, LOGPIXELSY) : DEFAULT_DPI;
    if (screen) ReleaseDC(nullptr, screen);
    RECT work = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int clientHeight = MulDiv(DEFAULT_CLIENT_HEIGHT, dpi, DEFAULT_DPI);
    const int available = (work.bottom - work.top) * 9 / 10;
    if (available > 0 && clientHeight > available) clientHeight = available;
    const int clientWidth = MulDiv(clientHeight, DEFAULT_CLIENT_WIDTH, DEFAULT_CLIENT_HEIGHT);

    const DWORD style = WS_OVERLAPPEDWINDOW;
    RECT frame = { 0, 0, clientWidth, clientHeight };
    AdjustWindowRect(&frame, style, FALSE);
    gClosed.store(false);
    gWindow = CreateWindowExW(0, WINDOW_CLASS, WINDOW_TITLE, style, CW_USEDEFAULT, CW_USEDEFAULT, frame.right - frame.left,
                              frame.bottom - frame.top, nullptr, nullptr, instance, nullptr);
    if (!gWindow) return false;
    ShowWindow(gWindow, SW_SHOWNORMAL);
    UpdateWindow(gWindow);
    SetForegroundWindow(gWindow);

    gCompositorStop.store(false);
    gJobPending = false;
    gCompositor = std::thread(CompositorLoop);
    return true;
}

bool HostDisplay::Capture()
{
    if (gClosed.load()) return false;
    if (!Active() || Mdss::ComposedSequence() != 0u) return true;
    const Types::U64 now = Clock::GuestNanos();
    if (now - gLastCapture < CAPTURE_INTERVAL_NANOS || Mdss::CommitCount() == gCommit) return true;
    gLastCapture = now;
    Mdss::Composition composition = {};
    Mdss::DisplayComposition(composition);
    if (Scanout::FrameBytes(composition) == 0) return true;
    gCommit = composition.commitCount;
    {
        std::lock_guard<std::mutex> lock(gJobMutex);
        gJob = composition;
        gJobPending = true;
    }
    return true;
}

void HostDisplay::SetSnapshotPath(const char* path)
{
    std::lock_guard<std::mutex> lock(gSnapshotMutex);
    gSnapshotPath = path ? path : "";
}

void HostDisplay::RequestSnapshot()
{
    gSnapshotRequested.store(true);
}

static void SaveSnapshot()
{
    if (!gSnapshotRequested.exchange(false)) return;
    std::string path;
    {
        std::lock_guard<std::mutex> lock(gSnapshotMutex);
        path = gSnapshotPath;
    }
    if (path.empty() || !gWindow) return;
    std::vector<Types::U8> rgba;
    unsigned width = 0;
    unsigned height = 0;
    {
        std::lock_guard<std::mutex> lock(gFrameMutex);
        width = gWidth;
        height = gHeight;
        const size_t bytes = static_cast<size_t>(width) * height * 4u;
        if (bytes == 0 || gPending.size() < bytes) return;
        rgba.assign(gPending.begin(), gPending.begin() + static_cast<std::ptrdiff_t>(bytes));
    }
    if (!Types::IsOk(Png::WriteRgba(path.c_str(), rgba.data(), width, height)))
        std::fprintf(stderr, "dm2q-emu: window snapshot %s could not be written\n", path.c_str());
}

Machine::RunResult HostDisplay::Run(Types::U64 budget)
{
    if (!Active()) return Machine::RunSystem(budget);
    Machine::RunResult result = {};
    std::atomic<bool> done{false};
    std::thread worker([&] {
        result = Machine::RunSystem(budget);
        done.store(true);
        PostMessageW(gWindow, WM_NULL, 0, 0);
    });
    while (!done.load())
    {
        MsgWaitForMultipleObjects(0, nullptr, FALSE, EVENT_WAIT_MILLISECONDS, QS_ALLINPUT);
        MSG message = {};
        while (PeekMessageW(&message, nullptr, 0, 0, PM_REMOVE))
        {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
        SaveSnapshot();
        FollowPanelLuminance();
    }
    worker.join();
    return result;
}

void HostDisplay::Stop()
{
    if (gCompositor.joinable())
    {
        gCompositorStop.store(true);
        gCompositor.join();
    }
    if (gCaptureCount)
        std::fprintf(stderr, "window: %llu captures, %llu ms total, %llu ms average, %llu ms max\n",
                     static_cast<unsigned long long>(gCaptureCount), static_cast<unsigned long long>(gCaptureNanos / 1000000),
                     static_cast<unsigned long long>(gCaptureNanos / gCaptureCount / 1000000),
                     static_cast<unsigned long long>(gCaptureMaxNanos / 1000000));
    if (gWindow)
    {
        DestroyWindow(gWindow);
        gWindow = nullptr;
        UnregisterClassW(WINDOW_CLASS, GetModuleHandleW(nullptr));
        gLuminance = -1.0f;
        gBrightness.store(BRIGHTNESS_ONE);
    }
    {
        std::lock_guard<std::mutex> lock(gFrameMutex);
        gPending.clear();
        gPending.shrink_to_fit();
        gWidth = gHeight = 0;
    }
    {
        std::lock_guard<std::mutex> lock(gDisplayMutex);
        gBgra.clear();
        gBgra.shrink_to_fit();
        gShownWidth = gShownHeight = 0;
    }
    gCommit = gLastCapture = 0;
}
