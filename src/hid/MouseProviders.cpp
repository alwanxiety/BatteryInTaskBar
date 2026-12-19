#include "hid/MouseProviders.h"
#include "core/Diagnostics.h"
#include "hid/BekenStatusProtocol.h"
#include "hid/LogitechProtocol.h"
#include "hid/RedSquareProtocol.h"
#include <windows.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <setupapi.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <string>
#include <utility>
#include <vector>

// Исправление конфликта макросов min/max из windows.h
#undef min
#undef max

namespace {
thread_local bool (*g_shouldAbortPoll)() noexcept = nullptr;

std::uint64_t NowUnixMs() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count());
}

std::wstring ToLowerCopy(std::wstring text) {
    if (!text.empty()) CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
    return text;
}

bool ContainsNoCase(const std::wstring& haystack, const wchar_t* needle) {
    if (!needle || !*needle) return true;
    return ToLowerCopy(haystack).find(ToLowerCopy(needle)) != std::wstring::npos;
}

// Bluetooth-узел с «батарейкой» может оказаться наушниками, а не мышью.
bool LooksLikeAudioDevice(const std::wstring& name) {
    static constexpr const wchar_t* kAudioHints[] = {
        L"headphone", L"headset", L"audio", L"buds", L"speaker", L"sound",
        L"наушник", L"гарнитур", L"колонк", L"динамик"
    };
    for (const wchar_t* hint : kAudioHints) {
        if (ContainsNoCase(name, hint)) return true;
    }
    return false;
}

// Устройства, которые тоже умеют отдавать заряд, но мышью не являются.
// Иначе заряд наушников/телефона/клавиатуры мог бы попасть в плитку мыши.
bool LooksLikeNonMouse(const std::wstring& name) {
    static constexpr const wchar_t* kOtherHints[] = {
        L"keyboard", L"клавиатур", L"iphone", L"ipad", L"phone", L"телефон",
        L"tablet", L"планшет", L"smartwatch", L"watch", L"часы",
        L"airpods", L"beats", L"headphone", L"headset", L"buds", L"наушник",
        L"gamepad", L"joystick", L"controller", L"геймпад", L"джойстик",
        L"presenter", L"stylus", L"презентер", L"стилус"
    };
    for (const wchar_t* hint : kOtherHints) {
        if (ContainsNoCase(name, hint)) return true;
    }
    return false;
}

int MouseNameScore(const std::wstring& name) {
    if (ContainsNoCase(name, L"mouse") || ContainsNoCase(name, L"мышь") ||
        ContainsNoCase(name, L"мыш")) {
        return 3;
    }
    for (const wchar_t* model : { L"mx master", L"mx anywhere", L"superlight",
                                  L"deathadder", L"basilisk", L"magic mouse" }) {
        if (ContainsNoCase(name, model)) return 2;
    }
    // Имя модели не обязано содержать слово mouse (Razer Naga, G502, Model O).
    // Не-мышиные типы отсеиваются вызывающим кодом до scoring.
    return 1;
}

constexpr DEVPROPKEY kPkeyBatteryLevel = {
    { 0x104ea319, 0x6ee2, 0x4701, { 0xbd, 0x47, 0x8d, 0xdb, 0xf4, 0x25, 0xbb, 0xe5 } }, 2
};
constexpr GUID kGuidHidClass = {
    0x745A17A0, 0x74D3, 0x11D0, { 0xB6, 0xFE, 0x00, 0xA0, 0xC9, 0x0F, 0x57, 0xDA }
};
constexpr GUID kGuidMouseClass = {
    0x4D36E96F, 0xE325, 0x11CE, { 0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18 }
};

// --- Battery Strength (Generic Device Controls 0x06 / 0x20) ---
constexpr USHORT kUsagePageBattery = 0x06;
constexpr USHORT kUsageBatteryStrength = 0x20;

bool FindBatteryCap(PHIDP_PREPARSED_DATA preparsed, HIDP_REPORT_TYPE type, HIDP_VALUE_CAPS& outCap) {
    USHORT count = 0;
    // Первый вызов с пустым буфером сообщает требуемое количество элементов.
    HidP_GetValueCaps(type, nullptr, &count, preparsed);
    if (count == 0) return false;

    std::vector<HIDP_VALUE_CAPS> caps(count);
    if (HidP_GetValueCaps(type, caps.data(), &count, preparsed) != HIDP_STATUS_SUCCESS) return false;
    for (USHORT i = 0; i < count; ++i) {
        // Поле идёт либо диапазоном, либо одиночным usage (Battery Strength — одиночный).
        if (!caps[i].IsRange && caps[i].UsagePage == kUsagePageBattery &&
            caps[i].NotRange.Usage == kUsageBatteryStrength) {
            outCap = caps[i];
            return true;
        }
    }
    return false;
}

bool ReadFeatureReport(HANDLE dev, const HIDP_CAPS& caps, UCHAR reportId,
                       std::vector<uint8_t>& report) {
    if (caps.FeatureReportByteLength == 0) return false;
    report.assign(caps.FeatureReportByteLength, 0);
    report[0] = reportId;
    return HidD_GetFeature(dev, report.data(), static_cast<ULONG>(report.size())) != FALSE;
}

bool ExtractBatteryPercent(PHIDP_PREPARSED_DATA preparsed, HIDP_REPORT_TYPE type,
                           const HIDP_VALUE_CAPS& cap, const std::vector<uint8_t>& report,
                           int& percent) {
    ULONG value = 0;
    if (HidP_GetUsageValue(type, cap.UsagePage, cap.LinkCollection, cap.NotRange.Usage, &value,
                           preparsed,
                           reinterpret_cast<PCHAR>(const_cast<uint8_t*>(report.data())),
                           static_cast<ULONG>(report.size())) != HIDP_STATUS_SUCCESS) {
        return false;
    }

    // По спецификации диапазон 0..100, но некоторые устройства объявляют свой.
    const LONG lo = cap.LogicalMin;
    const LONG hi = cap.LogicalMax;
    int result = static_cast<int>(value);
    if (hi > lo && (lo != 0 || hi != 100)) {
        result = static_cast<int>(std::lround((static_cast<double>(value) - lo) * 100.0 / (hi - lo)));
    }
    if (result < 0 || result > 100) return false;
    percent = result;
    return true;
}

/// Дождаться overlapped-запроса с таймаутом. По таймауту запрос отменяется, но
/// вызывающий обязан знать, что структура OVERLAPPED и буфер свободны только
/// после фактического завершения: ядро пишет результат именно туда.
bool WaitForIo(HANDLE dev, OVERLAPPED& ov, DWORD timeoutMs, DWORD& transferred) noexcept {
    if (WaitForSingleObject(ov.hEvent, timeoutMs) == WAIT_OBJECT_0) {
        return GetOverlappedResult(dev, &ov, &transferred, FALSE) != FALSE;
    }
    // CancelIoEx завершает IRP, после чего GetOverlappedResult с ожиданием
    // гарантирует, что ядро больше не тронет наш OVERLAPPED.
    CancelIoEx(dev, &ov);
    DWORD ignored = 0;
    GetOverlappedResult(dev, &ov, &ignored, TRUE);
    return false;
}

void ResetOverlapped(OVERLAPPED& ov) noexcept {
    ov.Internal = 0;
    ov.InternalHigh = 0;
    ov.Offset = 0;
    ov.OffsetHigh = 0;
    if (ov.hEvent) ResetEvent(ov.hEvent);
}

/// Прочитать следующий входной отчёт из потока с таймаутом. Нужен устройствам,
/// которые присылают заряд сами (Beken/Inphic): HidD_GetInputReport отдаёт
/// только последний отчёт и не ждёт следующего.
bool ReadInputFrame(HANDLE dev, const HIDP_CAPS& caps, std::vector<uint8_t>& report,
                    DWORD timeoutMs) {
    if (caps.InputReportByteLength == 0) return false;

    std::vector<uint8_t> buffer(caps.InputReportByteLength, 0);
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!ov.hEvent) return false;

    DWORD read = 0;
    bool ok = false;
    if (ReadFile(dev, buffer.data(), static_cast<DWORD>(buffer.size()), &read, &ov)) {
        ok = read > 0;
    } else if (GetLastError() == ERROR_IO_PENDING) {
        ok = WaitForIo(dev, ov, timeoutMs, read) && read > 0;
    }
    // После WaitForIo отмена уже дождалась завершения, поэтому и OVERLAPPED,
    // и буфер можно освобождать.
    CloseHandle(ov.hEvent);
    if (ok) {
        buffer.resize(std::min<DWORD>(read, static_cast<DWORD>(buffer.size())));
        report = std::move(buffer);
    }
    return ok;
}

bool ReportIdMatches(UCHAR reportId, const std::vector<uint8_t>& report) {
    // Для отчётов без report ID первый байт — уже данные. Для нумерованных
    // проверяем ID, иначе можно разобрать отчёт движения как заряд.
    return reportId == 0 || (!report.empty() && report[0] == reportId);
}

bool ReadInputReport(HANDLE dev, const HIDP_CAPS& caps, UCHAR reportId,
                     std::vector<uint8_t>& report) {
    if (caps.InputReportByteLength == 0) return false;

    report.assign(caps.InputReportByteLength, 0);
    report[0] = reportId;
    // Часть устройств отдаёт последний входной отчёт напрямую.
    if (HidD_GetInputReport(dev, report.data(), static_cast<ULONG>(report.size()))) {
        return ReportIdMatches(reportId, report);
    }

    // Остальные — только потоком; ждём недолго, опрос не должен залипать.
    std::vector<uint8_t> frame;
    if (!ReadInputFrame(dev, caps, frame, 150)) return false;
    if (!ReportIdMatches(reportId, frame)) return false;
    report = std::move(frame);
    return true;
}

}  // namespace

void PollAbort::SetCheck(bool (*shouldAbort)() noexcept) noexcept {
    g_shouldAbortPoll = shouldAbort;
}

bool PollAbort::Requested() noexcept {
    return g_shouldAbortPoll && g_shouldAbortPoll();
}

bool LooksLikeReceiverName(const std::wstring& name) {
    if (name.empty()) return false;
    const std::wstring lower = ToLowerCopy(name);
    static constexpr const wchar_t* kHints[] = {
        L"receiver", L"приемник", L"приёмник", L"dongle", L"донгл"
    };
    for (const wchar_t* hint : kHints) {
        if (lower.find(hint) != std::wstring::npos) return true;
    }
    return false;
}

// --- LogitechProvider ---
bool LogitechProvider::Match(uint16_t vid, uint16_t) const noexcept { return vid == 0x046D; }
bool LogitechProvider::Query(HANDLE hDev, const HIDP_CAPS& caps, DeviceTelemetry& outData) {
    if (caps.UsagePage < 0xFF00 || caps.InputReportByteLength < 20 || caps.OutputReportByteLength < 20 || caps.InputReportByteLength > 256 || caps.OutputReportByteLength > 256) return false;
    ReportSizes sizes{ caps.InputReportByteLength, caps.OutputReportByteLength };
    // Сначала индексы, которые уже отвечали: у спящей мыши это единственная
    // попытка вместо полного перебора шести индексов и 0xFF. Порядок — по
    // возрастанию, как раньше: мышь (1..6) важнее служебного 0xFF, иначе
    // плитка могла показать имя ресивера вместо модели мыши.
    std::vector<uint8_t> cachedIndices;
    cachedIndices.reserve(m_cache.size());
    for (const BatteryCache& cached : m_cache) {
        if (cached.interfaceId != outData.sourceId || !cached.battery) continue;
        cachedIndices.push_back(cached.deviceIndex);
    }
    std::sort(cachedIndices.begin(), cachedIndices.end());
    for (const uint8_t index : cachedIndices) {
        if (QueryCachedOrDiscover(hDev, sizes, index, outData)) return true;
        if (PollAbort::Requested()) return false;
    }
    const auto alreadyTried = [&cachedIndices](uint8_t index) {
        return std::binary_search(cachedIndices.begin(), cachedIndices.end(), index);
    };
    for (uint8_t d = 1; d <= 6; ++d) {
        if (PollAbort::Requested()) return false;
        if (!alreadyTried(d) && QueryCachedOrDiscover(hDev, sizes, d, outData)) return true;
    }
    if (PollAbort::Requested()) return false;
    return !alreadyTried(0xFF) && QueryCachedOrDiscover(hDev, sizes, 0xFF, outData);
}

LogitechProvider::BatteryCache& LogitechProvider::FindCache(const std::wstring& interfaceId,
                                                           uint8_t devIdx) {
    for (auto& entry : m_cache) {
        if (entry.interfaceId == interfaceId && entry.deviceIndex == devIdx) return entry;
    }
    auto oldest = std::min_element(m_cache.begin(), m_cache.end(),
                                   [](const BatteryCache& a, const BatteryCache& b) {
                                       return a.lastUsedTick < b.lastUsedTick;
                                   });
    *oldest = BatteryCache{};
    oldest->interfaceId = interfaceId;
    oldest->deviceIndex = devIdx;
    return *oldest;
}

int LogitechProvider::VoltageToPercent(int voltageMv) noexcept {
    static constexpr std::array<int, 100> table = { 4186,4156,4143,4133,4122,4113,4103,4094,4086,4075,4067,4059,4051,4043,4035,4027,4019,4011,4003,3997,3989,3983,3976,3969,3961,3955,3949,3942,3935,3929,3922,3916,3909,3902,3896,3890,3883,3877,3870,3865,3859,3853,3848,3842,3837,3833,3828,3824,3819,3815,3811,3808,3804,3800,3797,3793,3790,3787,3784,3781,3778,3775,3772,3769,3766,3763,3760,3757,3754,3751,3748,3745,3742,3739,3736,3733,3730,3727,3724,3721,3718,3715,3712,3709,3706,3703,3700,3697,3694,3691,3688,3685,3682,3679,3676,3673,3670,3667,3664,3661 };
    if (voltageMv >= table[0]) return 100; if (voltageMv < table.back()) return 0;
    for (size_t i = 0; i + 1 < table.size(); ++i) {
        if (voltageMv <= table[i] && voltageMv >= table[i + 1]) {
            double span = static_cast<double>(table[i] - table[i + 1]);
            double t = span > 0.0 ? static_cast<double>(table[i] - voltageMv) / span : 0.0;
            return std::clamp(static_cast<int>(std::lround(100.0 - static_cast<double>(i) - t)), 0, 100);
        }
    }
    return 0;
}

bool LogitechProvider::QueryCachedOrDiscover(HANDLE hDev, const ReportSizes& sizes, uint8_t devIdx, DeviceTelemetry& outData) {
    using LogitechProtocol::BatteryFeature;
    BatteryCache* cache = &FindCache(outData.sourceId, devIdx);
    const auto now = GetTickCount64();
    cache->lastUsedTick = now;
    const auto sourceId = outData.sourceId + L"|hidpp:" + std::to_wstring(devIdx);
    if (!cache->battery) {
        if (now < cache->retryDiscoveryTick || PollAbort::Requested()) return false;
        const auto previous = AppState::Instance().GetTelemetry();
        if (previous.sourceId == sourceId && previous.batteryLevel >= 0 && previous.voltageMv <= 0) {
            cache->percentageRequired = true;
        }
        cache->battery = LogitechProtocol::DiscoverBattery([&](BatteryFeature feature) {
            return GetFeatureIndex(hDev, sizes, devIdx, static_cast<uint16_t>(feature));
        }, cache->percentageRequired);
        if (!cache->battery) {
            cache->retryDiscoveryTick = GetTickCount64() + 15000;
            return false;
        }
    }
    const auto failed = [&] {
        if (!PollAbort::Requested() && ++cache->failedQueries >= 3) {
            cache->battery.reset();
            cache->nameIndex = 0;
            cache->name.clear();
            cache->retryNameTick = 0;
            cache->failedQueries = 0;
        }
        return false;
    };
    const auto [feature, index] = *cache->battery;
    std::array<uint8_t, 20> resp{};
    switch (feature) {
    case BatteryFeature::Unified:
        if (!SendPacket(hDev, sizes, devIdx, index, 0x01, {}, resp)) return failed();
        if (resp[4] > 100) return failed();
        outData.batteryLevel = resp[4];
        outData.isCharging = LogitechProtocol::IsUnifiedCharging(resp[6]);
        break;
    case BatteryFeature::Status:
        if (!SendPacket(hDev, sizes, devIdx, index, 0x00, {}, resp)) return failed();
        if (resp[4] > 100) return failed();
        outData.isCharging = LogitechProtocol::IsLegacyCharging(resp[6]);
        outData.levelFromCache = resp[4] == 0 && resp[6] != 0 && resp[6] != 3;
        outData.batteryLevel = resp[6] == 3 ? 100 : (outData.levelFromCache ? -1 : resp[4]);
        break;
    case BatteryFeature::Voltage: {
        if (!SendPacket(hDev, sizes, devIdx, index, 0x00, {}, resp)) return failed();
        const int millivolts = (resp[4] << 8) | resp[5];
        if (millivolts < 2500 || millivolts > 5000) return failed();
        outData.voltageMv = millivolts;
        outData.batteryLevel = VoltageToPercent(millivolts);
        // 0x1001: бит 7 — питание подключено, младшие 2 бита — ChargeStatus
        // (0 — идёт зарядка, 1 — заряжено, 2 — не заряжается).
        outData.isCharging = (resp[6] & 0x80) != 0 && (resp[6] & 0x03) == 0;
        break;
    }
    }
    if (feature != BatteryFeature::Voltage) cache->percentageRequired = true;
    outData.hidppBatteryFeature = static_cast<std::uint16_t>(feature);
    if (cache->loggedFeature != feature) {
        Diag::Log(L"Logitech: battery feature 0x%04X, slot=%u, level=%d, voltage=%d mV",
                  static_cast<unsigned>(feature), static_cast<unsigned>(devIdx),
                  outData.batteryLevel, outData.voltageMv);
        cache->loggedFeature = feature;
    }
    cache->failedQueries = 0;
    if (cache->name.empty() && now >= cache->retryNameTick && !PollAbort::Requested()) {
        cache->retryNameTick = now + 30'000;
        if (!cache->nameIndex) cache->nameIndex = GetFeatureIndex(hDev, sizes, devIdx, 0x0005).value_or(0);
        if (cache->nameIndex) {
            cache->name = QueryDeviceNameWithIndex(hDev, sizes, devIdx, cache->nameIndex);
            if (LooksLikeReceiverName(cache->name)) cache->name.clear();
        }
    }
    outData.deviceName = cache->name;
    outData.sourceId = sourceId;
    return true;
}

bool LogitechProvider::SendPacket(HANDLE hDev, const ReportSizes& sizes, uint8_t devIdx, uint8_t featIdx, uint8_t fnId, std::span<const uint8_t> params, std::span<uint8_t, 20> outResponse) noexcept {
    if (PollAbort::Requested()) return false;
    const bool longReport = sizes.outputLen >= 20 && sizes.inputLen >= 20; const uint8_t reportId = longReport ? 0x11 : 0x10;
    std::array<uint8_t, 256> report{}; report[0] = reportId; report[1] = devIdx; report[2] = featIdx; report[3] = static_cast<uint8_t>((fnId << 4) | 0x07);
    if (params.size()) memcpy(&report[4], params.data(), std::min(params.size(), (size_t)(longReport ? 16 : 3)));

    OVERLAPPED writeOv{};
    writeOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!writeOv.hEvent) return false;
    DWORD written = 0;
    bool sent = false;
    if (WriteFile(hDev, report.data(), sizes.outputLen, &written, &writeOv)) {
        sent = true;
    } else if (GetLastError() == ERROR_IO_PENDING) {
        sent = WaitForIo(hDev, writeOv, 75, written);
    }
    CloseHandle(writeOv.hEvent);
    if (!sent || written != sizes.outputLen) return false;

    std::array<uint8_t, 256> response{};
    OVERLAPPED readOv{};
    readOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readOv.hEvent) return false;
    const ULONGLONG deadline = GetTickCount64() + 200;
    while (GetTickCount64() < deadline) {
        if (PollAbort::Requested()) break;
        DWORD read = 0;
        ResetOverlapped(readOv);
        const bool started = ReadFile(hDev, response.data(), sizes.inputLen, &read, &readOv) != FALSE;
        if (!started && GetLastError() != ERROR_IO_PENDING) break;
        const auto now = GetTickCount64();
        if (started || WaitForIo(hDev, readOv, now < deadline ? static_cast<DWORD>(deadline - now) : 0, read)) {
            if (LogitechProtocol::MatchesReply(report, std::span(response.data(), read))) {
                memcpy(outResponse.data(), response.data(), std::min<size_t>(read, 20));
                CloseHandle(readOv.hEvent);
                return true;
            }
        }
    }
    CloseHandle(readOv.hEvent);
    return false;
}

std::optional<uint8_t> LogitechProvider::GetFeatureIndex(HANDLE hDev, const ReportSizes& sizes,
                                                        uint8_t devIdx, uint16_t featureId) noexcept {
    std::array<uint8_t, 2> params = { static_cast<uint8_t>(featureId >> 8), static_cast<uint8_t>(featureId & 0xFF) };
    std::array<uint8_t, 20> resp{};
    if (!SendPacket(hDev, sizes, devIdx, 0x00, 0x00, params, resp)) return std::nullopt;
    return resp[4];
}

std::wstring LogitechProvider::QueryDeviceNameWithIndex(HANDLE hDev, const ReportSizes& sizes, uint8_t devIdx, uint8_t fNameIdx) {
    std::array<uint8_t, 20> resp{};
    if (!SendPacket(hDev, sizes, devIdx, fNameIdx, 0x00, {}, resp)) return {};
    uint8_t totalLen = resp[4]; if (totalLen == 0 || totalLen > 64) return {};
    std::string rawName; rawName.reserve(totalLen);
    for (uint8_t read = 0; read < totalLen;) {
        std::array<uint8_t, 1> p = { read };
        if (!SendPacket(hDev, sizes, devIdx, fNameIdx, 0x01, p, resp)) return {};
        for (size_t b = 0; b < 16 && read < totalLen; ++b, ++read) if (resp[4 + b]) rawName.push_back(resp[4 + b]);
    }
    if (rawName.empty()) return {};
    // Конвертируем ровно len байт: -1 добавлял нулевой символ и давал запись за границу строки.
    const int wideLen = MultiByteToWideChar(CP_UTF8, 0, rawName.data(), static_cast<int>(rawName.size()), nullptr, 0);
    if (wideLen <= 0) return {};
    std::wstring wide(static_cast<size_t>(wideLen), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, rawName.data(), static_cast<int>(rawName.size()), wide.data(), wideLen) != wideLen) return {};
    return wide;
}

// --- RazerProvider ---
bool RazerProvider::Match(uint16_t vid, uint16_t) const noexcept { return vid == 0x1532; }
bool RazerProvider::Query(HANDLE hDev, const HIDP_CAPS& caps, DeviceTelemetry& outData) {
    const ULONG length = caps.FeatureReportByteLength;
    if (length != 90 && length != 91) return false;
    const auto read = [hDev, length](std::uint8_t transaction, std::uint8_t command,
                                   std::uint8_t& value) {
        if (PollAbort::Requested()) return false;
        std::array<std::uint8_t, 91> buffer{};
        auto report = std::span(buffer.data() + (length - 90), 90);
        report[1] = transaction;
        report[5] = 0x02;
        report[6] = 0x07;
        report[7] = command;
        report[88] = report[5] ^ report[6] ^ report[7];
        if (!HidD_SetFeature(hDev, buffer.data(), length)) return false;
        Sleep(10);
        if (PollAbort::Requested()) return false;
        buffer.fill(0);
        if (!HidD_GetFeature(hDev, buffer.data(), length) || report[0] != 0x02 ||
            report[2] != 0 || report[3] != 0 || report[5] < 2 ||
            report[6] != 0x07 || report[7] != command) return false;
        value = report[9];
        return true;
    };

    for (const auto transaction : { std::uint8_t{0x1F}, std::uint8_t{0x3F},
                                    std::uint8_t{0xFF}, std::uint8_t{0} }) {
        std::uint8_t rawLevel = 0;
        if (!read(transaction, 0x80, rawLevel)) continue;
        // Ресиверы Razer могут ответить нулём, когда сама мышь спит.
        if (rawLevel == 0) return false;
        std::uint8_t status = 0;
        outData.batteryLevel = (rawLevel * 100 + 127) / 255;
        outData.isCharging = read(transaction, 0x84, status) && status == 1;
        return true;
    }
    return false;
}

// --- BekenStatusProvider ---
bool BekenStatusProvider::Match(uint16_t vid, uint16_t pid) const noexcept {
    // FA60 — 2.4G-донгл, FA61 — USB-кабель, FA65 — Inphic.
    return vid == 0x1D57 && (pid == 0xFA60 || pid == 0xFA61 || pid == 0xFA65);
}

bool BekenStatusProvider::MatchDevice(HANDLE, const HIDP_CAPS& caps) noexcept {
    // Коллекция, куда вендорское ПО и открытые драйверы слушают interrupt-IN.
    // Мышиная коллекция 0x0001:0x0002 сюда не попадает: её отчёты — движение,
    // а не заряд.
    if (caps.UsagePage == 0x000A && caps.Usage == 0x0000 &&
        caps.InputReportByteLength >= 5 && caps.InputReportByteLength <= 64) {
        return true;
    }
    // В кабельном режиме (FA61) статусной коллекции 0x000A нет, но остаётся
    // вендорский 262-байтовый feature-интерфейс. Он нужен только как признак
    // «мышь на проводе»: уровень берём из последнего беспроводного кадра.
    return caps.UsagePage == 0x000B && caps.Usage == 0x0000 &&
           caps.FeatureReportByteLength >= 8;
}

bool BekenStatusProvider::Query(HANDLE hDev, const HIDP_CAPS& caps, DeviceTelemetry& outData) {
    if (!MatchDevice(hDev, caps)) return false;
    HIDD_ATTRIBUTES attr{ sizeof(HIDD_ATTRIBUTES) };
    if (!HidD_GetAttributes(hDev, &attr) || !Match(attr.VendorID, attr.ProductID)) return false;

    const uint16_t pid = attr.ProductID;

    // Само появление кабельного интерфейса сообщает только тип подключения.
    if (caps.UsagePage == 0x000B) {
        constexpr ULONGLONG kCachedLevelTtlMs = 24ull * 60 * 60 * 1000;
        if (pid != 0xFA61) return false;

        int level = -1;
        std::uint64_t measuredAt = 0;
        if (m_cache.level >= 0 &&
            m_cache.pid == 0xFA60 && (m_cache.model == 0x10 || m_cache.model == 0x85) &&
            GetTickCount64() - m_cache.tick <= kCachedLevelTtlMs) {
            level = m_cache.level;
            measuredAt = m_cache.measuredAtUnixMs;
        } else {
            // Виджет могли запустить уже с подключённым кабелем: в FA61
            // уровня нет, поэтому берём последний уровень X6 из постоянного
            // кэша телеметрии (он переживает перезапуск Explorer).
            const DeviceTelemetry cached = AppState::Instance().GetTelemetry();
            const std::uint64_t lastSuccess = AppState::Instance().LastSuccessUnixMs();
            const std::uint64_t now = NowUnixMs();
            if (cached.hasData && cached.batteryLevel >= 0 &&
                cached.deviceName == L"Attack Shark X6" &&
                lastSuccess != 0 && now >= lastSuccess &&
                now - lastSuccess <= kCachedLevelTtlMs) {
                level = cached.batteryLevel;
                measuredAt = lastSuccess;
            }
        }
        if (level < 0) return false;
        outData.batteryLevel = level;
        outData.levelFromCache = true;
        outData.cachedLevelUnixMs = measuredAt;
        outData.deviceName = L"Attack Shark X6";
        // FA61 — кабельный режим; без процента не считаем HID-ответ успешным.
        outData.isCharging = true;
        return true;
    }

    const auto modelName = [](uint16_t productId, uint8_t model) -> const wchar_t* {
        if (productId == 0xFA65) return L"Inphic In9 Pro";
        switch (model) {
            case 0x10:
            case 0x85: return L"Attack Shark X6";
            case 0x4D: return L"Attack Shark X3";
            case 0x4E: return L"Attack Shark X3 Max";
            case 0xBC: return L"Attack Shark M3";
            case 0x55: return L"Attack Shark X11";
            default: return L"Attack Shark";
        }
    };
    auto accept = [&](const BekenStatusProtocol::Reading& reading, uint8_t model) -> bool {
        if (m_cache.sourceId != outData.sourceId || m_cache.pid != pid || m_cache.model != model) {
            m_cache = Cache{};
            m_cache.pid = pid;
            m_cache.sourceId = outData.sourceId;
            m_cache.model = model;
        }
        if (reading.level >= 0) {
            m_cache.level = reading.level;
            m_cache.tick = GetTickCount64();
            m_cache.measuredAtUnixMs = NowUnixMs();
        }

        m_cache.charging = reading.charging;
        outData.batteryLevel = m_cache.level;
        outData.isCharging = m_cache.charging;
        outData.levelFromCache = reading.level < 0;
        outData.cachedLevelUnixMs = outData.levelFromCache ? m_cache.measuredAtUnixMs : 0;
        outData.voltageMv = -1;
        outData.hasData = true;
        outData.deviceName = modelName(pid, model);
        return true;
    };

    // Кадры приходят сами примерно раз в 1.5–2 с. Слушаем окно с запасом, но
    // не дольше: опрос идёт в фоновом потоке, а полный цикл и так нечастый.
    constexpr DWORD kReadTimeoutMs = 250;
    constexpr ULONGLONG kListenWindowMs = 2400;
    const ULONGLONG deadline = GetTickCount64() + kListenWindowMs;
    std::vector<uint8_t> frame;
    while (GetTickCount64() < deadline && !PollAbort::Requested()) {
        if (!ReadInputFrame(hDev, caps, frame, kReadTimeoutMs)) continue;
        BekenStatusProtocol::Reading reading;
        if (!BekenStatusProtocol::Parse(pid, frame, reading)) continue;
        if (accept(reading, frame[1])) return true;
    }

    // Свежий кадр не пришёл (мышь спит или мы между кадрами): показываем
    // последний известный уровень с исходным временем измерения.
    if (m_cache.sourceId == outData.sourceId && m_cache.pid == pid && m_cache.level >= 0 &&
        GetTickCount64() - m_cache.tick <= 90000) {
        outData.batteryLevel = m_cache.level;
        outData.isCharging = m_cache.charging;
        outData.chargingFromCache = true;
        outData.levelFromCache = true;
        outData.cachedLevelUnixMs = m_cache.measuredAtUnixMs;
        outData.voltageMv = -1;
        outData.hasData = true;
        outData.deviceName = modelName(pid, m_cache.model);
        return true;
    }
    return false;
}

// --- CompxNordicProvider ---
bool CompxNordicProvider::Match(uint16_t vid, uint16_t pid) const noexcept {
    if (BekenStatusProvider{}.Match(vid, pid)) return false;
    // Compx/Nordic-ресиверы: VXE/ATK, часть Attack Shark, VGN, Glorious и др.
    return vid == 0x258A || vid == 0x24AE || vid == 0x093A || vid == 0x1915 ||
           vid == 0x2BA2 || vid == 0x3554 || vid == 0x25A7 || vid == 0x25A8 ||
           vid == 0x1D57;
}

bool CompxNordicProvider::MatchDevice(HANDLE, const HIDP_CAPS& caps) noexcept {
    // Не трогаем клавиатуры и прочую периферию того же вендора: отчёт 0x08
    // имеет смысл только у мышиных/vendor-коллекций.
    if (caps.UsagePage == 0x0001) return caps.Usage == 0x02 || caps.Usage == 0x01;
    return caps.UsagePage == 0xFFA0 || caps.UsagePage == 0xFF00;
}
bool CompxNordicProvider::Query(HANDLE hDev, const HIDP_CAPS& caps, DeviceTelemetry& outData) {
    if (caps.UsagePage != 0xFFA0 && caps.UsagePage != 0xFF00 && caps.UsagePage != 0x0001) return false;

    // Разбор здесь эвристический (первое правдоподобное число в отчёте), поэтому
    // читаем дважды: одинаковый результат — это заряд, случайный отчёт движения
    // дважды одно и то же число не даст.
    auto readOnce = [&](DeviceTelemetry& out) -> bool {
        // Feature-отчёт: у части Compx/Nordic заряд лежит в 0x08 (64 байта) или
        // 0x04 (16 байт). Размер буфера обязан совпадать с объявленным, иначе
        // HidD_GetFeature вернёт ошибку.
        if (caps.FeatureReportByteLength >= 8 && caps.FeatureReportByteLength <= 4096) {
            std::vector<uint8_t> buf(caps.FeatureReportByteLength, 0);
            buf[0] = 0x08;
            const bool read = HidD_GetFeature(hDev, buf.data(), static_cast<ULONG>(buf.size())) != FALSE;
            if (read) {
                for (size_t i = 1; i + 1 < buf.size() && i < 8; ++i) {
                    if (buf[i] > 0 && buf[i] <= 100) {
                        out.batteryLevel = buf[i];
                        out.isCharging = (buf[i + 1] == 1 || buf[i + 1] == 2);
                        return true;
                    }
                }
            }
            if (buf.size() >= 16) {
                std::fill(buf.begin(), buf.end(), std::uint8_t{0});
                buf[0] = 0x04;
                if (HidD_GetFeature(hDev, buf.data(), 16) &&
                    buf[1] > 0 && buf[1] <= 100) {
                    out.batteryLevel = buf[1];
                    out.isCharging = (buf[2] == 0x01);
                    return true;
                }
            }
        }

        // Input-отчёт: только на vendor-страницах. На стандартной мышиной
        // коллекции (0x0001) это поток движения, а не заряд: байты X/Y легко
        // попадают в 1..100 и дают ложные проценты. У Attack Shark X6 заряд
        // приходит отдельным interrupt-IN на 0x000A:0x0000 (BekenStatus).
        if (caps.UsagePage != 0x0001 &&
            caps.InputReportByteLength > 0 && caps.InputReportByteLength <= 4096) {
            std::vector<uint8_t> buf(caps.InputReportByteLength, 0);
            if (HidD_GetInputReport(hDev, buf.data(), static_cast<ULONG>(buf.size()))) {
                for (size_t i = 1; i < buf.size() && i < 8; ++i) {
                    if (buf[i] == 0 || buf[i] > 100) continue;
                    if (i + 1 < buf.size()) {
                        if (buf[i + 1] != 1 && buf[i + 1] != 2) continue;
                        out.isCharging = true;
                    } else {
                        out.isCharging = false;
                    }
                    out.batteryLevel = buf[i];
                    return true;
                }
            }
        }
        return false;
    };

    DeviceTelemetry first;
    if (!readOnce(first)) return false;
    DeviceTelemetry second;
    if (!readOnce(second) || second.batteryLevel != first.batteryLevel ||
        second.isCharging != first.isCharging) return false;
    // У эвристического формата нет подтверждённого поля состояния зарядки.
    first.isCharging = false;
    outData = std::move(first);
    return true;
}

// --- RedSquareProvider (VXE / Red Square, ATK, VGN) ---
bool RedSquareProvider::Match(uint16_t vid, uint16_t) const noexcept {
    // 0x3554 — CompX/«Red Square» (VXE R1 SE+, R1 Pro Max, VGN), 0x373B — ATK
    // (в том числе VXE R1 SE+ с 1K-донглом). Модель определяется по PID, но
    // сама поддержка — по возможностям интерфейса, поэтому новые PID тоже работают.
    return vid == 0x3554 || vid == 0x373B;
}

const wchar_t* RedSquareProvider::ModelName(uint16_t vid, uint16_t pid) noexcept {
    if (vid == 0x3554) {
        switch (pid) {
        case 0xF58A: case 0xF58C: return L"VXE R1 Pro Max";
        case 0xF58E: case 0xF58F: return L"VXE R1 SE+";
        case 0xF503: case 0xF502: return L"VGN F1 Pro";
        case 0xFB3E: case 0xFB3D: return L"VGN F2 Pro Max";
        default: return L"VXE / Red Square";
        }
    }
    switch (pid) {
    case 0x1085: return L"VXE R1 SE+";
    case 0x1031: case 0x102E: return L"ATK F1 Ultimate";
    case 0x104D: case 0x103F: return L"VXE MAD R";
    case 0x1040: case 0x104C: return L"VXE MAD R Major+";
    case 0x11D9: case 0x11B6: return L"ATK A9 Ultimate";
    case 0x1155: case 0x124F: case 0x1154: return L"ATK Zero";
    case 0x1278: return L"ATK X1 Air+";
    default: return L"ATK / VXE";
    }
}

bool RedSquareProvider::Query(HANDLE hDev, const HIDP_CAPS& caps, DeviceTelemetry& outData) {
    HIDD_ATTRIBUTES attr{ sizeof(HIDD_ATTRIBUTES) };
    const bool haveAttributes = HidD_GetAttributes(hDev, &attr) != FALSE;
    if (outData.sourceId != m_deviceSource || (haveAttributes && attr.ProductID != m_devicePid)) {
        // Другое устройство — протокол может отличаться.
        m_deviceSource = outData.sourceId;
        m_devicePid = attr.ProductID;
        m_command = BatteryCommand::Unknown;
        m_cachedCommandFailures = 0;
        m_lastLevel = -1;
        m_lastVoltage = -1;
        m_lastCharging = false;
        m_featureBadReportLogged = false;
    }

    // Отчёт движения мыши тоже начинается с 0x08, а байт 1 может совпасть с
    // командой (например, 0x04 — средняя кнопка). Одиночное совпадение ничего
    // не доказывает: настоящий ответ стабилен, поэтому читаем дважды и требуем
    // одинаковый заряд. Иначе плитка могла «поймать» 100 % из отчёта движения
    // и залипнуть на нём до перезапуска.
    auto readConfirmed = [&](uint8_t command, DeviceTelemetry& out) -> bool {
        std::array<uint8_t, 17> first{};
        RedSquareProtocol::Reading a;
        if (!Exchange17(hDev, command, first) || !RedSquareProtocol::Parse(command, first, a)) {
            return false;
        }
        std::array<uint8_t, 17> second{};
        RedSquareProtocol::Reading b;
        if (!Exchange17(hDev, command, second) || !RedSquareProtocol::Parse(command, second, b)) {
            return false;
        }
        if (a.level != b.level || a.charging != b.charging) return false;

        out.batteryLevel = a.level;
        out.isCharging = a.charging;
        out.voltageMv = a.voltageMv;
        return true;
    };

    auto remember = [&](const DeviceTelemetry& data) {
        m_lastLevel = data.batteryLevel;
        m_lastVoltage = data.voltageMv;
        m_lastCharging = data.isCharging;
    };

    // Резкий прыжок на 100 % без зарядки — типичный признак ложного ответа
    // запасной команды/интерфейса. Не даём ему заменить последнее нормальное
    // значение; после перезапуска виджета проверка начнётся заново. Порог — любое
    // значение ниже 100: иначе 90–99 % от основной команды «разрешали» бы
    // запасной источнике соврать про полный заряд.
    auto suspiciousFull = [&](const DeviceTelemetry& data) {
        return data.batteryLevel == 100 && !data.isCharging &&
               m_lastLevel >= 0 && m_lastLevel < 100;
    };

    // Vendor-коллекция ATK/VXE: 17 байт в обе стороны. Страницы 0xFF02 и 0xFF00
    // встречаются в разных ревизиях ресиверов; остальное отсекаем по геометрии отчёта.
    if ((caps.UsagePage == 0xFF02 || caps.UsagePage == 0xFF00) &&
        caps.InputReportByteLength == 17 && caps.OutputReportByteLength == 17) {
        // Основной протокол — cmd 0x04 (процент, флаг питания, напряжение).
        // У части прошивок работает только 0x17 (шаг 2%): запоминаем удачную команду,
        // чтобы не тратить таймаут на перебор при каждом опросе.
        if (m_command == BatteryCommand::Unknown) {
            DeviceTelemetry candidate;
            if (readConfirmed(0x04, candidate)) {
                outData = std::move(candidate);
                m_command = BatteryCommand::Full;
                m_cachedCommandFailures = 0;
                remember(outData);
            } else if (readConfirmed(0x17, candidate)) {
                outData = std::move(candidate);
                m_command = BatteryCommand::Legacy;
                m_cachedCommandFailures = 0;
                remember(outData);
            } else {
                return false;
            }
        } else {
            const uint8_t cachedCommand =
                (m_command == BatteryCommand::Legacy) ? 0x17 : 0x04;
            DeviceTelemetry primary;
            if (readConfirmed(cachedCommand, primary)) {
                m_cachedCommandFailures = 0;
                if (suspiciousFull(primary)) {
                    Diag::Log(L"RedSquare: cached cmd 0x%02X returned 100%% without charging (previous %d%%, voltage %d)",
                              cachedCommand, m_lastLevel, m_lastVoltage);
                }
                outData = std::move(primary);
                remember(outData);
            } else {
                ++m_cachedCommandFailures;
                // Один таймаут — не повод менять протокол: мышь могла
                // проснуться/уснуть. Ждём несколько неудач подряд.
                if (m_cachedCommandFailures < 3) return false;

                const uint8_t alternateCommand =
                    (m_command == BatteryCommand::Legacy) ? 0x04 : 0x17;
                DeviceTelemetry alternate;
                if (!readConfirmed(alternateCommand, alternate)) return false;
                if (suspiciousFull(alternate)) {
                    Diag::Log(L"RedSquare: refusing switch to cmd 0x%02X: 100%% without charging (previous %d%%, voltage %d)",
                              alternateCommand, m_lastLevel, m_lastVoltage);
                    return false;
                }
                outData = std::move(alternate);
                m_command = (alternateCommand == 0x04) ? BatteryCommand::Full
                                                       : BatteryCommand::Legacy;
                m_cachedCommandFailures = 0;
                remember(outData);
                Diag::Log(L"RedSquare: command switched to 0x%02X, level=%d%%",
                          alternateCommand, outData.batteryLevel);
            }
        }
    } else if (caps.UsagePage == 0xFF04 && caps.FeatureReportByteLength >= 8) {
        // 1K-ресиверы некоторых ревизий держат заряд в feature report 0x06
        // (байт 3 — процент, байты 6..7 — напряжение little-endian).
        // У VXE R1 Pro Max тот же отчёт иногда отдаёт 06 00 00 64 64 64 65 C8:
        // процент 100, а «напряжение» 51301 мВ — это не батарейный отчёт.
        // ParseFeature отбрасывает его, иначе плитка залипает на 100 % до
        // перезапуска виджета.
        DeviceTelemetry feature;
        if (!QueryFeatureBattery(hDev, caps, feature)) return false;
        // Feature-отчёт не содержит признака зарядки. Если предыдущее значение
        // пришло из этого же источника, настоящие 100 % после 99 % нельзя
        // считать подозрительными: иначе заряд навсегда остаётся на 99 %.
        // Поддельный отчёт 0x06 уже отбрасывается ParseFeature по напряжению.
        outData = feature;
        remember(outData);
    } else {
        return false;
    }

    if (haveAttributes) {
        const wchar_t* name = ModelName(attr.VendorID, attr.ProductID);
        if (name && *name) outData.deviceName = name;
    }
    return true;
}

bool RedSquareProvider::Exchange17(HANDLE hDev, uint8_t command, std::array<uint8_t, 17>& response) noexcept {
    std::array<uint8_t, 17> request{};
    request[0] = 0x08;
    request[1] = command;
    request[16] = static_cast<uint8_t>(0x4D - command);  // контрольная сумма запроса

    OVERLAPPED writeOv{};
    writeOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!writeOv.hEvent) return false;

    bool sent = false;
    DWORD written = 0;
    if (WriteFile(hDev, request.data(), static_cast<DWORD>(request.size()), &written, &writeOv)) {
        sent = true;
    } else if (GetLastError() == ERROR_IO_PENDING) {
        sent = WaitForIo(hDev, writeOv, 100, written);
    }
    CloseHandle(writeOv.hEvent);
    if (!sent || written != static_cast<DWORD>(request.size())) return false;

    // Ответ приходит отдельным input-отчётом; чужие отчёты (движение мыши)
    // пропускаем, пока не истечёт короткий таймаут. Спящая мышь просто не ответит.
    OVERLAPPED readOv{};
    readOv.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!readOv.hEvent) return false;

    const ULONGLONG deadline = GetTickCount64() + 260;
    std::array<uint8_t, 17> report{};
    bool found = false;
    while (!found && GetTickCount64() < deadline) {
        if (PollAbort::Requested()) break;
        DWORD read = 0;
        report.fill(0);
        ResetOverlapped(readOv);
        if (!ReadFile(hDev, report.data(), static_cast<DWORD>(report.size()), &read, &readOv)) {
            if (GetLastError() != ERROR_IO_PENDING) break;
            const DWORD waitMs = static_cast<DWORD>(deadline > GetTickCount64() ? deadline - GetTickCount64() : 1);
            // WaitForIo при таймауте сам отменяет запрос и дожидается отмены —
            // освобождать OVERLAPPED раньше нельзя.
            if (!WaitForIo(hDev, readOv, waitMs, read)) break;
        }
        // Эхо отчёта: 0x08 — report ID, вторым байтом возвращается команда.
        if (read >= 3 && report[0] == 0x08 && report[1] == command) found = true;
    }
    CloseHandle(readOv.hEvent);
    if (!found) return false;

    response = report;
    return true;
}

bool RedSquareProvider::QueryFeatureBattery(HANDLE hDev, const HIDP_CAPS& caps, DeviceTelemetry& outData) noexcept {
    std::array<uint8_t, 64> buffer{};
    buffer[0] = 0x06;
    ULONG length = caps.FeatureReportByteLength;
    if (length > static_cast<ULONG>(buffer.size())) length = static_cast<ULONG>(buffer.size());
    if (length < 8) return false;
    if (!HidD_GetFeature(hDev, buffer.data(), length)) return false;

    RedSquareProtocol::Reading reading;
    if (!RedSquareProtocol::ParseFeature(buffer.data(), length, reading)) {
        // Один раз пишем сырой отчёт: по нему видно, что именно прислал
        // ресивер вместо заряда (у VXE бывает 06 00 00 64 64 64 65 C8).
        if (!m_featureBadReportLogged && length >= 8) {
            Diag::Log(L"RedSquare: feature 0x06 rejected (%02X %02X %02X %02X %02X %02X %02X %02X)",
                      buffer[0], buffer[1], buffer[2], buffer[3],
                      buffer[4], buffer[5], buffer[6], buffer[7]);
            m_featureBadReportLogged = true;
        }
        return false;
    }

    outData.batteryLevel = reading.level;
    outData.voltageMv = reading.voltageMv;
    outData.isCharging = false;
    return true;
}

// --- PnpBatteryProvider ---
bool PnpBatteryProvider::Query(DeviceTelemetry& outData) {
    DeviceTelemetry best;
    int bestScore = -1;
    const auto selected = AppState::Instance().GetTelemetry();

    const auto scan = [&](const GUID* classGuid, const wchar_t* enumerator, bool mouseClass) {
        HDEVINFO set = SetupDiGetClassDevsW(classGuid, enumerator, nullptr,
                                            DIGCF_PRESENT | (classGuid ? 0 : DIGCF_ALLCLASSES));
        if (set == INVALID_HANDLE_VALUE) return;

        SP_DEVINFO_DATA info{ sizeof(SP_DEVINFO_DATA) };
        for (DWORD i = 0; SetupDiEnumDeviceInfo(set, i, &info); ++i) {
            if (PollAbort::Requested()) break;
            DEVPROPTYPE type = 0;
            DWORD needed = 0;
            if (SetupDiGetDevicePropertyW(set, &info, &kPkeyBatteryLevel, &type, nullptr, 0, &needed, 0) ||
                GetLastError() != ERROR_INSUFFICIENT_BUFFER || needed == 0 || needed > sizeof(DWORD)) {
                continue;
            }
            std::vector<BYTE> raw(needed);
            if (!SetupDiGetDevicePropertyW(set, &info, &kPkeyBatteryLevel, &type, raw.data(), needed,
                                           &needed, 0)) {
                continue;
            }

            int level = -1;
            if (type == DEVPROP_TYPE_BYTE && needed >= 1) {
                level = raw[0];
            } else if (type == DEVPROP_TYPE_UINT16 && needed >= 2) {
                level = *reinterpret_cast<const WORD*>(raw.data());
            } else if (type == DEVPROP_TYPE_UINT32 && needed >= 4) {
                level = static_cast<int>(*reinterpret_cast<const DWORD*>(raw.data()));
            } else if (type == DEVPROP_TYPE_INT32 && needed >= 4) {
                level = *reinterpret_cast<const LONG*>(raw.data());
            }
            if (level < 0 || level > 100) continue;

            wchar_t friendly[256]{};
            std::wstring name;
            if (SetupDiGetDeviceRegistryPropertyW(set, &info, SPDRP_FRIENDLYNAME, nullptr,
                                                  reinterpret_cast<PBYTE>(friendly), sizeof(friendly),
                                                  nullptr)) {
                name = friendly;
            }
            if (LooksLikeAudioDevice(name) || LooksLikeNonMouse(name)) continue;
            const bool receiver = LooksLikeReceiverName(name);
            if (receiver) name.clear();
            int score = mouseClass ? 4 : (receiver ? 2 : MouseNameScore(name));
            if (score == 0) continue;
            wchar_t instanceId[512]{};
            if (!SetupDiGetDeviceInstanceIdW(set, &info, instanceId,
                                             static_cast<DWORD>(std::size(instanceId)), nullptr)) continue;
            std::wstring sourceId = std::wstring(L"pnp:") + instanceId;
            if (selected.sourceId == sourceId) score += 10;
            if (score <= bestScore) continue;

            bestScore = score;
            best.deviceName = name;
            best.sourceId = std::move(sourceId);
            best.batteryLevel = level;
            best.isCharging = false;
            best.voltageMv = -1;
            best.hasData = true;
        }
        SetupDiDestroyDeviceInfoList(set);
    };

    scan(&kGuidMouseClass, nullptr, true);
    scan(&kGuidHidClass, nullptr, false);
    scan(nullptr, L"BTHENUM", false);
    scan(nullptr, L"BTHLEDEVICE", false);

    if (bestScore < 0) return false;
    outData = std::move(best);
    return true;
}

// --- GenericBatteryProvider ---
bool GenericBatteryProvider::MatchDevice(HANDLE hDev, const HIDP_CAPS&) noexcept {
    PHIDP_PREPARSED_DATA preparsed = nullptr;
    if (!HidD_GetPreparsedData(hDev, &preparsed)) return false;

    HIDP_VALUE_CAPS cap{};
    const bool found = FindBatteryCap(preparsed, HidP_Input, cap) ||
                       FindBatteryCap(preparsed, HidP_Feature, cap);
    HidD_FreePreparsedData(preparsed);
    return found;
}

bool GenericBatteryProvider::Query(HANDLE hDev, const HIDP_CAPS& caps, DeviceTelemetry& outData) {
    PHIDP_PREPARSED_DATA preparsed = nullptr;
    if (!HidD_GetPreparsedData(hDev, &preparsed)) return false;

    int percent = -1;
    bool found = false;
    for (const HIDP_REPORT_TYPE type : { HidP_Input, HidP_Feature }) {
        HIDP_VALUE_CAPS cap{};
        if (!FindBatteryCap(preparsed, type, cap)) continue;

        std::vector<uint8_t> report;
        const bool read = (type == HidP_Input)
                              ? ReadInputReport(hDev, caps, cap.ReportID, report)
                              : ReadFeatureReport(hDev, caps, cap.ReportID, report);
        if (read && ExtractBatteryPercent(preparsed, type, cap, report, percent)) {
            found = true;
            break;
        }
    }
    HidD_FreePreparsedData(preparsed);

    if (!found) return false;
    outData.batteryLevel = percent;
    outData.isCharging = false;  // стандартное поле сообщает только уровень
    return true;
}
