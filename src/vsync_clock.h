// ============================================================================
// @file    src/vsync_clock.h
// @module  platform.vsync_clock
// @layer   Platform
// @brief   Unified on-demand DWM VSync frame scheduler with WaitableTimer fallback.
// @deps    Win32 (windows.h, dwmapi), C++17 STL
// @exports moying::VsyncReason, moying::VsyncClock
// @invariants
//   - Worker thread sleeps unconditionally on wakeCv_ when activeMask_ == 0 && !oneShot_ (0% CPU idle).
//   - Consumer active state is tracked via idempotent bitmask operations (never reference counts).
//   - PostMessageW delivers at most one coalesced frame notification in flight via frameInFlight_.
//   - stop() must be called before destroying the target HWND or tearing down Application.
// ============================================================================

#pragma once
#include <windows.h>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <thread>

namespace moying {

enum VsyncReason : uint32_t {
    kVsyncNone            = 0u,
    kVsyncPreviewScroll   = 1u << 0,
    kVsyncEditorScroll    = 1u << 1,
    kVsyncSettingsScroll  = 1u << 2,
    kVsyncWsScrollbars    = 1u << 3,
    kVsyncSplitDrag       = 1u << 4,
    kVsyncWindowResize    = 1u << 5,
    kVsyncTabAnim         = 1u << 6,
    kVsyncRailAnim        = 1u << 7,
    kVsyncSyntaxAnim      = 1u << 8,
    kVsyncDropdownAnim    = 1u << 9,
    kVsyncViewAnim        = 1u << 10,
    kVsyncPageAnim        = 1u << 11,
    kVsyncThemeAnim       = 1u << 12,
    kVsyncLangAnim        = 1u << 13,
    kVsyncPreviewPosAnim  = 1u << 14,
    kVsyncRailPosAnim     = 1u << 15,
    kVsyncHkFilterAnim    = 1u << 16,
    kVsyncFontCatAnim     = 1u << 17,
    kVsyncSubPageAnim     = 1u << 18,
    kVsyncSwitchAnim      = 1u << 19,
    kVsyncTabDrag         = 1u << 20,
    kVsyncPreviewInteract = 1u << 21,
    kVsyncBackdropAnim    = 1u << 22,
    kVsyncAll             = 0xFFFFFFFFu,
};

// On-demand DWM VSync frame scheduler driving UI-thread animations and smooth scrolling
// at native display refresh rates (30..500 Hz) while consuming 0% CPU when idle.
class VsyncClock {
public:
    VsyncClock() = default;
    ~VsyncClock();
    VsyncClock(const VsyncClock&) = delete;
    VsyncClock& operator=(const VsyncClock&) = delete;

    // Binds the UI target window and message ID and starts the sleeping VSync worker thread.
    bool start(HWND targetHwnd, UINT frameMsg);
    // Signals shutdown, wakes any waits, and joins the worker thread safely.
    void stop();

    // Idempotently marks reasonMask bits as active and wakes the VSync thread if previously idle.
    void requestActive(uint32_t reasonMask);
    // Idempotently clears reasonMask bits.
    void clearActive(uint32_t reasonMask);
    uint32_t activeMask() const noexcept;
    bool isAnyActive() const noexcept;

    // Requests a single VSync-paced frame wake-up (used for coalesced input commits).
    void requestOneShot();

    // Clears the in-flight frame gate on the UI thread at the start of frameMsg handling.
    void acknowledgeFrame() noexcept;

    // Recomputes and caches the refresh rate of the monitor hosting targetHwnd_.
    void refreshMonitorHz();
    double monitorRefreshHz() const noexcept;

    // Queries the native refresh rate for hwnd's current monitor (clamped to [30.0, 500.0] Hz).
    static double queryMonitorRefreshHz(HWND hwnd);

private:
    void threadMain();
    void waitNextVBlank(double fallbackHz, double invFreqMs,
        bool& useFallbackTimer, int& fastDwmStreak, int& fallbackRetryCounter);
    void waitWithTimer(double delayMs);

    HWND targetHwnd_ = nullptr;
    UINT frameMsg_ = 0;
    std::atomic<uint32_t> activeMask_{0};
    std::atomic<bool> oneShot_{false};
    std::atomic<bool> frameInFlight_{false};
    std::atomic<bool> stopping_{false};
    std::atomic<double> cachedHz_{60.0};
    std::mutex wakeMutex_;
    std::condition_variable wakeCv_;
    std::thread worker_;
    HANDLE hiResTimer_ = nullptr;
    HANDLE stopEvent_ = nullptr;
};

} // namespace moying
