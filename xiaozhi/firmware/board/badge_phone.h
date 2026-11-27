#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

struct ble_gap_event;
struct ble_hs_adv_fields;

namespace BadgePhone {
bool Initialize();
void SetEnabled(bool enabled);
void Deinitialize();
void AdvertiseService(ble_hs_adv_fields& fields);
int HandleEvent(const ble_gap_event& event);
void Reset();
void AllowPairing();
std::optional<uint32_t> PairingCode();

uint32_t Revision();
bool Send(std::span<const uint8_t> bytes);
size_t Read(std::span<uint8_t> bytes);
void Poll();
}  // namespace BadgePhone
