#pragma once

#include <algorithm>
#include <cstdint>
#include <optional>
#include <span>

namespace LogitechProtocol {

enum class BatteryFeature : std::uint16_t {
    Unified = 0x1004,
    Status = 0x1000,
    Voltage = 0x1001,
};

struct BatteryEndpoint {
    BatteryFeature feature;
    std::uint8_t index;
};

// Пустой optional — устройство не ответило. Индекс 0 — корневая
// функция ответила, что запрошенный протокол не поддерживается.
template <typename Probe>
std::optional<BatteryEndpoint> DiscoverBattery(Probe&& probe, bool percentageRequired) {
    for (const auto feature : { BatteryFeature::Unified, BatteryFeature::Status,
                                BatteryFeature::Voltage }) {
        if (feature == BatteryFeature::Voltage && percentageRequired) break;
        const auto index = probe(feature);
        if (!index) return std::nullopt;
        if (*index != 0) return BatteryEndpoint{ feature, *index };
    }
    return std::nullopt;
}

inline bool MatchesReply(std::span<const std::uint8_t> request,
                         std::span<const std::uint8_t> reply) {
    return request.size() >= 4 && reply.size() >= 7 &&
           std::equal(request.begin(), request.begin() + 4, reply.begin());
}

inline bool IsUnifiedCharging(std::uint8_t status) {
    // HID++ BatteryStatus: 4 — SLOW_RECHARGE, а не ошибка; 5/6 — invalid/thermal.
    return status == 1 || status == 2 || status == 4;
}

inline bool IsLegacyCharging(std::uint8_t status) {
    return status == 1 || status == 2 || status == 4;
}

}  // namespace LogitechProtocol
