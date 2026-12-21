/* ============================================================================
 * farfa_mbedtls_config.h -- Mbed TLS 3.6 configuration for the FarfaOS kernel
 *
 * A TLS 1.3 and 1.2 client (HTTPS for the browser). TLS 1.3: ephemeral
 * ECDHE, AES-GCM and ChaCha20-Poly1305, through Mbed TLS's PSA crypto layer.
 * TLS 1.2: ECDHE with RSA or ECDSA certificates, plain RSA key exchange for
 * old servers, AES-GCM, ChaCha20-Poly1305 and AES-CBC. No file system, no
 * sockets, no libc: the glue in src/kernel/net/tls.c gives it memory,
 * randomness (the kernel CSPRNG, also for PSA), locks (kernel mutexes, for
 * PSA's key slots shared by parallel connections), the time, and TCP.
 * ============================================================================ */
#ifndef FARFA_MBEDTLS_CONFIG_H
#define FARFA_MBEDTLS_CONFIG_H

/* --- platform --- */
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_NO_UDBL_DIVISION          /* no __udivti3 in the kernel */
#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_MEMORY
#define MBEDTLS_PLATFORM_NO_STD_FUNCTIONS
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_DEPRECATED_REMOVED
#define MBEDTLS_PLATFORM_CALLOC_MACRO    farfa_tls_calloc
#define MBEDTLS_PLATFORM_FREE_MACRO      farfa_tls_free
#define MBEDTLS_PLATFORM_SNPRINTF_MACRO  snprintf
#define MBEDTLS_PLATFORM_VSNPRINTF_MACRO vsnprintf
void *farfa_tls_calloc(unsigned long n, unsigned long size);
void  farfa_tls_free(void *p);

/* the clock (certificate dates): the kernel's UTC seconds */
#define MBEDTLS_HAVE_TIME
#define MBEDTLS_HAVE_TIME_DATE
#define MBEDTLS_PLATFORM_TIME_TYPE_MACRO long long
#define MBEDTLS_PLATFORM_TIME_MACRO      farfa_tls_time
#define MBEDTLS_PLATFORM_GMTIME_R_ALT
#define MBEDTLS_PLATFORM_MS_TIME_ALT
long long farfa_tls_time(long long *t);

/* --- symmetric crypto and hashes --- */
#define MBEDTLS_AES_C
#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_GCM_C
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C
#define MBEDTLS_CIPHER_C
#define MBEDTLS_CIPHER_MODE_CBC
#define MBEDTLS_CIPHER_PADDING_PKCS7
#define MBEDTLS_MD_C
#define MBEDTLS_SHA1_C
#define MBEDTLS_SHA224_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA384_C
#define MBEDTLS_SHA512_C

/* --- public key --- */
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_DP_SECP521R1_ENABLED
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_RSA_C
#define MBEDTLS_PKCS1_V15
#define MBEDTLS_PKCS1_V21
#define MBEDTLS_OID_C
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C
#define MBEDTLS_X509_REMOVE_INFO
#define MBEDTLS_X509_RSASSA_PSS_SUPPORT       /* TLS 1.3 servers with RSA keys sign with PSS */

/* --- PSA crypto (required by TLS 1.3) --- */
#define MBEDTLS_PSA_CRYPTO_C
#define MBEDTLS_PSA_CRYPTO_EXTERNAL_RNG       /* mbedtls_psa_external_get_random() in tls.c */
#define MBEDTLS_THREADING_C
#define MBEDTLS_THREADING_ALT                 /* kernel mutexes, see threading_alt.h */
#define MBEDTLS_HKDF_C

/* --- TLS --- */
#define MBEDTLS_SSL_PROTO_TLS1_3
#define MBEDTLS_SSL_TLS1_3_COMPATIBILITY_MODE
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE     /* required by TLS 1.3 */
#define MBEDTLS_SSL_TLS1_3_KEY_EXCHANGE_MODE_EPHEMERAL_ENABLED
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_RSA_ENABLED
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_EXTENDED_MASTER_SECRET
#define MBEDTLS_SSL_ENCRYPT_THEN_MAC
#define MBEDTLS_SSL_ALPN
#define MBEDTLS_SSL_IN_CONTENT_LEN  16384   /* servers send full 16 KiB records */
#define MBEDTLS_SSL_OUT_CONTENT_LEN 4096

#endif
