#include "GameManager/Window.hpp"
#include "GameManager/WindowDetail.hpp"
#include "GameManager/PadRemote.hpp"

#include "Core/ScreenMode.hpp"
#include "Core/Settings.hpp"
#include "Gx2/AsyncContext.hpp"
#include "Gx2/RenderApi.hpp"
#include "Mods/ModLoader.hpp"
#include "Online/OnlineIdentity.hpp"
#include "Ui/ImGuiOverlay.hpp"
#include "Utils.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#if defined(SPLATPORT_HAVE_SDL3) || defined(HAVE_SDL3)
#include <SDL3/SDL.h>
#endif

namespace SplatPortEngine::Runtime::GameManager {

namespace Detail {

#if defined(SPLATPORT_HAVE_SDL3) || defined(HAVE_SDL3)
SDL_Window* Window{nullptr};
SDL_Window* PadWindow{nullptr};
SDL_ThreadID ThreadId{0};
bool Borderless{false};
bool MouseReleasedForPad{false};
std::atomic<bool> PadWindowLive{false};
#endif

#if defined(_WIN32)
namespace PadView {
std::mutex Lock;
std::condition_variable Wake;
std::vector<uint8_t> Pixels;
uint32_t Width = 0;
uint32_t Height = 0;
bool Fresh = false;
bool StopFlag = false;
HWND Hwnd = nullptr;
std::thread Thread;

void Sink(const uint8_t* Rgba, uint32_t W, uint32_t H) {
    {
        std::lock_guard Guard(Lock);
        Pixels.assign(Rgba, Rgba + size_t(W) * H * 4u);
        Width = W;
        Height = H;
        Fresh = true;
    }
    Wake.notify_one();
}

void DrawLoop() {
    std::vector<uint8_t> Bgra;
    for (;;) {
        uint32_t W = 0;
        uint32_t H = 0;
        {
            std::unique_lock Guard(Lock);
            Wake.wait(Guard, [] { return Fresh || StopFlag; });
            if (StopFlag) return;
            Bgra.swap(Pixels);
            W = Width;
            H = Height;
            Fresh = false;
        }
        for (size_t I = 0; I + 3u < Bgra.size(); I += 4u) {
            std::swap(Bgra[I], Bgra[I + 2u]);
            Bgra[I + 3u] = 255u;
        }
        RECT Client{};
        GetClientRect(Hwnd, &Client);
        if (Bgra.size() < size_t(W) * H * 4u || !W || !H) continue;
        if (HDC Dc = GetDC(Hwnd)) {
            BITMAPINFO Info{};
            Info.bmiHeader.biSize = sizeof(Info.bmiHeader);
            Info.bmiHeader.biWidth = static_cast<LONG>(W);
            Info.bmiHeader.biHeight = -static_cast<LONG>(H);
            Info.bmiHeader.biPlanes = 1;
            Info.bmiHeader.biBitCount = 32;
            Info.bmiHeader.biCompression = BI_RGB;
            SetStretchBltMode(Dc, HALFTONE);
            SetBrushOrgEx(Dc, 0, 0, nullptr);
            StretchDIBits(Dc, 0, 0, Client.right, Client.bottom, 0, 0, static_cast<LONG>(W), static_cast<LONG>(H),
                          Bgra.data(), &Info, DIB_RGB_COLORS, SRCCOPY);
            ReleaseDC(Hwnd, Dc);
        }
        std::lock_guard Guard(Lock);
        if (Pixels.empty()) Pixels.swap(Bgra);
    }
}

void Start(HWND TargetHwnd) {
    Hwnd = TargetHwnd;
    StopFlag = false;
    Fresh = false;
    Thread = std::thread(DrawLoop);
}

void Stop() {
    {
        std::lock_guard Guard(Lock);
        StopFlag = true;
    }
    Wake.notify_one();
    if (Thread.joinable()) Thread.join();
    Hwnd = nullptr;
}
} // namespace PadView
#endif

#if defined(SPLATPORT_HAVE_SDL3) || defined(HAVE_SDL3)
void PadFanout(const uint8_t* Rgba, uint32_t W, uint32_t H) {
#if defined(_WIN32)
    if (PadWindowLive.load(std::memory_order_relaxed)) PadView::Sink(Rgba, W, H);
#endif
    PadRemote::Sink(Rgba, W, H);
}

void SetGamepadWindowSetting(bool On) {
    auto V = Settings::Get();
    if (V.GamepadWindow == On) return;
    V.GamepadWindow = On;
    Settings::Set(V);
}
#endif

bool OverlayCursorEnabled() {
    const std::string Value = Utils::GetEnv("SPLATPORT_OVERLAY_CURSOR");
    return !Value.empty() && Value[0] == '1';
}

} // namespace Detail

#if defined(SPLATPORT_HAVE_SDL3) || defined(HAVE_SDL3)

void* SdlWindowHandle() {
    return Detail::Window;
}

void* SdlPadWindowHandle() {
    return Detail::PadWindow;
}

bool IsPadWindowOpen() {
    return Detail::PadWindow != nullptr;
}

bool IsMouseOnPadWindow() {
    return Detail::PadWindow && (Detail::MouseReleasedForPad || SDL_GetMouseFocus() == Detail::PadWindow);
}

void SetMouseReleasedForPad(bool Released) {
    Detail::MouseReleasedForPad = Released;
}

bool IsMouseReleasedForPad() {
    return Detail::MouseReleasedForPad;
}

bool IsWindowThread() {
    return Detail::Window && SDL_GetCurrentThreadID() == Detail::ThreadId;
}

bool IsBorderlessWindow() {
    return Detail::Borderless;
}

bool ImGuiWantsCursor() {
    static const bool OverlayCursor = Detail::OverlayCursorEnabled();
    return Renderer::Ui::IsMenuOpen() || Renderer::Ui::IsStartupModalActive() ||
           Renderer::Ui::IsQuitConfirmationOpen() || (OverlayCursor && Renderer::Ui::IsPerfOverlayVisible());
}

void SyncOverlayMouseMode() {
    if (!Detail::Window) return;
    static bool PrevRelative = false;
    const bool AllowRelative =
        CurrentScreenMode.load(std::memory_order_relaxed) == ScreenMode::Tv || Mods::IsRelativeMouseInGamepad();
    const bool WantRelative = AllowRelative && !ImGuiWantsCursor() && !Detail::MouseReleasedForPad;
    if (!WantRelative) {
        SDL_SetWindowRelativeMouseMode(Detail::Window, false);
        SDL_ShowCursor();
    } else if (!PrevRelative) {
        SDL_HideCursor();
        SDL_SetWindowRelativeMouseMode(Detail::Window, true);
        float DrainX = 0.0f;
        float DrainY = 0.0f;
        SDL_GetRelativeMouseState(&DrainX, &DrainY);
        SDL_FlushEvent(SDL_EVENT_MOUSE_MOTION);
    }
    PrevRelative = WantRelative;
}

void UpdateWindowTitle() {
    if (!Detail::Window) return;

    std::string ModTitle;
    if (Mods::CopyWindowTitleOverride(ModTitle)) {
        SDL_SetWindowTitle(Detail::Window, ModTitle.c_str());
        return;
    }

    const char* ModeStr = CurrentScreenMode.load(std::memory_order_relaxed) == ScreenMode::Tv ? "TV" : "Gamepad";
    if (Detail::PadWindow) {
        ModeStr = CurrentScreenMode.load(std::memory_order_relaxed) == ScreenMode::Tv ? "TV (mouse aims)"
                                                                                      : "TV (mouse on GamePad window)";
    }
    const char* ExtraHint = Online::GetOnlineConfig().Online ? "F4=social" : "F11=window";

    char Title[256]{};
    std::snprintf(Title, sizeof(Title), "Splatoon | %s | Vulkan [F3=overlay | Tab=%s | %s]", ModeStr,
                  Detail::PadWindow ? "mouse" : "view", ExtraHint);
    SDL_SetWindowTitle(Detail::Window, Title);
    if (Detail::PadWindow) {
        SDL_SetWindowTitle(Detail::PadWindow, CurrentScreenMode.load(std::memory_order_relaxed) == ScreenMode::Gamepad
                                                  ? "Splatoon | GamePad | click = touch | Tab = back to aiming"
                                                  : "Splatoon | GamePad | Tab = touch with the mouse");
    }
}

void ApplyScreenMode(int Mode) {
    const ScreenMode Next = Mode == SPLATMOD_SCREEN_GAMEPAD ? ScreenMode::Gamepad : ScreenMode::Tv;
    CurrentScreenMode.store(Next, std::memory_order_relaxed);
    Mods::NoteScreenMode(Mode);
    if (Detail::PadWindow) {
        if (Next == ScreenMode::Gamepad) {
            int W = 0;
            int H = 0;
            SDL_GetWindowSize(Detail::PadWindow, &W, &H);
            SDL_RaiseWindow(Detail::PadWindow);
            SDL_WarpMouseInWindow(Detail::PadWindow, static_cast<float>(W) * 0.5f, static_cast<float>(H) * 0.5f);
        } else {
            SDL_RaiseWindow(Detail::Window);
        }
    }
    SyncOverlayMouseMode();
    CurrentTouchState = {};
    UpdateWindowTitle();
}

void SyncPadWindowAndConsumers() {
    const bool WantedWindow = Settings::GGamepadWindow.load(std::memory_order_relaxed);
    if (WantedWindow != (Detail::PadWindow != nullptr)) {
#if defined(_WIN32)
        if (WantedWindow) {
            SDL_Window* PadWin = SDL_CreateWindow("Splatoon | GamePad", 854, 480,
                                                  SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY);
            HWND Hwnd =
                PadWin ? static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(PadWin),
                                                                  SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr))
                       : nullptr;
            if (!PadWin || !Hwnd) {
                Utils::TraceLog(Utils::LogLevel::Error, "gx2", "GamePad window unavailable: %s", SDL_GetError());
                if (PadWin) SDL_DestroyWindow(PadWin);
                Detail::SetGamepadWindowSetting(false);
            } else {
                if (const HICON Icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(101))) {
                    SendMessageW(Hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(Icon));
                    SendMessageW(Hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(Icon));
                }
                Detail::PadView::Start(Hwnd);
                Detail::PadWindowLive = true;
                Detail::PadWindow = PadWin;
                if (CurrentScreenMode.load(std::memory_order_relaxed) == ScreenMode::Gamepad) {
                    ApplyScreenMode(SPLATMOD_SCREEN_TV);
                } else {
                    SDL_RaiseWindow(Detail::Window);
                }
                SyncOverlayMouseMode();
                UpdateWindowTitle();
            }
        } else {
            Detail::PadWindowLive = false;
            Detail::PadView::Stop();
            SDL_DestroyWindow(Detail::PadWindow);
            Detail::PadWindow = nullptr;
            if (CurrentScreenMode.load(std::memory_order_relaxed) == ScreenMode::Gamepad) {
                ApplyScreenMode(SPLATMOD_SCREEN_TV);
            }
            Detail::MouseReleasedForPad = false;
            SyncOverlayMouseMode();
            UpdateWindowTitle();
        }
#else
        Detail::SetGamepadWindowSetting(false);
#endif
    }

    static int ActivePhonePort = 0;
    const bool Phone = Settings::GPhoneGamepad.load(std::memory_order_relaxed);
    const int Port = Settings::GPhonePort.load(std::memory_order_relaxed);
    if (Phone && ActivePhonePort != Port) {
        PadRemote::Start(Port);
        ActivePhonePort = Port;
    } else if (!Phone && ActivePhonePort != 0) {
        PadRemote::Stop();
        ActivePhonePort = 0;
    }

    static bool Registered = false;
    const bool WantedSink = Detail::PadWindowLive.load(std::memory_order_relaxed) || PadRemote::WantsFrames();
    if (WantedSink != Registered) {
        Registered = WantedSink;
        Renderer::Gx2::RunOnRenderThread(
            true, [WantedSink]() { Renderer::Gx2::SetPadWindowSink(WantedSink ? &Detail::PadFanout : nullptr); });
    }
}

bool IsWindowFullscreen() {
    return Detail::Window && (SDL_GetWindowFlags(Detail::Window) & SDL_WINDOW_FULLSCREEN) != 0;
}

void SetWindowBorderless(bool On) {
    if (!Detail::Window) return;

    Detail::Borderless = On;
    if (IsWindowFullscreen()) SDL_SetWindowFullscreen(Detail::Window, false);

    if (On) {
        SDL_Rect Rect{};
        const SDL_DisplayID Display = SDL_GetDisplayForWindow(Detail::Window);
        if (!Display || !SDL_GetDisplayBounds(Display, &Rect)) return;
        SDL_SetWindowBordered(Detail::Window, false);
        SDL_SetWindowPosition(Detail::Window, Rect.x, Rect.y);
        SDL_SetWindowSize(Detail::Window, Rect.w, Rect.h + 1);
    } else {
        SDL_SetWindowBordered(Detail::Window, true);
        SDL_SetWindowSize(Detail::Window, 1280, 720);
        SDL_SetWindowPosition(Detail::Window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }

    UpdateWindowTitle();
}

void SetWindowFullscreen(bool Full) {
    if (!Detail::Window || IsWindowFullscreen() == Full) return;

    if (!Full) {
        SDL_SetWindowFullscreen(Detail::Window, false);
        SDL_SetWindowBordered(Detail::Window, true);
        Detail::Borderless = false;
        SDL_SetWindowSize(Detail::Window, 1280, 720);
        SDL_SetWindowPosition(Detail::Window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    } else {
        Detail::Borderless = false;
        SDL_SetWindowFullscreen(Detail::Window, true);
    }

    UpdateWindowTitle();
}

bool OpenPlatformWindow() {
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (!Detail::InitSdlWithVulkanVideoFallback()) return false;

    const auto InitialSettings = Settings::Get();
    if (InitialSettings.Borderless) SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");

    Detail::Window = Detail::CreateVulkanPlatformWindow("Splatoon", InitialSettings.Fullscreen);
    if (!Detail::Window) return false;

    Renderer::Gx2::SetAsyncWindow(Detail::Window);
    Detail::ThreadId = SDL_GetCurrentThreadID();

    SDL_RaiseWindow(Detail::Window);
    SDL_PumpEvents();
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);
    SDL_SetWindowRelativeMouseMode(Detail::Window, !ImGuiWantsCursor());
    if (ImGuiWantsCursor())
        SDL_ShowCursor();
    else
        SDL_HideCursor();
    SDL_PumpEvents();
    SDL_FlushEvents(SDL_EVENT_FIRST, SDL_EVENT_LAST);

    CurrentScreenMode.store(ScreenMode::Tv, std::memory_order_relaxed);
    UpdateWindowTitle();

    if (!InitialSettings.Fullscreen) {
        if (InitialSettings.Borderless)
            SetWindowBorderless(true);
        else
            SDL_SetWindowPosition(Detail::Window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }

    Renderer::Ui::NoteBorderlessState(Detail::Borderless);
    Renderer::Ui::SetPerfOverlayVisible(InitialSettings.FpsOverlay);
    Renderer::Ui::SetSimpleOverlayVisible(InitialSettings.SimpleOverlay);
    Renderer::Ui::NoteFullscreenState(IsWindowFullscreen());

    Renderer::Gx2::InitRenderer();
    Renderer::Gx2::StartRenderThread();
    Renderer::Gx2::StartSplashWarmup();
    return true;
}

void ClosePlatformWindow() {
    PadRemote::Stop();
    Detail::PadWindowLive = false;
    Renderer::Gx2::StopRenderThread();
    Renderer::Gx2::ShutdownRenderer();

#if defined(_WIN32)
    if (Detail::PadWindow) {
        Detail::PadView::Stop();
        SDL_DestroyWindow(Detail::PadWindow);
        Detail::PadWindow = nullptr;
    }
#endif

    if (Detail::Window) {
        SDL_DestroyWindow(Detail::Window);
        Detail::Window = nullptr;
    }

    SDL_Quit();
}

#else

void* SdlWindowHandle() {
    return nullptr;
}

void* SdlPadWindowHandle() {
    return nullptr;
}

bool IsPadWindowOpen() {
    return false;
}

bool IsMouseOnPadWindow() {
    return false;
}

void SetMouseReleasedForPad(bool) {}

bool IsMouseReleasedForPad() {
    return false;
}

void SyncPadWindowAndConsumers() {}

bool IsWindowThread() {
    return false;
}

bool IsBorderlessWindow() {
    return false;
}

void SyncOverlayMouseMode() {}
void UpdateWindowTitle() {}
void ApplyScreenMode(int) {}
void SetWindowBorderless(bool) {}
void SetWindowFullscreen(bool) {}

bool IsWindowFullscreen() {
    return false;
}

bool OpenPlatformWindow() {
    return false;
}

void ClosePlatformWindow() {}

#endif

} // namespace SplatPortEngine::Runtime::GameManager
