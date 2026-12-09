#include "twitch_api.h"

#include "cJSON.h"
#include "https.h"
#include "stream_log.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static vault_t g_v;
static pthread_mutex_t g_vmtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_refresh_mtx = PTHREAD_MUTEX_INITIALIZER;

/* device login state */
static pthread_mutex_t g_lmtx = PTHREAD_MUTEX_INITIALIZER;
static char g_lstate[160] = "idle";
static char g_user_code[32], g_uri[160], g_device_code[128];
static int g_interval = 5;
static long g_expires_at;
static int g_poll_running;

void twitch_init(void) {
  pthread_mutex_lock(&g_vmtx);
  if (vault_load(&g_v) != 0) {
    vault_wipe(&g_v);
    slog("[twitch] no saved secrets yet\n");
  } else {
    slog("[twitch] secrets loaded (stream key %s, client id %s, login %s)\n",
         g_v.stream_key[0] ? "set" : "not set", g_v.client_id[0] ? "set" : "not set",
         g_v.login[0] ? g_v.login : "none");
  }
  pthread_mutex_unlock(&g_vmtx);
}

vault_t *twitch_vault_lock(void) {
  pthread_mutex_lock(&g_vmtx);
  return &g_v;
}

void twitch_vault_unlock(int save) {
  if (save && vault_save(&g_v) != 0) slog("[twitch] WARNING: could not save the vault\n");
  pthread_mutex_unlock(&g_vmtx);
}

int twitch_logged_in(void) {
  pthread_mutex_lock(&g_vmtx);
  int r = g_v.refresh_token[0] && g_v.user_id[0];
  pthread_mutex_unlock(&g_vmtx);
  return r;
}

static const char *jstr(cJSON *o, const char *k) {
  cJSON *x = cJSON_GetObjectItemCaseSensitive(o, k);
  return cJSON_IsString(x) ? x->valuestring : NULL;
}

/* Save tokens from a token response. Lock held. */
static int store_tokens_locked(const char *json) {
  cJSON *j = cJSON_Parse(json);
  if (!j) return -1;
  const char *at = jstr(j, "access_token"), *rt = jstr(j, "refresh_token");
  cJSON *exp = cJSON_GetObjectItemCaseSensitive(j, "expires_in");
  int ok = at && rt;
  if (ok) {
    snprintf(g_v.access_token, sizeof g_v.access_token, "%s", at);
    snprintf(g_v.refresh_token, sizeof g_v.refresh_token, "%s", rt);
    g_v.token_expires = time(NULL) + (cJSON_IsNumber(exp) ? (long)exp->valuedouble : 3600);
  }
  cJSON_Delete(j);
  return ok ? 0 : -1;
}

static int refresh_tokens(void) {
  char cid[64], rt_enc[600], body[800], err[160];
  pthread_mutex_lock(&g_refresh_mtx);
  pthread_mutex_lock(&g_vmtx);
  snprintf(cid, sizeof cid, "%s", g_v.client_id);
  url_encode(g_v.refresh_token, rt_enc, sizeof rt_enc);
  pthread_mutex_unlock(&g_vmtx);
  if (!cid[0] || !rt_enc[0]) {
    pthread_mutex_unlock(&g_refresh_mtx);
    return -1;
  }
  snprintf(body, sizeof body, "client_id=%s&grant_type=refresh_token&refresh_token=%s", cid, rt_enc);
  memset(rt_enc, 0, sizeof rt_enc);
  char *resp = NULL;
  int st = https_request("POST", "id.twitch.tv", "/oauth2/token", NULL,
                         "application/x-www-form-urlencoded", body, &resp, err, sizeof err);
  memset(body, 0, sizeof body);
  int rc = -1;
  pthread_mutex_lock(&g_vmtx);
  if (st == 200 && resp && store_tokens_locked(resp) == 0) {
    vault_save(&g_v);
    rc = 0;
    slog("[twitch] token refreshed\n");
  } else if (st == 400 || st == 401) {
    slog("[twitch] refresh rejected (%d): login again\n", st);
    g_v.access_token[0] = g_v.refresh_token[0] = 0;
    vault_save(&g_v);
  } else {
    slog("[twitch] refresh failed (%d %s)\n", st, err);
  }
  pthread_mutex_unlock(&g_vmtx);
  if (resp) {
    memset(resp, 0, strlen(resp));
    free(resp);
  }
  pthread_mutex_unlock(&g_refresh_mtx);
  return rc;
}

int twitch_helix(const char *method, const char *path, const char *json_body, char **resp) {
  char hdr[512], err[160], url[1200];
  *resp = NULL;
  snprintf(url, sizeof url, "/helix%s", path);
  for (int attempt = 0; attempt < 2; attempt++) {
    pthread_mutex_lock(&g_vmtx);
    int have = g_v.access_token[0] && g_v.client_id[0];
    int stale = g_v.token_expires && time(NULL) > g_v.token_expires - 60;
    snprintf(hdr, sizeof hdr, "Authorization: Bearer %s\r\nClient-Id: %s\r\n", g_v.access_token, g_v.client_id);
    pthread_mutex_unlock(&g_vmtx);
    if (!have || stale) {
      memset(hdr, 0, sizeof hdr);
      if (refresh_tokens() != 0) return 401;
      continue;
    }
    int st = https_request(method, "api.twitch.tv", url, hdr, "application/json", json_body, resp, err, sizeof err);
    memset(hdr, 0, sizeof hdr);
    if (st == 401 && attempt == 0) {
      free(*resp);
      *resp = NULL;
      if (refresh_tokens() != 0) return 401;
      continue;
    }
    if (st < 0) slog("[twitch] %s %s failed: %s\n", method, path, err);
    return st;
  }
  return 401;
}

static void fetch_user(void) {
  char *resp = NULL;
  int st = twitch_helix("GET", "/users", NULL, &resp);
  if (st == 200 && resp) {
    cJSON *j = cJSON_Parse(resp);
    cJSON *d = j ? cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(j, "data"), 0) : NULL;
    if (d) {
      pthread_mutex_lock(&g_vmtx);
      snprintf(g_v.user_id, sizeof g_v.user_id, "%s", jstr(d, "id") ? jstr(d, "id") : "");
      snprintf(g_v.login, sizeof g_v.login, "%s", jstr(d, "login") ? jstr(d, "login") : "");
      snprintf(g_v.display_name, sizeof g_v.display_name, "%s",
               jstr(d, "display_name") ? jstr(d, "display_name") : "");
      vault_save(&g_v);
      pthread_mutex_unlock(&g_vmtx);
      slog("[twitch] logged in as %s\n", g_v.login);
    }
    cJSON_Delete(j);
  } else {
    slog("[twitch] could not read user (%d)\n", st);
  }
  free(resp);
}

static void set_lstate(const char *s) {
  pthread_mutex_lock(&g_lmtx);
  snprintf(g_lstate, sizeof g_lstate, "%s", s);
  pthread_mutex_unlock(&g_lmtx);
}

static void *poll_thread(void *arg) {
  (void)arg;
  char cid[64], dc[128], body[600], err[160], scopes[400];
  url_encode(TWITCH_SCOPES, scopes, sizeof scopes);
  while (1) {
    pthread_mutex_lock(&g_lmtx);
    int interval = g_interval;
    long exp = g_expires_at;
    snprintf(dc, sizeof dc, "%s", g_device_code);
    pthread_mutex_unlock(&g_lmtx);
    sleep((unsigned)interval);
    if (time(NULL) > exp) {
      set_lstate("expired");
      break;
    }
    pthread_mutex_lock(&g_vmtx);
    snprintf(cid, sizeof cid, "%s", g_v.client_id);
    pthread_mutex_unlock(&g_vmtx);
    snprintf(body, sizeof body,
             "client_id=%s&scopes=%s&device_code=%s&grant_type=urn%%3Aietf%%3Aparams%%3Aoauth%%3Agrant-type%%3Adevice_code",
             cid, scopes, dc);
    char *resp = NULL;
    int st = https_request("POST", "id.twitch.tv", "/oauth2/token", NULL,
                           "application/x-www-form-urlencoded", body, &resp, err, sizeof err);
    if (st == 200 && resp) {
      pthread_mutex_lock(&g_vmtx);
      int ok = store_tokens_locked(resp) == 0;
      if (ok) vault_save(&g_v);
      pthread_mutex_unlock(&g_vmtx);
      memset(resp, 0, strlen(resp));
      free(resp);
      if (ok) {
        fetch_user();
        set_lstate("done");
      } else {
        set_lstate("error: unexpected token response");
      }
      break;
    }
    const char *m = "";
    cJSON *j = resp ? cJSON_Parse(resp) : NULL;
    if (j && jstr(j, "message")) m = jstr(j, "message");
    if (st == 400 && strstr(m, "pending")) {
      /* keep waiting */
    } else if (st == 400 && strstr(m, "slow_down")) {
      pthread_mutex_lock(&g_lmtx);
      g_interval += 5;
      pthread_mutex_unlock(&g_lmtx);
    } else if (st < 0) {
      /* network blip: keep trying until expiry */
    } else {
      char s[160];
      snprintf(s, sizeof s, "error: %s", m[0] ? m : "login refused");
      set_lstate(s);
      cJSON_Delete(j);
      free(resp);
      break;
    }
    cJSON_Delete(j);
    free(resp);
  }
  pthread_mutex_lock(&g_lmtx);
  g_poll_running = 0;
  memset(g_device_code, 0, sizeof g_device_code);
  pthread_mutex_unlock(&g_lmtx);
  return NULL;
}

int twitch_login_start(char *user_code, size_t ucap, char *uri, size_t urcap, char *msg, size_t mcap) {
  char cid[64], body[600], err[160], scopes[400];
  pthread_mutex_lock(&g_vmtx);
  snprintf(cid, sizeof cid, "%s", g_v.client_id);
  pthread_mutex_unlock(&g_vmtx);
  if (!cid[0]) {
    snprintf(msg, mcap, "set the Twitch app client ID first");
    return -1;
  }
  pthread_mutex_lock(&g_lmtx);
  if (g_poll_running) {
    snprintf(user_code, ucap, "%s", g_user_code);
    snprintf(uri, urcap, "%s", g_uri);
    pthread_mutex_unlock(&g_lmtx);
    return 0;
  }
  pthread_mutex_unlock(&g_lmtx);
  url_encode(TWITCH_SCOPES, scopes, sizeof scopes);
  snprintf(body, sizeof body, "client_id=%s&scopes=%s", cid, scopes);
  char *resp = NULL;
  int st = https_request("POST", "id.twitch.tv", "/oauth2/device", NULL,
                         "application/x-www-form-urlencoded", body, &resp, err, sizeof err);
  cJSON *j = resp ? cJSON_Parse(resp) : NULL;
  if (st != 200 || !j || !jstr(j, "device_code")) {
    snprintf(msg, mcap, "Twitch refused the login request (%d%s%s)", st,
             j && jstr(j, "message") ? ": " : "", j && jstr(j, "message") ? jstr(j, "message") : err);
    cJSON_Delete(j);
    free(resp);
    return -1;
  }
  cJSON *iv = cJSON_GetObjectItemCaseSensitive(j, "interval");
  cJSON *ex = cJSON_GetObjectItemCaseSensitive(j, "expires_in");
  pthread_mutex_lock(&g_lmtx);
  snprintf(g_device_code, sizeof g_device_code, "%s", jstr(j, "device_code"));
  snprintf(g_user_code, sizeof g_user_code, "%s", jstr(j, "user_code") ? jstr(j, "user_code") : "");
  snprintf(g_uri, sizeof g_uri, "%s", jstr(j, "verification_uri") ? jstr(j, "verification_uri") : "https://www.twitch.tv/activate");
  g_interval = cJSON_IsNumber(iv) && iv->valuedouble >= 1 ? (int)iv->valuedouble : 5;
  g_expires_at = time(NULL) + (cJSON_IsNumber(ex) ? (long)ex->valuedouble : 1800);
  snprintf(g_lstate, sizeof g_lstate, "pending");
  g_poll_running = 1;
  snprintf(user_code, ucap, "%s", g_user_code);
  snprintf(uri, urcap, "%s", g_uri);
  pthread_mutex_unlock(&g_lmtx);
  cJSON_Delete(j);
  free(resp);
  pthread_t t;
  pthread_create(&t, NULL, poll_thread, NULL);
  pthread_detach(t);
  return 0;
}

void twitch_login_state(char *out, size_t cap, char *user_code, size_t ucap, char *uri, size_t urcap) {
  pthread_mutex_lock(&g_lmtx);
  snprintf(out, cap, "%s", g_lstate);
  snprintf(user_code, ucap, "%s", g_user_code);
  snprintf(uri, urcap, "%s", g_uri);
  pthread_mutex_unlock(&g_lmtx);
}

void twitch_logout(void) {
  pthread_mutex_lock(&g_vmtx);
  memset(g_v.access_token, 0, sizeof g_v.access_token);
  memset(g_v.refresh_token, 0, sizeof g_v.refresh_token);
  g_v.user_id[0] = g_v.login[0] = g_v.display_name[0] = 0;
  g_v.token_expires = 0;
  vault_save(&g_v);
  pthread_mutex_unlock(&g_vmtx);
  set_lstate("idle");
}

void twitch_keepalive(void) {
  char hdr[256], err[160];
  if (!twitch_logged_in()) return;
  pthread_mutex_lock(&g_vmtx);
  snprintf(hdr, sizeof hdr, "Authorization: OAuth %s\r\n", g_v.access_token);
  pthread_mutex_unlock(&g_vmtx);
  char *resp = NULL;
  int st = https_request("GET", "id.twitch.tv", "/oauth2/validate", hdr, NULL, NULL, &resp, err, sizeof err);
  memset(hdr, 0, sizeof hdr);
  free(resp);
  if (st == 401) refresh_tokens();
  else if (st != 200) slog("[twitch] validate: %d %s\n", st, err);
}
