idf_component_get_property(supplicant wpa_supplicant COMPONENT_LIB)
idf_component_get_property(supplicant_dir wpa_supplicant COMPONENT_DIR)

# Build the SDK's internal TLS client alongside the default EAP client.
set(rsa_client_sources
    ${CMAKE_CURRENT_LIST_DIR}/tls.c
    ${supplicant_dir}/src/tls/asn1.c
    ${supplicant_dir}/src/tls/bignum.c
    ${supplicant_dir}/src/tls/pkcs1.c
    ${supplicant_dir}/src/tls/pkcs5.c
    ${supplicant_dir}/src/tls/pkcs8.c
    ${supplicant_dir}/src/tls/rsa.c
    ${supplicant_dir}/src/tls/tlsv1_client.c
    ${supplicant_dir}/src/tls/tlsv1_client_read.c
    ${supplicant_dir}/src/tls/tlsv1_client_write.c
    ${supplicant_dir}/src/tls/tlsv1_client_ocsp.c
    ${supplicant_dir}/src/tls/tlsv1_common.c
    ${supplicant_dir}/src/tls/tlsv1_cred.c
    ${supplicant_dir}/src/tls/tlsv1_record.c
    ${supplicant_dir}/src/tls/x509v3.c
)
if(CONFIG_ESP_WIFI_MBEDTLS_CRYPTO)
    list(APPEND rsa_client_sources ${supplicant_dir}/src/crypto/crypto_internal-cipher.c)
endif()

set_property(SOURCE ${rsa_client_sources} TARGET_DIRECTORY ${supplicant}
    APPEND PROPERTY COMPILE_DEFINITIONS CONFIG_TLSV12 CONFIG_TLSV11)
target_sources(${supplicant} PRIVATE ${rsa_client_sources})

foreach(symbol IN ITEMS
    mbedtls_ssl_handshake_step
    tlsv1_client_process_handshake
    tls_connection_init tls_connection_set_params tls_connection_deinit
    tls_connection_handshake tls_connection_encrypt tls_connection_decrypt
    tls_connection_export_key tls_connection_get_random tls_connection_get_failed
    tls_connection_established tls_connection_resumed tls_connection_shutdown
    tls_get_version tls_get_cipher
)
    target_link_options(${CMAKE_PROJECT_NAME}.elf PRIVATE "-Wl,--wrap=${symbol}")
endforeach()
