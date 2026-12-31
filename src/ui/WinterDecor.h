#pragma once
#include <d2d1.h>
#include <algorithm>
#include <cmath>

// Лёгкие зимние детали: статичная снежная шапка и маленькие снежинки в меню.
// Оба эффекта рисуются существующими D2D-кистями и не создают фоновых таймеров.
namespace WinterDecor {

inline void DrawSnowCap(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                        float left, float right, float top, float scale, bool dark) {
    if (!target || !brush || right <= left) return;
    const float margin = 5.0f * scale;
    const float start = left + margin;
    const float end = right - margin;
    if (end <= start) return;

    constexpr int count = 7;
    const float segment = (end - start) / static_cast<float>(count);
    const float baseY = top + 1.65f * scale;

    // Лёгкая голубоватая подложка отделяет снег от светлой темы.
    brush->SetColor(dark ? D2D1::ColorF(0.55f, 0.75f, 0.95f, 0.26f)
                         : D2D1::ColorF(0.35f, 0.52f, 0.70f, 0.26f));
    for (int i = 0; i < count; ++i) {
        const float cx = start + segment * static_cast<float>(i) + segment * 0.5f;
        const float wobble = 0.74f + 0.26f * std::sin(static_cast<float>(i) * 1.7f + 0.6f);
        const float rx = segment * 0.68f;
        const float ry = (1.00f + 0.80f * wobble) * scale;
        const float y = baseY + 0.40f * scale +
                        0.30f * std::sin(static_cast<float>(i) * 2.1f + 0.4f) * scale;
        target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, y), rx, ry), brush);
    }

    brush->SetColor(D2D1::ColorF(1.0f, 1.0f, 1.0f, 0.97f));
    for (int i = 0; i < count; ++i) {
        const float cx = start + segment * static_cast<float>(i) + segment * 0.5f;
        const float wobble = 0.74f + 0.26f * std::sin(static_cast<float>(i) * 1.7f + 0.6f);
        const float rx = segment * 0.68f;
        const float ry = (0.80f + 0.75f * wobble) * scale;
        const float y = baseY + 0.45f * std::sin(static_cast<float>(i) * 2.1f + 0.4f) * scale;
        target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, y), rx, ry), brush);
    }
}

inline void DrawSnowflake(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                          float x, float y, float radius) {
    if (!target || !brush || radius <= 0.1f) return;
    constexpr float kPi = 3.1415926535f;
    const float width = radius > 2.4f ? radius * 0.22f : 0.55f;
    for (int arm = 0; arm < 6; ++arm) {
        const float angle = kPi / 3.0f * static_cast<float>(arm);
        const float ux = std::cos(angle);
        const float uy = std::sin(angle);
        target->DrawLine(D2D1::Point2F(x, y),
                         D2D1::Point2F(x + ux * radius, y + uy * radius), brush, width);
        if (radius > 1.25f) {
            const float bx = x + ux * radius * 0.62f;
            const float by = y + uy * radius * 0.62f;
            const float branch = radius * 0.30f;
            for (int side = -1; side <= 1; side += 2) {
                const float ba = angle + static_cast<float>(side) * (kPi / 3.0f);
                target->DrawLine(D2D1::Point2F(bx, by),
                                 D2D1::Point2F(bx + std::cos(ba) * branch,
                                               by + std::sin(ba) * branch),
                                 brush, width * 0.82f);
            }
        }
    }
    target->FillEllipse(D2D1::Ellipse(D2D1::Point2F(x, y), radius * 0.18f, radius * 0.18f), brush);
}

inline void DrawSnowfall(ID2D1RenderTarget* target, ID2D1SolidColorBrush* brush,
                         const D2D1_RECT_F& body, float scale, float timeSeconds, bool dark) {
    if (!target || !brush || body.right <= body.left || body.bottom <= body.top) return;
    const float inset = 8.0f * scale;
    const float left = body.left + inset;
    const float right = body.right - inset;
    const float top = body.top + inset;
    const float bottom = body.bottom - inset;
    if (right <= left || bottom <= top) return;

    constexpr int flakes = 24;
    for (int i = 0; i < flakes; ++i) {
        const float seed = static_cast<float>(i + 1);
        const float speed = 0.055f + 0.045f * (0.5f + 0.5f * std::sin(seed * 12.9898f));
        float phase = timeSeconds * speed + seed * 0.6180339887f;
        phase -= std::floor(phase);

        const float x0 = 0.5f + 0.5f * std::sin(seed * 78.233f);
        const float sway = (3.0f + 2.0f * std::sin(seed * 3.7f)) * scale;
        const float x = std::clamp(
            left + (right - left) * x0 +
                sway * std::sin(timeSeconds * (0.8f + 0.04f * static_cast<float>(i)) + seed),
            left, right);
        const float y = top + (bottom - top) * phase;
        const float fade = std::clamp(std::sin(3.14159265f * phase) * 1.25f, 0.0f, 1.0f);
        const float alpha = (0.45f + 0.45f * (0.5f + 0.5f * std::sin(seed * 5.1f))) * fade;
        if (alpha <= 0.01f) continue;

        const float radius = (1.05f + 0.75f * (0.5f + 0.5f * std::sin(seed * 9.3f))) * scale;
        brush->SetColor(dark ? D2D1::ColorF(1.0f, 1.0f, 1.0f, alpha)
                             : D2D1::ColorF(0.42f, 0.62f, 0.82f, alpha));
        DrawSnowflake(target, brush, x, y, radius);
    }
}

}  // namespace WinterDecor
