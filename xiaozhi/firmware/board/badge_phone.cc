#include <sdkconfig.h>

#if CONFIG_WAVESHARE_1_75C_MAC_BRIDGE
#include "badge_phone.h"

#include "application.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <mutex>

#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/stream_buffer.h>
#include <host/ble_hs.h>
#include <nimble/nimble_port.h>

extern "C" void ble_store_config_init(void);

namespace BadgePhone {
namespace {
constexpr uint16_t kNoConnection = BLE_HS_CONN_HANDLE_NONE;
constexpr size_t kQueueSize = 4096;
constexpr ble_uuid128_t kService = BLE_UUID128_INIT(0x5c, 0x17, 0x20, 0x17, 0xf3, 0x2d, 0xcb, 0x9a,
                                          0xa1, 0x47, 0x19, 0x3a, 0x00, 0x38, 0x6e, 0x2f);
constexpr ble_uuid128_t kWrite = BLE_UUID128_INIT(0x5c, 0x17, 0x20, 0x17, 0xf3, 0x2d, 0xcb, 0x9a,
                                        0xa1, 0x47, 0x19, 0x3a, 0x01, 0x38, 0x6e, 0x2f);
constexpr ble_uuid128_t kNotify = BLE_UUID128_INIT(0x5c, 0x17, 0x20, 0x17, 0xf3, 0x2d, 0xcb, 0x9a,
                                         0xa1, 0x47, 0x19, 0x3a, 0x02, 0x38, 0x6e, 0x2f);

std::mutex mutex;
StreamBufferHandle_t tx = nullptr;
StreamBufferHandle_t rx = nullptr;
StaticStreamBuffer_t tx_buffer;
StaticStreamBuffer_t rx_buffer;
ble_npl_event pump;
uint16_t notify_handle;
uint16_t subscribed = kNoConnection;
uint16_t authenticated = kNoConnection;
std::atomic<uint32_t> revision{0};
int64_t pairing_until;
uint32_t passkey;
std::array<uint8_t, 244> pending;
size_t pending_size;
bool enabled = false;

void ResetConnection() {
    subscribed = kNoConnection;
    authenticated = kNoConnection;
    pending_size = 0;
    if (tx && rx) {
        xStreamBufferReset(tx);
        xStreamBufferReset(rx);
    }
    ++revision;
}

bool Secure(uint16_t connection) {
    ble_gap_conn_desc peer{};
    return ble_gap_conn_find(connection, &peer) == 0 && peer.sec_state.encrypted &&
           peer.sec_state.authenticated && peer.sec_state.key_size == 16;
}

int Receive(uint16_t connection, uint16_t, ble_gatt_access_ctxt* context, void*) {
    if (context->op != BLE_GATT_ACCESS_OP_WRITE_CHR || !Secure(connection)) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }
    std::array<uint8_t, BLE_ATT_ATTR_MAX_LEN> bytes;
    uint16_t size;
    if (ble_hs_mbuf_to_flat(context->om, bytes.data(), bytes.size(), &size) != 0 || !size) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    {
        std::lock_guard lock(mutex);
        if (!enabled || subscribed != connection) {
            return BLE_ATT_ERR_UNLIKELY;
        }
        if (xStreamBufferSpacesAvailable(rx) < size) {
            return BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        authenticated = connection;
        pairing_until = 0;
        xStreamBufferSend(rx, bytes.data(), size, 0);
    }
    Application::GetInstance().NotifyProtocolPending();
    return 0;
}

int NotifyOnly(uint16_t, uint16_t, ble_gatt_access_ctxt*, void*) {
    return BLE_ATT_ERR_READ_NOT_PERMITTED;
}

void Flush(ble_npl_event*) {
    for (int chunk = 0; chunk < 4; ++chunk) {
        uint16_t connection;
        {
            std::lock_guard lock(mutex);
            connection = authenticated;
        }
        if (connection == kNoConnection || !Secure(connection)) {
            return;
        }
        const auto length = std::min<size_t>(ble_att_mtu(connection) - 3, pending.size());
        os_mbuf* data;
        {
            std::lock_guard lock(mutex);
            if (!pending_size) {
                pending_size = xStreamBufferReceive(tx, pending.data(), length, 0);
            }
            if (!pending_size) {
                return;
            }
            data = ble_hs_mbuf_from_flat(pending.data(), pending_size);
        }
        if (!data) {
            return;
        }
        const int result = ble_gatts_notify_custom(connection, notify_handle, data);
        if (result == BLE_HS_ENOMEM || result == BLE_HS_EAGAIN || result == BLE_HS_EBUSY) {
            return;
        }
        if (result != 0) {
            ble_gap_terminate(connection, BLE_ERR_REM_USER_CONN_TERM);
            return;
        }
        std::lock_guard lock(mutex);
        pending_size = 0;
    }
}
}  // namespace

bool Initialize() {
    std::lock_guard lock(mutex);
    static const ble_gatt_chr_def characteristics[] = {
        {.uuid = &kWrite.u,
         .access_cb = Receive,
         .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | BLE_GATT_CHR_F_WRITE_AUTHEN,
         .min_key_size = 16},
        {.uuid = &kNotify.u,
         .access_cb = NotifyOnly,
         .flags = BLE_GATT_CHR_F_NOTIFY,
         .val_handle = &notify_handle},
        {},
    };
    static const ble_gatt_svc_def services[] = {
        {.type = BLE_GATT_SVC_TYPE_PRIMARY, .uuid = &kService.u, .characteristics = characteristics},
        {},
    };
    if (ble_gatts_count_cfg(services) != 0 || ble_gatts_add_svcs(services) != 0) {
        return false;
    }
    if (!tx) {
        auto* buffers = static_cast<uint8_t*>(heap_caps_malloc(2 * kQueueSize, MALLOC_CAP_SPIRAM));
        if (!buffers) {
            return false;
        }
        tx = xStreamBufferCreateStatic(kQueueSize, 1, buffers, &tx_buffer);
        rx = xStreamBufferCreateStatic(kQueueSize, 1, buffers + kQueueSize, &rx_buffer);
    }
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_DISP_ONLY;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist |= BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist |= BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_store_config_init();
    ble_npl_event_init(&pump, Flush, nullptr);
    return true;
}

void SetEnabled(bool active) {
    std::lock_guard lock(mutex);
    enabled = active && tx;
    if (!enabled) {
        pairing_until = 0;
        ResetConnection();
    }
}

void Deinitialize() {
    std::lock_guard lock(mutex);
    ble_npl_event_deinit(&pump);
}

void AdvertiseService(ble_hs_adv_fields& fields) {
    std::lock_guard lock(mutex);
    if (enabled) {
        fields.uuids128 = &kService;
        fields.num_uuids128 = 1;
        fields.uuids128_is_complete = 1;
    }
}

int HandleEvent(const ble_gap_event& event) {
    switch (event.type) {
        case BLE_GAP_EVENT_SUBSCRIBE:
            if (event.subscribe.attr_handle == notify_handle) {
                std::lock_guard lock(mutex);
                if (event.subscribe.cur_notify && enabled) {
                    subscribed = event.subscribe.conn_handle;
                } else if (subscribed == event.subscribe.conn_handle) {
                    ResetConnection();
                }
            }
            break;
        case BLE_GAP_EVENT_DISCONNECT:
            Reset();
            break;
        case BLE_GAP_EVENT_PASSKEY_ACTION:
            if (const auto code = PairingCode(); code && event.passkey.params.action == BLE_SM_IOACT_DISP) {
                ble_sm_io input{};
                input.action = BLE_SM_IOACT_DISP;
                input.passkey = *code;
                return ble_sm_inject_io(event.passkey.conn_handle, &input);
            }
            ble_gap_terminate(event.passkey.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
            break;
        case BLE_GAP_EVENT_REPEAT_PAIRING: {
            ble_gap_conn_desc peer{};
            if (PairingCode() && ble_gap_conn_find(event.repeat_pairing.conn_handle, &peer) == 0 &&
                ble_store_util_delete_peer(&peer.peer_id_addr) == 0) {
                return BLE_GAP_REPEAT_PAIRING_RETRY;
            }
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        default:
            break;
    }
    return 0;
}

void Reset() {
    std::lock_guard lock(mutex);
    ResetConnection();
}

void AllowPairing() {
    std::lock_guard lock(mutex);
    if (enabled) {
        passkey = 100000 + esp_random() % 900000;
        pairing_until = esp_timer_get_time() + 90000000;
    }
}

std::optional<uint32_t> PairingCode() {
    std::lock_guard lock(mutex);
    if (esp_timer_get_time() < pairing_until) {
        return passkey;
    }
    return std::nullopt;
}

uint32_t Revision() { return revision; }

bool Send(std::span<const uint8_t> bytes) {
    std::lock_guard lock(mutex);
    return enabled && authenticated != kNoConnection &&
           xStreamBufferSpacesAvailable(tx) >= bytes.size() &&
           xStreamBufferSend(tx, bytes.data(), bytes.size(), 0) == bytes.size();
}

size_t Read(std::span<uint8_t> bytes) {
    std::lock_guard lock(mutex);
    return enabled && authenticated != kNoConnection
               ? xStreamBufferReceive(rx, bytes.data(), bytes.size(), 0)
               : 0;
}

void Poll() {
    std::lock_guard lock(mutex);
    if (enabled && authenticated != kNoConnection && (pending_size || !xStreamBufferIsEmpty(tx))) {
        ble_npl_eventq_put(nimble_port_get_dflt_eventq(), &pump);
    }
}
}  // namespace BadgePhone
#endif
