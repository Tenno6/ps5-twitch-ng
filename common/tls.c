/* TLS on the PS5's own LibreSSL (libSceLibreSsl3.sprx), loaded at runtime.
 * The loading approach and some declarations follow geodox/ps5-discord-ng
 * src/libressl_dyn.c (MIT, see common/LICENSE.ps5-discord-ng). */
#include "tls.h"

#include "ca_roots.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SSL_ERROR_WANT_READ 2
#define SSL_ERROR_WANT_WRITE 3
#define SSL_VERIFY_PEER 1
#define SSL_CTRL_SET_TLSEXT_HOSTNAME 55
#define X509_V_OK 0

#ifdef TLS_HOST_OPENSSL
/* ---------------- PC backend: OpenSSL ---------------- */
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#define F(name) name
static int api_ready(char *err, size_t cap) { (void)err; (void)cap; return 0; }

#else
/* ---------------- PS5 backend: system LibreSSL ---------------- */
#include <ps5/kernel.h>
#include <pthread.h>
#include <unistd.h>

int sceKernelLoadStartModule(const char *path, size_t args, const void *argp, uint32_t flags,
                             const void *opt, int *res);

static struct {
  int loaded;
  const void *(*TLS_client_method)(void);
  void *(*SSL_CTX_new)(const void *);
  void (*SSL_CTX_free)(void *);
  void (*SSL_CTX_set_verify)(void *, int, void *);
  void *(*SSL_CTX_get_cert_store)(const void *);
  void *(*SSL_new)(void *);
  void (*SSL_free)(void *);
  int (*SSL_set_fd)(void *, int);
  long (*SSL_ctrl)(void *, int, long, void *);
  int (*SSL_connect)(void *);
  int (*SSL_read)(void *, void *, int);
  int (*SSL_write)(void *, const void *, int);
  int (*SSL_get_error)(const void *, int);
  int (*SSL_shutdown)(void *);
  long (*SSL_get_verify_result)(const void *);
  void *(*SSL_get0_param)(void *);
  int (*X509_VERIFY_PARAM_set1_host)(void *, const char *, size_t);
  void *(*BIO_new_mem_buf)(const void *, int);
  int (*BIO_free)(void *);
  void *(*PEM_read_bio_X509)(void *, void *, void *, void *);
  int (*X509_STORE_add_cert)(void *, void *);
  void (*X509_free)(void *);
  unsigned char *(*SHA256)(const unsigned char *, size_t, unsigned char *);
  int (*RAND_bytes)(unsigned char *, int);
  void *(*EVP_CIPHER_CTX_new)(void);
  void (*EVP_CIPHER_CTX_free)(void *);
  const void *(*EVP_aes_256_gcm)(void);
  int (*EVP_EncryptInit_ex)(void *, const void *, void *, const unsigned char *, const unsigned char *);
  int (*EVP_EncryptUpdate)(void *, unsigned char *, int *, const unsigned char *, int);
  int (*EVP_EncryptFinal_ex)(void *, unsigned char *, int *);
  int (*EVP_DecryptInit_ex)(void *, const void *, void *, const unsigned char *, const unsigned char *);
  int (*EVP_DecryptUpdate)(void *, unsigned char *, int *, const unsigned char *, int);
  int (*EVP_DecryptFinal_ex)(void *, unsigned char *, int *);
  int (*EVP_CIPHER_CTX_ctrl)(void *, int, int, void *);
} L;

static pthread_mutex_t g_init_mtx = PTHREAD_MUTEX_INITIALIZER;

#define F(name) L.name

static int api_ready(char *err, size_t cap) {
  pthread_mutex_lock(&g_init_mtx);
  if (L.loaded) {
    pthread_mutex_unlock(&g_init_mtx);
    return 0;
  }
  int res = 0;
  sceKernelLoadStartModule("/system/common/lib/libSceRandom.sprx", 0, NULL, 0, NULL, &res);
  sceKernelLoadStartModule("/system/common/lib/libSceNet.sprx", 0, NULL, 0, NULL, &res);
  sceKernelLoadStartModule("/system/common/lib/libSceRegMgr.sprx", 0, NULL, 0, NULL, &res);
  int h = sceKernelLoadStartModule("/system/common/lib/libSceLibreSsl3.sprx", 0, NULL, 0, NULL, &res);
  if (h < 0) {
    snprintf(err, cap, "cannot load system TLS library (%#x)", h);
    pthread_mutex_unlock(&g_init_mtx);
    return -1;
  }
  pid_t me = getpid();
  int (*ssl_init)(size_t) = (int (*)(size_t))kernel_dynlib_resolve(me, (uint32_t)h, "DWzAHSX9KW8");
  if (ssl_init) ssl_init(2 * 1024 * 1024);
  int (*lib_init)(void) = (int (*)(void))kernel_dynlib_resolve(me, (uint32_t)h, "8Ad6pf9G7cY");
  if (lib_init) lib_init();

#define R(sym, nid)                                                           \
  do {                                                                        \
    *(void **)&L.sym = (void *)kernel_dynlib_resolve(me, (uint32_t)h, nid);   \
    if (!L.sym) {                                                             \
      snprintf(err, cap, "TLS library is missing %s", #sym);                  \
      pthread_mutex_unlock(&g_init_mtx);                                      \
      return -1;                                                              \
    }                                                                         \
  } while (0)
  /* NIDs: SDK bin/prospero-nid <symbol> (TLS_client_method etc. match the
   * values ps5-discord-ng resolves). */
  R(TLS_client_method, "R3LE7Aiw2io");
  R(SSL_CTX_new, "lhgt7StD7RM");
  R(SSL_CTX_free, "rCPCMV9J+kw");
  R(SSL_CTX_set_verify, "WgKbCCA4IHY");
  R(SSL_CTX_get_cert_store, "MsfV1B5yOIQ");
  R(SSL_new, "D8Br9BnZoqo");
  R(SSL_free, "gOmQbOkqJBE");
  R(SSL_set_fd, "VLvKI1JQntk");
  R(SSL_ctrl, "iGuym9i4NcU");
  R(SSL_connect, "i9AvJK-l5Jk");
  R(SSL_read, "lg5Z+eVXA-A");
  R(SSL_write, "RG8VRsQoTls");
  R(SSL_get_error, "0wGjbW+tVlc");
  R(SSL_shutdown, "-UDxVMs9h9M");
  R(SSL_get_verify_result, "A9aDQi3tJMI");
  R(SSL_get0_param, "OjlHVH8jjsw");
  R(X509_VERIFY_PARAM_set1_host, "dE6EbLNjC3A");
  R(BIO_new_mem_buf, "GMzjS9jvyDQ");
  R(BIO_free, "lpJ3zhgftCg");
  R(PEM_read_bio_X509, "r2ChuXgZiXQ");
  R(X509_STORE_add_cert, "vfV2r97B45A");
  R(X509_free, "YgfU8FqE-38");
  /* crypto (NIDs as resolved by ps5-discord-ng src/libressl_dyn.c) */
  R(SHA256, "ZUoKWZ2dJVo");
  R(RAND_bytes, "iM-jh22O6cI");
  R(EVP_CIPHER_CTX_new, "BZCFjYmSXCg");
  R(EVP_CIPHER_CTX_free, "2q1DC47z1JM");
  R(EVP_aes_256_gcm, "BCvXipfsDpg");
  R(EVP_EncryptInit_ex, "SKlr+nCivO4");
  R(EVP_EncryptUpdate, "OnoZKqFGNjA");
  R(EVP_EncryptFinal_ex, "9x78-Zpc+XE");
  R(EVP_DecryptInit_ex, "v6+-XI7oasY");
  R(EVP_DecryptUpdate, "IXiXAHDFjeU");
  R(EVP_DecryptFinal_ex, "urpDB9rHb4s");
  R(EVP_CIPHER_CTX_ctrl, "loEDv3wwKmc");
#undef R
  L.loaded = 1;
  pthread_mutex_unlock(&g_init_mtx);
  return 0;
}
#endif

/* ---------------- shared ---------------- */

struct tls {
  void *ctx, *ssl;
  int want;
};

static int add_roots(void *ctx, char *err, size_t cap) {
  void *store = F(SSL_CTX_get_cert_store)(ctx);
  void *bio = F(BIO_new_mem_buf)(ca_roots_pem, (int)sizeof ca_roots_pem - 1);
  int added = 0;
  void *x;
  if (!store || !bio) {
    snprintf(err, cap, "TLS: cannot set up certificate store");
    return -1;
  }
  while ((x = F(PEM_read_bio_X509)(bio, NULL, NULL, NULL)) != NULL) {
    if (F(X509_STORE_add_cert)(store, x) == 1) added++;
    F(X509_free)(x);
  }
  F(BIO_free)(bio);
  if (!added) {
    snprintf(err, cap, "TLS: no root certificates loaded");
    return -1;
  }
  return 0;
}

tls_t *tls_connect(int fd, const char *host, char *err, size_t cap) {
  if (api_ready(err, cap) < 0) return NULL;
  tls_t *t = calloc(1, sizeof *t);
  if (!t) return NULL;
  t->ctx = F(SSL_CTX_new)(F(TLS_client_method)());
  if (!t->ctx) {
    snprintf(err, cap, "TLS: SSL_CTX_new failed");
    goto fail;
  }
  if (add_roots(t->ctx, err, cap) < 0) goto fail;
  F(SSL_CTX_set_verify)(t->ctx, SSL_VERIFY_PEER, NULL);
  t->ssl = F(SSL_new)(t->ctx);
  if (!t->ssl) {
    snprintf(err, cap, "TLS: SSL_new failed");
    goto fail;
  }
  F(X509_VERIFY_PARAM_set1_host)(F(SSL_get0_param)(t->ssl), host, 0);
  F(SSL_ctrl)(t->ssl, SSL_CTRL_SET_TLSEXT_HOSTNAME, 0, (void *)host);
  F(SSL_set_fd)(t->ssl, fd);
  int rc = F(SSL_connect)(t->ssl);
  if (rc != 1) {
    long v = F(SSL_get_verify_result)(t->ssl);
    if (v != X509_V_OK)
      snprintf(err, cap, "TLS: certificate check failed (code %ld)", v);
    else
      snprintf(err, cap, "TLS: handshake failed (%d)", F(SSL_get_error)(t->ssl, rc));
    goto fail;
  }
  if (F(SSL_get_verify_result)(t->ssl) != X509_V_OK) {
    snprintf(err, cap, "TLS: certificate not trusted");
    goto fail;
  }
  return t;
fail:
  tls_close(t);
  return NULL;
}

int tls_write(tls_t *t, const void *buf, size_t len) {
  int n = F(SSL_write)(t->ssl, buf, (int)(len > 1 << 20 ? 1 << 20 : len));
  if (n > 0) return n;
  int e = F(SSL_get_error)(t->ssl, n);
  if (e == SSL_ERROR_WANT_WRITE || e == SSL_ERROR_WANT_READ) {
    t->want = e == SSL_ERROR_WANT_READ ? 1 : 2;
    return 0;
  }
  return -1;
}

int tls_read(tls_t *t, void *buf, size_t len) {
  int n = F(SSL_read)(t->ssl, buf, (int)len);
  if (n > 0) return n;
  int e = F(SSL_get_error)(t->ssl, n);
  if (e == SSL_ERROR_WANT_READ || e == SSL_ERROR_WANT_WRITE) {
    t->want = e == SSL_ERROR_WANT_READ ? 1 : 2;
    return 0;
  }
  return -1;
}

int tls_want(tls_t *t) { return t->want; }

void tls_close(tls_t *t) {
  if (!t) return;
  if (t->ssl) {
    F(SSL_shutdown)(t->ssl);
    F(SSL_free)(t->ssl);
  }
  if (t->ctx) F(SSL_CTX_free)(t->ctx);
  free(t);
}

/* ---------------- crypto ---------------- */

#define GCM_SET_IVLEN 0x9
#define GCM_GET_TAG 0x10
#define GCM_SET_TAG 0x11

int crypto_rand(void *out, size_t len) {
  char e[8];
  if (api_ready(e, sizeof e) < 0) return -1;
  return F(RAND_bytes)(out, (int)len) == 1 ? 0 : -1;
}

int crypto_sha256(const void *in, size_t len, unsigned char out[32]) {
  char e[8];
  if (api_ready(e, sizeof e) < 0) return -1;
  F(SHA256)(in, len, out);
  return 0;
}

int crypto_gcm_seal(const unsigned char key[32], const unsigned char iv[12], const void *in,
                    size_t len, void *out, unsigned char tag[16]) {
  char e[8];
  int l1 = 0, l2 = 0, ok = 0;
  if (api_ready(e, sizeof e) < 0) return -1;
  void *c = F(EVP_CIPHER_CTX_new)();
  if (!c) return -1;
  if (F(EVP_EncryptInit_ex)(c, F(EVP_aes_256_gcm)(), NULL, NULL, NULL) == 1 &&
      F(EVP_CIPHER_CTX_ctrl)(c, GCM_SET_IVLEN, 12, NULL) == 1 &&
      F(EVP_EncryptInit_ex)(c, NULL, NULL, key, iv) == 1 &&
      F(EVP_EncryptUpdate)(c, out, &l1, in, (int)len) == 1 &&
      F(EVP_EncryptFinal_ex)(c, (unsigned char *)out + l1, &l2) == 1 &&
      F(EVP_CIPHER_CTX_ctrl)(c, GCM_GET_TAG, 16, tag) == 1)
    ok = (size_t)(l1 + l2) == len;
  F(EVP_CIPHER_CTX_free)(c);
  return ok ? 0 : -1;
}

int crypto_gcm_open(const unsigned char key[32], const unsigned char iv[12], const void *in,
                    size_t len, const unsigned char tag[16], void *out) {
  char e[8];
  int l1 = 0, l2 = 0, ok = 0;
  if (api_ready(e, sizeof e) < 0) return -1;
  void *c = F(EVP_CIPHER_CTX_new)();
  if (!c) return -1;
  if (F(EVP_DecryptInit_ex)(c, F(EVP_aes_256_gcm)(), NULL, NULL, NULL) == 1 &&
      F(EVP_CIPHER_CTX_ctrl)(c, GCM_SET_IVLEN, 12, NULL) == 1 &&
      F(EVP_DecryptInit_ex)(c, NULL, NULL, key, iv) == 1 &&
      F(EVP_DecryptUpdate)(c, out, &l1, in, (int)len) == 1 &&
      F(EVP_CIPHER_CTX_ctrl)(c, GCM_SET_TAG, 16, (void *)tag) == 1 &&
      F(EVP_DecryptFinal_ex)(c, (unsigned char *)out + l1, &l2) == 1)
    ok = 1;
  F(EVP_CIPHER_CTX_free)(c);
  return ok ? 0 : -1;
}
