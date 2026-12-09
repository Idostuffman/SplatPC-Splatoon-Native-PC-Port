#pragma once

#include <atomic>
#include <cstdint>

namespace SplatPortEngine::Runtime {

enum class ScreenMode : int {
    Tv = 0,
    Gamepad = 1,
};

struct TouchState {
    bool Touched{false};
    uint16_t X{0};
    uint16_t Y{0};
};

inline std::atomic<ScreenMode> CurrentScreenMode{ScreenMode::Tv};
inline TouchState CurrentTouchState{};

// Touch from the phone page (PadRemote): bit 31 touched, X in bits 0..15, Y in bits 16..30.
inline std::atomic<uint32_t> PhoneTouch{0};

inline TouchState ActiveTouchState() {
    if (CurrentTouchState.Touched) return CurrentTouchState;
    const uint32_t P = PhoneTouch.load(std::memory_order_relaxed);
    if (P >> 31) return {true, static_cast<uint16_t>(P & 0xFFFFu), static_cast<uint16_t>((P >> 16) & 0x7FFFu)};
    return {false, 0u, 0u};
}

} // namespace SplatPortEngine::Runtime
