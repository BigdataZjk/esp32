#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct mbedtls_x509_crt;

struct badge_eap_rsa_trace {
    int peer_alert;
    int client_alert;
    int last_state;
    int server_version;
};

bool badge_eap_is_leaf(const struct mbedtls_x509_crt *certificate);
void badge_eap_prepare(bool use_pinned_rsa);
int badge_eap_peer_alert(void);
struct badge_eap_rsa_trace badge_eap_get_rsa_trace(void);
const char *badge_eap_stage(void);
bool badge_eap_tunnel_established(void);

#ifdef __cplusplus
}
#endif
