#pragma once
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>
#include <atomic>
#include <string>
#include <thread>
#include <vector>
#include "core/AppState.h"
#include "ui/AppsEdgeProbe.h"
#include "ui/HeadsetTile.h"
#include "ui/Renderer.h"
#include "ui/SlotOverlay.h"

class WidgetWindow {
public:
    explicit WidgetWindow(HMODULE hModule);
    bool Create();
    void Destroy();
    void Relayout();
    void ScheduleRelayout();
    void SetFullscreenState(bool active);
    void LogForegroundWindow() const;
    void ForceRestore() const;
    [[nodiscard]] HWND Handle() const noexcept { return m_hwnd; }
    static void NotifyTelemetryChanged(HWND window) noexcept;

    // --- API для второй плитки (HeadsetTile) ---
    [[nodiscard]] bool CanStartDrag() const noexcept;
    [[nodiscard]] bool ComputeSlotsForDrag(std::vector<RECT>& slots, int& stepDip);
    [[nodiscard]] int MouseSlot() const noexcept { return m_currentMouseSlot; }
    [[nodiscard]] int StepDip() const noexcept { return m_currentStepDip; }
    [[nodiscard]] bool MenuDark() const noexcept { return IsMenuDark(); }
    [[nodiscard]] bool SystemDark() const noexcept { return m_isDarkTheme; }
    [[nodiscard]] WidgetTheme CurrentTheme() const noexcept { return m_theme; }
    void ApplyThemeFromMenu(WidgetTheme theme) { ApplyTheme(theme, true); }
    void ShowSlotOverlay(const std::vector<RECT>& slots, int active);
    void UpdateSlotOverlay(int active);
    void HideSlotOverlay();
    /// Открыто/закрыто контекстное меню любой из плиток: пока оно на экране,
    /// раскладка окна не двигает, иначе меню «уезжает» от плитки.
    void SetMenuOpen(bool open) noexcept { m_menuOpen = open; }
    /// Меню закрылось: обновить раскладку и, если пришёл WM_CLOSE, закрыть окно.
    void NotifyMenuClosed();
    /// Поменять плитки местами: мышь в mouseSlot, наушники в headsetSlot.
    void SwapTiles(int mouseSlot, int headsetSlot);
    /// «Скрыть виджет» из меню наушников: убрать плитку и остановить опрос.
    void HideHeadsetTile();
    /// Предпросмотр обмена при перетаскивании наушников: мышь временно
    /// переезжает в освободившуюся ячейку, не меняя сохранённую позицию.
    void PreviewMouseToSlot(int slot);
    void EndMousePreview();
    /// Синхронизировать сетку ячеек перед предпросмотром со стороны наушников.
    void UpdateSlotCache(const std::vector<RECT>& slots, int stepDip) {
        m_lastSlots = slots;
        m_currentStepDip = stepDip > 0 ? stepDip : 176;
    }

private:
    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static void CALLBACK StaticWinEventProc(HWINEVENTHOOK, DWORD event, HWND hwnd, LONG idObject, LONG, DWORD, DWORD);
    static int LogStructuredException(DWORD code) noexcept;

    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    /// SEH-обёртка вынесена в отдельный кадр: в функции с __try нельзя держать
    /// объекты с деструкторами, а C++-исключения ловятся уже снаружи.
    LRESULT HandleMessageSafe(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) noexcept;
    bool RegisterWindowClass();
    void UnregisterWindowClass();
    void RefreshAnimationState();
    void UpdateAnimationTimer(bool needAnim);
    void UpdatePulseAmount(ULONGLONG now);
    bool IsFullscreenAppActive() const noexcept;
    bool IsTaskbarShowing() const noexcept;
    static bool QuerySystemIsDark() noexcept;
    static bool IsAutoRunEnabled();
    static void ToggleAutoRun(HMODULE hInst);
    static void SyncAutoRunCommand(HMODULE hInst);
    static std::wstring BuildAutoRunCommand(HMODULE hInst);
    static WidgetTheme LoadTheme();
    static void SaveTheme(WidgetTheme theme);
    void ApplyTheme(WidgetTheme theme, bool persist);
    bool IsMenuDark() const noexcept;
    static void SignalUserExit() noexcept;
    void ShowContextMenu(HWND hwnd, HMODULE hInst);
    void ShowDiagnosticsReport(HWND hwnd);
    static void LaunchUpdater(HWND hwnd, HMODULE hInst, const wchar_t* arguments,
                              bool reportMissing = true);
    void SetHoverTarget(float target);
    void TickHover();

    // Вторая плитка (наушники): видимость, скрытие и возобновление по событию
    // подключения Bluetooth-устройства.
    [[nodiscard]] bool ShouldShowHeadsetTile() const;
    void UpdateHeadsetState();
    static bool LoadHeadsetHidden();
    static void SaveHeadsetHidden(bool hidden);
    void FinishDiagnosticsReport(HWND hwnd);

    // Перетаскивание по панели задач: ячейки считаются по свободной полосе
    // между кнопками приложений и треем, поэтому виджет никогда не ложится
    // на чужие кнопки.
    bool ComputeSlots(std::vector<RECT>& slots, int& stepDip, bool forceAppsRefresh = false);
    int StoredSlotIndex(int slotCount, int stepDip) const;
    void StartDrag(HWND hwnd);
    void UpdateDrag(HWND hwnd);
    void FinishDrag(HWND hwnd, bool allowSnap);
    void CancelDrag();
    void StartSnap(HWND hwnd, int slotIndex);
    void TickSnap(HWND hwnd);
    int NearestSlot(int centerX) const;
    static int LoadPosOffset();
    static void SavePosOffset(int dip);

    HMODULE m_hInst;
    std::wstring m_className;  // уникальное имя класса для этой загрузки DLL
    HWND m_hwnd{ nullptr };
    HWND m_hTaskbarWnd{ nullptr };
    HWINEVENTHOOK m_hEventHookForeground{ nullptr };
    HWINEVENTHOOK m_hEventHookLocation{ nullptr };
    HDEVNOTIFY m_hDevNotify{ nullptr };
    UINT m_wmShellHook{ 0 };

    Renderer m_renderer;
    HeadsetTile m_headset{ *this };
    WidgetTheme m_theme{ WidgetTheme::Glass };  // выбранная тема виджета
    bool m_isDarkTheme{ true };                 // системная тема (для Glass и меню)
    bool m_animActive{ false };
    float m_animPhase{ 0.0f };
    float m_pulseAmount{ 0.0f };  // 1 — полная пульсация, 0 — спокойное свечение
    bool m_hoverTracking{ false };
    bool m_hoverTimerActive{ false };
    bool m_menuOpen{ false };
    bool m_exitRequested{ false };  // WM_CLOSE пришёл, пока было открыто меню
    bool m_updateAvailable{ false };  // есть обновление: маленькая точка на плитке
    bool m_fullscreenState{ false };
    float m_hoverProgress{ 0.0f };
    float m_hoverTarget{ 0.0f };
    ULONGLONG m_hoverLastTick{ 0 };

    int m_currentMouseSlot{ 0 };
    int m_currentStepDip{ 176 };
    std::vector<RECT> m_lastSlots;          // свободные ячейки на момент последнего Relayout
    bool m_mousePreviewActive{ false };     // мышь временно показана в чужой ячейке

    // События оболочки приходят пачками (и на каждый кадр анимации панели).
    // Пересчёт склеиваем до 10 раз в секунду и не двигаем окно, если ячейка
    // не изменилась: SetWindowPos с теми же координатами всё равно будит DWM.
    ULONGLONG m_lastLayoutTick{ 0 };
    bool m_layoutDirty{ false };
    RECT m_lastAppliedRect{};
    bool m_lastAppliedValid{ false };

    bool m_headsetUserHidden{ false };      // «Скрыть виджет» до следующего подключения
    bool m_headsetStillConnected{ false };  // скрыта, но наушники всё ещё подключены
    bool m_headsetWanted{ false };          // данные есть; места на панели может не хватить
    std::uint64_t m_headsetHiddenSinceUnixMs{ 0 };  // данные старше этого момента не считаем свежими
    AirPodsTelemetry m_lastAirPods;         // для точечной перерисовки без мигания

    // Анимация пульсации: включаем при смене состояния и гасим через 15 секунд,
    // а при сохраняющемся низком заряде повторяем раз в час.
    bool m_lastNeedAnim{ false };
    bool m_paintedMouseCharging{ false };
    bool m_paintedMouseLastKnown{ false };
    bool m_paintedMouseLevelStale{ false };
    bool m_headsetAnimNeeded{ false };
    ULONGLONG m_animDeadline{ 0 };
    ULONGLONG m_nextPulseAt{ 0 };  // следующий повтор пульсации низкого заряда

    // Отчёт диагностики собирается в фоновом потоке: HID-дамп и PnP-опрос
    // занимают секунды и не должны вешать оболочку.
    std::thread m_reportThread;
    std::atomic<bool> m_reportBusy{ false };
    std::atomic<bool> m_reportDone{ false };
    std::wstring m_reportPath;

    AppsEdgeProbe m_appsEdge;

    // Перетаскивание и «магнит» к ячейкам.
    bool m_dragging{ false };
    bool m_dragMoved{ false };
    POINT m_dragStartCursor{};
    RECT m_dragStartRect{};
    std::vector<RECT> m_dragSlots;
    int m_dragStepDip{ 176 };
    int m_dragActive{ -1 };
    int m_dragHeadsetSlot{ -1 };
    bool m_previewHeadsetActive{ false };
    int m_posOffsetDip{ 0 };  // сохранённое смещение от ячейки у трея, в DIP
    bool m_snapping{ false };
    int m_snapIndex{ 0 };
    int m_snapStepDip{ 176 };
    int m_snapOldMouseSlot{ 0 };
    ULONGLONG m_snapStartTick{ 0 };
    RECT m_snapFrom{};
    RECT m_snapTo{};
    SlotOverlay m_slotOverlay;

    inline static WidgetWindow* s_instance{ nullptr };
};
