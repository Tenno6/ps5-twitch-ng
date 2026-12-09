#ifndef TLS_H
#define TLS_H

#include <stddef.h>

/* TLS client with certificate checks against the embedded Twitch roots
 * (common/ca_roots.h) and a host-name check.
 * PS5: the system's /system/common/lib/libSceLibreSsl3.sprx, loaded at run
 *      time (approach from geodox/ps5-discord-ng src/libressl_dyn.c, MIT).
 * PC (-DTLS_HOST_OPENSSL): OpenSSL, for tests. */

typedef struct tls tls_t;

/* Handshake on a connected, blocking socket. Returns NULL on failure with a
 * reason in err. */
tls_t *tls_connect(int fd, const char *host, char *err, size_t errcap);

/* Non-blocking use after the handshake (socket set O_NONBLOCK by caller):
 * return bytes moved, 0 if the call would block, <0 on error/close. */
int tls_write(tls_t *t, const void *buf, size_t len);
int tls_read(tls_t *t, void *buf, size_t len);
/* Which way a 0 return was waiting: 1 = needs readable, 2 = needs writable. */
int tls_want(tls_t *t);

void tls_close(tls_t *t);

/* Crypto helpers from the same library (vault). 0 on success. */
int crypto_rand(void *out, size_t len);
int crypto_sha256(const void *in, size_t len, unsigned char out[32]);
int crypto_gcm_seal(const unsigned char key[32], const unsigned char iv[12], const void *in,
                    size_t len, void *out, unsigned char tag[16]);
int crypto_gcm_open(const unsigned char key[32], const unsigned char iv[12], const void *in,
                    size_t len, const unsigned char tag[16], void *out);

#endif
