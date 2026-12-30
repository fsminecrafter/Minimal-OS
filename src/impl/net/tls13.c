#include "net/tls13.h"
#include "minimaSSL/tls_gcm.h"
#include "minimaSSL/tls13_kdf.h"
#include "minimaSSL/tls13_verify.h"
#include "x86_64/kcrypto.h"
#include "x86_64/random.h"
#include "x86_64/allocator.h"
#include "x86_64/clock.h"
#include "time.h"
#include "x86_64/scheduler.h"
#include "string.h"
#include "serial.h"

/* Section numbers are those of RFC 8446. */

/* A generated root list with only a test certificate, for tls13_tests and
 * https_test.sh. A normal build never sets this. */
#ifdef TLS13_TEST_ROOTS_FILE
#include TLS13_TEST_ROOTS_FILE
#endif

#define TLS13_MAX_PLAIN    16384u
#define TLS13_MAX_CIPHER   (TLS13_MAX_PLAIN + 256u)     /* 5.2 */
#define TLS13_MAX_MESSAGE  65536u   /* one handshake message, e.g. Certificate */
#define TLS13_TIMEOUT      15000u
#define TLS13_MAX_CERTS    10u
#define TLS13_MAX_HOST     253u

enum { REC_CCS = 20, REC_ALERT = 21, REC_HANDSHAKE = 22, REC_DATA = 23 };
enum {
    HS_CLIENT_HELLO = 1, HS_SERVER_HELLO = 2, HS_NEW_SESSION_TICKET = 4,
    HS_ENCRYPTED_EXTENSIONS = 8, HS_CERTIFICATE = 11, HS_CERTIFICATE_REQUEST = 13,
    HS_CERTIFICATE_VERIFY = 15, HS_FINISHED = 20, HS_KEY_UPDATE = 24
};

/* Record protection for one direction. */
typedef struct {
    uint8_t secret[32];
    uint8_t key[16], iv[12];
    uint64_t seq;
} tls13_keys_t;

struct tls13_client {
    tcp_conn_t* conn;
    tls13_error_t error;
    const char* recv_error;
    uint64_t deadline;                  /* handshake only, 0 = none */
    uint32_t timeout_ms;
    bool established, dead;
    tls13_keys_t tx, rx;
    kcrypto_sha256_ctx transcript;

    /* Handshake messages, joined from records. [hs_off, hs_len) is unread. */
    uint8_t hs[TLS13_MAX_MESSAGE + 4u];
    uint32_t hs_off, hs_len;

    /* The current record, decrypted in place; application data is handed
     * out from [data_off, data_len) before the next one is read. */
    uint8_t record[TLS13_MAX_CIPHER];
    uint32_t data_off, data_len;

    uint8_t out[5 + TLS13_MAX_PLAIN + 1 + 16];
};

static uint32_t be24(const uint8_t* p) { return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | p[2]; }
static uint16_t be16(const uint8_t* p) { return (uint16_t)(((uint16_t)p[0] << 8) | p[1]); }
static void put16(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void put24(uint8_t* p, uint32_t v) { p[0] = (uint8_t)(v >> 16); put16(p + 1, v); }

static bool fail(tls13_client_t* c, const char* stage) {
    c->error.stage = stage;
    return false;
}

static const char* alert_name(uint8_t description) {
    switch (description) {
        case 0:   return "server closed the connection";
        case 40:  return "server alert: handshake failure";
        case 47:  return "server alert: illegal parameter";
        case 50:  return "server alert: decode error";
        case 70:  return "server alert: protocol version";
        case 109: return "server alert: missing extension";
        case 112: return "server alert: unknown host name";
        default:  return "server alert";
    }
}

/* ---- TCP ---------------------------------------------------------------- */

static bool send_all(tcp_conn_t* conn, const uint8_t* p, uint32_t len) {
    uint32_t sent = 0;
    uint64_t last = time_get_uptime_ms();
    while (sent < len) {
        int32_t n = tcp_send(conn, p + sent, len - sent, 5000);
        if (n < 0) return false;
        if (n == 0) {
            if (time_get_uptime_ms() - last > 6000) return false;
            sleep(1);
            continue;
        }
        sent += (uint32_t)n;
        last = time_get_uptime_ms();
    }
    return true;
}

/* Fails when the connection ends or nothing comes for `timeout` ms. Giving up
 * in the middle leaves c->dead set: the place in the stream is lost. */
static bool recv_all(tls13_client_t* c, uint8_t* p, uint32_t len, uint32_t timeout) {
    uint32_t got = 0;
    uint64_t start = time_get_uptime_ms();
    while (got < len) {
        if (got) c->dead = true;        /* until the rest is here, see below */
        /* A server that sends a byte now and then must not hold us forever. */
        if (c->deadline && time_get_uptime_ms() > c->deadline) return false;
        int32_t n = tcp_recv(c->conn, p + got, len - got);
        if (n < 0) return false;
        if (n == 0) {
            if (time_get_uptime_ms() - start > timeout) return false;
            // Yield instead of spinning. Syscalls run with interrupts off,
            // and the uptime clock only moves on cpu0's PIT interrupt, so a
            // spin here never times out and freezes cpu0 until the hang
            // watchdog panics. sleep() lets the timer and other processes run.
            sleep(1);
            continue;
        }
        got += (uint32_t)n;
        start = time_get_uptime_ms();
    }
    c->dead = false;
    return true;
}

/* ---- Records (5) -------------------------------------------------------- */

static void set_keys(tls13_keys_t* k, const uint8_t secret[32]) {
    memmove(k->secret, secret, 32);
    mssl_hkdf_expand_label(k->secret, "key", NULL, 0, k->key, sizeof(k->key));
    mssl_hkdf_expand_label(k->secret, "iv", NULL, 0, k->iv, sizeof(k->iv));
    k->seq = 0;
}

static void next_nonce(tls13_keys_t* k, uint8_t nonce[12]) {
    memcpy(nonce, k->iv, 12);
    for (int i = 0; i < 8; i++) nonce[11 - i] ^= (uint8_t)(k->seq >> (i * 8));
    k->seq++;
}

static bool send_record(tls13_client_t* c, uint8_t type, const uint8_t* data, uint32_t len) {
    if (len > TLS13_MAX_PLAIN) return false;
    uint8_t nonce[12];
    uint32_t inner = len + 1;
    c->out[0] = REC_DATA;
    put16(c->out + 1, 0x0303);
    put16(c->out + 3, inner + 16);
    memcpy(c->out + 5, data, len);
    c->out[5 + len] = type;
    next_nonce(&c->tx, nonce);
    mssl_aes128_gcm_encrypt_aad(c->tx.key, nonce, c->out, 5, c->out + 5, inner,
                                c->out + 5, c->out + 5 + inner);
    return send_all(c->conn, c->out, 5 + inner + 16);
}

/* Reads one record into c->record, still encrypted. */
static bool read_record(tls13_client_t* c, uint8_t header[5], uint32_t* len, uint32_t timeout) {
    if (!recv_all(c, header, 5, timeout)) return fail(c, "no answer from the server");
    *len = be16(header + 3);
    if (header[1] != 3 || *len > TLS13_MAX_CIPHER) return fail(c, "not a TLS record");
    if (!recv_all(c, c->record, *len, timeout)) {
        c->dead = true;
        return fail(c, "record cut off");
    }
    return true;
}

/* Reads and decrypts one record. ChangeCipherSpec, which servers send only
 * for old middleboxes, is skipped during the handshake. */
static bool read_protected(tls13_client_t* c, uint8_t* type, uint32_t* len, uint32_t timeout) {
    uint8_t header[5], nonce[12];
    uint32_t n;
    for (int skipped = 0; ; skipped++) {
        if (!read_record(c, header, &n, timeout)) return false;
        if (header[0] != REC_CCS) break;
        if (c->established || skipped || n != 1 || c->record[0] != 1) {
            c->dead = true;
            return fail(c, "unexpected record");
        }
    }
    if (header[0] != REC_DATA || n < 17) {
        c->dead = true;
        return fail(c, "unexpected record");
    }
    next_nonce(&c->rx, nonce);
    if (!mssl_aes128_gcm_decrypt_aad(c->rx.key, nonce, header, 5, c->record, n - 16,
                                     c->record + n - 16, c->record)) {
        c->dead = true;
        c->recv_error = "record authentication";
        return fail(c, c->recv_error);
    }
    n -= 16;
    while (n && c->record[n - 1] == 0) n--;         /* padding */
    if (!n || n - 1 > TLS13_MAX_PLAIN) {
        c->dead = true;
        return fail(c, "bad record");
    }
    *type = c->record[n - 1];
    *len = n - 1;
    return true;
}

/* ---- Handshake messages (4) --------------------------------------------- */

static bool add_handshake(tls13_client_t* c, uint32_t len) {
    if (c->hs_off) {
        memmove(c->hs, c->hs + c->hs_off, c->hs_len - c->hs_off);
        c->hs_len -= c->hs_off;
        c->hs_off = 0;
    }
    if (!len || len > sizeof(c->hs) - c->hs_len) return fail(c, "handshake message too long");
    memcpy(c->hs + c->hs_len, c->record, len);
    c->hs_len += len;
    return true;
}

/* The next complete message in the buffer, with its 4-byte header. */
static uint8_t* buffered_message(tls13_client_t* c, uint32_t* total) {
    uint32_t have = c->hs_len - c->hs_off;
    uint8_t* m = c->hs + c->hs_off;
    if (have < 4 || have - 4 < be24(m + 1)) return NULL;
    *total = 4 + be24(m + 1);
    c->hs_off += *total;
    return m;
}

/* The next message of the encrypted handshake. It is NOT in the transcript
 * yet: some checks need the hash from before it. */
static uint8_t* next_message(tls13_client_t* c, uint32_t* total) {
    for (;;) {
        uint8_t* m = buffered_message(c, total);
        if (m) return m;
        if (c->hs_len - c->hs_off >= 4 && be24(c->hs + c->hs_off + 1) > TLS13_MAX_MESSAGE) {
            fail(c, "handshake message too long");
            return NULL;
        }
        uint8_t type;
        uint32_t len;
        if (!read_protected(c, &type, &len, c->timeout_ms)) return NULL;
        if (type == REC_ALERT) {
            fail(c, len >= 2 ? alert_name(c->record[1]) : "server alert");
            return NULL;
        }
        if (type != REC_HANDSHAKE) { fail(c, "data before the handshake ended"); return NULL; }
        if (!add_handshake(c, len)) return NULL;
    }
}

static void transcript_hash(const tls13_client_t* c, uint8_t out[32]) {
    kcrypto_sha256_ctx copy = c->transcript;
    kcrypto_sha256_final(&copy, out);
}

static bool is_ipv4(const char* host) {
    for (; *host; host++) if (*host != '.' && (*host < '0' || *host > '9')) return false;
    return true;
}

static bool send_client_hello(tls13_client_t* c, const char* host, uint32_t host_len,
                              const uint8_t public_key[32], uint8_t session_id[32]) {
    uint8_t* const hs = c->out + 5;     /* record header, then the message */
    uint8_t* p = hs + 4;
    put16(p, 0x0303); p += 2;
    random_bytes(p, 32); p += 32;
    random_bytes(session_id, 32);       /* not empty: middlebox mode, D.4 */
    *p++ = 32; memcpy(p, session_id, 32); p += 32;
    put16(p, 2); put16(p + 2, 0x1301); p += 4;      /* TLS_AES_128_GCM_SHA256 */
    *p++ = 1; *p++ = 0;                             /* no compression */

    uint8_t* const ext = p; p += 2;
    if (!is_ipv4(host)) {               /* server_name may not hold an address */
        put16(p, 0x0000); put16(p + 2, host_len + 5); put16(p + 4, host_len + 3);
        p[6] = 0; put16(p + 7, host_len); memcpy(p + 9, host, host_len);
        p += 9 + host_len;
    }
    put16(p, 0x002b); put16(p + 2, 3); p[4] = 2; put16(p + 5, 0x0304); p += 7;
    put16(p, 0x000a); put16(p + 2, 4); put16(p + 4, 2); put16(p + 6, 0x001d); p += 8;
    put16(p, 0x0033); put16(p + 2, 38); put16(p + 4, 36); put16(p + 6, 0x001d);
    put16(p + 8, 32); memcpy(p + 10, public_key, 32); p += 42;
    /* signature_algorithms. The rsa_pkcs1 ones (0x0?01) are for certificates
     * only; CertificateVerify may not use them and we refuse it if it does. */
    static const uint16_t sigs[] = {
        0x0403, 0x0503, 0x0804, 0x0805, 0x0806, 0x0401, 0x0501, 0x0601
    };
    uint32_t count = sizeof(sigs) / sizeof(sigs[0]);
    put16(p, 0x000d); put16(p + 2, 2 + 2 * count); put16(p + 4, 2 * count); p += 6;
    for (uint32_t i = 0; i < count; i++, p += 2) put16(p, sigs[i]);
    put16(ext, (uint32_t)(p - ext) - 2);

    uint32_t len = (uint32_t)(p - hs);
    hs[0] = HS_CLIENT_HELLO;
    put24(hs + 1, len - 4);
    c->out[0] = REC_HANDSHAKE;
    put16(c->out + 1, 0x0301);
    put16(c->out + 3, len);
    kcrypto_sha256_update(&c->transcript, hs, len);
    return send_all(c->conn, c->out, 5 + len) || fail(c, "could not send the request");
}

static bool parse_server_hello(tls13_client_t* c, const uint8_t* m, uint32_t total,
                               const uint8_t session_id[32], uint8_t peer[32]) {
    /* SHA-256("HelloRetryRequest") as the random value marks that message. */
    static const uint8_t retry[32] = {
        0xcf, 0x21, 0xad, 0x74, 0xe5, 0x9a, 0x61, 0x11, 0xbe, 0x1d, 0x8c, 0x02, 0x1e, 0x65, 0xb8, 0x91,
        0xc2, 0xa2, 0x11, 0x16, 0x7a, 0xbb, 0x8c, 0x5e, 0x07, 0x9e, 0x09, 0xe2, 0xc8, 0xa8, 0x33, 0x9c
    };
    const uint8_t *p = m + 4, *end = m + total;
    if (m[0] != HS_SERVER_HELLO) return fail(c, "not a server hello");
    if (end - p < 2 + 32 + 1 + 32 + 2 + 1 + 2) return fail(c, "server does not speak TLS 1.3");
    if (be16(p) != 0x0303) return fail(c, "server does not speak TLS 1.3");
    if (mssl_equal(p + 2, retry, 32)) return fail(c, "server wants another key exchange");
    p += 34;
    if (p[0] != 32 || !mssl_equal(p + 1, session_id, 32))
        return fail(c, "server does not speak TLS 1.3");
    p += 33;
    if (be16(p) != 0x1301 || p[2] != 0) return fail(c, "unsupported cipher");
    p += 3;
    if (be16(p) != (uint32_t)(end - p) - 2) return fail(c, "bad server hello");
    p += 2;
    bool have_version = false, have_key = false;
    while (p < end) {
        if (end - p < 4 || (uint32_t)(end - p) - 4 < be16(p + 2)) return fail(c, "bad server hello");
        uint16_t id = be16(p), len = be16(p + 2);
        p += 4;
        if (id == 0x002b && !have_version && len == 2 && be16(p) == 0x0304) {
            have_version = true;
        } else if (id == 0x0033 && !have_key && len == 36 && be16(p) == 0x001d && be16(p + 2) == 32) {
            memcpy(peer, p + 4, 32);
            have_key = true;
        } else {
            return fail(c, "server does not speak TLS 1.3");
        }
        p += len;
    }
    if (!have_version || !have_key) return fail(c, "server does not speak TLS 1.3");
    return true;
}

static bool read_server_hello(tls13_client_t* c, const uint8_t session_id[32], uint8_t peer[32]) {
    uint32_t total;
    uint8_t* m;
    while (!(m = buffered_message(c, &total))) {
        uint8_t header[5];
        uint32_t len;
        if (!read_record(c, header, &len, c->timeout_ms)) return false;
        if (header[0] == REC_ALERT) return fail(c, len >= 2 ? alert_name(c->record[1]) : "server alert");
        if (header[0] != REC_HANDSHAKE) return fail(c, "not a TLS server");
        if (c->hs_len + len > 4096) return fail(c, "server hello too long");
        if (!add_handshake(c, len)) return false;
    }
    if (!parse_server_hello(c, m, total, session_id, peer)) return false;
    if (c->hs_off != c->hs_len) return fail(c, "data after the server hello");  /* 5.1 */
    kcrypto_sha256_update(&c->transcript, m, total);
    return true;
}

/* ---- Who is the server? (4.4.2, 4.4.3) ---------------------------------- */

static bool cert_fail(tls13_client_t* c, mssl_result r) {
    c->error.cert = r;
    return fail(c, mssl_strerror(r));
}

static bool check_certificate(tls13_client_t* c, const uint8_t* m, uint32_t total,
                              const char* host, mssl_x509* x) {
    const uint8_t *p = m + 4, *end = m + total;
    mssl_cert chain[TLS13_MAX_CERTS];
    uint32_t count = 0;
    if (end - p < 4 || p[0] != 0 || be24(p + 1) != (uint32_t)(end - p) - 4)
        return cert_fail(c, MSSL_ERR_BAD_CERT);
    p += 4;
    while (p < end) {
        if (end - p < 3 || (uint32_t)(end - p) - 3 < be24(p)) return cert_fail(c, MSSL_ERR_BAD_CERT);
        uint32_t len = be24(p);
        if (count == TLS13_MAX_CERTS) return cert_fail(c, MSSL_ERR_BAD_CERT);
        chain[count].der = p + 3;
        chain[count++].len = len;
        p += 3 + len;
        if (end - p < 2 || (uint32_t)(end - p) - 2 < be16(p)) return cert_fail(c, MSSL_ERR_BAD_CERT);
        p += 2 + be16(p);
    }
    if (!x) return true;                /* tls13_connect_insecure() */
#ifdef TLS13_TEST_ROOTS_FILE
    const mssl_root_list* roots = &test_roots;
    serial_write_str("tls13: TEST BUILD, trusting a test certificate\n");
#else
    const mssl_root_list* roots = &mssl_mozilla_roots;
#endif
    mssl_result r = mssl_x509_verify(x, chain, count, host,
                                     clock_realtime_ns() / 1000000000ull, roots);
    return r == MSSL_OK || cert_fail(c, r);
}

static bool check_certificate_verify(tls13_client_t* c, const uint8_t* m, uint32_t total,
                                     const mssl_x509* x) {
    uint8_t hash[32];
    if (total < 9 || be16(m + 6) != total - 8) return cert_fail(c, MSSL_ERR_SIGNATURE);
    if (!x) return true;
    transcript_hash(c, hash);
    mssl_result r = mssl_tls13_verify_signature(x, be16(m + 4), hash, m + 8, total - 8);
    return r == MSSL_OK || cert_fail(c, r);
}

/* ---- The handshake ------------------------------------------------------ */

static void finished_mac(const tls13_client_t* c, const uint8_t secret[32], uint8_t out[32]) {
    uint8_t key[32], hash[32];
    transcript_hash(c, hash);
    mssl_hkdf_expand_label(secret, "finished", NULL, 0, key, 32);
    mssl_hmac_sha256(key, 32, hash, 32, out);
    mssl_cleanse(key, sizeof(key));
}

/* EncryptedExtensions, [CertificateRequest], Certificate, CertificateVerify,
 * Finished: exactly this order. Resumption is never offered, so a server
 * that leaves the certificate out is an impostor, not a shortcut. */
static bool read_server_flight(tls13_client_t* c, const char* host, mssl_x509* x,
                               bool* certificate_wanted) {
    uint8_t expected = HS_ENCRYPTED_EXTENSIONS, mac[32];
    for (;;) {
        uint32_t total;
        uint8_t* m = next_message(c, &total);
        if (!m) return false;
        if (m[0] == HS_CERTIFICATE_REQUEST && expected == HS_CERTIFICATE && !*certificate_wanted) {
            if (total < 5 || m[4] != 0) return fail(c, "bad certificate request");
            *certificate_wanted = true;
        } else if (m[0] != expected) {
            return fail(c, "handshake message out of order");
        } else if (expected == HS_ENCRYPTED_EXTENSIONS) {
            expected = HS_CERTIFICATE;
        } else if (expected == HS_CERTIFICATE) {
            if (!check_certificate(c, m, total, host, x)) return false;
            expected = HS_CERTIFICATE_VERIFY;
        } else if (expected == HS_CERTIFICATE_VERIFY) {
            if (!check_certificate_verify(c, m, total, x)) return false;
            expected = HS_FINISHED;
        } else {
            finished_mac(c, c->rx.secret, mac);
            if (total != 36 || !mssl_equal(mac, m + 4, 32))
                return fail(c, "server finished check");
            if (c->hs_off != c->hs_len) return fail(c, "data after the handshake");
            kcrypto_sha256_update(&c->transcript, m, total);
            return true;
        }
        kcrypto_sha256_update(&c->transcript, m, total);
    }
}

typedef struct {
    uint8_t private_key[32], public_key[32], peer[32], session_id[32];
    uint8_t shared[32], secret[32], derived[32], hash[32];
    uint8_t client_hs[32], server_hs[32], client_app[32], server_app[32];
    uint8_t message[36];
} handshake_t;

static bool handshake(tls13_client_t* c, const char* host, mssl_x509* x, handshake_t* h) {
    static const uint8_t zero[32];
    uint32_t host_len = (uint32_t)strlen(host);
    kcrypto_sha256_init(&c->transcript);
    random_bytes(h->private_key, 32);
    mssl_x25519_public(h->public_key, h->private_key);
    if (!send_client_hello(c, host, host_len, h->public_key, h->session_id)) return false;
    if (!read_server_hello(c, h->session_id, h->peer)) return false;
    if (!mssl_x25519(h->shared, h->private_key, h->peer)) return fail(c, "bad server key");

    /* Key schedule (7.1) */
    uint8_t empty_hash[32];
    kcrypto_sha256(NULL, 0, empty_hash);
    mssl_hkdf_extract(NULL, 0, zero, 32, h->secret);
    mssl_hkdf_expand_label(h->secret, "derived", empty_hash, 32, h->derived, 32);
    mssl_hkdf_extract(h->derived, 32, h->shared, 32, h->secret);
    transcript_hash(c, h->hash);
    mssl_hkdf_expand_label(h->secret, "s hs traffic", h->hash, 32, h->server_hs, 32);
    mssl_hkdf_expand_label(h->secret, "c hs traffic", h->hash, 32, h->client_hs, 32);
    set_keys(&c->rx, h->server_hs);
    set_keys(&c->tx, h->client_hs);

    bool certificate_wanted = false;
    if (!read_server_flight(c, host, x, &certificate_wanted)) {
        if (c->error.cert != MSSL_OK) {
            const uint8_t alert[2] = {2, 42};       /* fatal, bad_certificate */
            send_record(c, REC_ALERT, alert, 2);
        }
        return false;
    }

    transcript_hash(c, h->hash);
    mssl_hkdf_expand_label(h->secret, "derived", empty_hash, 32, h->derived, 32);
    mssl_hkdf_extract(h->derived, 32, zero, 32, h->secret);
    mssl_hkdf_expand_label(h->secret, "c ap traffic", h->hash, 32, h->client_app, 32);
    mssl_hkdf_expand_label(h->secret, "s ap traffic", h->hash, 32, h->server_app, 32);

    if (certificate_wanted) {           /* we have none: an empty list, 4.4.2 */
        static const uint8_t none[8] = {HS_CERTIFICATE, 0, 0, 4, 0, 0, 0, 0};
        kcrypto_sha256_update(&c->transcript, none, sizeof(none));
        if (!send_record(c, REC_HANDSHAKE, none, sizeof(none)))
            return fail(c, "could not finish the handshake");
    }
    h->message[0] = HS_FINISHED;
    put24(h->message + 1, 32);
    finished_mac(c, h->client_hs, h->message + 4);
    if (!send_record(c, REC_HANDSHAKE, h->message, 36))
        return fail(c, "could not finish the handshake");
    set_keys(&c->tx, h->client_app);
    set_keys(&c->rx, h->server_app);
    return true;
}

static tls13_client_t* tls_connect(uint32_t ip, uint16_t port, const char* host,
                               uint32_t timeout_ms, tls13_error_t* error, bool insecure) {
    tls13_error_t ignored;
    if (!error) error = &ignored;
    error->cert = MSSL_OK;
    error->stage = "bad host name";
    /* Copied first: `host` can be a program's memory, which may change. */
    char name[TLS13_MAX_HOST + 1u];
    uint32_t length = 0;
    while (host && length < TLS13_MAX_HOST && host[length]) {
        name[length] = host[length];
        length++;
    }
    name[length] = 0;
    if (!length || host[length]) return NULL;

    /* These are too big for a 32 KiB kernel stack. */
    error->stage = "out of memory";
    tls13_client_t* c = (tls13_client_t*)alloc(sizeof(*c));
    handshake_t* h = (handshake_t*)alloc(sizeof(*h));
    mssl_x509* x = insecure ? NULL : (mssl_x509*)alloc(sizeof(*x));
    if (c && h && (x || insecure)) {
        memset(c, 0, sizeof(*c));
        memset(h, 0, sizeof(*h));
        c->error.stage = "TCP connection failed";
        c->timeout_ms = timeout_ms ? timeout_ms : TLS13_TIMEOUT;
        c->conn = tcp_connect(ip, port, timeout_ms ? timeout_ms : 5000);
        c->deadline = time_get_uptime_ms() + 2u * (uint64_t)c->timeout_ms;
        c->established = c->conn && handshake(c, name, x, h);
        c->deadline = 0;
        *error = c->error;
    }
    if (h) { mssl_cleanse(h, sizeof(*h)); free_mem(h); }
    if (x) free_mem(x);
    if (c && c->established) {
        error->stage = "connected";
        serial_write_str(insecure ? "tls13: connected, server NOT checked\n"
                                  : "tls13: connected, server checked\n");
        return c;
    }
    serial_write_str("tls13: ");
    serial_write_str(error->stage);
    serial_write_str("\n");
    if (c && c->conn) tls13_close(c);
    else if (c) free_mem(c);
    return NULL;
}

tls13_client_t* tls13_connect(uint32_t ip, uint16_t port, const char* host,
                              uint32_t timeout_ms, tls13_error_t* error) {
    return tls_connect(ip, port, host, timeout_ms, error, false);
}

tls13_client_t* tls13_connect_insecure(uint32_t ip, uint16_t port, const char* host,
                                       uint32_t timeout_ms, tls13_error_t* error) {
    return tls_connect(ip, port, host, timeout_ms, error, true);
}

/* ---- Application data --------------------------------------------------- */

int32_t tls13_send(tls13_client_t* c, const void* data, uint32_t len) {
    if (!c || !c->established || c->dead || !data || len > TLS13_MAX_PLAIN) return -1;
    if (!send_record(c, REC_DATA, (const uint8_t*)data, len)) {
        c->dead = true;                 /* half a record may be on the wire */
        return -1;
    }
    return (int32_t)len;
}

static void update_keys(tls13_keys_t* k) {          /* 7.2 */
    uint8_t next[32];
    mssl_hkdf_expand_label(k->secret, "traffic upd", NULL, 0, next, 32);
    set_keys(k, next);
    mssl_cleanse(next, sizeof(next));
}

/* Session tickets are ignored; KeyUpdate changes the keys (4.6). */
static bool post_handshake(tls13_client_t* c, uint32_t len) {
    if (!add_handshake(c, len)) return false;
    uint32_t total;
    uint8_t* m;
    while ((m = buffered_message(c, &total))) {
        if (m[0] == HS_NEW_SESSION_TICKET) continue;
        if (m[0] != HS_KEY_UPDATE || total != 5 || m[4] > 1 || c->hs_off != c->hs_len)
            return fail(c, "unexpected handshake message");
        bool answer = m[4] == 1;
        update_keys(&c->rx);
        if (answer) {
            static const uint8_t update[5] = {HS_KEY_UPDATE, 0, 0, 1, 0};
            if (!send_record(c, REC_HANDSHAKE, update, sizeof(update))) return false;
            update_keys(&c->tx);
        }
    }
    return true;
}

int32_t tls13_recv(tls13_client_t* c, void* data, uint32_t cap, uint32_t timeout) {
    if (!c || !c->established || !data || cap == 0) return -1;
    while (c->data_off == c->data_len) {
        uint8_t type;
        uint32_t len;
        if (c->dead) return -1;
        /* Data may not be mixed into a split handshake message (5.1). */
        if (!read_protected(c, &type, &len, timeout)) return -1;
        if (type == REC_DATA && c->hs_off == c->hs_len) {
            c->data_off = 0;
            c->data_len = len;
        } else if (type != REC_HANDSHAKE || !post_handshake(c, len)) {
            c->dead = true;             /* an alert, or something not allowed */
            return -1;
        }
    }
    uint32_t n = c->data_len - c->data_off;
    if (n > cap) n = cap;
    memcpy(data, c->record + c->data_off, n);
    c->data_off += n;
    return (int32_t)n;
}

const char* tls13_recv_error(const tls13_client_t* c) { return c ? c->recv_error : NULL; }

void tls13_close(tls13_client_t* c) {
    if (!c) return;
    if (c->conn) tcp_close(c->conn);
    mssl_cleanse(c, sizeof(*c));
    free_mem(c);
}
