#include "HostDisplay.hpp"
#include "Clock.hpp"
#include "FrameStats.hpp"
#include "HostOs.hpp"
#include "Machine.hpp"
#include "Mdss.hpp"
#include "Snapshot.hpp"
#include "Png.hpp"
#include "ResetGate.hpp"
#include "Scanout.hpp"
#include "Spmi.hpp"
#include "Touchscreen.hpp"

#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>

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
// A third of the panel (1080x2340 on the S23, 1080x2400 on the M52), so the window keeps its aspect.
static constexpr int DEFAULT_CLIENT_WIDTH = static_cast<int>(Mdss::CONSOLE_WIDTH / 3u);
static constexpr int DEFAULT_CLIENT_HEIGHT = static_cast<int>(Mdss::CONSOLE_HEIGHT / 3u);
// DM2Q_WINDOW_TITLE replaces the title.
static constexpr wchar_t WINDOW_TITLE_ENV[] = L"DM2Q_WINDOW_TITLE";
static constexpr DWORD WINDOW_TITLE_SUFFIX_MAX = 64;
static constexpr int DEFAULT_DPI = 96;
static constexpr float DISPLAY_GAMMA = 2.2f;
static constexpr Types::U32 BRIGHTNESS_ONE = 256;
static constexpr double TOUCH_RANGE = 4095.0;
static constexpr WPARAM POWER_KEY = 'P';
static constexpr WPARAM VOLUME_UP_KEY = VK_PRIOR;
static constexpr WPARAM VOLUME_DOWN_KEY = VK_NEXT;
// The toolbar to the right of the panel, in the style of desktop Android emulators: a narrow dark strip against the
// image with square icon buttons (Segoe MDL2 Assets glyphs). A press holds the side key down until the mouse button is
// released, so a long press works too. Sizes are in points at 96 DPI and scale with the screen.
static constexpr int TOOLBAR_POINTS = 48;
static constexpr int TOOL_BUTTON_POINTS = 40;
static constexpr int TOOL_GAP_POINTS = 4;
static constexpr int TOOL_TOP_POINTS = 10;
static constexpr int TOOL_SEPARATOR_POINTS = 14;
static constexpr int TOOL_RADIUS_POINTS = 8;
static constexpr int TOOL_GLYPH_POINTS = 18;
static constexpr int TOOL_BADGE_POINTS = 11;
static constexpr COLORREF TOOLBAR_COLOR = RGB(30, 31, 36);
static constexpr COLORREF TOOLBAR_EDGE_COLOR = RGB(48, 50, 57);
static constexpr COLORREF TOOL_HOVER_COLOR = RGB(52, 54, 62);
static constexpr COLORREF TOOL_PRESSED_COLOR = RGB(47, 125, 225);
static constexpr COLORREF TOOL_ICON_COLOR = RGB(214, 216, 222);
static constexpr COLORREF TOOL_ICON_ACTIVE_COLOR = RGB(255, 255, 255);
static constexpr wchar_t ICON_FONT[] = L"Segoe MDL2 Assets";
static constexpr wchar_t SPEAKER_GLYPH[] = L"\uE767";
static constexpr wchar_t POWER_GLYPH[] = L"\uE7E8";
static constexpr wchar_t CAMERA_GLYPH[] = L"\uE722";
static constexpr wchar_t SCREENSHOT_FOLDER[] = L"capturas";
static constexpr int NO_TOOL = -1;

static HWND gWindow;
static std::atomic<bool> gClosed{false};
static std::atomic<bool> gSuspending{false};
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
static int gDpi = 96;
static int gHeldTool = NO_TOOL;
static int gHoverTool = NO_TOOL;
static bool gTrackingLeave = false;
static bool gToolbarPlaced = false;
static HWND gTooltip;

enum class ToolKind
{
    Key,
    Screenshot
};

struct ToolButton
{
    ToolKind kind;
    const wchar_t* glyph;
    const wchar_t* badge;
    const wchar_t* tip;
    void (*setKey)(bool);
    bool* pressed;
    bool separatorBefore;
};

static const ToolButton TOOL_BUTTONS[] = {
    { ToolKind::Key, SPEAKER_GLYPH, L"+", L"Volume + (Page Up)", Spmi::SetVolumeUpKey, &gVolumeUpPressed, false },
    { ToolKind::Key, SPEAKER_GLYPH, L"\u2212", L"Volume \u2212 (Page Down)", Spmi::SetVolumeDownKey, &gVolumeDownPressed, false },
    { ToolKind::Key, POWER_GLYPH, nullptr, L"Power (P); segure para press\u00e3o longa", Spmi::SetPowerKey, &gPowerPressed, false },
    { ToolKind::Screenshot, CAMERA_GLYPH, nullptr, L"Captura de tela (pasta capturas)", nullptr, nullptr, true },
};
static constexpr int TOOL_COUNT = static_cast<int>(sizeof(TOOL_BUTTONS) / sizeof(TOOL_BUTTONS[0]));

static int Points(int points)
{
    return MulDiv(points, gDpi, 96);
}

static int ToolbarWidth()
{
    return Points(TOOLBAR_POINTS);
}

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

// The part of the client area the panel image uses: everything left of the toolbar.
static RECT ImageArea(const RECT& client)
{
    RECT area = client;
    area.right = std::max<LONG>(area.left, client.right - ToolbarWidth());
    return area;
}

// The toolbar sits against the right edge of the image (or of the image area before the first frame).
static RECT ToolbarRect(const RECT& client)
{
    const RECT area = ImageArea(client);
    unsigned width = 0;
    unsigned height = 0;
    {
        std::lock_guard<std::mutex> lock(gDisplayMutex);
        width = gShownWidth;
        height = gShownHeight;
    }
    LONG left = area.right;
    if (width != 0 && height != 0)
    {
        const Placement placement = Fit(area.right, area.bottom, width, height);
        if (placement.width > 0) left = placement.x + placement.width;
    }
    return RECT{ left, client.top, left + ToolbarWidth(), client.bottom };
}

static RECT ToolRect(const RECT& client, int index)
{
    const RECT bar = ToolbarRect(client);
    int top = Points(TOOL_TOP_POINTS);
    for (int before = 0; before <= index; ++before)
    {
        if (TOOL_BUTTONS[before].separatorBefore) top += Points(TOOL_SEPARATOR_POINTS);
        if (before < index) top += Points(TOOL_BUTTON_POINTS) + Points(TOOL_GAP_POINTS);
    }
    const int left = static_cast<int>(bar.left) + (ToolbarWidth() - Points(TOOL_BUTTON_POINTS)) / 2;
    return RECT{ left, top, left + Points(TOOL_BUTTON_POINTS), top + Points(TOOL_BUTTON_POINTS) };
}

static int ToolAt(HWND window, int x, int y)
{
    RECT client = {};
    GetClientRect(window, &client);
    for (int index = 0; index < TOOL_COUNT; ++index)
    {
        const RECT button = ToolRect(client, index);
        if (x >= button.left && x < button.right && y >= button.top && y < button.bottom) return index;
    }
    return NO_TOOL;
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
    const RECT area = ImageArea(client);
    const Placement placement = Fit(area.right, area.bottom, imageWidth, imageHeight);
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
    gHeldTool = NO_TOOL;
}

static void WriteFramePng(const std::string& path);

static void InvalidateToolbar(HWND window)
{
    RECT client = {};
    GetClientRect(window, &client);
    const RECT bar = ToolbarRect(client);
    InvalidateRect(window, &bar, FALSE);
}

// Saves what the panel shows into capturas\\m52-YYYYMMDD-HHMMSS.png under the working folder.
static void TakeScreenshot()
{
    CreateDirectoryW(SCREENSHOT_FOLDER, nullptr);
    SYSTEMTIME now = {};
    GetLocalTime(&now);
    char path[MAX_PATH];
    std::snprintf(path, sizeof(path), "capturas\\m52-%04u%02u%02u-%02u%02u%02u.png", now.wYear, now.wMonth, now.wDay, now.wHour,
                  now.wMinute, now.wSecond);
    WriteFramePng(path);
}

// Presses or releases what a toolbar button stands for; a key already held from the keyboard is left alone.
static void HoldTool(HWND window, int index, bool down)
{
    if (index < 0 || index >= TOOL_COUNT) return;
    const ToolButton& button = TOOL_BUTTONS[index];
    gHeldTool = down ? index : NO_TOOL;
    if (button.kind == ToolKind::Key && down != *button.pressed)
    {
        GatedKey(button.setKey, down);
        *button.pressed = down;
    }
    if (button.kind == ToolKind::Screenshot && !down) TakeScreenshot();
    InvalidateToolbar(window);
}

static void FillRounded(HDC context, const RECT& rect, int radius, COLORREF color)
{
    const HBRUSH brush = CreateSolidBrush(color);
    const HGDIOBJ previousBrush = SelectObject(context, brush);
    const HGDIOBJ previousPen = SelectObject(context, GetStockObject(NULL_PEN));
    RoundRect(context, rect.left, rect.top, rect.right + 1, rect.bottom + 1, radius, radius);
    SelectObject(context, previousPen);
    SelectObject(context, previousBrush);
    DeleteObject(brush);
}

static void PaintToolbar(HDC context, const RECT& client)
{
    const RECT bar = ToolbarRect(client);
    const HBRUSH barBrush = CreateSolidBrush(TOOLBAR_COLOR);
    FillRect(context, &bar, barBrush);
    DeleteObject(barBrush);
    RECT edge = bar;
    edge.right = edge.left + std::max(1, Points(1));
    const HBRUSH edgeBrush = CreateSolidBrush(TOOLBAR_EDGE_COLOR);
    FillRect(context, &edge, edgeBrush);

    const HFONT icons = CreateFontW(-Points(TOOL_GLYPH_POINTS), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                    CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, ICON_FONT);
    const HFONT badges = CreateFontW(-Points(TOOL_BADGE_POINTS), 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                     CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    const HGDIOBJ previousFont = SelectObject(context, icons);
    SetBkMode(context, TRANSPARENT);

    for (int index = 0; index < TOOL_COUNT; ++index)
    {
        const ToolButton& tool = TOOL_BUTTONS[index];
        const RECT button = ToolRect(client, index);
        const bool active = gHeldTool == index || (tool.pressed != nullptr && *tool.pressed);
        if (tool.separatorBefore)
        {
            RECT line = { bar.left + Points(12), button.top - Points(TOOL_SEPARATOR_POINTS) / 2 - Points(TOOL_GAP_POINTS) / 2,
                          bar.right - Points(12), 0 };
            line.bottom = line.top + std::max(1, Points(1));
            FillRect(context, &line, edgeBrush);
        }
        if (active) FillRounded(context, button, Points(TOOL_RADIUS_POINTS), TOOL_PRESSED_COLOR);
        else if (gHoverTool == index) FillRounded(context, button, Points(TOOL_RADIUS_POINTS), TOOL_HOVER_COLOR);

        SetTextColor(context, active ? TOOL_ICON_ACTIVE_COLOR : TOOL_ICON_COLOR);
        RECT glyph = button;
        if (tool.badge != nullptr) OffsetRect(&glyph, -Points(3), 0);
        SelectObject(context, icons);
        DrawTextW(context, tool.glyph, -1, &glyph, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        if (tool.badge != nullptr)
        {
            RECT badge = { button.left + Points(TOOL_BUTTON_POINTS) / 2 + Points(5), button.top + Points(3), button.right - Points(1),
                           button.top + Points(TOOL_BUTTON_POINTS) / 2 };
            SelectObject(context, badges);
            DrawTextW(context, tool.badge, -1, &badge, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
    }

    SelectObject(context, previousFont);
    DeleteObject(icons);
    DeleteObject(badges);
    DeleteObject(edgeBrush);
}

static void RefreshTooltips(HWND window)
{
    if (!gTooltip) return;
    RECT client = {};
    GetClientRect(window, &client);
    for (int index = 0; index < TOOL_COUNT; ++index)
    {
        TOOLINFOW info = {};
        info.cbSize = sizeof(info);
        info.hwnd = window;
        info.uId = static_cast<UINT_PTR>(index + 1);
        info.rect = ToolRect(client, index);
        SendMessageW(gTooltip, TTM_NEWTOOLRECTW, 0, reinterpret_cast<LPARAM>(&info));
    }
}

static void CreateTooltips(HWND window)
{
    INITCOMMONCONTROLSEX controls = { sizeof(controls), ICC_WIN95_CLASSES };
    InitCommonControlsEx(&controls);
    gTooltip = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP, CW_USEDEFAULT,
                               CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, window, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!gTooltip) return;
    RECT client = {};
    GetClientRect(window, &client);
    for (int index = 0; index < TOOL_COUNT; ++index)
    {
        TOOLINFOW info = {};
        info.cbSize = sizeof(info);
        info.uFlags = TTF_SUBCLASS;
        info.hwnd = window;
        info.uId = static_cast<UINT_PTR>(index + 1);
        info.rect = ToolRect(client, index);
        info.lpszText = const_cast<LPWSTR>(TOOL_BUTTONS[index].tip);
        SendMessageW(gTooltip, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&info));
    }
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

// DM2Q_SPLASH=FILE.bmp: what the window shows until the guest puts its first frame on the panel. A real phone has the
// bootloader's logo there, and no bootloader runs here.
static HBITMAP Splash()
{
    static const HBITMAP bitmap = []() -> HBITMAP
    {
        wchar_t path[MAX_PATH];
        const DWORD length = GetEnvironmentVariableW(L"DM2Q_SPLASH", path, MAX_PATH);

        if (length == 0 || length >= MAX_PATH) return nullptr;

        return static_cast<HBITMAP>(LoadImageW(nullptr, path, IMAGE_BITMAP, 0, 0, LR_LOADFROMFILE | LR_CREATEDIBSECTION));
    }();

    return bitmap;
}

// The caption follows the dark toolbar. Windows 10 before 2004 has no such attribute, and keeps its white caption.
static void DarkenTitleBar(HWND window)
{
    static constexpr DWORD USE_IMMERSIVE_DARK_MODE = 20;
    using SetAttribute = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);

    const HMODULE library = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);

    if (library == nullptr) return;

    const auto setAttribute = reinterpret_cast<SetAttribute>(reinterpret_cast<void*>(GetProcAddress(library, "DwmSetWindowAttribute")));
    const BOOL dark = TRUE;

    if (setAttribute != nullptr) setAttribute(window, USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
}

static void PaintSplash(HDC context, const RECT& area)
{
    const HBITMAP splash = Splash();
    BITMAP shape = {};

    if (splash == nullptr || GetObjectW(splash, sizeof(shape), &shape) == 0) return;

    const Placement placement = Fit(area.right, area.bottom, static_cast<Types::U32>(shape.bmWidth), static_cast<Types::U32>(shape.bmHeight));
    const HDC source = CreateCompatibleDC(context);
    const HGDIOBJ previous = SelectObject(source, splash);

    SetStretchBltMode(context, HALFTONE);
    SetBrushOrgEx(context, 0, 0, nullptr);
    StretchBlt(context, placement.x, placement.y, placement.width, placement.height, source, 0, 0, shape.bmWidth, shape.bmHeight, SRCCOPY);
    SelectObject(source, previous);
    DeleteDC(source);
    ExcludeClipRect(context, placement.x, placement.y, placement.x + placement.width, placement.y + placement.height);
}

static void Paint(HWND window)
{
    PAINTSTRUCT paint = {};
    const HDC context = BeginPaint(window, &paint);
    RECT client = {};
    GetClientRect(window, &client);
    const RECT area = ImageArea(client);
    const RECT bar = ToolbarRect(client);
    PaintToolbar(context, client);
    ExcludeClipRect(context, bar.left, bar.top, bar.right, bar.bottom);
    {
        std::lock_guard<std::mutex> lock(gDisplayMutex);
        const size_t pixels = static_cast<size_t>(gShownWidth) * gShownHeight;
        if (pixels != 0 && gBgra.size() >= pixels * 4u)
        {
            const Placement placement = Fit(area.right, area.bottom, gShownWidth, gShownHeight);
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
        else
        {
            PaintSplash(context, area);
        }
    }
    FillRect(context, &client, static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH)));
    EndPaint(window, &paint);
}

static bool Suspend()
{
    char path[MAX_PATH];
    const DWORD length = GetEnvironmentVariableA("DM2Q_WINDOW_SUSPEND", path, MAX_PATH);

    if (length == 0 || length >= MAX_PATH || !Snapshot::RequestSave(path)) return false;

    gSuspending.store(true);
    ShowWindow(gWindow, SW_HIDE);

    return true;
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
        RefreshTooltips(window);
        InvalidateRect(window, nullptr, FALSE);
        return 0;
    case FRAME_READY_MESSAGE:
        if (!gToolbarPlaced)
        {
            gToolbarPlaced = true;
            RefreshTooltips(window);
        }
        InvalidateRect(window, nullptr, FALSE);
        FrameStats::NotePresent(static_cast<Types::U64>(lParam));
        return 0;
    case WM_LBUTTONDOWN:
    {
        SetFocus(window);
        SetCapture(window);
        const int tool = ToolAt(window, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (tool != NO_TOOL)
        {
            HoldTool(window, tool, true);
            return 0;
        }
        // A phone whose screen went off looks like a window that hangs: a click on it presses the power key.
        if (Machine::GuestUp() && !Mdss::PanelOn())
        {
            GatedKey(Spmi::SetPowerKey, true);
            GatedKey(Spmi::SetPowerKey, false);
            return 0;
        }
        SendContact(window, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), true);
        return 0;
    }
    case WM_MOUSEMOVE:
    {
        if (gPressed) SendContact(window, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), true);
        const int hover = ToolAt(window, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (hover != gHoverTool)
        {
            gHoverTool = hover;
            InvalidateToolbar(window);
        }
        if (!gTrackingLeave)
        {
            TRACKMOUSEEVENT track = { sizeof(track), TME_LEAVE, window, 0 };
            gTrackingLeave = TrackMouseEvent(&track) != FALSE;
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        gTrackingLeave = false;
        if (gHoverTool != NO_TOOL)
        {
            gHoverTool = NO_TOOL;
            InvalidateToolbar(window);
        }
        return 0;
    case WM_LBUTTONUP:
        if (gHeldTool != NO_TOOL) HoldTool(window, gHeldTool, false);
        else if (gPressed) SendContact(window, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), false);
        ReleaseCapture();
        return 0;
    case WM_KEYDOWN:
    case WM_KEYUP:
    {
        const bool down = message == WM_KEYDOWN;
        // Bit 30 of lParam is set when the key was already down: an auto-repeat.
        const bool repeat = down && (lParam & (1L << 30)) != 0;
        if (SideKey(wParam, down, repeat))
        {
            InvalidateRect(window, nullptr, FALSE);
            return 0;
        }
        break;
    }
    case WM_CAPTURECHANGED:
        if ((gPressed || gHeldTool != NO_TOOL) && reinterpret_cast<HWND>(lParam) != window) ReleaseContact();
        return 0;
    case WM_KILLFOCUS:
        ReleaseContact();
        return 0;
    case WM_CLOSE:
        ReleaseContact();
        // DM2Q_WINDOW_SUSPEND=FILE (with DM2Q_SNAPSHOT_EXIT=1): closing the window saves the machine to FILE and ends the run, so
        // that the phone opens again where it was.
        if (Suspend()) return 0;
        // DM2Q_WINDOW_KEEP=1: closing the window only puts it away, the phone goes on running.
        if (GetEnvironmentVariableW(L"DM2Q_WINDOW_KEEP", nullptr, 0) == 0) gClosed.store(true);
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

    // The phone takes nine tenths of the height of the desktop, with the panel's proportions.
    const HDC screen = GetDC(nullptr);
    const int dpi = screen ? GetDeviceCaps(screen, LOGPIXELSY) : DEFAULT_DPI;
    if (screen) ReleaseDC(nullptr, screen);
    gDpi = dpi;
    RECT work = {};
    SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
    int clientHeight = MulDiv(DEFAULT_CLIENT_HEIGHT, dpi, DEFAULT_DPI);
    const int available = (work.bottom - work.top) * 9 / 10;
    if (available > 0) clientHeight = available;
    const int clientWidth = MulDiv(clientHeight, DEFAULT_CLIENT_WIDTH, DEFAULT_CLIENT_HEIGHT) + ToolbarWidth();

    const DWORD style = WS_OVERLAPPEDWINDOW;
    RECT frame = { 0, 0, clientWidth, clientHeight };
    AdjustWindowRect(&frame, style, FALSE);
    gClosed.store(false);
    std::wstring title = WINDOW_TITLE;
    wchar_t suffix[WINDOW_TITLE_SUFFIX_MAX];
    const DWORD suffixLength = GetEnvironmentVariableW(WINDOW_TITLE_ENV, suffix, WINDOW_TITLE_SUFFIX_MAX);
    if (suffixLength > 0 && suffixLength < WINDOW_TITLE_SUFFIX_MAX) title = suffix;
    gWindow = CreateWindowExW(0, WINDOW_CLASS, title.c_str(), style, CW_USEDEFAULT, CW_USEDEFAULT, frame.right - frame.left,
                              frame.bottom - frame.top, nullptr, nullptr, instance, nullptr);
    if (!gWindow) return false;
    DarkenTitleBar(gWindow);
    CreateTooltips(gWindow);
    // DM2Q_WINDOW_HIDDEN=1 composes frames (so the control channel can save them as PNG) without putting anything on screen.
    if (GetEnvironmentVariableW(L"DM2Q_WINDOW_HIDDEN", nullptr, 0) == 0)
    {
        // Somebody is looking at this phone: do not let background work on the computer slow it down.
        SetPriorityClass(GetCurrentProcess(), ABOVE_NORMAL_PRIORITY_CLASS);
        ShowWindow(gWindow, SW_SHOWNORMAL);
        // The first call obeys whoever started the process, who may have asked for a minimised or hidden window.
        if (IsIconic(gWindow) || !IsWindowVisible(gWindow)) ShowWindow(gWindow, SW_RESTORE);
        UpdateWindow(gWindow);
        SetForegroundWindow(gWindow);
    }

    gCompositorStop.store(false);
    gJobPending = false;
    gCompositor = std::thread(CompositorLoop);
    return true;
}

bool HostDisplay::Capture()
{
    if (gClosed.load()) return false;
    // Still here after the request was served: the save failed, and the phone goes on.
    if (gSuspending.load() && !Snapshot::SaveRequestPending())
    {
        gSuspending.store(false);
        ShowWindowAsync(gWindow, SW_SHOWNORMAL);
    }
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
    WriteFramePng(path);
}

static void WriteFramePng(const std::string& path)
{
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
