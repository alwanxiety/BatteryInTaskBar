#include "core/DeviceManager.h"
#include "core/Diagnostics.h"
#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <vector>

namespace {
constexpr ULONGLONG kEnumerationTtlMs = 60'000;        // страховочное перечисление
constexpr ULONGLONG kEmptyEnumerationRetryMs = 5'000;  // поддерживаемых устройств не нашли

// Имя модели не пришло от устройства — оставляем пустым, UI подставит
// локализованную подпись по языку системы.
bool HasPlaceholderName(const std::wstring& name) {
    return name.empty();
}

bool QueryProviderSafe(IMouseProvider& provider, HANDLE hDevice, const HIDP_CAPS& caps, DeviceTelemetry& outTelemetry) noexcept {
    __try { return provider.Query(hDevice, caps, outTelemetry); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
}

DeviceManager::DeviceManager()
    : m_providers({ &m_logitech, &m_razer, &m_beken, &m_redSquare, &m_compx, &m_generic }) {}

bool DeviceManager::EnumerateCandidates() {
    const std::size_t previousCount = m_candidates.size();
    const bool hadEnumeration = m_lastEnumerationTick != 0;
    std::vector<Candidate> candidates;

    GUID hidGuid{};
    HidD_GetHidGuid(&hidGuid);
    HDEVINFO devInfo = SetupDiGetClassDevsW(&hidGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE) return false;

    SP_DEVICE_INTERFACE_DATA devData = { sizeof(SP_DEVICE_INTERFACE_DATA) };
    bool sawSupported = false;

    bool complete = false;
    for (DWORD i = 0; !PollAbort::Requested(); ++i) {
        if (!SetupDiEnumDeviceInterfaces(devInfo, nullptr, &hidGuid, i, &devData)) {
            complete = GetLastError() == ERROR_NO_MORE_ITEMS;
            break;
        }
        DWORD requiredSize = 0;
        SetupDiGetDeviceInterfaceDetailW(devInfo, &devData, nullptr, 0, &requiredSize, nullptr);
        if (requiredSize == 0) continue;

        // vector<uintptr_t> даёт выравнивание под PSP_DEVICE_INTERFACE_DETAIL_DATA_W
        // и позволяет обработать путь длиннее фиксированных 1024 байт.
        std::vector<std::uintptr_t> buffer((requiredSize + sizeof(std::uintptr_t) - 1) / sizeof(std::uintptr_t));
        auto* detailData = reinterpret_cast<PSP_DEVICE_INTERFACE_DETAIL_DATA_W>(buffer.data());
        detailData->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(devInfo, &devData, detailData, requiredSize, nullptr, nullptr)) continue;

        // HID-коллекции мыши часто открываются только на чтение: система держит
        // их для ввода. Пробуем RW, затем GENERIC_READ и совсем без прав —
        // провайдеры, которым нужна запись, просто вернут «нет ответа», а
        // Compx/Generic смогут прочитать feature/input report.
        auto openDevice = [&](DWORD access) {
            return CreateFileW(detailData->DevicePath, access,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                               FILE_FLAG_OVERLAPPED | FILE_ATTRIBUTE_NORMAL, nullptr);
        };
        HANDLE hDevice = openDevice(GENERIC_READ | GENERIC_WRITE);
        if (hDevice == INVALID_HANDLE_VALUE) hDevice = openDevice(GENERIC_READ);
        if (hDevice == INVALID_HANDLE_VALUE) hDevice = openDevice(0);
        if (hDevice == INVALID_HANDLE_VALUE) {
            // Существующий интерфейс мог временно не открыться. Его нельзя считать отключённым.
            for (const auto& previous : m_candidates) {
                if (previous.path == detailData->DevicePath) candidates.push_back(previous);
            }
            continue;
        }

        HIDD_ATTRIBUTES attr = { sizeof(HIDD_ATTRIBUTES) };
        if (!HidD_GetAttributes(hDevice, &attr)) {
            CloseHandle(hDevice);
            continue;
        }

        // Описание интерфейса нужно generic-провайдеру: он цепляется не по VID/PID,
        // а по наличию поля Battery Strength (0x06/0x20) в отчётах.
        HIDP_CAPS caps{};
        bool haveCaps = false;
        PHIDP_PREPARSED_DATA preparsedData = nullptr;
        if (HidD_GetPreparsedData(hDevice, &preparsedData)) {
            haveCaps = HidP_GetCaps(preparsedData, &caps) == HIDP_STATUS_SUCCESS;
            HidD_FreePreparsedData(preparsedData);
        }

        // Один и тот же интерфейс может подойти нескольким провайдерам
        // (например, VXE и generic CompX): храним все варианты, Poll перебирает
        // их по приоритету, пока какой-нибудь не ответит.
        for (std::size_t p = 0; p < m_providers.size(); ++p) {
            if (!m_providers[p]->Match(attr.VendorID, attr.ProductID)) continue;
            if (haveCaps && !m_providers[p]->MatchDevice(hDevice, caps)) continue;
            candidates.push_back({ detailData->DevicePath, m_providers[p], p });
            sawSupported = true;
        }
        CloseHandle(hDevice);
    }
    SetupDiDestroyDeviceInfoList(devInfo);
    if (!complete) return false;
    m_candidates = std::move(candidates);
    m_lastEnumerationTick = GetTickCount64();

    std::stable_sort(m_candidates.begin(), m_candidates.end(),
                     [](const Candidate& a, const Candidate& b) { return a.priority < b.priority; });
    // В журнал — только изменения набора: перечисление идёт по таймеру, и построчный
    // лог каждого прохода быстро раздул бы файл.
    if (!hadEnumeration || m_candidates.size() != previousCount) {
        Diag::Log(L"HID: %zu supported interface(s), enumeration %ls", m_candidates.size(),
                  sawSupported ? L"ok" : L"found nothing");
    }
    return true;
}

bool DeviceManager::Poll(DeviceTelemetry& outTelemetry, bool forceRescan,
                         bool (*shouldAbort)() noexcept) {
    const ULONGLONG cycleStart = GetTickCount64();
    m_lastTrace = PollTrace{};
    m_lastTrace.valid = true;
    // Время цикла проставляется на любом выходе, включая раннее прерывание.
    struct CycleTimer {
        PollTrace& trace;
        ULONGLONG start;
        ~CycleTimer() { trace.totalMs = static_cast<int>(GetTickCount64() - start); }
    } cycleTimer{ m_lastTrace, cycleStart };
    // Провайдеры проверяют флаг PollAbort внутри своих переборов; после цикла
    // его обязательно сбрасываем, иначе следующий опрос завершится сразу.
    struct AbortReset {
        ~AbortReset() { PollAbort::SetCheck(nullptr); }
    } abortReset;
    PollAbort::SetCheck(shouldAbort);

    const auto selected = AppState::Instance().GetTelemetry();
    const ULONGLONG now = GetTickCount64();
    bool needEnumerate = false;
    if (forceRescan || m_lastEnumerationTick == 0) {
        needEnumerate = true;
    } else if (m_candidates.empty()) {
        needEnumerate = (now - m_lastEnumerationTick) >= kEmptyEnumerationRetryMs;
    } else {
        needEnumerate = (now - m_lastEnumerationTick) >= kEnumerationTtlMs;
    }
    const bool enumerated = needEnumerate && EnumerateCandidates();
    if (enumerated && m_lastGoodPath.empty() && !selected.sourceId.empty()) {
        for (const auto& candidate : m_candidates) {
            const auto source = candidate.path + L"|" + candidate.provider->Name();
            if (selected.sourceId == source || selected.sourceId.starts_with(source + L"|")) {
                m_lastGoodPath = candidate.path;
                m_lastGoodProvider = candidate.priority;
                break;
            }
        }
    }
    // Устройство могли заменить: если прошлый удачный интерфейс исчез из
    // перечисления, сбрасываем «залипшее» предпочтение.
    if (enumerated && m_lastGoodProvider != static_cast<std::size_t>(-1)) {
        bool stillPresent = false;
        for (const Candidate& candidate : m_candidates) {
            if (candidate.path == m_lastGoodPath && candidate.priority == m_lastGoodProvider) {
                stillPresent = true;
                break;
            }
        }
        if (!stillPresent) {
            m_lastTrace.deviceRemoved = true;
            m_lastGoodPath.clear();
            m_lastGoodProvider = static_cast<std::size_t>(-1);
        }
    }
    m_lastTrace.attempts.reserve(m_candidates.size() + 1);

    auto tryCandidate = [&](const Candidate& candidate) -> bool {
        if (!candidate.provider) return false;
        const ULONGLONG attemptStart = GetTickCount64();
        // Свежий снимок на каждую попытку: провайдер не «загрязняет» данные следующего.
        DeviceTelemetry candidateTelemetry;
        const auto interfaceId = candidate.path + L"|" + candidate.provider->Name();
        candidateTelemetry.sourceId = interfaceId;
        PollAttempt::Failure failure = PollAttempt::Failure::None;
        bool ok = QueryCandidate(candidate, candidateTelemetry, failure);
        if (candidateTelemetry.sourceId.empty()) candidateTelemetry.sourceId = interfaceId;
        if (ok && !m_lastGoodPath.empty() && candidateTelemetry.sourceId != selected.sourceId &&
            (selected.deviceName.empty() || candidateTelemetry.deviceName != selected.deviceName) &&
            !(candidate.path == m_lastGoodPath && candidate.priority <= m_lastGoodProvider)) {
            ok = false;
            failure = PollAttempt::Failure::DifferentDevice;
        }
        const int elapsedMs = static_cast<int>(GetTickCount64() - attemptStart);

        PollAttempt attempt;
        attempt.path = candidate.path;
        attempt.provider = candidate.provider->Name();
        attempt.ok = ok;
        attempt.failure = failure;
        attempt.elapsedMs = elapsedMs;

        if (!ok) {
            m_lastTrace.attempts.push_back(std::move(attempt));
            return false;
        }

        outTelemetry = std::move(candidateTelemetry);
        outTelemetry.hasData = true;
        m_lastGoodPath = candidate.path;
        m_lastGoodProvider = candidate.priority;

        m_lastTrace.succeeded = true;
        m_lastTrace.selectedPath = candidate.path;
        m_lastTrace.selectedProvider = attempt.provider;
        m_lastTrace.selectedMs = elapsedMs;
        m_lastTrace.attempts.push_back(std::move(attempt));
        m_lastTrace.selectedAttempt = static_cast<int>(m_lastTrace.attempts.size());
        return true;
    };

    // Интерфейс и провайдер, ответившие в прошлый раз, опрашиваем первыми:
    // «молчащие» интерфейсы ресивера иначе тратят таймауты на каждом цикле.
    // Но на одном интерфейсе может подойти несколько провайдеров: менее точный
    // (Compx с эвристикой по байтам) не должен забирать приоритет у более
    // точного (RedSquare) только потому, что он ответил в прошлый раз.
    bool preferLastGood = !m_lastGoodPath.empty() &&
                          m_lastGoodProvider != static_cast<std::size_t>(-1);
    if (preferLastGood) {
        for (const Candidate& candidate : m_candidates) {
            if (candidate.path == m_lastGoodPath && candidate.priority < m_lastGoodProvider) {
                preferLastGood = false;
                break;
            }
        }
    }
    const auto stop = [this] { m_lastTrace.aborted = true; return false; };
    if (PollAbort::Requested()) return stop();
    if (preferLastGood) {
        for (const Candidate& candidate : m_candidates) {
            if (candidate.path == m_lastGoodPath && candidate.priority == m_lastGoodProvider && tryCandidate(candidate)) return true;
        }
    }
    for (const Candidate& candidate : m_candidates) {
        if (preferLastGood && candidate.path == m_lastGoodPath && candidate.priority == m_lastGoodProvider) continue;
        // Полноэкранная игра могла начаться прямо сейчас — не тратим ещё ~1 с на
        // следующий молчащий интерфейс.
        if (PollAbort::Requested()) return stop();
        if (tryCandidate(candidate)) return true;
    }

    if (PollAbort::Requested()) return stop();
    // PnP-запас нужен устройствам без вендорского протокола. Если HID-провайдер
    // уже отвечал за это устройство, его молчание означает сон, а не «нет
    // данных»: не подменяем показания кэшем Windows, иначе плитка прыгает на
    // 100 % и залипает, пока не перезапустишь виджет.
    if (m_lastGoodProvider != static_cast<std::size_t>(-1)) return false;
    m_lastTrace.bluetoothTried = true;
    DeviceTelemetry bluetoothTelemetry;
    if (QueryBluetooth(bluetoothTelemetry)) {
        outTelemetry = std::move(bluetoothTelemetry);
        outTelemetry.hasData = true;
        m_lastTrace.bluetoothAnswered = true;
        m_lastTrace.succeeded = true;
        return true;
    }

    return false;
}

bool DeviceManager::QueryCandidate(const Candidate& candidate, DeviceTelemetry& outTelemetry,
                                   PollAttempt::Failure& failure) {
    failure = PollAttempt::Failure::NoAnswer;
    auto openDevice = [&](DWORD access) {
        return CreateFileW(candidate.path.c_str(), access,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                           FILE_FLAG_OVERLAPPED | FILE_ATTRIBUTE_NORMAL, nullptr);
    };
    HANDLE hDevice = openDevice(GENERIC_READ | GENERIC_WRITE);
    if (hDevice == INVALID_HANDLE_VALUE) hDevice = openDevice(GENERIC_READ);
    if (hDevice == INVALID_HANDLE_VALUE) hDevice = openDevice(0);
    if (hDevice == INVALID_HANDLE_VALUE) {
        failure = PollAttempt::Failure::Open;
        return false;
    }

    bool success = false;
    PHIDP_PREPARSED_DATA preparsedData = nullptr;
    if (!HidD_GetPreparsedData(hDevice, &preparsedData)) {
        failure = PollAttempt::Failure::NoCaps;
        CloseHandle(hDevice);
        return false;
    }

    HIDP_CAPS caps{};
    if (HidP_GetCaps(preparsedData, &caps) != HIDP_STATUS_SUCCESS) {
        failure = PollAttempt::Failure::NoCaps;
    } else if (QueryProviderSafe(*candidate.provider, hDevice, caps, outTelemetry)) {
        if (HasPlaceholderName(outTelemetry.deviceName)) {
            std::array<WCHAR, 128> productString{};
            if (HidD_GetProductString(hDevice, productString.data(),
                                      static_cast<ULONG>(productString.size() * sizeof(WCHAR)))) {
                const std::wstring product = productString.data();
                if (!LooksLikeReceiverName(product)) outTelemetry.deviceName = product;
            }
        }
        success = true;
        failure = PollAttempt::Failure::None;
    }
    HidD_FreePreparsedData(preparsedData);

    CloseHandle(hDevice);
    return success;
}

bool DeviceManager::QueryBluetooth(DeviceTelemetry& outTelemetry) {
    // Сначала HID-провайдеры, затем общий PnP-запас: Windows иногда сам знает
    // заряд устройства, даже если vendor-протокол нам неизвестен.
    return PnpBatteryProvider::Query(outTelemetry);
}
