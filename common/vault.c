/* Console-bound encrypted secrets. The console-ID key source (OpenPsId with a
 * kern.hostuuid fallback) follows geodox/ps5-discord-ng src/vault.c (MIT, see
 * common/LICENSE.ps5-discord-ng). */
#include "vault.h"

#include "tls.h"

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef VAULT_PATH
#define VAULT_PATH "/data/twitch-ng/vault.bin"
#endif

static const unsigned char MAGIC[8] = {'T', 'W', 'N', 'G', 'V', 'L', 'T', '1'};

typedef struct {
  unsigned char magic[8];
  unsigned char salt[16];
  unsigned char iv[12];
  uint32_t len;
  unsigned char tag[16];
} hdr_t;

#ifdef TLS_HOST_OPENSSL
static void console_id(unsigned char out[16]) { memset(out, 0x5a, 16); }
#else
#include <sys/sysctl.h>
int sceKernelGetOpenPsId(uint8_t out[16]) __attribute__((weak));
static void console_id(unsigned char out[16]) {
  memset(out, 0, 16);
  if (sceKernelGetOpenPsId && sceKernelGetOpenPsId(out) == 0) {
    int nz = 0;
    for (int i = 0; i < 16; i++) nz |= out[i];
    if (nz) return;
  }
  char uuid[64] = {0};
  size_t sz = sizeof uuid;
  if (sysctlbyname("kern.hostuuid", uuid, &sz, NULL, 0) == 0 && sz > 0) {
    unsigned char h[32];
    crypto_sha256(uuid, sz, h);
    memcpy(out, h, 16);
  }
}
#endif

static int derive(const unsigned char salt[16], unsigned char key[32]) {
  static const char domain[] = "ps5-twitch-ng-vault-v1";
  unsigned char m[sizeof domain + 32], id[16];
  console_id(id);
  memcpy(m, domain, sizeof domain - 1);
  memcpy(m + sizeof domain - 1, id, 16);
  memcpy(m + sizeof domain - 1 + 16, salt, 16);
  int rc = crypto_sha256(m, sizeof domain - 1 + 32, key);
  memset(m, 0, sizeof m);
  memset(id, 0, sizeof id);
  return rc;
}

void vault_wipe(vault_t *v) {
  volatile unsigned char *p = (volatile unsigned char *)v;
  for (size_t i = 0; i < sizeof *v; i++) p[i] = 0;
}

/* Seal len bytes into path (header + ciphertext), replacing it atomically. */
int vault_save_secret(const char *path, const void *data, size_t len) {
  hdr_t h;
  unsigned char key[32], ct[4096];
  if (len > sizeof ct) return -1;
  memset(&h, 0, sizeof h);
  memcpy(h.magic, MAGIC, 8);
  h.len = (uint32_t)len;
  if (crypto_rand(h.salt, 16) || crypto_rand(h.iv, 12) || derive(h.salt, key)) return -1;
  int rc = crypto_gcm_seal(key, h.iv, data, len, ct, h.tag);
  memset(key, 0, sizeof key);
  if (rc) return -1;
  char tmp[300];
  snprintf(tmp, sizeof tmp, "%s.tmp", path);
  int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) return -1;
  int ok = write(fd, &h, sizeof h) == (ssize_t)sizeof h && write(fd, ct, len) == (ssize_t)len;
  close(fd);
  memset(ct, 0, len);
  if (!ok || rename(tmp, path) != 0) {
    unlink(tmp);
    return -1;
  }
  chmod(path, 0600);
  return 0;
}

/* Open a file written by vault_save_secret with exactly len bytes into data.
 * On any failure data is zeroed and -1 returned. */
int vault_load_secret(const char *path, void *data, size_t len) {
  hdr_t h;
  unsigned char key[32], ct[4096];
  memset(data, 0, len);
  if (len > sizeof ct) return -1;
  int fd = open(path, O_RDONLY);
  if (fd < 0) return -1;
  int ok = read(fd, &h, sizeof h) == (ssize_t)sizeof h && !memcmp(h.magic, MAGIC, 8) && h.len == len &&
           read(fd, ct, len) == (ssize_t)len;
  close(fd);
  if (!ok || derive(h.salt, key)) return -1;
  int rc = crypto_gcm_open(key, h.iv, ct, len, h.tag, data);
  memset(key, 0, sizeof key);
  memset(ct, 0, len);
  if (rc) {
    memset(data, 0, len);
    return -1;
  }
  return 0;
}

int vault_save(const vault_t *v) { return vault_save_secret(VAULT_PATH, v, sizeof *v); }

int vault_load(vault_t *v) {
  vault_wipe(v);
  if (vault_load_secret(VAULT_PATH, v, sizeof *v) != 0) {
    vault_wipe(v);
    return -1;
  }
  /* force termination of every string field */
  v->stream_key[sizeof v->stream_key - 1] = 0;
  v->client_id[sizeof v->client_id - 1] = 0;
  v->access_token[sizeof v->access_token - 1] = 0;
  v->refresh_token[sizeof v->refresh_token - 1] = 0;
  v->user_id[sizeof v->user_id - 1] = 0;
  v->login[sizeof v->login - 1] = 0;
  v->display_name[sizeof v->display_name - 1] = 0;
  return 0;
}
