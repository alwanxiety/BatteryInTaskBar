#pragma once
#include <windows.h>

// Зимний сезонный слой включается локальной датой: 1 декабря — конец февраля.
namespace Winter {
inline bool IsMonth(int month) noexcept {
    return month == 12 || month == 1 || month == 2;
}

inline bool IsActive() noexcept {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    return IsMonth(time.wMonth);
}
}  // namespace Winter
