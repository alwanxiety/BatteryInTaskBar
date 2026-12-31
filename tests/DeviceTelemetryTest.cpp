#include "core/AppState.h"
#include "core/Season.h"
#include "hid/LogitechProtocol.h"

#include <array>
#include <cstdio>

namespace {
int failures = 0;

void Check(bool condition, const char* description) {
    if (condition) return;
    std::printf("FAIL: %s\n", description);
    ++failures;
}
}

int main() {
    auto& state = AppState::Instance();
    constexpr std::uint64_t now = 1'000'000;
    DeviceTelemetry measured;
    measured.sourceId = L"receiver|hidpp:1";
    measured.deviceName = L"Test mouse";
    measured.batteryLevel = 42;
    measured.hasData = true;
    measured.isCharging = true;

    state.RestoreTelemetry(measured, now - 1);
    auto view = state.GetTelemetry(now);
    Check(view.lastKnownLevel && !view.isCharging, "a restored snapshot is historical");
    Check(view.estimatedMinutes < 0, "a restored snapshot cannot produce a forecast");
    Check(view.deviceName == measured.deviceName && view.batteryLevel == 42, "keep historical level and name");

    auto nameless = measured;
    nameless.deviceName.clear();
    state.UpdateTelemetry(nameless, now);
    view = state.GetTelemetry(now);
    Check(view.isCharging && !view.lastKnownLevel, "fresh result restores charging");
    Check(view.estimatedMinutes == 87, "fresh charging level estimates time to full");
    Check(view.deviceName == measured.deviceName, "same source keeps the model across a failed name query");

    auto cached = nameless;
    cached.levelFromCache = true;
    cached.chargingFromCache = true;
    state.UpdateTelemetry(cached, now + AppState::kReadingTtlMs);
    view = state.GetTelemetry(now + AppState::kReadingTtlMs);
    Check(!view.isCharging && view.lastKnownLevel, "repeated cached readings cannot keep charging alive");
    Check(view.estimatedMinutes < 0, "cached charging readings cannot turn into a discharge forecast");
    Check(state.LastSuccessUnixMs() == now, "cached percentage does not refresh its measurement time");

    state.UpdateTelemetry(nameless, now + AppState::kReadingTtlMs + 1);
    Check(state.GetTelemetry(now + AppState::kReadingTtlMs + 1).isCharging, "charging returns after reconnect");
    auto statusOnly = nameless;
    statusOnly.batteryLevel = -1;
    statusOnly.levelFromCache = true;
    statusOnly.isCharging = false;
    state.UpdateTelemetry(statusOnly, now + AppState::kReadingTtlMs + 2);
    view = state.GetTelemetry(now + AppState::kReadingTtlMs + 2);
    Check(view.lastKnownLevel && view.batteryLevel == 42 && !view.isCharging, "status-only report keeps the old measurement");
    Check(view.estimatedMinutes < 0, "a fresh status without a fresh percentage cannot produce a forecast");

    auto discharging = nameless;
    discharging.isCharging = false;
    state.UpdateTelemetry(discharging, now + AppState::kReadingTtlMs + 3);
    Check(state.GetTelemetry(now + AppState::kReadingTtlMs + 3).estimatedMinutes == 2394,
          "fresh discharge level estimates time to empty");
    Check(state.GetTelemetry(now + 2 * AppState::kReadingTtlMs + 3).estimatedMinutes < 0,
          "the forecast expires with the underlying measurement");

    nameless.sourceId = L"receiver|hidpp:2";
    state.UpdateTelemetry(nameless, now + 2 * AppState::kReadingTtlMs + 4);
    Check(state.GetTelemetry(now + 2 * AppState::kReadingTtlMs + 4).deviceName.empty(),
          "a different receiver slot cannot inherit the first model");
    state.ClearTelemetry();
    Check(!state.GetTelemetry(now).hasData && state.LastSuccessUnixMs() == 0, "confirmed removal clears the snapshot");

    constexpr std::array<std::uint8_t, 4> request{ 0x11, 0x01, 0x06, 0x17 };
    std::array<std::uint8_t, 7> reply{ 0x11, 0x01, 0x06, 0x17, 42, 0x08, 0x00 };
    Check(LogitechProtocol::MatchesReply(request, reply), "accept a matching HID++ reply");
    reply[3] = 0x00;
    Check(!LogitechProtocol::MatchesReply(request, reply), "reject an unsolicited event for the same feature");
    reply[3] = 0x16;
    Check(!LogitechProtocol::MatchesReply(request, reply), "reject a reply for a different client");
    Check(LogitechProtocol::IsUnifiedCharging(1) && LogitechProtocol::IsUnifiedCharging(2) &&
          LogitechProtocol::IsUnifiedCharging(4) && !LogitechProtocol::IsUnifiedCharging(3) &&
          !LogitechProtocol::IsUnifiedCharging(5) && !LogitechProtocol::IsUnifiedCharging(6),
          "HID++ unified charging includes slow recharge and excludes full/errors");
    Check(!LogitechProtocol::IsLegacyCharging(3) && LogitechProtocol::IsLegacyCharging(4),
          "HID++ legacy full and slow charging have different meanings");

    using LogitechProtocol::BatteryFeature;
    unsigned probes = 0;
    const auto direct = LogitechProtocol::DiscoverBattery([&](BatteryFeature feature)
        -> std::optional<std::uint8_t> {
        ++probes;
        return feature == BatteryFeature::Unified ? 6 : 8;
    }, false);
    Check(direct && direct->feature == BatteryFeature::Unified && direct->index == 6 && probes == 1,
          "direct percentage takes priority over voltage");

    probes = 0;
    const auto sleeping = LogitechProtocol::DiscoverBattery([&](BatteryFeature feature)
        -> std::optional<std::uint8_t> {
        ++probes;
        if (feature == BatteryFeature::Unified) return std::nullopt;
        return feature == BatteryFeature::Voltage ? 8 : 0;
    }, false);
    Check(!sleeping && probes == 1, "a timeout after sleep does not permit voltage fallback");

    const auto probeVoltageOnly = [](BatteryFeature feature) -> std::optional<std::uint8_t> {
        return feature == BatteryFeature::Voltage ? 8 : 0;
    };
    Check(!LogitechProtocol::DiscoverBattery(probeVoltageOnly, true),
          "a device known to report percentage cannot fall back to a voltage estimate");
    const auto voltageOnly = LogitechProtocol::DiscoverBattery(probeVoltageOnly, false);
    Check(voltageOnly && voltageOnly->feature == BatteryFeature::Voltage,
          "genuine voltage-only devices still work");

    Check(Winter::IsMonth(12) && Winter::IsMonth(1) && Winter::IsMonth(2),
          "winter season includes December, January and February");
    Check(!Winter::IsMonth(11) && !Winter::IsMonth(3),
          "winter season starts on December 1 and ends after February");
    return failures == 0 ? 0 : 1;
}
