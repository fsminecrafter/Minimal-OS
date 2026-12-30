#ifndef NET_TLS13_H
#define NET_TLS13_H

#include <stdint.h>
#include <stdbool.h>
#include "net/tcp.h"
#include "minimaSSL/x509.h"

/*
 * TLS 1.3 client for HTTPS: TLS_AES_128_GCM_SHA256 with X25519.
 *
 * tls13_connect() authenticates the server. The certificate chain must lead
 * to a trusted root (MinimaSSL's list of Mozilla's roots), be in date and
 * match `host`, and CertificateVerify must be signed with its key. If any
 * of that fails there is no connection.
 *
 * Not supported: TLS 1.2, HelloRetryRequest, resumption, client
 * certificates, revocation checks.
 */
typedef struct tls13_client tls13_client_t;

typedef struct {
    const char* stage;      // what went wrong, for people; never NULL
    mssl_result cert;       // not MSSL_OK: the server's identity was the problem
} tls13_error_t;

tls13_client_t* tls13_connect(uint32_t ip, uint16_t port, const char* host,
                              uint32_t timeout_ms, tls13_error_t* error);

// Does not check who the server is: anyone on the network path can pose as
// it. Only for tests and for users who ask for it by name.
tls13_client_t* tls13_connect_insecure(uint32_t ip, uint16_t port, const char* host,
                                       uint32_t timeout_ms, tls13_error_t* error);

int32_t tls13_send(tls13_client_t* client, const void* data, uint32_t len);
// Bytes read, or -1 when the connection ended, failed or timed out.
int32_t tls13_recv(tls13_client_t* client, void* data, uint32_t cap,
                   uint32_t timeout_ms);
// NULL unless the last tls13_recv() failed because a record was forged or
// broken, rather than because the connection ended.
const char* tls13_recv_error(const tls13_client_t* client);
void tls13_close(tls13_client_t* client);

#endif
