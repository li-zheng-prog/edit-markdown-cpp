// ============================================================================
// @file    src/vsync_clock.cpp
// @module  platform.vsync_clock
// @layer   Platform
// @brief   DWM VSync frame scheduler implementation with WaitableTimer high-resolution fallback.
// @deps    vsync_clock.h, Win32 (dwmapi.h, kernel32 CreateWaitableTimerExW), STL
// @exports moying::VsyncClock
// @invariants
//   - Falls back to high-resolution WaitableTimer if DwmFlush() fails or returns in < 0.8 ms twice in a row.
//   - Periodically retries DwmFlush() every 60 fallback frames to restore native VSync alignment.
// ============================================================================

#include "vsync_clock.h"
#include <dwmapi.h>
#include <algorithm>
#include <cmath>
#include <cstring>

namespace moying {
namespace {

constexpr DWORD kCreateWaitableTimerHighResolution = 0x00000002u;

HANDLE createHighResWaitableTimer() noexcept {
    using CreateWaitableTimerExWFn = HANDLE(WINAPI*)(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD, DWORD);
    if (HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll")) {
        if (const FARPROC raw = GetProcAddress(kernel32, "CreateWaitableTimerExW")) {
            CreateWaitableTimerExWFn createEx = nullptr;
            std::memcpy(&createEx, &raw, sizeof(createEx));
            if (createEx) {
                HANDLE h = createEx(nullptr, nullptr, kCreateWaitableTimerHighResolution, TIMER_ALL_ACCESS);
                if (h) return h;
            }
        }
    }
    return CreateWaitableTimerW(nullptr, FALSE, nullptr);
}

} // namespace

VsyncClock::~VsyncClock() {
    stop();
}

bool VsyncClock::start(HWND targetHwnd, UINT frameMsg) {
    stop();
    if (!targetHwnd || !IsWindow(targetHwnd) || frameMsg == 0) {
        return false;
    }

    targetHwnd_ = targetHwnd;
    frameMsg_ = frameMsg;
    activeMask_.store(0u, std::memory_order_release);
    oneShot_.store(false, std::memory_order_release);
    frameInFlight_.store(false, std::memory_order_release);
    stopping_.store(false, std::memory_order_release);
    cachedHz_.store(queryMonitorRefreshHz(targetHwnd_), std::memory_order_release);

    stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    hiResTimer_ = createHighResWaitableTimer();

    worker_ = std::thread(&VsyncClock::threadMain, this);
    return true;
}

void VsyncClock::stop() {
    {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        stopping_.store(true, std::memory_order_release);
        activeMask_.store(0u, std::memory_order_release);
        oneShot_.store(false, std::memory_order_release);
    }
    if (stopEvent_) {
        SetEvent(stopEvent_);
    }
    wakeCv_.notify_all();
    if (worker_.joinable()) {
        worker_.join();
    }
    if (hiResTimer_) {
        CancelWaitableTimer(hiResTimer_);
        CloseHandle(hiResTimer_);
        hiResTimer_ = nullptr;
    }
    if (stopEvent_) {
        CloseHandle(stopEvent_);
        stopEvent_ = nullptr;
    }
    frameInFlight_.store(false, std::memory_order_release);
    targetHwnd_ = nullptr;
    frameMsg_ = 0;
}

void VsyncClock::requestActive(uint32_t reasonMask) {
    if (reasonMask == 0u || stopping_.load(std::memory_order_acquire)) return;
    const uint32_t prev = activeMask_.fetch_or(reasonMask, std::memory_order_acq_rel);
    if ((prev & reasonMask) == 0u && prev == 0u) {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        wakeCv_.notify_one();
    }
}

void VsyncClock::clearActive(uint32_t reasonMask) {
    if (reasonMask == 0u) return;
    activeMask_.fetch_and(~reasonMask, std::memory_order_acq_rel);
}

uint32_t VsyncClock::activeMask() const noexcept {
    return activeMask_.load(std::memory_order_acquire);
}

bool VsyncClock::isAnyActive() const noexcept {
    return activeMask_.load(std::memory_order_acquire) != 0u;
}

void VsyncClock::requestOneShot() {
    if (stopping_.load(std::memory_order_acquire)) return;
    const bool prev = oneShot_.exchange(true, std::memory_order_acq_rel);
    if (!prev) {
        std::lock_guard<std::mutex> lock(wakeMutex_);
        wakeCv_.notify_one();
    }
}

void VsyncClock::acknowledgeFrame() noexcept {
    frameInFlight_.store(false, std::memory_order_release);
}

void VsyncClock::refreshMonitorHz() {
    if (!targetHwnd_) return;
    cachedHz_.store(queryMonitorRefreshHz(targetHwnd_), std::memory_order_release);
}

double VsyncClock::monitorRefreshHz() const noexcept {
    return cachedHz_.load(std::memory_order_acquire);
}

double VsyncClock::queryMonitorRefreshHz(HWND hwnd) {
    double enumHz = 0.0;
    if (hwnd && IsWindow(hwnd)) {
        HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (mon && GetMonitorInfoW(mon, &mi) &&
            EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm) &&
            dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 500) {
            enumHz = static_cast<double>(dm.dmDisplayFrequency);
        }
    }

    double dwmHz = 0.0;
    DWM_TIMING_INFO ti{};
    ti.cbSize = sizeof(ti);
    if (SUCCEEDED(DwmGetCompositionTimingInfo(nullptr, &ti)) &&
        ti.rateRefresh.uiDenominator > 0 && ti.rateRefresh.uiNumerator > 0) {
        dwmHz = static_cast<double>(ti.rateRefresh.uiNumerator) /
                static_cast<double>(ti.rateRefresh.uiDenominator);
    }

    double hz = enumHz;
    if (hz >= 30.0) {
        // Refine integer EnumDisplaySettings rate (e.g. 59 / 143 / 239) with exact DWM
        // rational refresh rate when the window sits on the DWM-timed primary output.
        if (dwmHz >= 30.0 && std::abs(dwmHz - hz) <= 2.0) {
            hz = dwmHz;
        }
    } else if (dwmHz >= 30.0) {
        hz = dwmHz;
    } else {
        hz = 60.0;
    }
    return std::clamp(hz, 30.0, 500.0);
}

void VsyncClock::waitWithTimer(double delayMs) {
    const double clampedMs = std::clamp(delayMs, 1.0, 34.0);
    if (hiResTimer_) {
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(std::llround(clampedMs * 10000.0));
        if (SetWaitableTimer(hiResTimer_, &due, 0, nullptr, nullptr, FALSE)) {
            if (stopEvent_) {
                HANDLE handles[2] = {stopEvent_, hiResTimer_};
                WaitForMultipleObjects(2, handles, FALSE, 100);
            } else {
                WaitForSingleObject(hiResTimer_, 100);
            }
            return;
        }
    }
    const DWORD sleepMs = std::max<DWORD>(1u, static_cast<DWORD>(std::lround(clampedMs)));
    if (stopEvent_) {
        WaitForSingleObject(stopEvent_, sleepMs);
    } else {
        Sleep(sleepMs);
    }
}

void VsyncClock::waitNextVBlank(
    double fallbackHz,
    double invFreqMs,
    bool& useFallbackTimer,
    int& fastDwmStreak,
    int& fallbackRetryCounter) {
    const double frameMs = std::clamp(1000.0 / std::clamp(fallbackHz, 30.0, 500.0), 2.0, 33.4);

    if (useFallbackTimer) {
        waitWithTimer(frameMs);
        if (++fallbackRetryCounter >= 60) {
            useFallbackTimer = false;
            fallbackRetryCounter = 0;
            fastDwmStreak = 0;
        }
        return;
    }

    LARGE_INTEGER t0{};
    LARGE_INTEGER t1{};
    QueryPerformanceCounter(&t0);
    const HRESULT hr = DwmFlush();
    QueryPerformanceCounter(&t1);

    const double waitMs = (t1.QuadPart >= t0.QuadPart)
        ? static_cast<double>(t1.QuadPart - t0.QuadPart) * invFreqMs
        : 0.0;
    const double minValidWaitMs = std::min(0.8, 0.45 * frameMs);

    if (FAILED(hr) || waitMs < minValidWaitMs) {
        ++fastDwmStreak;
        if (FAILED(hr) || fastDwmStreak >= 2) {
            useFallbackTimer = true;
            fastDwmStreak = 0;
            fallbackRetryCounter = 0;
            waitWithTimer(std::max(1.0, frameMs - waitMs));
        }
    } else {
        fastDwmStreak = 0;
    }
}

void VsyncClock::threadMain() {
    LARGE_INTEGER freqLi{};
    QueryPerformanceFrequency(&freqLi);
    const double invFreqMs = (freqLi.QuadPart > 0)
        ? (1000.0 / static_cast<double>(freqLi.QuadPart))
        : 0.0;

    bool useFallbackTimer = false;
    int fastDwmStreak = 0;
    int fallbackRetryCounter = 0;

    while (!stopping_.load(std::memory_order_acquire)) {
        {
            std::unique_lock<std::mutex> lock(wakeMutex_);
            wakeCv_.wait(lock, [this]() {
                return stopping_.load(std::memory_order_acquire) ||
                       activeMask_.load(std::memory_order_acquire) != 0u ||
                       oneShot_.load(std::memory_order_acquire);
            });
        }
        if (stopping_.load(std::memory_order_acquire)) {
            break;
        }

        const double hz = cachedHz_.load(std::memory_order_acquire);
        if (frameInFlight_.load(std::memory_order_acquire)) {
            waitNextVBlank(hz, invFreqMs, useFallbackTimer, fastDwmStreak, fallbackRetryCounter);
            continue;
        }

        waitNextVBlank(hz, invFreqMs, useFallbackTimer, fastDwmStreak, fallbackRetryCounter);
        if (stopping_.load(std::memory_order_acquire)) {
            break;
        }

        const bool hadOneShot = oneShot_.exchange(false, std::memory_order_acq_rel);
        const bool hasWork = hadOneShot || (activeMask_.load(std::memory_order_acquire) != 0u);
        if (hasWork && !frameInFlight_.exchange(true, std::memory_order_acq_rel)) {
            if (!targetHwnd_ || !PostMessageW(targetHwnd_, frameMsg_, 0, 0)) {
                frameInFlight_.store(false, std::memory_order_release);
            }
        }
    }
}

} // namespace moying
