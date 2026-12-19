#include "Application.h"
#include "airpods/AirPodsMonitor.h"
#include "core/AppState.h"
#include "core/DeviceManager.h"
#include "core/Diagnostics.h"
#include "core/TelemetryCache.h"
#include <algorithm>
#include <memory>
#include <mutex>
#include <new>

namespace {
// Период опроса устройства: 40 шагов по 100 мс с проверкой события остановки/пересканирования.
constexpr int kPollDelayStepMs = 100;
constexpr int kPollDelaySteps = 40;
// Мышь спит — незачем долбить её каждые 4 с: один такой цикл стоит ~4.5 с
// таймаутов по молчащим интерфейсам. После трёх неудач подряд ждём 30 с.
constexpr int kPollIdleSteps = 300;
constexpr int kFailuresBeforeSlow = 3;
thread_local HANDLE g_pollStopEvent = nullptr;
std::mutex g_windowGateMutex;
HWND g_windowGateHandle = nullptr;

void NotifyWindowTelemetry(HWND window) {
    std::lock_guard<std::mutex> lock(g_windowGateMutex);
    if (window && g_windowGateHandle == window) {
        WidgetWindow::NotifyTelemetryChanged(window);
    }
}

struct PollContext {
    HANDLE stopEvent = nullptr;
    HWND window = nullptr;
    ~PollContext() {
        if (stopEvent) CloseHandle(stopEvent);
    }
};

bool ShouldStopPolling() noexcept {
    return WaitForSingleObject(g_pollStopEvent, 0) == WAIT_OBJECT_0 ||
           AppState::Instance().IsFullscreenAppActive();
}
}

Application::Application(HMODULE hModule) : m_window(hModule) {}

bool Application::Run() {
    m_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!m_stopEvent) return true;

    if (!m_window.Create()) {
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
        return true;
    }

    {
        std::lock_guard<std::mutex> lock(g_windowGateMutex);
        g_windowGateHandle = m_window.Handle();
    }
    AirPodsMonitor::Instance().Start();

    auto context = std::unique_ptr<PollContext>(new (std::nothrow) PollContext{});
    if (!context) return Stop();
    context->window = m_window.Handle();
    const HANDLE process = GetCurrentProcess();
    if (!DuplicateHandle(process, m_stopEvent, process, &context->stopEvent,
                         SYNCHRONIZE, FALSE, 0)) return Stop();
    auto* threadContext = context.release();
    m_pollingThread = CreateThread(nullptr, 0, StaticPollingThread, threadContext, 0, nullptr);
    if (!m_pollingThread) {
        delete threadContext;
        return Stop();
    }

    MSG msg;
    BOOL result = 0;
    while ((result = GetMessageW(&msg, nullptr, 0, 0)) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    return Stop();
}

bool Application::Stop() {
    if (m_stopEvent) SetEvent(m_stopEvent);

    bool pollingStopped = true;
    if (m_pollingThread) {
        const auto deadline = GetTickCount64() + 5000;
        do {
            CancelSynchronousIo(m_pollingThread);
            pollingStopped = WaitForSingleObject(m_pollingThread, 100) == WAIT_OBJECT_0;
        } while (!pollingStopped && GetTickCount64() < deadline);
        if (!pollingStopped) Diag::Log(L"telemetry: driver did not finish in 5 s; DLL stays loaded");
        CloseHandle(m_pollingThread);
        m_pollingThread = nullptr;
    }

    if (m_stopEvent) {
        CloseHandle(m_stopEvent);
        m_stopEvent = nullptr;
    }

    TelemetryCache::SaveFromState();
    // Destroy сначала join'ит отчётный поток. Отчёт читает AirPodsMonitor,
    // поэтому останавливать AirPods нужно только после разрушения окна.
    {
        std::lock_guard<std::mutex> lock(g_windowGateMutex);
        g_windowGateHandle = nullptr;
        m_window.Destroy();
    }
    const bool airPodsStopped = AirPodsMonitor::Instance().Stop();
    return pollingStopped && airPodsStopped;
}

DWORD WINAPI Application::StaticPollingThread(LPVOID param) {
    std::unique_ptr<PollContext> context(static_cast<PollContext*>(param));
    g_pollStopEvent = context->stopEvent;
    for (;;) {
        try {
            return PollingWorker(context->stopEvent, context->window);
        } catch (...) {
            try {
                Diag::Log(L"telemetry: polling failed with an exception; retrying");
            } catch (...) {
            }
            if (WaitForSingleObject(context->stopEvent, 5000) != WAIT_TIMEOUT) return 0;
        }
    }
}

DWORD Application::PollingWorker(HANDLE stopEvent, HWND window) {
    DeviceManager manager;
    auto& state = AppState::Instance();
    bool pendingRescan = false;
    bool paused = false;
    int failures = 0;
    ULONGLONG lastCacheSave = 0;

    while (WaitForSingleObject(stopEvent, 0) == WAIT_TIMEOUT) {
        // Кэш пишем не чаще раза в 5 минут и сразу при изменении данных:
        // после рестарта Explorer плитка не должна показывать «поиск».
        const ULONGLONG cacheTick = GetTickCount64();
        if (lastCacheSave == 0 || cacheTick - lastCacheSave >= 5 * 60 * 1000) {
            TelemetryCache::SaveFromState();
            lastCacheSave = cacheTick;
        }
        // Пока на переднем плане полноэкранное приложение (игра, кино), виджет скрыт,
        // поэтому HID не опрашиваем совсем: ни задержек от запросов, ни лишних
        // пробуждений устройства. Выход из режима ловится по 100-мс шагам ниже,
        // так что после игры данные обновляются сразу, а не через период.
        const bool fullscreen = AppState::Instance().IsFullscreenAppActive();
        if (fullscreen != paused) {
            paused = fullscreen;
            if (fullscreen) Diag::Log(L"telemetry: polling paused (fullscreen app on foreground)");
            else Diag::Log(L"telemetry: polling resumed (fullscreen app closed)");
        }

        if (!fullscreen) {
            const bool requested = state.CheckAndResetRescan();
            const bool forceRescan = pendingRescan || requested;
            pendingRescan = false;

            // Неудачный опрос — это норма: беспроводная мышь засыпает после 10–15 с простоя.
            // Последние известные показатели не сбрасываем, иначе вместо заряда появлялось бы «СПИТ».
            DeviceTelemetry telemetry;
            const bool ok = manager.Poll(telemetry, forceRescan, ShouldStopPolling);
            if (WaitForSingleObject(stopEvent, 0) != WAIT_TIMEOUT) return 0;
            const auto& trace = manager.LastTrace();
            if (!trace.aborted) failures = ok ? 0 : (std::min)(failures + 1, kFailuresBeforeSlow);
            // Что именно пробовали и кто ответил — пригодится в отчёте.
            state.SetPollTrace(trace);

            if (ok) {
                const auto before = state.GetTelemetry();
                const std::uint64_t previous = state.LastSuccessUnixMs();
                if (state.UpdateTelemetry(telemetry)) NotifyWindowTelemetry(window);
                const auto after = state.GetTelemetry();
                const std::uint64_t now = state.LastSuccessUnixMs();

                if (!before.hasData || before.sourceId != after.sourceId ||
                    before.deviceName != after.deviceName) {
                    Diag::Log(L"telemetry: provider=%ls, name=%ls -> %ls, level=%d -> %d, charging=%d",
                              trace.bluetoothAnswered ? L"PnP" : trace.selectedProvider.c_str(),
                              before.deviceName.empty() ? L"(unknown)" : before.deviceName.c_str(),
                              after.deviceName.empty() ? L"(unknown)" : after.deviceName.c_str(),
                              before.batteryLevel, after.batteryLevel, after.isCharging ? 1 : 0);
                } else if (now > previous && (now - previous) / 1000 >= 60) {
                    Diag::Log(L"telemetry: data resumed after %llu s",
                              static_cast<unsigned long long>((now - previous) / 1000));
                }

                if (before != after) {
                    TelemetryCache::SaveFromState();
                    lastCacheSave = GetTickCount64();
                }
            } else if (trace.deviceRemoved) {
                state.ClearTelemetry();
                NotifyWindowTelemetry(window);
                TelemetryCache::SaveFromState();
            }
        }
        // Запросы на пересканирование во время паузы не теряем: флаг остаётся
        // выставленным и обрабатывается первым же опросом после выхода из игры.

        // Пока мышь спит, каждый цикл — это ~4.5 с таймаутов по молчащим интерфейсам.
        // После трёх неудач подряд переходим на редкий период; движение курсора
        // считается признаком «мышь проснулась» и возвращает опрос сразу.
        const bool slow = failures >= kFailuresBeforeSlow;
        const int steps = slow ? kPollIdleSteps : kPollDelaySteps;
        POINT waitCursor{};
        GetCursorPos(&waitCursor);

        for (int i = 0; i < steps; ++i) {
            if (WaitForSingleObject(stopEvent, kPollDelayStepMs) != WAIT_TIMEOUT) return 0;
            if (AppState::Instance().CheckAndResetRescan()) {
                // Устройство подключилось/отключилось — не ждём конца периода.
                pendingRescan = true;
                break;
            }
            // Режим сменился (игра открылась или закрылась) — не досыпаем остаток
            // периода: пауза должна начаться сразу, а данные — обновиться сразу.
            if (AppState::Instance().IsFullscreenAppActive() != fullscreen) break;
            if (slow) {
                POINT cursor{};
                if (GetCursorPos(&cursor) && (cursor.x != waitCursor.x || cursor.y != waitCursor.y)) break;
            }
        }
    }
    return 0;
}
