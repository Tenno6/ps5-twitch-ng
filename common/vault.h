#ifndef VAULT_H
#define VAULT_H

/* Console-bound encrypted secrets (/data/twitch-ng/vault.bin): AES-256-GCM
 * with a key derived from the PS5's OpenPsId + a random per-file salt, so a
 * copied file cannot be decrypted on another machine. Approach from
 * geodox/ps5-discord-ng src/vault.c (MIT). */

typedef struct {
  char stream_key[128];
  char client_id[64];      /* Twitch app (public client) */
  char access_token[128];
  char refresh_token[256];
  char user_id[32];
  char login[64];
  char display_name[64];
  long token_expires;      /* unix time */
} vault_t;

int vault_load(vault_t *v);        /* 0 = loaded; -1 = none or unreadable */
int vault_save(const vault_t *v);
void vault_wipe(vault_t *v);

#endif
