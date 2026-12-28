/* RizipMoonlightStream -- NVHTTP/Sunshine HTTPS client.
   SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#include <stdbool.h>
#include <stddef.h>

#include <Limelight.h>

#define NVHTTP_HOST_MAX 256
#define NVHTTP_KEY_DIR_MAX 512
#define NVHTTP_PIN_LEN 5

#define ERR_OK                0
#define ERR_UNREACHABLE      -1
#define ERR_HTTP             -2
#define ERR_XML              -3
#define ERR_PAIR_REJECTED    -4
#define ERR_LAUNCH           -5

typedef struct APP_LIST_NODE {
	int id;
	char name[256];
	struct APP_LIST_NODE *next;
} APP_LIST_NODE, *PAPP_LIST;

typedef struct {
	bool paired;
	SERVER_INFORMATION serverInfo;
} NVHTTP_SERVER_STATE;

/*
 * Per-pairing transient state. Sunshine's pairing requires four HTTP
 * round-trips that share state across them: a random 16-byte device salt
 * the server keeps until the PIN arrives, an AES key derived from
 * sha256(salt || pin) truncated to 16, server-side challenge/secret,
 * and the client's challenge. All four phases run on the same nvhttp_pair_ctx_t.
 */
typedef struct {
	char device_unique_id[64];
	unsigned char client_salt[16];
	unsigned char aes_key[16];

	/* Phase 2: client challenge sent to server */
	unsigned char client_challenge[16];

	/* Phase 3: server challenge received from phase 2 response */
	unsigned char server_challenge[16];

	/* Phase 3: client secret sent to server */
	unsigned char client_secret[16];

	/* Phase 3: server pairing secret received from phase 3 response.
	 * Contains serversecret(16) + server_signature(RSA sig).
	 * NOT sent in phase 4 - phase 4 sends client_secret instead. */
	unsigned char server_pairing_secret[256];
	int server_pairing_secret_len;

	/* Client certificate signature (from our own cert, extracted once
	 * during pairing). Used in Phase 3 hash: SHA256(server_challenge ||
	 * client_cert_sig || client_secret). Moonlight Qt: getSignatureFromCert(m_Cert) */
	unsigned char client_cert_sig[512];
	int client_cert_sig_len;

	bool paired;
} nvhttp_pair_ctx_t;

typedef struct {
	char host[NVHTTP_HOST_MAX];
	char key_dir[NVHTTP_KEY_DIR_MAX];
	int port;
	int https_port; /* HTTPS port from serverinfo, for pairing stage 5 */

	nvhttp_pair_ctx_t pair;
	NVHTTP_SERVER_STATE server;
} nvhttp_session_t;

/* nvhttp_* return 0 on success, negative on error. */
int nvhttp_connect(nvhttp_session_t *s, const char *host, const char *key_dir,
		   int port);
int nvhttp_begin_pairing(nvhttp_session_t *s, const char *pin,
			 const char *devicename, char status_out[256]);
int nvhttp_launch(nvhttp_session_t *s, const STREAM_CONFIGURATION *cfg,
		  int app_id, const unsigned char (*rikey)[16], uint32_t rikeyid,
		  char status_out[256]);
int nvhttp_get_applist(nvhttp_session_t *s, PAPP_LIST *out_list);

/* Returns the app ID currently running on the host (0 = none/desktop),
 * or negative error code. Uses /serverinfo's state + currentgame fields. */
int nvhttp_get_running_app(nvhttp_session_t *s, int *out_app_id);

void nvhttp_free_applist(PAPP_LIST list);
int nvhttp_cancel(nvhttp_session_t *s);

const char *nvhttp_error_message(int code);
