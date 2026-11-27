#include "includes.h"

#include <stdatomic.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/oid.h>
#include <mbedtls/ssl.h>
#include <psa/crypto.h>

#include "common.h"
#include "crypto/tls.h"
#include "tls/tlsv1_client.h"
#include "tls/tlsv1_common.h"
#include "tls/tlsv1_cred.h"
#include "tls/tlsv1_record.h"
#include "tls/tlsv1_client_i.h"
#include "tls.h"

static atomic_bool pinned_rsa;
static atomic_int peer_alert;
static atomic_int rsa_peer_alert;
static atomic_int rsa_client_alert;
static atomic_int rsa_last_state;
static atomic_int rsa_server_version;
static atomic_bool tunnel_established;
static _Atomic(const char *) eap_stage;
static _Atomic(TaskHandle_t) default_handshake_task;
// The badge's station has one outer PEAP TLS connection at a time.
static struct tlsv1_client *rsa_client;

bool badge_eap_is_leaf(const mbedtls_x509_crt *certificate)
{
    if (!certificate || !certificate->raw.len || certificate->next) {
        return false;
    }
    const int ca = mbedtls_x509_crt_get_ca_istrue(certificate);
    // A parsed end-entity certificate can omit Basic Constraints.
    return ca == 0 || ca == MBEDTLS_ERR_X509_INVALID_EXTENSIONS;
}

void badge_eap_prepare(bool use_pinned_rsa)
{
    peer_alert = 0;
    rsa_peer_alert = 0;
    rsa_client_alert = 0;
    rsa_last_state = -1;
    rsa_server_version = 0;
    tunnel_established = false;
    eap_stage = use_pinned_rsa ? "rsa_retry" : "tls";
    pinned_rsa = use_pinned_rsa;
}

int badge_eap_peer_alert(void)
{
    return peer_alert;
}

struct badge_eap_rsa_trace badge_eap_get_rsa_trace(void)
{
    return (struct badge_eap_rsa_trace){rsa_peer_alert, rsa_client_alert, rsa_last_state,
                                       rsa_server_version};
}

const char *badge_eap_stage(void)
{
    return eap_stage;
}

bool badge_eap_tunnel_established(void)
{
    return tunnel_established;
}

static bool is_rsa_client(const struct tls_connection *conn)
{
    return conn && (const void *)conn == (const void *)rsa_client;
}

static int verify_pinned_leaf(void *anchor, mbedtls_x509_crt *cert, int depth, uint32_t *flags)
{
    if (depth == 0 && cert == anchor) {
        *flags &= ~(uint32_t)MBEDTLS_X509_BADCERT_NOT_TRUSTED;
    }
    return 0;
}

static int configure_rsa_client(const struct tls_connection_params *params)
{
    if (!params || !params->ca_cert_blob || !params->ca_cert_blob_len ||
        !params->domain_match || !params->domain_match[0]) {
        return -1;
    }

    mbedtls_x509_crt certificate;
    mbedtls_x509_crt_init(&certificate);
    uint32_t flags = 0;
    uint8_t digest[32];
    size_t digest_length = 0;
    const bool valid =
        mbedtls_x509_crt_parse(&certificate, params->ca_cert_blob, params->ca_cert_blob_len) == 0 &&
        badge_eap_is_leaf(&certificate) &&
        mbedtls_x509_crt_verify(&certificate, &certificate, NULL, params->domain_match, &flags,
                                verify_pinned_leaf, &certificate) == 0 && flags == 0 &&
        mbedtls_x509_crt_check_key_usage(&certificate, MBEDTLS_X509_KU_KEY_ENCIPHERMENT) == 0 &&
        mbedtls_x509_crt_check_extended_key_usage(&certificate, MBEDTLS_OID_SERVER_AUTH,
                                                 MBEDTLS_OID_SIZE(MBEDTLS_OID_SERVER_AUTH)) == 0 &&
        psa_hash_compute(PSA_ALG_SHA_256, certificate.raw.p, certificate.raw.len,
                         digest, sizeof(digest), &digest_length) == PSA_SUCCESS &&
        digest_length == sizeof(digest);
    mbedtls_x509_crt_free(&certificate);
    if (!valid) {
        return -1;
    }

    char pin[sizeof("hash://server/sha256/") + 2 * sizeof(digest)] = "hash://server/sha256/";
    wpa_snprintf_hex(pin + sizeof("hash://server/sha256/") - 1, 2 * sizeof(digest) + 1,
                     digest, sizeof(digest));
    struct tlsv1_credentials *credential = tlsv1_cred_alloc();
    if (!credential) {
        return -1;
    }
    if (tlsv1_set_ca_cert(credential, pin, NULL, 0, NULL) != 0 ||
        tlsv1_client_set_cred(rsa_client, credential) != 0) {
        tlsv1_cred_free(credential);
        return -1;
    }

    tlsv1_client_set_flags(rsa_client, TLS_CONN_DISABLE_SESSION_TICKET);
    rsa_client->cipher_suites[0] = TLS_RSA_WITH_AES_256_CBC_SHA;
    rsa_client->num_cipher_suites = 1;
    return 0;
}

struct tls_connection *__real_tls_connection_init(void *ctx);
struct tls_connection *__wrap_tls_connection_init(void *ctx)
{
    if (!pinned_rsa) {
        return __real_tls_connection_init(ctx);
    }
    if (rsa_client) {
        eap_stage = "rsa_init_failed";
        return NULL;
    }
    rsa_client = tlsv1_client_init();
    if (!rsa_client) {
        eap_stage = "rsa_init_failed";
    }
    return (struct tls_connection *)rsa_client;
}

int __real_tls_connection_set_params(void *ctx, struct tls_connection *conn,
                                     const struct tls_connection_params *params);
int __wrap_tls_connection_set_params(void *ctx, struct tls_connection *conn,
                                     const struct tls_connection_params *params)
{
    if (!is_rsa_client(conn)) {
        return __real_tls_connection_set_params(ctx, conn, params);
    }
    const int result = configure_rsa_client(params);
    eap_stage = result == 0 ? "rsa_ready" : "rsa_config_failed";
    return result;
}

void __real_tls_connection_deinit(void *ctx, struct tls_connection *conn);
void __wrap_tls_connection_deinit(void *ctx, struct tls_connection *conn)
{
    if (!is_rsa_client(conn)) {
        __real_tls_connection_deinit(ctx, conn);
        return;
    }
    tlsv1_client_deinit(rsa_client);
    rsa_client = NULL;
}

int __real_mbedtls_ssl_handshake_step(mbedtls_ssl_context *ssl);
int __wrap_mbedtls_ssl_handshake_step(mbedtls_ssl_context *ssl)
{
    const int result = __real_mbedtls_ssl_handshake_step(ssl);
    if (result == MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE &&
        default_handshake_task == xTaskGetCurrentTaskHandle()) {
        peer_alert = mbedtls_ssl_get_fatal_alert(ssl);
        eap_stage = "tls_peer_alert";
    }
    return result;
}

static struct wpabuf *wrap_owned_buffer(uint8_t *data, size_t length)
{
    if (!data) {
        return NULL;
    }
    struct wpabuf *buffer = wpabuf_alloc_ext_data(data, length);
    if (!buffer) {
        os_free(data);
    }
    return buffer;
}

int __real_tlsv1_client_process_handshake(struct tlsv1_client *client, u8 type, const u8 *data,
                                          size_t *length, u8 **output, size_t *output_length);
int __wrap_tlsv1_client_process_handshake(struct tlsv1_client *client, u8 type, const u8 *data,
                                          size_t *length, u8 **output, size_t *output_length)
{
    if (client == rsa_client) {
        if (client->state != FAILED) {
            rsa_last_state = client->state;
        }
        if (type == TLS_CONTENT_TYPE_ALERT && *length >= 2 && data[0] == TLS_ALERT_LEVEL_FATAL) {
            rsa_peer_alert = data[1];
        }
        if (type == TLS_CONTENT_TYPE_HANDSHAKE && client->state == SERVER_HELLO && *length >= 6 &&
            data[0] == TLS_HANDSHAKE_TYPE_SERVER_HELLO) {
            rsa_server_version = WPA_GET_BE16(data + 4);
        }
    }
    return __real_tlsv1_client_process_handshake(client, type, data, length, output, output_length);
}

struct wpabuf *__real_tls_connection_handshake(void *ctx, struct tls_connection *conn,
                                               const struct wpabuf *input, struct wpabuf **application);
int __real_tls_connection_established(void *ctx, struct tls_connection *conn);
struct wpabuf *__wrap_tls_connection_handshake(void *ctx, struct tls_connection *conn,
                                               const struct wpabuf *input, struct wpabuf **application)
{
    if (!is_rsa_client(conn)) {
        default_handshake_task = xTaskGetCurrentTaskHandle();
        struct wpabuf *response = __real_tls_connection_handshake(ctx, conn, input, application);
        default_handshake_task = NULL;
        if (__real_tls_connection_established(ctx, conn)) {
            tunnel_established = true;
            eap_stage = "tls_established";
        }
        return response;
    }

    size_t response_length = 0;
    size_t application_length = 0;
    uint8_t *application_data = NULL;
    const bool sending_hello = rsa_client->state == CLIENT_HELLO;
    int need_more_data = 0;
    uint8_t *response = tlsv1_client_handshake(rsa_client,
                                              input ? wpabuf_head(input) : NULL,
                                              input ? wpabuf_len(input) : 0,
                                              &response_length, &application_data, &application_length,
                                              &need_more_data);
    if (need_more_data && !response) {
        response = os_zalloc(1);
    }
    if (sending_hello && response && response_length >= TLS_RECORD_HEADER_LEN) {
        // The handshake still advertises the highest supported version.
        WPA_PUT_BE16(response + 1, TLS_VERSION_1);
    }
    struct wpabuf *output = wrap_owned_buffer(response, response_length);
    if (output && application) {
        *application = wrap_owned_buffer(application_data, application_length);
    } else {
        os_free(application_data);
    }
    if (tlsv1_client_established(rsa_client)) {
        tunnel_established = true;
        eap_stage = "rsa_established";
    } else if (rsa_client->state == FAILED) {
        rsa_client_alert = rsa_client->alert_description;
        eap_stage = "rsa_handshake_failed";
    } else if (sending_hello) {
        eap_stage = output ? "rsa_client_hello" : "rsa_hello_failed";
    }
    return output;
}

struct wpabuf *__real_tls_connection_encrypt(void *ctx, struct tls_connection *conn,
                                             const struct wpabuf *input);
struct wpabuf *__wrap_tls_connection_encrypt(void *ctx, struct tls_connection *conn,
                                             const struct wpabuf *input)
{
    if (!is_rsa_client(conn)) {
        return __real_tls_connection_encrypt(ctx, conn, input);
    }
    struct wpabuf *buffer = wpabuf_alloc(wpabuf_len(input) + 300);
    if (!buffer) {
        return NULL;
    }
    const int size = tlsv1_client_encrypt(rsa_client, wpabuf_head(input), wpabuf_len(input),
                                         wpabuf_mhead(buffer), wpabuf_size(buffer));
    if (size < 0) {
        wpabuf_free(buffer);
        return NULL;
    }
    wpabuf_put(buffer, size);
    return buffer;
}

struct wpabuf *__real_tls_connection_decrypt(void *ctx, struct tls_connection *conn,
                                             const struct wpabuf *input);
struct wpabuf *__wrap_tls_connection_decrypt(void *ctx, struct tls_connection *conn,
                                             const struct wpabuf *input)
{
    if (!is_rsa_client(conn)) {
        return __real_tls_connection_decrypt(ctx, conn, input);
    }
    return tlsv1_client_decrypt(rsa_client, wpabuf_head(input), wpabuf_len(input), NULL);
}

int __real_tls_connection_export_key(void *ctx, struct tls_connection *conn, const char *label,
                                     const u8 *context, size_t context_length, u8 *out, size_t out_length);
int __wrap_tls_connection_export_key(void *ctx, struct tls_connection *conn, const char *label,
                                     const u8 *context, size_t context_length, u8 *out, size_t out_length)
{
    if (!is_rsa_client(conn)) {
        return __real_tls_connection_export_key(ctx, conn, label, context, context_length, out, out_length);
    }
    return tlsv1_client_prf(rsa_client, label, context, context_length, 0, out, out_length);
}

#define FORWARD_TLS_STATUS(name, legacy)                                   \
    int __real_##name(void *ctx, struct tls_connection *conn);              \
    int __wrap_##name(void *ctx, struct tls_connection *conn)               \
    {                                                                     \
        return is_rsa_client(conn) ? (legacy) : __real_##name(ctx, conn);    \
    }

FORWARD_TLS_STATUS(tls_connection_established, tlsv1_client_established(rsa_client))
FORWARD_TLS_STATUS(tls_connection_resumed, tlsv1_client_resumed(rsa_client))
FORWARD_TLS_STATUS(tls_connection_shutdown, tlsv1_client_shutdown(rsa_client))
FORWARD_TLS_STATUS(tls_connection_get_failed, rsa_client->state == FAILED)

int __real_tls_connection_get_random(void *ctx, struct tls_connection *conn, struct tls_random *random);
int __wrap_tls_connection_get_random(void *ctx, struct tls_connection *conn, struct tls_random *random)
{
    return is_rsa_client(conn) ? tlsv1_client_get_random(rsa_client, random)
                               : __real_tls_connection_get_random(ctx, conn, random);
}

int __real_tls_get_version(void *ctx, struct tls_connection *conn, char *buffer, size_t length);
int __wrap_tls_get_version(void *ctx, struct tls_connection *conn, char *buffer, size_t length)
{
    return is_rsa_client(conn) ? tlsv1_client_get_version(rsa_client, buffer, length)
                               : __real_tls_get_version(ctx, conn, buffer, length);
}

int __real_tls_get_cipher(void *ctx, struct tls_connection *conn, char *buffer, size_t length);
int __wrap_tls_get_cipher(void *ctx, struct tls_connection *conn, char *buffer, size_t length)
{
    return is_rsa_client(conn) ? tlsv1_client_get_cipher(rsa_client, buffer, length)
                               : __real_tls_get_cipher(ctx, conn, buffer, length);
}
