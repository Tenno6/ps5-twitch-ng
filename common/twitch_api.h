#ifndef TWITCH_API_H
#define TWITCH_API_H

#include "vault.h"

#include <stddef.h>

/* Twitch login (Device Code Grant, public client) + Helix calls.
 * Tokens live only in the encrypted vault; nothing here logs them. */

#define TWITCH_SCOPES                                                                    \
  "channel:manage:broadcast user:write:chat moderator:manage:chat_messages "             \
  "moderator:manage:banned_users moderator:manage:chat_settings channel:manage:raids "  \
  "moderator:manage:shoutouts moderator:read:chatters"

/* Load secrets from the vault (call once). */
void twitch_init(void);

/* Access to the shared vault (lock while reading/writing fields). */
vault_t *twitch_vault_lock(void);
void twitch_vault_unlock(int save);

/* Device login. start: 0 ok (user_code/uri filled), <0 error (msg filled). */
int twitch_login_start(char *user_code, size_t ucap, char *uri, size_t urcap, char *msg, size_t mcap);
/* "idle", "pending", "done", "expired", "error: ..." */
void twitch_login_state(char *out, size_t cap, char *user_code, size_t ucap, char *uri, size_t urcap);
void twitch_logout(void);
int twitch_logged_in(void);

/* Helix request: path starts with "/" (e.g. "/channels?broadcaster_id=1").
 * Returns HTTP status (<0 on failure); *resp malloc'd body (may be NULL). */
int twitch_helix(const char *method, const char *path, const char *json_body, char **resp);

/* Validate now and refresh if needed (call hourly). */
void twitch_keepalive(void);

#endif
