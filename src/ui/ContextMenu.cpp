// min/max из windows.h ломают std::clamp/std::max — отключаем их до первого включения.
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "ui/ContextMenu.h"
#include "core/Diagnostics.h"
#include "core/Localization.h"
#include "core/Season.h"
#include "core/UpdateState.h"
#include "ui/WinterDecor.h"
#include <commctrl.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wrl/client.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <memory>
#include <utility>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {


constexpr wchar_t kMenuWindowTitle[] = L"BatteryInTaskBar.ContextMenu";
constexpr wchar_t kSubmenuWindowTitle[] = L"BatteryInTaskBar.ContextSubmenu";
constexpr UINT_PTR kTimerFrame = 201;
// Период кадров анимации. WM_TIMER квантуется по ~15.6 мс (и это заметно рвано),
// поэтому кадры ведёт высокоточный waitable-таймер, а WM_TIMER остаётся запасным.
constexpr DWORD kFramePeriodMs = 7;
// Снежинки в меню двигаются реже остальных анимаций — 30 fps достаточно.
constexpr DWORD kSnowFramePeriodMs = 33;

// Скрытая команда: столько кликов по названию устройства собирают отчёт.
constexpr int kReportClickCount = 5;

// Геометрия в DIP (умножается на DPI через render target).
constexpr float kShadowPad = 12.0f;
constexpr float kBodyPadX = 12.0f;
constexpr float kBodyPadTop = 4.0f;
constexpr float kBodyPadBottom = 4.0f;
constexpr float kTitleHeight = 32.0f;
constexpr float kInfoHeight = 22.0f;
constexpr float kActionHeight = 30.0f;
constexpr float kFooterHeight = 30.0f;
// Запас справа под галочку/стрелку подменю: текст не должен прилипать к знаку.
constexpr float kTrailingMarkReserve = 22.0f;
constexpr float kFooterIconSize = 24.0f;
constexpr float kFooterIconGap = 6.0f;
constexpr float kFooterRightPad = 8.0f;
constexpr int kHitFooterCheck = -3;
constexpr int kHitFooterUpdate = -4;
constexpr float kMinWidth = 196.0f;
constexpr float kMinWidthSubmenu = 140.0f;
constexpr float kMaxWidth = 320.0f;
constexpr float kCornerRadius = 8.0f;
constexpr float kRowRadius = 5.0f;
constexpr float kSubmenuGap = 2.0f;          // зазор между панелью и подменю
constexpr ULONGLONG kSubmenuOpenDelayMs = 150;  // задержка раскрытия при наведении

constexpr float kShowSeconds = 0.19f;
constexpr float kHideSeconds = 0.10f;
constexpr float kHoverTauSeconds = 0.07f;

float Clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

// Мягкий «выскок»: чуть перелетает единицу и возвращается.
float EaseOutBack(float t) {
    constexpr float c1 = 0.9f;
    constexpr float c3 = c1 + 1.0f;
    const float u = t - 1.0f;
    return 1.0f + c3 * u * u * u + c1 * u * u;
}

D2D1_COLOR_F MakeColor(float r, float g, float b, float a = 1.0f) {
    return D2D1::ColorF(r, g, b, a);
}

bool PointInRoundedRect(float x, float y, float left, float top,
                        float right, float bottom, float radius) {
    if (x < left || x > right || y < top || y > bottom) return false;
    const float px = std::clamp(x, left + radius, right - radius);
    const float py = std::clamp(y, top + radius, bottom - radius);
    const float dx = x - px;
    const float dy = y - py;
    return dx * dx + dy * dy <= radius * radius;
}

void BoxBlurHorizontal(const std::uint8_t* source, std::uint8_t* target,
                       int width, int height, int radius) {
    const int span = radius * 2 + 1;
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* row = source + static_cast<std::size_t>(y) * width * 4;
        std::uint8_t* out = target + static_cast<std::size_t>(y) * width * 4;
        int sum[3] = {};
        for (int k = -radius; k <= radius; ++k) {
            const int x = std::clamp(k, 0, width - 1);
            sum[0] += row[x * 4 + 0];
            sum[1] += row[x * 4 + 1];
            sum[2] += row[x * 4 + 2];
        }
        for (int x = 0; x < width; ++x) {
            out[x * 4 + 0] = static_cast<std::uint8_t>(sum[0] / span);
            out[x * 4 + 1] = static_cast<std::uint8_t>(sum[1] / span);
            out[x * 4 + 2] = static_cast<std::uint8_t>(sum[2] / span);
            out[x * 4 + 3] = 255;
            const int oldX = std::clamp(x - radius, 0, width - 1);
            const int newX = std::clamp(x + radius + 1, 0, width - 1);
            sum[0] += row[newX * 4 + 0] - row[oldX * 4 + 0];
            sum[1] += row[newX * 4 + 1] - row[oldX * 4 + 1];
            sum[2] += row[newX * 4 + 2] - row[oldX * 4 + 2];
        }
    }
}

void BoxBlurVertical(const std::uint8_t* source, std::uint8_t* target,
                     int width, int height, int radius) {
    const int span = radius * 2 + 1;
    for (int x = 0; x < width; ++x) {
        int sum[3] = {};
        for (int k = -radius; k <= radius; ++k) {
            const int y = std::clamp(k, 0, height - 1);
            const std::uint8_t* pixel =
                source + (static_cast<std::size_t>(y) * width + x) * 4;
            sum[0] += pixel[0];
            sum[1] += pixel[1];
            sum[2] += pixel[2];
        }
        for (int y = 0; y < height; ++y) {
            std::uint8_t* out =
                target + (static_cast<std::size_t>(y) * width + x) * 4;
            out[0] = static_cast<std::uint8_t>(sum[0] / span);
            out[1] = static_cast<std::uint8_t>(sum[1] / span);
            out[2] = static_cast<std::uint8_t>(sum[2] / span);
            out[3] = 255;
            const int oldY = std::clamp(y - radius, 0, height - 1);
            const int newY = std::clamp(y + radius + 1, 0, height - 1);
            const std::uint8_t* oldPixel =
                source + (static_cast<std::size_t>(oldY) * width + x) * 4;
            const std::uint8_t* newPixel =
                source + (static_cast<std::size_t>(newY) * width + x) * 4;
            sum[0] += newPixel[0] - oldPixel[0];
            sum[1] += newPixel[1] - oldPixel[1];
            sum[2] += newPixel[2] - oldPixel[2];
        }
    }
}

void BlurBackdrop(std::vector<std::uint8_t>& pixels, int width, int height,
                  int radius) {
    if (radius <= 0 || width <= 0 || height <= 0) return;
    std::vector<std::uint8_t> temp(pixels.size());
    std::vector<std::uint8_t> work(pixels.size());
    BoxBlurHorizontal(pixels.data(), temp.data(), width, height, radius);
    BoxBlurVertical(temp.data(), work.data(), width, height, radius);
    BoxBlurHorizontal(work.data(), temp.data(), width, height, radius);
    BoxBlurVertical(temp.data(), pixels.data(), width, height, radius);
}

}  // namespace

class Win11Menu {
public:
    Win11Menu(HINSTANCE hInst, HWND owner, bool darkTheme, RECT anchor,
              std::vector<ContextMenuItem> items, bool submenuStyle = false);
    ~Win11Menu();

    UINT Run();

    void SetMatte(bool matte) noexcept { m_matte = matte; }

    // Подменю живёт внутри родительского меню: ввод приходит от родителя,
    // поэтому сама панель фокуса и захвата мыши не берёт.
    bool IsDone() const noexcept { return m_done; }
    bool IsClosing() const noexcept { return m_closing; }
    UINT Result() const noexcept { return m_result; }
    bool ContainsScreenPoint(POINT screenPt) const noexcept;
    void ExternalMouseMove(POINT screenPt);
    bool ExternalClick(POINT screenPt);
    void ExternalKey(WPARAM vk);
    void Close() { Dismiss(); }

    /// Закрыть меню, которое сейчас показывает вложенный цикл (если есть).
    static void CloseActive();

private:
    bool Init();
    bool CreateTextFormats();
    void BuildLayout();
    bool CreateMenuWindow();
    bool CreateRenderTarget();
    void Cleanup();

    void Render();
    void Tick();
    void Dismiss();
    void Choose(int index);
    void MoveSelection(int delta);
    int HitTest(POINT clientPt) const;
    int TitleIndexAt(POINT clientPt) const;

    void OpenSubmenu(int index);
    void CloseSubmenu(bool fromKeyboard = false);
    void SyncSubmenu();
    bool HasSubmenu(int index) const;
    static bool NeedsTrailingMark(const ContextMenuItem& item);

    void DrawBody();
    void DrawItems();
    void DrawItemText(int index, const D2D1_RECT_F& rect, const D2D1_COLOR_F& color);
    void DrawCheckmark(float right, float centerY);
    void DrawChevron(float x, float centerY);
    void DrawFooter(int index, float bodyLeft, float bodyTop, float bodyRight);
    int FooterIndex() const;
    void CreateFooterTooltips(int footerIndex);
    void UpdateInstallTooltip();

    static LRESULT CALLBACK StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    static LRESULT SafeHandle(Win11Menu* self, HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);

    HINSTANCE m_hInst;
    HWND m_owner{ nullptr };
    HWND m_hwnd{ nullptr };
    HWND m_tooltip{ nullptr };
    std::wstring m_tooltipInstallText;
    bool m_dark;
    bool m_matte{ false };
    bool m_submenuStyle{ false };  // панель — подменю (без захвата ввода)
    bool m_openLeft{ false };      // подменю раскрылось влево от пункта
    RECT m_anchor{};
    std::vector<ContextMenuItem> m_items;
    std::wstring m_className;

    std::unique_ptr<Win11Menu> m_submenu;
    int m_submenuOwner{ -1 };       // индекс пункта, раскрывшего подменю
    int m_submenuHoverItem{ -1 };
    ULONGLONG m_submenuHoverStart{ 0 };

    UINT m_dpi{ 96 };
    float m_scale{ 1.0f };

    float m_contentW{ 0.0f };
    float m_contentH{ 0.0f };
    std::vector<float> m_itemTop;
    std::vector<float> m_itemH;
    std::vector<ComPtr<IDWriteTextLayout>> m_layouts;

    int m_hover{ -1 };
    int m_footerHoverButton{ 0 };  // 0 — нет, 1 — проверка, 2 — обновление
    float m_footerHoverProgress[2]{ 0.0f, 0.0f };
    bool m_footerHoverDirty{ false };
    ULONGLONG m_checkStarted{ 0 };
    ULONGLONG m_checkLastPoll{ 0 };
    std::uint64_t m_checkLastSeen{ 0 };
    std::wstring m_footerNotice;
    ULONGLONG m_noticeUntil{ 0 };
    int m_noticeKind{ 0 };  // 1 — есть обновление, 2 — нет, 3 — ошибка
    bool m_hoverFromMouse{ false };
    bool m_escapeDown{ false };
    // Защита от повторного раскрытия подменю, закрытого клавишей: курсор остаётся
    // на строке, и системный WM_MOUSEMOVE иначе раскрыл бы подменю снова.
    bool m_ignoreReopen{ false };
    POINT m_reopenGuardPt{};
    std::vector<float> m_hoverProgress;

    float m_show{ 0.0f };
    float m_close{ 0.0f };
    bool m_showDone{ false };
    bool m_closing{ false };
    bool m_done{ false };
    ULONGLONG m_showStart{ 0 };
    ULONGLONG m_closeStart{ 0 };
    ULONGLONG m_lastTick{ 0 };
    UINT m_result{ 0 };
    int m_titleClicks{ 0 };
    ULONGLONG m_titleLastClick{ 0 };

    int m_winX{ 0 };
    int m_winY{ 0 };
    int m_winW{ 0 };
    int m_winH{ 0 };
    ComPtr<ID2D1Bitmap> m_backdropBitmap;
    bool m_backdropAttempted{ false };

    ComPtr<ID2D1Factory> m_d2dFactory;
    ComPtr<IDWriteFactory> m_dwrite;
    ComPtr<ID2D1DCRenderTarget> m_renderTarget;
    ComPtr<IDWriteTextFormat> m_formatTitle;
    ComPtr<IDWriteTextFormat> m_formatInfo;
    ComPtr<IDWriteTextFormat> m_formatAction;
    ComPtr<IDWriteTextFormat> m_formatIcon;
    ComPtr<IDWriteInlineObject> m_ellipsis;
    ComPtr<ID2D1SolidColorBrush> m_brush;
    // Круглые концы/стыки для мелких штрихов (галочка) — иначе они выглядят «рвано».
    ComPtr<ID2D1StrokeStyle> m_roundStroke;

    HDC m_memDC{ nullptr };
    HBITMAP m_dib{ nullptr };
    HGDIOBJ m_oldBitmap{ nullptr };
    void* m_bits{ nullptr };

    // Меню, которое сейчас крутит вложенный цикл сообщений. Нужно, чтобы
    // WM_CLOSE мог сначала закрыть меню, а уже потом разрушать окно владельца.
    inline static Win11Menu* s_active{ nullptr };
};

Win11Menu::Win11Menu(HINSTANCE hInst, HWND owner, bool darkTheme, RECT anchor,
                     std::vector<ContextMenuItem> items, bool submenuStyle)
    : m_hInst(hInst), m_owner(owner), m_dark(darkTheme), m_submenuStyle(submenuStyle),
      m_anchor(anchor), m_items(std::move(items)) {}

Win11Menu::~Win11Menu() {
    Cleanup();
}

bool Win11Menu::Init() {
    INITCOMMONCONTROLSEX icc{ sizeof(icc), ICC_WIN95_CLASSES };
    InitCommonControlsEx(&icc);
    if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, m_d2dFactory.GetAddressOf()))) return false;
    const D2D1_STROKE_STYLE_PROPERTIES strokeProps = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
        D2D1_LINE_JOIN_ROUND, 0.0f, D2D1_DASH_STYLE_SOLID, 0.0f);
    if (FAILED(m_d2dFactory->CreateStrokeStyle(strokeProps, nullptr, 0,
                                               m_roundStroke.GetAddressOf()))) return false;
    if (FAILED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                   reinterpret_cast<IUnknown**>(m_dwrite.GetAddressOf())))) return false;
    if (!CreateTextFormats()) return false;
    BuildLayout();
    if (!CreateMenuWindow()) return false;
    if (!CreateRenderTarget()) return false;
    return true;
}

bool Win11Menu::CreateTextFormats() {
    auto create = [this](const wchar_t* family, float size, DWRITE_FONT_WEIGHT weight,
                         ComPtr<IDWriteTextFormat>& out) {
        HRESULT hr = m_dwrite->CreateTextFormat(family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                                DWRITE_FONT_STRETCH_NORMAL, size, L10n::LocaleName(),
                                                out.GetAddressOf());
        if (FAILED(hr) && wcscmp(family, L"Segoe UI Variable Text") == 0) {
            hr = m_dwrite->CreateTextFormat(L"Segoe UI", nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
                                            DWRITE_FONT_STRETCH_NORMAL, size, L10n::LocaleName(),
                                            out.GetAddressOf());
        }
        if (FAILED(hr)) return false;
        out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        out->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        return true;
    };

    if (!create(L"Segoe UI Variable Text", 12.0f, DWRITE_FONT_WEIGHT_SEMI_BOLD, m_formatTitle)) return false;
    if (!create(L"Segoe UI Variable Text", 11.5f, DWRITE_FONT_WEIGHT_NORMAL, m_formatInfo)) return false;
    if (!create(L"Segoe UI Variable Text", 11.5f, DWRITE_FONT_WEIGHT_NORMAL, m_formatAction)) return false;
    if (!create(L"Segoe UI Symbol", 13.5f, DWRITE_FONT_WEIGHT_NORMAL, m_formatIcon)) return false;
    m_formatIcon->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    m_formatIcon->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);

    return SUCCEEDED(m_dwrite->CreateEllipsisTrimmingSign(m_formatAction.Get(), m_ellipsis.GetAddressOf()));
}

void Win11Menu::BuildLayout() {
    m_itemTop.clear();
    m_itemH.clear();
    m_layouts.clear();

    auto measureWidth = [this](const std::wstring& text, IDWriteTextFormat* format) -> float {
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(m_dwrite->CreateTextLayout(text.c_str(), static_cast<UINT32>(text.size()),
                                              format, 10000.0f, 1000.0f, layout.GetAddressOf()))) {
            return 0.0f;
        }
        DWRITE_TEXT_METRICS metrics{};
        if (FAILED(layout->GetMetrics(&metrics))) return 0.0f;
        return metrics.widthIncludingTrailingWhitespace;
    };

    const float minWidth = m_submenuStyle ? kMinWidthSubmenu : kMinWidth;
    float widest = minWidth;
    for (const auto& item : m_items) {
        float height = kActionHeight;
        float width = minWidth;
        switch (item.kind) {
        case ContextMenuItem::Kind::Title:
            height = kTitleHeight;
            width = measureWidth(item.text, m_formatTitle.Get()) + kBodyPadX * 2.0f;
            break;
        case ContextMenuItem::Kind::Info:
            height = kInfoHeight;
            width = measureWidth(item.text, m_formatInfo.Get()) + kBodyPadX * 2.0f;
            break;
        case ContextMenuItem::Kind::Action:
            height = kActionHeight;
            width = measureWidth(item.text, m_formatAction.Get()) + kBodyPadX * 2.0f +
                    (NeedsTrailingMark(item) ? kTrailingMarkReserve : 0.0f);
            break;
        case ContextMenuItem::Kind::Footer:
            height = kFooterHeight;
            width = measureWidth(item.text, m_formatInfo.Get()) + kBodyPadX * 2.0f +
                    kFooterIconSize * 2.0f + kFooterIconGap + kFooterRightPad;
            break;
        }
        m_itemH.push_back(height);
        widest = std::max(widest, width);
    }

    m_contentW = std::clamp(widest, minWidth, kMaxWidth);
    m_contentH = kBodyPadTop + kBodyPadBottom;
    for (float h : m_itemH) m_contentH += h;

    float y = kBodyPadTop;
    for (float h : m_itemH) {
        m_itemTop.push_back(y);
        y += h;
    }

    // Готовые текстовые раскладки: пересоздавать их на каждом кадре анимации незачем.
    m_layouts.assign(m_items.size(), nullptr);
    for (size_t i = 0; i < m_items.size(); ++i) {
        const auto& item = m_items[i];

        float left = kBodyPadX;
        IDWriteTextFormat* format = m_formatInfo.Get();
        if (item.kind == ContextMenuItem::Kind::Title) format = m_formatTitle.Get();
        else if (item.kind == ContextMenuItem::Kind::Action) format = m_formatAction.Get();
        float width = m_contentW - left - kBodyPadX -
                      (NeedsTrailingMark(item) ? kTrailingMarkReserve : 0.0f);
        if (item.kind == ContextMenuItem::Kind::Footer) {
            width -= kFooterIconSize * 2.0f + kFooterIconGap + kFooterRightPad;
        }
        ComPtr<IDWriteTextLayout> layout;
        if (FAILED(m_dwrite->CreateTextLayout(item.text.c_str(), static_cast<UINT32>(item.text.size()),
                                              format, width, m_itemH[i], layout.GetAddressOf()))) {
            continue;
        }
        DWRITE_TRIMMING trim{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 };
        layout->SetTrimming(&trim, m_ellipsis.Get());
        m_layouts[i] = std::move(layout);
    }

    m_hoverProgress.assign(m_items.size(), 0.0f);
}

bool Win11Menu::CreateMenuWindow() {
    m_dpi = GetDpiForWindow(m_owner);
    if (m_dpi == 0) m_dpi = 96;
    m_scale = static_cast<float>(m_dpi) / 96.0f;

    const int bodyW = static_cast<int>(std::lround(m_contentW * m_scale));
    const int bodyH = static_cast<int>(std::lround(m_contentH * m_scale));
    const int shadow = static_cast<int>(std::lround(kShadowPad * m_scale));
    const int gap = static_cast<int>(std::lround(6.0f * m_scale));

    MONITORINFO mi{ sizeof(MONITORINFO) };
    RECT anchor = m_anchor;
    HMONITOR monitor = MonitorFromRect(&anchor, MONITOR_DEFAULTTONEAREST);
    if (!GetMonitorInfoW(monitor, &mi)) return false;
    const RECT work = mi.rcWork;
    const int workLeft = static_cast<int>(work.left);
    const int workRight = static_cast<int>(work.right);
    // По вертикали ограничиваемся монитором, а не рабочей областью: виджет стоит
    // на панели задач, и меню-всплывашка может чуть перекрывать её, как в Win11.
    const int boundsTop = static_cast<int>(mi.rcMonitor.top);
    const int boundsBottom = static_cast<int>(mi.rcMonitor.bottom);

    int bodyLeft = static_cast<int>(m_anchor.left);
    int bodyTop = 0;
    if (m_submenuStyle) {
        // Подменю прижимается верхом к строке-родителю и раскрывается вправо;
        // у правого края экрана — влево, как в Windows 11.
        const int gap = static_cast<int>(std::lround(kSubmenuGap * m_scale));
        const int rightSide = static_cast<int>(m_anchor.right) + gap;
        const int leftSide = static_cast<int>(m_anchor.left) - gap - bodyW;
        m_openLeft = rightSide + bodyW > workRight - 8 && leftSide >= workLeft + 8;
        bodyLeft = m_openLeft ? leftSide : rightSide;
        bodyLeft = std::clamp(bodyLeft, workLeft + 8,
                              std::max(workLeft + 8, workRight - bodyW - 8));
        bodyTop = static_cast<int>(m_anchor.top) - static_cast<int>(std::lround(kBodyPadTop * m_scale));
        bodyTop = std::clamp(bodyTop, boundsTop + 8,
                             std::max(boundsTop + 8, boundsBottom - 8 - bodyH));
    } else {
        if (bodyLeft + bodyW > workRight - 8) bodyLeft = static_cast<int>(m_anchor.right) - bodyW;
        bodyLeft = std::clamp(bodyLeft, workLeft + 8,
                              std::max(workLeft + 8, workRight - bodyW - 8));

        bodyTop = static_cast<int>(m_anchor.top) - gap - bodyH;
        if (bodyTop < boundsTop + 8) bodyTop = static_cast<int>(m_anchor.bottom) + gap;
        if (bodyTop + bodyH > boundsBottom - 8) bodyTop = boundsBottom - 8 - bodyH;
        bodyTop = std::max(bodyTop, boundsTop + 8);
    }

    m_winX = bodyLeft - shadow;
    m_winY = bodyTop - shadow;
    m_winW = bodyW + shadow * 2;
    m_winH = bodyH + shadow * 2;

    // Уникальность класса: id процесса + адрес объекта + тик. Адрес нужен,
    // чтобы основное меню и его подменю не столкнулись в одну миллисекунду.
    m_className = L"BatteryInTaskBar.Menu." +
                  std::to_wstring(reinterpret_cast<std::uintptr_t>(m_hInst)) + L"." +
                  std::to_wstring(reinterpret_cast<std::uintptr_t>(this)) + L"." +
                  std::to_wstring(GetTickCount64());

    WNDCLASSEXW wc = { sizeof(WNDCLASSEXW), CS_HREDRAW | CS_VREDRAW, StaticWndProc, 0, 0,
                       m_hInst, nullptr, LoadCursor(nullptr, IDC_ARROW), nullptr, nullptr,
                       m_className.c_str(), nullptr };
    if (!RegisterClassExW(&wc)) return false;

    DWORD exStyle = WS_EX_LAYERED | WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
    if (m_submenuStyle) exStyle |= WS_EX_NOACTIVATE;  // фокус остаётся у основного меню
    m_hwnd = CreateWindowExW(
        exStyle,
        m_className.c_str(), m_submenuStyle ? kSubmenuWindowTitle : kMenuWindowTitle,
        WS_POPUP,
        m_winX, m_winY, m_winW, m_winH,
        nullptr, nullptr, m_hInst, this);
    if (!m_hwnd) return false;

    const int footer = FooterIndex();
    if (footer >= 0) CreateFooterTooltips(footer);

    m_showStart = GetTickCount64();
    m_lastTick = m_showStart;
    m_hover = -1;
    return true;
}

bool Win11Menu::CreateRenderTarget() {
    HDC screen = GetDC(nullptr);
    m_memDC = CreateCompatibleDC(screen);
    if (screen) ReleaseDC(nullptr, screen);
    if (!m_memDC) return false;

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = m_winW;
    bmi.bmiHeader.biHeight = -m_winH;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    m_dib = CreateDIBSection(m_memDC, &bmi, DIB_RGB_COLORS, &m_bits, nullptr, 0);
    if (!m_dib) return false;
    m_oldBitmap = SelectObject(m_memDC, m_dib);

    D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
        D2D1_RENDER_TARGET_TYPE_DEFAULT,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
        static_cast<float>(m_dpi), static_cast<float>(m_dpi));
    if (FAILED(m_d2dFactory->CreateDCRenderTarget(&props, m_renderTarget.GetAddressOf()))) return false;

    RECT rc{ 0, 0, m_winW, m_winH };
    if (FAILED(m_renderTarget->BindDC(m_memDC, &rc))) return false;
    m_renderTarget->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    if (FAILED(m_renderTarget->CreateSolidColorBrush(D2D1::ColorF(1.0f, 1.0f, 1.0f), m_brush.GetAddressOf()))) {
        return false;
    }

    if (!m_backdropAttempted) {
        m_backdropAttempted = true;
        LARGE_INTEGER freq{};
        LARGE_INTEGER start{};
        LARGE_INTEGER end{};
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
        bool blurred = false;
        if (m_winW > 0 && m_winH > 0) {
            HDC screen = GetDC(nullptr);
            if (screen) {
                HDC captureDC = CreateCompatibleDC(screen);
                if (captureDC) {
                    BITMAPINFO captureBmi{};
                    captureBmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                    captureBmi.bmiHeader.biWidth = m_winW;
                    captureBmi.bmiHeader.biHeight = -m_winH;
                    captureBmi.bmiHeader.biPlanes = 1;
                    captureBmi.bmiHeader.biBitCount = 32;
                    captureBmi.bmiHeader.biCompression = BI_RGB;
                    void* captured = nullptr;
                    HBITMAP captureBitmap = CreateDIBSection(
                        captureDC, &captureBmi, DIB_RGB_COLORS,
                        &captured, nullptr, 0);
                    if (captureBitmap && captured) {
                        HGDIOBJ old = SelectObject(captureDC, captureBitmap);
                        if (BitBlt(captureDC, 0, 0, m_winW, m_winH, screen,
                                   m_winX, m_winY, SRCCOPY | CAPTUREBLT)) {
                            std::vector<std::uint8_t> pixels(
                                static_cast<std::size_t>(m_winW) * m_winH * 4);
                            std::memcpy(pixels.data(), captured, pixels.size());
                            for (std::size_t i = 3; i < pixels.size(); i += 4) {
                                pixels[i] = 255;
                            }
                            const int radius = std::max(
                                1, static_cast<int>(std::lround(16.0f * m_scale)));
                            BlurBackdrop(pixels, m_winW, m_winH, radius);

                            const float bodyLeft = kShadowPad * m_scale;
                            const float bodyTop = kShadowPad * m_scale;
                            const float bodyRight =
                                (kShadowPad + m_contentW) * m_scale;
                            const float bodyBottom =
                                (kShadowPad + m_contentH) * m_scale;
                            const float corner = kCornerRadius * m_scale;
                            for (int y = 0; y < m_winH; ++y) {
                                for (int x = 0; x < m_winW; ++x) {
                                    if (!PointInRoundedRect(
                                            x + 0.5f, y + 0.5f,
                                            bodyLeft, bodyTop, bodyRight,
                                            bodyBottom, corner)) {
                                        const std::size_t index =
                                            (static_cast<std::size_t>(y) * m_winW + x) * 4;
                                        pixels[index + 0] = 0;
                                        pixels[index + 1] = 0;
                                        pixels[index + 2] = 0;
                                        pixels[index + 3] = 0;
                                    }
                                }
                            }

                            const D2D1_BITMAP_PROPERTIES bitmapProps =
                                D2D1::BitmapProperties(
                                    D2D1::PixelFormat(
                                        DXGI_FORMAT_B8G8R8A8_UNORM,
                                        D2D1_ALPHA_MODE_PREMULTIPLIED),
                                    static_cast<float>(m_dpi),
                                    static_cast<float>(m_dpi));
                            blurred = SUCCEEDED(m_renderTarget->CreateBitmap(
                                D2D1::SizeU(static_cast<UINT32>(m_winW),
                                            static_cast<UINT32>(m_winH)),
                                pixels.data(),
                                static_cast<UINT32>(m_winW * 4),
                                &bitmapProps,
                                m_backdropBitmap.GetAddressOf()));
                        }
                        SelectObject(captureDC, old);
                    }
                    if (captureBitmap) DeleteObject(captureBitmap);
                    DeleteDC(captureDC);
                }
                ReleaseDC(nullptr, screen);
            }
        }
        QueryPerformanceCounter(&end);
        const double elapsedMs =
            freq.QuadPart > 0
                ? 1000.0 * static_cast<double>(end.QuadPart - start.QuadPart) /
                      static_cast<double>(freq.QuadPart)
                : 0.0;
        if (blurred && elapsedMs > 20.0) {
            m_backdropBitmap.Reset();
            blurred = false;
            Diag::Log(L"menu: backdrop blur disabled, %.2f ms", elapsedMs);
        } else if (!blurred) {
            m_backdropBitmap.Reset();
            Diag::Log(L"menu: backdrop unavailable, %.2f ms", elapsedMs);
        } else {
            Diag::Log(L"menu: backdrop blur %.2f ms (%dx%d)",
                      elapsedMs, m_winW, m_winH);
        }
    }

    // Первый кадр рисуем до показа окна, чтобы не мигнуть пустым прямоугольником.
    Render();
    ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
    SetWindowPos(m_hwnd, HWND_TOPMOST, m_winX, m_winY, m_winW, m_winH,
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    if (!m_submenuStyle) {
        // Фокус и мышь остаются у основного меню: подменю получает ввод через него.
        SetForegroundWindow(m_hwnd);
        SetFocus(m_hwnd);
        SetCapture(m_hwnd);
    }
    // Кадры тикает цикл Run(): подменю не нужно собственного таймера, его
    // анимацию двигает родительское меню.
    return true;
}

void Win11Menu::Cleanup() {
    if (m_tooltip) {
        DestroyWindow(m_tooltip);
        m_tooltip = nullptr;
    }
    if (m_hwnd) {
        KillTimer(m_hwnd, kTimerFrame);
        if (GetCapture() == m_hwnd) ReleaseCapture();
        DestroyWindow(m_hwnd);
        m_hwnd = nullptr;
    }
    if (m_memDC && m_oldBitmap) {
        SelectObject(m_memDC, m_oldBitmap);
        m_oldBitmap = nullptr;
    }
    m_renderTarget.Reset();
    m_backdropBitmap.Reset();
    m_brush.Reset();
    m_roundStroke.Reset();
    m_layouts.clear();
    m_ellipsis.Reset();
    m_formatTitle.Reset();
    m_formatInfo.Reset();
    m_formatAction.Reset();
    m_dwrite.Reset();
    m_d2dFactory.Reset();
    if (m_dib) { DeleteObject(m_dib); m_dib = nullptr; }
    if (m_memDC) { DeleteDC(m_memDC); m_memDC = nullptr; }
    if (!m_className.empty()) {
        if (!UnregisterClassW(m_className.c_str(), m_hInst)) {
            Diag::Log(L"menu: UnregisterClass failed, error=%lu", GetLastError());
        }
        m_className.clear();
    }
}

UINT Win11Menu::Run() {
    if (!Init()) {
        Cleanup();
        return 0;
    }
    s_active = this;

    // Высокоточный таймер кадров: SetTimer/WM_TIMER дают шаг ~15.6 мс, из-за чего
    // анимация открытия выглядела как несколько рывков. Фолбэк — обычный WM_TIMER.
    HANDLE frameTimer = CreateWaitableTimerExW(nullptr, nullptr,
                                               CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                               TIMER_ALL_ACCESS);
    if (frameTimer) {
        LARGE_INTEGER due{};
        due.QuadPart = -static_cast<LONGLONG>(kFramePeriodMs) * 10000LL;  // 100-нс единицы
        if (!SetWaitableTimer(frameTimer, &due, static_cast<LONG>(kFramePeriodMs),
                              nullptr, nullptr, FALSE)) {
            CloseHandle(frameTimer);
            frameTimer = nullptr;
        }
    }
    if (!frameTimer) SetTimer(m_hwnd, kTimerFrame, kFramePeriodMs, nullptr);

    MSG msg{};
    bool gotQuit = false;
    WPARAM quitParam = 0;
    const DWORD msgIndex = frameTimer ? WAIT_OBJECT_0 + 1 : WAIT_OBJECT_0;

    // Кадры нужны только пока что-то движется. Открытое, но «застывшее» меню
    // не должно будить поток 140 раз в секунду high-resolution таймером.
    auto needsFrames = [this]() -> bool {
        if (!m_showDone || m_closing || m_submenu) return true;
        if (m_hoverFromMouse && HasSubmenu(m_hover)) return true;  // задержка подменю
        // Пока идёт проверка или показывается её результат, кадры нужны:
        // иначе «застывшее» меню перестанет опрашивать UpdateState.
        const int footer = FooterIndex();
        if (footer >= 0 && m_items[footer].updateChecking) return true;
        if (m_noticeUntil != 0 && GetTickCount64() < m_noticeUntil) return true;
        if (m_footerHoverDirty) return true;
        for (int i = 0; i < 2; ++i) {
            const float target = (m_footerHoverButton == i + 1) ? 1.0f : 0.0f;
            if (m_footerHoverProgress[i] != target) return true;
        }
        for (std::size_t i = 0; i < m_hoverProgress.size(); ++i) {
            const float target = (static_cast<int>(i) == m_hover) ? 1.0f : 0.0f;
            if (m_hoverProgress[i] != target) return true;
        }
        return false;
    };
    auto armTimer = [&](DWORD periodMs) {
        if (!frameTimer) return;
        if (periodMs > 0) {
            LARGE_INTEGER due{};
            due.QuadPart = -static_cast<LONGLONG>(periodMs) * 10000LL;
            SetWaitableTimer(frameTimer, &due, static_cast<LONG>(periodMs), nullptr,
                             nullptr, FALSE);
        } else {
            CancelWaitableTimer(frameTimer);
        }
    };
    DWORD timerPeriod = frameTimer ? kFramePeriodMs : 0;

    while (!m_done) {
        DWORD desiredPeriod = 0;
        if (!frameTimer || needsFrames()) {
            desiredPeriod = kFramePeriodMs;
        } else if (Winter::IsActive()) {
            desiredPeriod = kSnowFramePeriodMs;
        }
        if (frameTimer && desiredPeriod != timerPeriod) {
            armTimer(desiredPeriod);
            timerPeriod = desiredPeriod;
        }
        const DWORD wait = MsgWaitForMultipleObjects(frameTimer ? 1 : 0, &frameTimer, FALSE,
                                                     INFINITE, QS_ALLINPUT);
        if (frameTimer && wait == WAIT_OBJECT_0) {
            Tick();
            continue;
        }
        if (wait != msgIndex) break;  // ошибка ожидания

        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                gotQuit = true;
                quitParam = msg.wParam;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (gotQuit) break;
    }

    if (frameTimer) CloseHandle(frameTimer);
    Cleanup();
    if (s_active == this) s_active = nullptr;
    // Если во вложенном цикле пришёл WM_QUIT (например, виджет закрыли из меню),
    // возвращаем его внешнему циклу приложения, иначе тот продолжит ждать сообщений.
    if (gotQuit) PostQuitMessage(static_cast<int>(quitParam));
    return m_result;
}

void Win11Menu::CloseActive() {
    if (s_active) s_active->Dismiss();
}

void CloseActiveMenu() {
    Win11Menu::CloseActive();
}

void Win11Menu::Render() {
    if (!m_renderTarget) return;

    m_renderTarget->BeginDraw();
    m_renderTarget->SetTransform(D2D1::Matrix3x2F::Identity());
    m_renderTarget->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));

    float fade = m_showDone ? 1.0f : Clamp01(m_show);
    float scale = 1.0f;
    float offsetX = 0.0f;
    float offsetY = 0.0f;

    if (!m_showDone) {
        const float t = Clamp01(static_cast<float>(GetTickCount64() - m_showStart) /
                                (kShowSeconds * 1000.0f));
        const float eased = EaseOutBack(t);
        scale = 0.90f + 0.10f * eased;
        offsetY = (1.0f - eased) * 10.0f;
        // Подменю «выезжает» из строки-родителя по горизонтали.
        if (m_submenuStyle) offsetX = (1.0f - eased) * (m_openLeft ? -6.0f : 6.0f);
        fade = Clamp01(t * 1.8f);
    }
    if (m_closing) {
        fade *= (1.0f - m_close);
        scale *= (1.0f - 0.02f * m_close);
        offsetY += 4.0f * m_close;
    }

    const D2D1_POINT_2F anchor = m_submenuStyle
        ? D2D1::Point2F(kShadowPad + (m_openLeft ? m_contentW : 0.0f), kShadowPad + m_contentH * 0.5f)
        : D2D1::Point2F(kShadowPad + m_contentW * 0.5f, kShadowPad + m_contentH);
    const D2D1_MATRIX_3X2_F transform =
        D2D1::Matrix3x2F::Scale(scale, scale, anchor) *
        D2D1::Matrix3x2F::Translation(offsetX, offsetY);
    m_renderTarget->SetTransform(transform);

    DrawBody();
    if (Winter::IsActive()) {
        const float snowTime = static_cast<float>(GetTickCount64() % 60000ULL) / 1000.0f;
        WinterDecor::DrawSnowfall(
            m_renderTarget.Get(), m_brush.Get(),
            D2D1::RectF(kShadowPad, kShadowPad, kShadowPad + m_contentW, kShadowPad + m_contentH),
            1.0f, snowTime, m_dark);
    }
    DrawItems();

    m_renderTarget->EndDraw();
    m_renderTarget->SetTransform(D2D1::Matrix3x2F::Identity());

    BLENDFUNCTION blend{ AC_SRC_OVER, 0,
                         static_cast<BYTE>(std::clamp(static_cast<int>(std::lround(fade * 255.0f)), 0, 255)),
                         AC_SRC_ALPHA };
    POINT dst{ m_winX, m_winY };
    SIZE size{ m_winW, m_winH };
    POINT src{ 0, 0 };
    UpdateLayeredWindow(m_hwnd, nullptr, &dst, &size, m_memDC, &src, 0, &blend, ULW_ALPHA);
}

void Win11Menu::Tick() {
    const ULONGLONG now = GetTickCount64();
    float dt = static_cast<float>(now - m_lastTick) / 1000.0f;
    m_lastTick = now;
    dt = std::clamp(dt, 0.0f, 0.1f);

    bool needsPaint = false;

    if (m_noticeUntil != 0 && now >= m_noticeUntil) {
        m_noticeUntil = 0;
        m_footerNotice.clear();
        m_noticeKind = 0;
        needsPaint = true;
    }

    if (!m_showDone) {
        const float t = Clamp01(static_cast<float>(now - m_showStart) / (kShowSeconds * 1000.0f));
        m_show = t;
        if (t >= 1.0f) {
            m_show = 1.0f;
            m_showDone = true;
        }
        needsPaint = true;
    }

    if (m_closing) {
        m_close = Clamp01(static_cast<float>(now - m_closeStart) / (kHideSeconds * 1000.0f));
        needsPaint = true;
        if (m_close >= 1.0f) {
            m_done = true;
            // Будим GetMessage, не трогая очередь WM_QUIT внешнего цикла приложения.
            PostThreadMessageW(GetCurrentThreadId(), WM_NULL, 0, 0);
            return;
        }
    }

    if (m_footerHoverDirty) {
        m_footerHoverDirty = false;
        needsPaint = true;
    }

    // Ручная проверка идёт в фоне: меню остаётся открытым, раз в 400 мс
    // смотрим, не записал ли updater.exe новый результат.
    const int footer = FooterIndex();
    if (footer >= 0 && m_items[footer].updateChecking) {
        const ULONGLONG now = GetTickCount64();
        if (m_checkLastPoll == 0 || now - m_checkLastPoll >= 400) {
            m_checkLastPoll = now;
            const UpdateState::Info state = UpdateState::Read();
            if (state.checkedAtUnixMs != 0 &&
                state.checkedAtUnixMs != m_checkLastSeen) {
                m_items[footer].updateChecking = false;
                m_items[footer].updateAvailable = state.available;
                if (state.available) m_items[footer].updateVersion = state.latest;
                UpdateInstallTooltip();
                m_noticeUntil = now + 6000;
                if (state.available) {
                    wchar_t notice[128]{};
                    swprintf_s(notice, L10n::Get(Str::UpdateNoticeAvailable),
                               state.latest.c_str());
                    m_footerNotice = notice;
                    m_noticeKind = 1;
                } else if (!state.error.empty()) {
                    m_footerNotice = L10n::Get(Str::UpdateNoticeError);
                    m_noticeKind = 3;
                } else {
                    m_footerNotice = L10n::Get(Str::UpdateNoticeCurrent);
                    m_noticeKind = 2;
                }
                needsPaint = true;
            } else if (m_checkStarted != 0 && now - m_checkStarted > 15000) {
                m_items[footer].updateChecking = false;
                m_footerNotice = L10n::Get(Str::UpdateNoticeError);
                m_noticeKind = 3;
                m_noticeUntil = now + 6000;
                needsPaint = true;
            }
        }
    }

    const float smoothing = 1.0f - std::exp(-dt / kHoverTauSeconds);
    for (size_t i = 0; i < m_hoverProgress.size(); ++i) {
        const float target = (static_cast<int>(i) == m_hover) ? 1.0f : 0.0f;
        float next = m_hoverProgress[i] + (target - m_hoverProgress[i]) * smoothing;
        if (std::abs(next - target) < 0.004f) next = target;
        if (std::abs(next - m_hoverProgress[i]) > 0.001f) {
            m_hoverProgress[i] = next;
            needsPaint = true;
        } else {
            m_hoverProgress[i] = next;
        }
    }

    // Футерные иконки анимируются так же, как обычные пункты меню.
    for (int i = 0; i < 2; ++i) {
        const float target = (m_footerHoverButton == i + 1) ? 1.0f : 0.0f;
        float next = m_footerHoverProgress[i] +
                     (target - m_footerHoverProgress[i]) * smoothing;
        if (std::abs(next - target) < 0.004f) next = target;
        if (std::abs(next - m_footerHoverProgress[i]) > 0.001f) {
            m_footerHoverProgress[i] = next;
            needsPaint = true;
        } else {
            m_footerHoverProgress[i] = next;
        }
    }

    // Подменю своего таймера не имеет: его кадры двигает родительское меню.
    if (m_submenu && !m_submenu->IsDone()) m_submenu->Tick();

    SyncSubmenu();
    if (m_done) return;

    // Реагируем только на нажатие, а не на удержание: первое нажатие закрывает
    // подменю, второе — всё меню. WM_KEYDOWN помечает нажатие обработанным.
    const bool escapeDown = (GetAsyncKeyState(VK_ESCAPE) & 0x8000) != 0;
    if (escapeDown && !m_escapeDown) {
        m_escapeDown = true;
        if (m_submenu && !m_submenu->IsDone() && !m_submenu->IsClosing()) {
            CloseSubmenu(true);
        } else {
            Dismiss();
        }
        return;
    }
    m_escapeDown = escapeDown;

    if (Winter::IsActive()) needsPaint = true;
    if (needsPaint) Render();
}

void Win11Menu::Dismiss() {
    if (m_closing || m_done) return;
    if (m_submenu) m_submenu->Close();
    m_closing = true;
    m_close = 0.0f;
    m_closeStart = GetTickCount64();
}

void Win11Menu::Choose(int index) {
    if (index < 0 || index >= static_cast<int>(m_items.size())) return;
    const auto& item = m_items[index];
    if (item.kind != ContextMenuItem::Kind::Action || !item.enabled) return;
    if (!item.submenu.empty()) {
        OpenSubmenu(index);
        return;
    }
    m_result = item.id;
    Dismiss();
}

void Win11Menu::MoveSelection(int delta) {
    m_hoverFromMouse = false;
    std::vector<int> actions;
    for (size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i].kind == ContextMenuItem::Kind::Action && m_items[i].enabled) {
            actions.push_back(static_cast<int>(i));
        }
    }
    if (actions.empty()) return;

    int pos = -1;
    for (size_t i = 0; i < actions.size(); ++i) {
        if (actions[i] == m_hover) { pos = static_cast<int>(i); break; }
    }
    if (pos < 0) pos = (delta > 0) ? 0 : static_cast<int>(actions.size()) - 1;
    else pos = (pos + delta + static_cast<int>(actions.size())) % static_cast<int>(actions.size());

    m_hover = actions[pos];
}

int Win11Menu::HitTest(POINT clientPt) const {
    if (m_scale <= 0.0f) return -1;
    const float x = static_cast<float>(clientPt.x) / m_scale - kShadowPad;
    const float y = static_cast<float>(clientPt.y) / m_scale - kShadowPad;
    if (x < 0.0f || y < 0.0f || x >= m_contentW || y >= m_contentH) return -1;

    for (size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i].kind != ContextMenuItem::Kind::Action) continue;
        const float top = m_itemTop[i];
        if (y >= top && y < top + m_itemH[i]) {
            return m_items[i].enabled ? static_cast<int>(i) : -2;
        }
    }

    const int footer = FooterIndex();
    if (footer >= 0) {
        const float top = m_itemTop[footer];
        if (y >= top && y < top + m_itemH[footer]) {
            const auto& item = m_items[footer];
            const float updateLeft =
                m_contentW - kBodyPadX - kFooterRightPad - kFooterIconSize;
            const float checkLeft =
                updateLeft - kFooterIconGap - kFooterIconSize;
            if (x >= updateLeft && x < updateLeft + kFooterIconSize) {
                return item.updateAvailable ? kHitFooterUpdate : -2;
            }
            if (x >= checkLeft && x < checkLeft + kFooterIconSize) {
                return item.updateChecking ? -2 : kHitFooterCheck;
            }
        }
    }
    return -2;  // внутри панели, но не интерактивный пункт
}

int Win11Menu::TitleIndexAt(POINT clientPt) const {
    if (m_scale <= 0.0f) return -1;
    const float x = static_cast<float>(clientPt.x) / m_scale - kShadowPad;
    const float y = static_cast<float>(clientPt.y) / m_scale - kShadowPad;
    if (x < 0.0f || y < 0.0f || x >= m_contentW || y >= m_contentH) return -1;

    for (size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i].kind != ContextMenuItem::Kind::Title) continue;
        if (y >= m_itemTop[i] && y < m_itemTop[i] + m_itemH[i]) return static_cast<int>(i);
    }
    return -1;
}

bool Win11Menu::HasSubmenu(int index) const {
    return index >= 0 && index < static_cast<int>(m_items.size()) && !m_items[index].submenu.empty();
}

bool Win11Menu::NeedsTrailingMark(const ContextMenuItem& item) {
    return item.kind == ContextMenuItem::Kind::Action && (item.checked || !item.submenu.empty());
}

void Win11Menu::OpenSubmenu(int index) {
    if (m_submenuStyle || m_closing || m_done) return;
    if (!HasSubmenu(index)) return;
    if (m_submenu) {
        // Прежнее подменю сначала должно дозакрыться: два окна разом — визуальный шум.
        if (m_submenuOwner != index) m_submenu->Close();
        return;
    }

    const int shadow = static_cast<int>(std::lround(kShadowPad * m_scale));
    const int bodyLeft = m_winX + shadow;
    const int bodyTop = m_winY + shadow;
    const int rowTop = bodyTop + static_cast<int>(std::lround(m_itemTop[index] * m_scale));
    const int rowBottom = rowTop + static_cast<int>(std::lround(m_itemH[index] * m_scale));
    RECT row{ bodyLeft, rowTop,
              bodyLeft + static_cast<int>(std::lround(m_contentW * m_scale)), rowBottom };

    auto submenu = std::make_unique<Win11Menu>(m_hInst, m_owner, m_dark, row,
                                               m_items[index].submenu, true);
    submenu->SetMatte(m_matte);
    if (!submenu->Init()) {
        submenu->Cleanup();
        return;
    }
    m_submenu = std::move(submenu);
    m_submenuOwner = index;
    m_submenuHoverItem = index;
}

void Win11Menu::CloseSubmenu(bool fromKeyboard) {
    if (m_submenu) m_submenu->Close();
    m_submenuHoverItem = -1;
    // После закрытия клавишей подменю не должно раскрываться само, пока курсор
    // не сдвинется: иначе Esc и стрелка «влево» закрывали бы его бесконечно.
    m_hoverFromMouse = false;
    if (fromKeyboard) {
        m_ignoreReopen = true;
        GetCursorPos(&m_reopenGuardPt);
    }
}

void Win11Menu::SyncSubmenu() {
    if (m_submenu) {
        // Выбор в подменю закрывает всё меню, как в Windows 11.
        if (m_submenu->Result() != 0) {
            m_result = m_submenu->Result();
            Dismiss();
            return;
        }
        if (m_submenu->IsDone()) {
            m_submenu.reset();
            m_submenuOwner = -1;
            m_submenuHoverItem = -1;
        }
    }

    if (m_submenu || m_closing || m_done || m_submenuStyle || !m_hoverFromMouse) return;
    if (HasSubmenu(m_hover)) {
        const ULONGLONG now = GetTickCount64();
        if (m_submenuHoverItem != m_hover) {
            m_submenuHoverItem = m_hover;
            m_submenuHoverStart = now;
        } else if (now - m_submenuHoverStart >= kSubmenuOpenDelayMs) {
            OpenSubmenu(m_hover);
        }
    } else {
        m_submenuHoverItem = -1;
    }
}

bool Win11Menu::ContainsScreenPoint(POINT screenPt) const noexcept {
    if (!m_hwnd) return false;
    RECT rc{};
    if (!GetWindowRect(m_hwnd, &rc)) return false;
    return PtInRect(&rc, screenPt) != FALSE;
}

void Win11Menu::ExternalMouseMove(POINT screenPt) {
    if (!m_hwnd) return;
    POINT pt = screenPt;
    if (!ScreenToClient(m_hwnd, &pt)) return;
    const int hit = HitTest(pt);
    m_hover = (hit >= 0) ? hit : -1;
}

bool Win11Menu::ExternalClick(POINT screenPt) {
    if (!m_hwnd) return false;
    POINT pt = screenPt;
    if (!ScreenToClient(m_hwnd, &pt)) return false;
    const int hit = HitTest(pt);
    if (hit >= 0) {
        Choose(hit);
        return true;
    }
    // Клик по «телу» подменю вне пункта: гасим его, но родителю не отдаём.
    return hit == -2;
}

void Win11Menu::ExternalKey(WPARAM vk) {
    if (!m_hwnd || m_closing || m_done) return;
    switch (vk) {
    case VK_UP: MoveSelection(-1); break;
    case VK_DOWN: MoveSelection(1); break;
    case VK_RETURN:
    case VK_SPACE:
        if (m_hover >= 0) Choose(m_hover);
        break;
    default: break;
    }
}

void Win11Menu::DrawBody() {
    const float left = kShadowPad;
    const float top = kShadowPad;
    const float right = kShadowPad + m_contentW;
    const float bottom = kShadowPad + m_contentH;

    // Мягкая тень: несколько полупрозрачных скруглённых слоёв со сдвигом вниз.
    for (int i = 4; i >= 1; --i) {
        const float grow = static_cast<float>(i) * 2.2f;
        const D2D1_ROUNDED_RECT shadow = D2D1::RoundedRect(
            D2D1::RectF(left - grow, top - grow + 2.0f, right + grow, bottom + grow + 2.0f),
            kCornerRadius + grow, kCornerRadius + grow);
        m_brush->SetColor(MakeColor(0.0f, 0.0f, 0.0f, 0.045f));
        m_renderTarget->FillRoundedRectangle(shadow, m_brush.Get());
    }

    const D2D1_ROUNDED_RECT body = D2D1::RoundedRect(
        D2D1::RectF(left, top, right, bottom), kCornerRadius, kCornerRadius);
    if (m_backdropBitmap) {
        const D2D1_RECT_F backdropRect = D2D1::RectF(
            0.0f, 0.0f,
            static_cast<float>(m_winW) / m_scale,
            static_cast<float>(m_winH) / m_scale);
        m_renderTarget->DrawBitmap(m_backdropBitmap.Get(), backdropRect, 1.0f,
                                   D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        if (!m_dark) {
            m_brush->SetColor(MakeColor(0.976f, 0.976f, 0.976f, 0.84f));
        } else if (m_matte) {
            m_brush->SetColor(MakeColor(0.173f, 0.173f, 0.173f, 0.84f));
        } else {
            m_brush->SetColor(MakeColor(0.14f, 0.14f, 0.16f, 0.86f));
        }
    } else {
        m_brush->SetColor(m_dark ? MakeColor(0.173f, 0.173f, 0.173f)
                                 : MakeColor(0.976f, 0.976f, 0.976f));
    }
    m_renderTarget->FillRoundedRectangle(body, m_brush.Get());

    m_brush->SetColor(m_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.08f)
                             : MakeColor(0.0f, 0.0f, 0.0f, 0.10f));
    m_renderTarget->DrawRoundedRectangle(body, m_brush.Get(), 1.0f);
}

void Win11Menu::DrawItems() {
    const D2D1_COLOR_F primary = m_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.96f)
                                        : MakeColor(0.05f, 0.05f, 0.05f, 0.96f);
    const D2D1_COLOR_F secondary = m_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.62f)
                                          : MakeColor(0.35f, 0.35f, 0.35f, 0.96f);
    const D2D1_COLOR_F hoverColor = m_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.065f)
                                           : MakeColor(0.0f, 0.0f, 0.0f, 0.05f);

    const float bodyLeft = kShadowPad;
    const float bodyTop = kShadowPad;
    const float bodyRight = bodyLeft + m_contentW;

    for (size_t i = 0; i < m_items.size(); ++i) {
        const auto& item = m_items[i];
        const float top = bodyTop + m_itemTop[i];
        const float height = m_itemH[i];

        if (item.kind == ContextMenuItem::Kind::Footer) {
            DrawFooter(static_cast<int>(i), bodyLeft, bodyTop, bodyRight);
            continue;
        }

        if (item.kind == ContextMenuItem::Kind::Action) {
            const float progress = m_hoverProgress[i];
            if (progress > 0.001f) {
                D2D1_COLOR_F color = hoverColor;
                color.a *= progress;
                m_brush->SetColor(color);
                const D2D1_ROUNDED_RECT highlight = D2D1::RoundedRect(
                    D2D1::RectF(bodyLeft + 3.0f, top + 1.0f, bodyRight - 3.0f, top + height - 1.0f),
                    kRowRadius, kRowRadius);
                m_renderTarget->FillRoundedRectangle(highlight, m_brush.Get());
            }
            if (item.checked) {
                // Галочка справа: слева не оставляем пустую «иконочную» колонку.
                DrawCheckmark(bodyRight - kBodyPadX - 4.5f, top + height * 0.5f);
            } else if (!item.submenu.empty()) {
                // Стрелка раскрывающегося подменю — там же, где была бы галочка.
                DrawChevron(bodyRight - kBodyPadX - 7.5f, top + height * 0.5f);
            }
        }

        D2D1_COLOR_F color = primary;
        if (item.kind == ContextMenuItem::Kind::Info) color = secondary;
        if (item.kind == ContextMenuItem::Kind::Action && !item.enabled) color = secondary;

        DrawItemText(static_cast<int>(i),
                     D2D1::RectF(bodyLeft + kBodyPadX, top, bodyRight - kBodyPadX, top + height), color);
    }
}

void Win11Menu::DrawItemText(int index, const D2D1_RECT_F& rect, const D2D1_COLOR_F& color) {
    if (index < 0 || index >= static_cast<int>(m_layouts.size())) return;
    const auto& layout = m_layouts[index];
    if (!layout) return;

    // Формат уже центрирует строку по вертикали внутри высоты строки меню.
    m_brush->SetColor(color);
    m_renderTarget->DrawTextLayout(D2D1::Point2F(rect.left, rect.top), layout.Get(), m_brush.Get(),
                                   D2D1_DRAW_TEXT_OPTIONS_NONE);
}

void Win11Menu::DrawCheckmark(float right, float centerY) {
    // Галочка в цвете текста — чуть мягче и заметно мельче прежней «акцентной».
    m_brush->SetColor(m_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.86f)
                             : MakeColor(0.22f, 0.22f, 0.22f, 0.94f));

    const D2D1_POINT_2F p1 = D2D1::Point2F(right - 8.2f, centerY + 0.3f);
    const D2D1_POINT_2F p2 = D2D1::Point2F(right - 5.1f, centerY + 3.4f);
    const D2D1_POINT_2F p3 = D2D1::Point2F(right, centerY - 3.4f);
    m_renderTarget->DrawLine(p1, p2, m_brush.Get(), 1.3f, m_roundStroke.Get());
    m_renderTarget->DrawLine(p2, p3, m_brush.Get(), 1.3f, m_roundStroke.Get());
}

void Win11Menu::DrawChevron(float x, float centerY) {
    // Тонкий «уголок» справа — как у раскрывающихся пунктов Windows 11.
    m_brush->SetColor(m_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.62f)
                             : MakeColor(0.35f, 0.35f, 0.35f, 0.96f));
    const D2D1_POINT_2F p1 = D2D1::Point2F(x - 3.0f, centerY - 5.0f);
    const D2D1_POINT_2F p2 = D2D1::Point2F(x + 2.0f, centerY);
    const D2D1_POINT_2F p3 = D2D1::Point2F(x - 3.0f, centerY + 5.0f);
    m_renderTarget->DrawLine(p1, p2, m_brush.Get(), 1.4f);
    m_renderTarget->DrawLine(p2, p3, m_brush.Get(), 1.4f);
}

int Win11Menu::FooterIndex() const {
    for (std::size_t i = 0; i < m_items.size(); ++i) {
        if (m_items[i].kind == ContextMenuItem::Kind::Footer) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

void Win11Menu::CreateFooterTooltips(int footerIndex) {
    if (footerIndex < 0 || footerIndex >= static_cast<int>(m_items.size())) return;

    m_tooltip = CreateWindowExW(
        WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr,
        WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX, 0, 0, 0, 0, m_hwnd, nullptr,
        m_hInst, nullptr);
    if (!m_tooltip) return;

    SetWindowPos(m_tooltip, HWND_TOPMOST, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SendMessageW(m_tooltip, TTM_SETMAXTIPWIDTH, 0, 280);

    const float shadow = kShadowPad * m_scale;
    const float checkLeft =
        (m_contentW - kBodyPadX - kFooterRightPad - kFooterIconSize * 2.0f -
         kFooterIconGap) * m_scale + shadow;
    const float updateLeft =
        checkLeft + (kFooterIconSize + kFooterIconGap) * m_scale;
    const float top =
        (m_itemTop[footerIndex] +
         (m_itemH[footerIndex] - kFooterIconSize) * 0.5f) * m_scale + shadow;
    const int size = static_cast<int>(std::lround(kFooterIconSize * m_scale));

    auto addTool = [&](UINT id, const RECT& rect, const wchar_t* text) {
        TOOLINFOW info{ sizeof(info) };
        info.uFlags = TTF_SUBCLASS;
        info.hwnd = m_hwnd;
        info.uId = id;
        info.rect = rect;
        info.lpszText = const_cast<LPWSTR>(text);
        SendMessageW(m_tooltip, TTM_ADDTOOLW, 0,
                     reinterpret_cast<LPARAM>(&info));
    };

    const RECT checkRect{
        static_cast<LONG>(std::lround(checkLeft)),
        static_cast<LONG>(std::lround(top)),
        static_cast<LONG>(std::lround(checkLeft)) + size,
        static_cast<LONG>(std::lround(top)) + size
    };
    const RECT updateRect{
        static_cast<LONG>(std::lround(updateLeft)),
        static_cast<LONG>(std::lround(top)),
        static_cast<LONG>(std::lround(updateLeft)) + size,
        static_cast<LONG>(std::lround(top)) + size
    };

    addTool(1, checkRect, L10n::Get(Str::CheckUpdates));
    UpdateInstallTooltip();
    addTool(2, updateRect, m_tooltipInstallText.c_str());
}

void Win11Menu::UpdateInstallTooltip() {
    const int footer = FooterIndex();
    if (footer < 0) return;

    const auto& item = m_items[footer];
    if (item.updateAvailable) {
        wchar_t text[128]{};
        swprintf_s(text, L10n::Get(Str::UpdateAvailableTooltip),
                   item.updateVersion.c_str());
        m_tooltipInstallText = text;
    } else {
        m_tooltipInstallText = L10n::Get(Str::UpdateNoUpdatesTooltip);
    }

    if (!m_tooltip) return;
    TOOLINFOW info{ sizeof(info) };
    info.hwnd = m_hwnd;
    info.uId = 2;
    info.lpszText = m_tooltipInstallText.data();
    SendMessageW(m_tooltip, TTM_UPDATETIPTEXTW, 0,
                 reinterpret_cast<LPARAM>(&info));
}

void Win11Menu::DrawFooter(int index, float bodyLeft, float bodyTop,
                           float bodyRight) {
    if (index < 0 || index >= static_cast<int>(m_items.size())) return;
    const auto& item = m_items[index];
    const float top = bodyTop + m_itemTop[index];
    const float height = m_itemH[index];
    const float centerY = top + height * 0.5f;

    const D2D1_COLOR_F primary = m_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.96f)
                                        : MakeColor(0.05f, 0.05f, 0.05f, 0.96f);
    const D2D1_COLOR_F secondary = m_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.52f)
                                          : MakeColor(0.35f, 0.35f, 0.35f, 0.72f);
    const D2D1_COLOR_F hoverColor = m_dark ? MakeColor(1.0f, 1.0f, 1.0f, 0.075f)
                                           : MakeColor(0.0f, 0.0f, 0.0f, 0.055f);

    const float updateLeft =
        bodyRight - kBodyPadX - kFooterRightPad - kFooterIconSize;
    const float checkLeft =
        updateLeft - kFooterIconGap - kFooterIconSize;

    // Без разделителя: версия/уведомление и иконки — одна строка.
    std::wstring text = item.text;
    D2D1_COLOR_F textColor = secondary;
    const ULONGLONG now = GetTickCount64();
    if (!m_footerNotice.empty() && m_noticeUntil != 0 && now < m_noticeUntil) {
        text = m_footerNotice;
        if (m_noticeKind == 1) {
            textColor = m_dark ? MakeColor(0.30f, 0.76f, 1.0f)
                               : MakeColor(0.0f, 0.47f, 0.83f);
        } else if (m_noticeKind == 3) {
            textColor = m_dark ? MakeColor(1.0f, 0.45f, 0.48f)
                               : MakeColor(0.82f, 0.20f, 0.22f);
        }
    } else if (item.updateChecking) {
        text = L10n::Get(Str::UpdateCheckingShort);
    }

    m_brush->SetColor(textColor);
    m_renderTarget->DrawText(
        text.c_str(), static_cast<UINT32>(text.size()), m_formatInfo.Get(),
        D2D1::RectF(bodyLeft + kBodyPadX, top, checkLeft - 6.0f,
                    top + height),
        m_brush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP,
        DWRITE_MEASURING_MODE_NATURAL);

    auto drawButton = [&](float left, int hoverButton, bool enabled,
                          const wchar_t* glyph) {
        const float hover = enabled ? m_footerHoverProgress[hoverButton - 1]
                                    : 0.0f;
        if (hover > 0.001f) {
            D2D1_COLOR_F color = hoverColor;
            color.a *= hover;
            m_brush->SetColor(color);
            m_renderTarget->FillRoundedRectangle(
                D2D1::RoundedRect(
                    D2D1::RectF(left, centerY - kFooterIconSize * 0.5f,
                                left + kFooterIconSize,
                                centerY + kFooterIconSize * 0.5f),
                    kRowRadius, kRowRadius),
                m_brush.Get());
        }
        m_brush->SetColor(enabled ? primary : secondary);
        m_renderTarget->DrawText(
            glyph, 1, m_formatIcon.Get(),
            D2D1::RectF(left, centerY - kFooterIconSize * 0.5f,
                        left + kFooterIconSize,
                        centerY + kFooterIconSize * 0.5f),
            m_brush.Get(), D2D1_DRAW_TEXT_OPTIONS_NONE,
            DWRITE_MEASURING_MODE_NATURAL);
    };

    drawButton(checkLeft, 1, !item.updateChecking,
               item.updateChecking ? L"\u2026" : L"\u21BB");
    drawButton(updateLeft, 2, item.updateAvailable, L"\u2191");

    if (item.updateAvailable) {
        const D2D1_POINT_2F dot{
            updateLeft + kFooterIconSize - 3.0f,
            centerY - kFooterIconSize * 0.5f + 3.0f
        };
        const D2D1_COLOR_F bodyColor = m_dark ? MakeColor(0.173f, 0.173f, 0.173f)
                                              : MakeColor(0.976f, 0.976f, 0.976f);
        m_brush->SetColor(bodyColor);
        m_renderTarget->FillEllipse(D2D1::Ellipse(dot, 4.0f, 4.0f),
                                    m_brush.Get());
        m_brush->SetColor(m_dark ? MakeColor(0.30f, 0.76f, 1.0f)
                                 : MakeColor(0.0f, 0.47f, 0.83f));
        m_renderTarget->FillEllipse(D2D1::Ellipse(dot, 2.6f, 2.6f),
                                    m_brush.Get());
    }
}

LRESULT CALLBACK Win11Menu::StaticWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    Win11Menu* self = nullptr;
    if (msg == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<Win11Menu*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<Win11Menu*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (!self) return DefWindowProcW(hwnd, msg, wParam, lParam);
    try {
        return SafeHandle(self, hwnd, msg, wParam, lParam);
    } catch (...) {
        return 0;
    }
}

LRESULT Win11Menu::SafeHandle(Win11Menu* self, HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    __try {
        return self->HandleMessage(hwnd, msg, wParam, lParam);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

LRESULT Win11Menu::HandleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT: {
        PAINTSTRUCT ps;
        BeginPaint(hwnd, &ps);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_MOUSEMOVE: {
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        POINT screen = pt;
        ClientToScreen(hwnd, &screen);
        // Система присылает WM_MOUSEMOVE и без движения курсора (например, когда
        // подменю закрылось и окно под курсором сменилось). После закрытия подменю
        // клавишей такие события игнорируем, иначе подменю тут же раскроется снова.
        if (m_ignoreReopen) {
            if (screen.x == m_reopenGuardPt.x && screen.y == m_reopenGuardPt.y) return 0;
            m_ignoreReopen = false;
        }
        // Подменю своего захвата не имеет: пока курсор над ним, ввод идёт в него.
        if (m_submenu && !m_submenu->IsDone() && !m_submenu->IsClosing() &&
            m_submenu->ContainsScreenPoint(screen)) {
            m_submenu->ExternalMouseMove(screen);
            return 0;
        }
        m_hoverFromMouse = true;
        const int hit = HitTest(pt);
        const int footerHover = (hit == kHitFooterCheck) ? 1
                             : (hit == kHitFooterUpdate) ? 2 : 0;
        if (footerHover != m_footerHoverButton) {
            m_footerHoverButton = footerHover;
            m_footerHoverDirty = true;
        }
        const int hover = (hit >= 0) ? hit : -1;
        if (hover != m_hover) {
            // Ушли с пункта, раскрывшего подменю, — подменю закрывается.
            if (m_submenu && m_submenuOwner >= 0 && hover != m_submenuOwner) {
                CloseSubmenu();
                m_hoverFromMouse = true;  // закрыли мышью, а не клавишей
            }
            m_hover = hover;
        }
        return 0;
    }

    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP: {
        POINT pt{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
        POINT screen = pt;
        ClientToScreen(hwnd, &screen);
        if (m_submenu && !m_submenu->IsDone() && !m_submenu->IsClosing() &&
            m_submenu->ContainsScreenPoint(screen)) {
            if (msg == WM_LBUTTONUP) m_submenu->ExternalClick(screen);
            return 0;
        }
        const int hit = HitTest(pt);
        if (msg == WM_LBUTTONUP) {
            const int footer = FooterIndex();
            if (hit == kHitFooterCheck && footer >= 0) {
                auto& item = m_items[footer];
                if (item.updateChecking) return 0;
                if (item.onCheck) {
                    item.updateChecking = true;
                    m_footerNotice.clear();
                    m_noticeUntil = 0;
                    m_noticeKind = 0;
                    m_checkStarted = GetTickCount64();
                    m_checkLastPoll = 0;
                    m_checkLastSeen = UpdateState::Read().checkedAtUnixMs;
                    item.onCheck();
                    m_footerHoverDirty = true;
                    return 0;
                }
                m_result = item.checkId;
                Dismiss();
                return 0;
            }
            if (hit == kHitFooterUpdate && footer >= 0) {
                m_result = m_items[footer].installId;
                Dismiss();
                return 0;
            }
            if (hit >= 0) {
                Choose(hit);
            } else if (hit == -1) {
                Dismiss();
            } else if (!m_submenuStyle) {
                // Скрытая команда поддержки: пять кликов по названию устройства
                // собирают единый отчёт (версия, HID-дамп, журнал). Пункт-заголовок
                // не выбирается обычным кликом, поэтому счётчик живёт только здесь.
                // Счётчик сбрасывается, если клики идут не подряд: случайные
                // правые клики за месяц не должны собирать отчёт.
                const int titleIndex = TitleIndexAt(pt);
                if (titleIndex >= 0) {
                    const ULONGLONG now = GetTickCount64();
                    if (now - m_titleLastClick > 1500) m_titleClicks = 0;
                    m_titleLastClick = now;
                    if (++m_titleClicks >= kReportClickCount) {
                        m_result = m_items[titleIndex].id;
                        Dismiss();
                    }
                }
            }
        }
        return 0;
    }

    case WM_RBUTTONUP:
    case WM_MBUTTONUP:
        Dismiss();
        return 0;

    case WM_KEYDOWN:
        if (wParam == VK_ESCAPE) m_escapeDown = true;  // чтобы Tick не закрыл меню повторно
        // Пока открыто подменю, стрелки и Enter работают в нём.
        if (m_submenu && !m_submenu->IsDone() && !m_submenu->IsClosing()) {
            switch (wParam) {
            case VK_ESCAPE:
            case VK_LEFT:
                CloseSubmenu(true);
                return 0;
            case VK_UP:
                m_submenu->ExternalKey(VK_UP);
                return 0;
            case VK_DOWN:
                m_submenu->ExternalKey(VK_DOWN);
                return 0;
            case VK_RETURN:
            case VK_SPACE:
                m_submenu->ExternalKey(VK_RETURN);
                return 0;
            default:
                break;
            }
        }
        switch (wParam) {
        case VK_ESCAPE:
            Dismiss();
            break;
        case VK_UP:
            MoveSelection(-1);
            break;
        case VK_DOWN:
            MoveSelection(1);
            break;
        case VK_RIGHT:
            if (HasSubmenu(m_hover)) OpenSubmenu(m_hover);
            break;
        case VK_RETURN:
        case VK_SPACE:
            if (m_hover >= 0) {
                if (HasSubmenu(m_hover)) {
                    OpenSubmenu(m_hover);
                    if (m_submenu) m_submenu->ExternalKey(VK_DOWN);  // сразу выбираем первый пункт
                } else {
                    Choose(m_hover);
                }
            }
            break;
        default:
            break;
        }
        return 0;

    case WM_ACTIVATE:
        if (LOWORD(wParam) == WA_INACTIVE && m_showDone && !m_closing &&
            (GetTickCount64() - m_showStart) > 250) {
            Dismiss();
        }
        return 0;

    case WM_MOUSEACTIVATE:
        return MA_ACTIVATE;

    case WM_CAPTURECHANGED:
        if (!m_closing && !m_done) Dismiss();
        return 0;

    case WM_TIMER:
        if (wParam == kTimerFrame) Tick();
        return 0;

    case WM_CLOSE:
        // Закрываем меню через обычную анимацию, чтобы Run() завершился
        // штатно даже при системном Alt+F4/Close.
        Dismiss();
        return 0;

    case WM_DESTROY:
        m_hwnd = nullptr;
        return 0;

    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

UINT ShowWin11Menu(HINSTANCE hInst, HWND owner, bool darkTheme, const RECT& anchorRect,
                   const std::vector<ContextMenuItem>& items, bool matteTheme) {
    if (items.empty()) return 0;
    Win11Menu menu(hInst, owner, darkTheme, anchorRect, items);
    menu.SetMatte(matteTheme);
    return menu.Run();
}
