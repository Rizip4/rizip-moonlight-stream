/* RizipMoonlightStream -- NVHTTP/Sunshine HTTPS client.
   SPDX-License-Identifier: GPL-3.0-or-later */

#include "nvhttp-adapter.h"
#include <plugin-support.h>

#include <obs-module.h>
#include <util/platform.h>

#include <curl/curl.h>
#include <expat.h>

#include <openssl/bio.h>
#include <openssl/buffer.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/pkcs12.h>
#include <openssl/rand.h>
#include <openssl/rsa.h>
#include <openssl/sha.h>
#include <openssl/ssl.h>
#include <openssl/x509.h>

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * SunClient adapter.  Protocol reads from LizardByte/Sunshine >=2026-05.
 * Every endpoint returns XML property-tree shapes -- not JSON -- and
 * pair.1 needs the four-phase x509+salted-pin handshake from
 * src/nvhttp.cpp + src/crypto.cpp.  We don't and won't replicate
 * libgamestream (last standalone release was 2018, and it was the
 * wrong shape for modern Sunshine anyway).
 *
 * Constraints carried over from PLAN.md §7:
 *   - AUDIO_CONFIGURATION  / REMOTE INPUT (rikey) encryption: deferred to
 *     PLAN.md §9 (v2).  We settle for rtspenc:// being unused, rtsp://
 *     instead -- localhost-style LAN setups work fine without it.
 *   - HDR frame handling: in package list we report Moonlight codec
 *     mode support for what the host advertised via /serverinfo.
 */

/* Error codes are defined in nvhttp-adapter.h */

static const char *NVHTTP_ERR_MESSAGES[] = {
	"OK",
	"Host unreachable",
	"HTTP error",
	"XML parse error",
	"Pair rejected",
	"Launch failed",
};

const char *nvhttp_error_message(int code)
{
	int v = code < 0 ? -code : code;
	if ((size_t)v >= sizeof(NVHTTP_ERR_MESSAGES) /
				  sizeof(NVHTTP_ERR_MESSAGES[0]))
		return "Unknown error";
	return NVHTTP_ERR_MESSAGES[v];
}

/* ============================== hex / bytes util ============================== */

static int hex_byte(char hi, char lo, unsigned char *out)
{
	int h =
		(hi >= '0' && hi <= '9') ? hi - '0'
		: (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10
		: (hi >= 'A' && hi <= 'F') ? hi - 'A' + 10
					   : -1;
	int l =
		(lo >= '0' && lo <= '9') ? lo - '0'
		: (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10
		: (lo >= 'A' && lo <= 'F') ? lo - 'A' + 10
					   : -1;
	if (h < 0 || l < 0)
		return -1;
	*out = (unsigned char)((h << 4) | l);
	return 0;
}

static int hex_decode(const char *hex, unsigned char *out, size_t out_cap)
{
	size_t len = strlen(hex);
	if (len % 2 != 0)
		return -1;
	size_t bytes = len / 2;
	if (bytes > out_cap)
		return -1;
	for (size_t i = 0; i < bytes; i++) {
		if (hex_byte(hex[2 * i], hex[2 * i + 1], &out[i]) < 0)
			return -1;
	}
	return (int)bytes;
}

static void hex_encode(const unsigned char *in, size_t n, char *out)
{
	static const char H[] = "0123456789abcdef";
	for (size_t i = 0; i < n; i++) {
		out[2 * i] = H[(in[i] >> 4) & 0xf];
		out[2 * i + 1] = H[in[i] & 0xf];
	}
	out[2 * n] = '\0';
}

/* ============================== HTTP transport ============================== */

static char *slurp_file(const char *path);

struct curl_buf {
	char *data;
	size_t len;
	size_t cap;
};

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *ud)
{
	struct curl_buf *b = ud;
	size_t add = size * nmemb;
	if (b->len + add + 1 > b->cap) {
		size_t new_cap = b->cap ? b->cap * 2 : 1024;
		while (new_cap < b->len + add + 1)
			new_cap *= 2;
		char *p = bmalloc(new_cap);
		if (b->len)
			memcpy(p, b->data, b->len);
		bfree(b->data);
		b->data = p;
		b->cap = new_cap;
	}
	memcpy(b->data + b->len, ptr, add);
	b->len += add;
	b->data[b->len] = '\0';
	return add;
}

/* ============================== OpenSSL HTTPS ============================== */

static void log_openssl_errors(const char *context)
{
	unsigned long err;
	char buf[256];
	while ((err = ERR_get_error()) != 0) {
		ERR_error_string_n(err, buf, sizeof(buf));
		obs_log(LOG_WARNING, "[nvhttp] OpenSSL %s: %s", context, buf);
	}
}

/* Make an HTTPS GET using OpenSSL directly, bypassing libcurl/Schannel.
 * Like moonlight-qt: uses OpenSSL for TLS, pins server cert from pairing. */
static int openssl_https_get(const char *host, int port, const char *path,
			     const char *cert_pem_path,
			     const char *key_pem_path,
			     const char *server_pem_path,
			     struct curl_buf *out, long timeout_sec)
{
	int rc = ERR_UNREACHABLE;
	SSL_CTX *ctx = NULL;
	SSL *ssl = NULL;
	BIO *bio = NULL;
	X509 *pinned_cert = NULL;

	ctx = SSL_CTX_new(TLS_client_method());
	if (!ctx) {
		log_openssl_errors("SSL_CTX_new");
		return ERR_UNREACHABLE;
	}

	/* Always SSL_VERIFY_NONE — Sunshine's self-signed cert won't pass
	 * OpenSSL chain validation (no CA:TRUE). We do manual pin check
	 * after handshake, matching moonlight-qt's handleSslErrors(). */
	SSL_CTX_set_verify(ctx, SSL_VERIFY_NONE, NULL);

	/* Load pinned server cert for post-handshake comparison */
	if (server_pem_path && os_file_exists(server_pem_path)) {
		char *pem = slurp_file(server_pem_path);
		if (pem) {
			BIO *bio = BIO_new_mem_buf(pem, -1);
			pinned_cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
			BIO_free(bio);
			bfree(pem);
		}
	}

	/* Load client cert+key for mTLS — use memory BIOs to avoid
	 * OPENSSL_Applink crash (OpenSSL file I/O vs OBS CRT mismatch) */
	if (cert_pem_path && os_file_exists(cert_pem_path)) {
		char *pem = slurp_file(cert_pem_path);
		if (pem) {
			BIO *bio = BIO_new_mem_buf(pem, -1);
			X509 *cert = PEM_read_bio_X509(bio, NULL, NULL, NULL);
			BIO_free(bio);
			bfree(pem);
			if (cert) {
				SSL_CTX_use_certificate(ctx, cert);
				X509_free(cert);
			}
		}
	}
	if (key_pem_path && os_file_exists(key_pem_path)) {
		char *pem = slurp_file(key_pem_path);
		if (pem) {
			BIO *bio = BIO_new_mem_buf(pem, -1);
			EVP_PKEY *key = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
			BIO_free(bio);
			bfree(pem);
			if (key) {
				SSL_CTX_use_PrivateKey(ctx, key);
				EVP_PKEY_free(key);
			}
		}
	}

	char connect_str[512];
	snprintf(connect_str, sizeof(connect_str), "%s:%d", host, port);

	bio = BIO_new_ssl_connect(ctx);
	if (!bio) {
		log_openssl_errors("BIO_new_ssl_connect");
		goto cleanup;
	}

	BIO_get_ssl(bio, &ssl);
	SSL_set_mode(ssl, SSL_MODE_AUTO_RETRY);
	SSL_set_tlsext_host_name(ssl, host);
	BIO_set_conn_hostname(bio, connect_str);

	/* TLS handshake */
	if (BIO_do_connect(bio) != 1) {
		log_openssl_errors("connect");
		unsigned long e = ERR_get_error();
		char ebuf[256];
		ERR_error_string_n(e, ebuf, sizeof(ebuf));
		obs_log(LOG_WARNING, "[nvhttp] OpenSSL connect %s failed: %s",
			connect_str, ebuf);
		goto cleanup;
	}
	if (BIO_do_handshake(bio) != 1) {
		log_openssl_errors("handshake");
		obs_log(LOG_WARNING, "[nvhttp] OpenSSL handshake to %s failed",
			connect_str);
		goto cleanup;
	}

	/* Post-handshake pin check — like moonlight-qt's handleSslErrors():
	 * if pinned cert exists, the peer cert MUST match it exactly. */
	{
		X509 *peer = SSL_get_peer_certificate(ssl);
		if (pinned_cert) {
			if (!peer) {
				obs_log(LOG_WARNING, "[nvhttp] Server sent no cert");
				goto cleanup;
			}
			if (X509_cmp(peer, pinned_cert) != 0) {
				obs_log(LOG_WARNING, "[nvhttp] Server cert does NOT match pinned cert — refusing");
				X509_free(peer);
				goto cleanup;
			}
			obs_log(LOG_INFO, "[nvhttp] Server cert matches pinned cert — OK");
		} else {
			obs_log(LOG_WARNING, "[nvhttp] No pinned cert, accepting server cert");
		}
		if (peer)
			X509_free(peer);
	}

	/* Send HTTP GET */
	{
		char request[2048];
		int rlen = snprintf(request, sizeof(request),
				     "GET %s HTTP/1.1\r\n"
				     "Host: %s\r\n"
				     "Connection: close\r\n"
				     "\r\n",
				     path, host);
		if (BIO_write(bio, request, rlen) != rlen) {
			log_openssl_errors("write");
			goto cleanup;
		}
	}

	/* Read response */
	{
		char buf[8192];
		int n;
		size_t total = 0;
		while ((n = BIO_read(bio, buf, sizeof(buf))) > 0) {
			if (total + (size_t)n + 1 > out->cap) {
				size_t newcap = out->cap ? out->cap * 2 : 16384;
				while (newcap < total + (size_t)n + 1)
					newcap *= 2;
				char *np = bmalloc(newcap);
				if (out->data && total > 0)
					memcpy(np, out->data, total);
				bfree(out->data);
				out->data = np;
				out->cap = newcap;
			}
			memcpy(out->data + total, buf, (size_t)n);
			total += (size_t)n;
		}
		if (out->data)
			out->data[total] = '\0';
		out->len = total;

		/* Check HTTP status */
		if (out->data && total > 0) {
			int status = 0;
			if (strncmp(out->data, "HTTP/1.1 ", 9) == 0 ||
			    strncmp(out->data, "HTTP/1.0 ", 9) == 0)
				status = atoi(out->data + 9);

			/* Strip headers */
			char *body = strstr(out->data, "\r\n\r\n");
			if (body) {
				body += 4;
				size_t blen = total - (size_t)(body - out->data);
				memmove(out->data, body, blen);
				out->data[blen] = '\0';
				out->len = blen;
			}

			if (status < 200 || status >= 300) {
				obs_log(LOG_WARNING, "[nvhttp] %s -> HTTP %d", path, status);
				rc = ERR_HTTP;
				goto cleanup;
			}
		}
	}

	rc = ERR_OK;

cleanup:
	if (pinned_cert)
		X509_free(pinned_cert);
	if (bio)
		BIO_free_all(bio);
	if (ctx)
		SSL_CTX_free(ctx);
	return rc;
}

static int http_get(const char *url, struct curl_buf *out, bool use_https,
		    const char *cert, const char *key, const char *ca_file,
		    long timeout_sec)
{
	if (!use_https) {
		int rc_code = ERR_OK;
		CURL *c = curl_easy_init();
		if (!c)
			return ERR_UNREACHABLE;
		curl_easy_setopt(c, CURLOPT_URL, url);
		curl_easy_setopt(c, CURLOPT_TIMEOUT, timeout_sec);
		curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
		curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write_cb);
		curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
		CURLcode rc = curl_easy_perform(c);
		long status = 0;
		curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
		curl_easy_cleanup(c);
		if (rc != CURLE_OK)
			return ERR_UNREACHABLE;
		if (status < 200 || status >= 300)
			return ERR_HTTP;
		return rc_code;
	}

	/* HTTPS — use OpenSSL directly */
	const char *p = url;
	if (strncmp(p, "https://", 8) == 0)
		p += 8;

	char host[256] = {0};
	int port = 443;
	char path[1024] = "/";

	const char *hstart = p;
	const char *hend = strchr(p, ':');
	if (!hend)
		hend = strchr(p, '/');
	if (!hend)
		hend = p + strlen(p);
	size_t hlen = (size_t)(hend - hstart);
	if (hlen >= sizeof(host))
		hlen = sizeof(host) - 1;
	memcpy(host, hstart, hlen);
	host[hlen] = '\0';

	if (*hend == ':') {
		p = hend + 1;
		port = atoi(p);
		while (*p && *p != '/')
			p++;
	}
	if (*p == '/') {
		size_t plen = strlen(p);
		if (plen >= sizeof(path))
			plen = sizeof(path) - 1;
		memcpy(path, p, plen);
		path[plen] = '\0';
	}

	return openssl_https_get(host, port, path, cert, key, ca_file,
				 out, timeout_sec);
}

static int http_post(const char *url, const char *post_data,
		     struct curl_buf *out, bool use_https, const char *cert,
		     const char *key)
{
	CURL *c = curl_easy_init();
	if (!c)
		return ERR_UNREACHABLE;
	curl_easy_setopt(c, CURLOPT_URL, url);
	curl_easy_setopt(c, CURLOPT_TIMEOUT, 8L);
	curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
	curl_easy_setopt(c, CURLOPT_POST, 1L);
	curl_easy_setopt(c, CURLOPT_POSTFIELDS, post_data);
	curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, curl_write_cb);
	curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
	if (use_https && cert && key) {
		curl_easy_setopt(c, CURLOPT_SSLKEY, key);
		curl_easy_setopt(c, CURLOPT_SSLCERT, cert);
		curl_easy_setopt(c, CURLOPT_SSL_VERIFYPEER, 0L);
		curl_easy_setopt(c, CURLOPT_SSL_VERIFYHOST, 0L);
		curl_easy_setopt(c, CURLOPT_SSL_CIPHER_LIST,
				 "DEFAULT@SECLEVEL=0");
		curl_easy_setopt(c, CURLOPT_SSLVERSION,
				 (long)CURL_SSLVERSION_TLSv1);
	}
	CURLcode rc = curl_easy_perform(c);
	long status = 0;
	curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &status);
	if (rc == CURLE_OK && (status < 200 || status >= 300))
		obs_log(LOG_DEBUG, "[nvhttp] POST %s -> HTTP %ld", url,
			status);
	curl_easy_cleanup(c);
	if (rc != CURLE_OK) {
		obs_log(LOG_DEBUG, "[nvhttp] curl POST: %s",
			curl_easy_strerror(rc));
		return ERR_UNREACHABLE;
	}
	if (status < 200 || status >= 300)
		return ERR_HTTP;
	return ERR_OK;
}

/* ============================== XML property-tree walker ==============================
 *
 * expat's StartElement/EndElement/CharacterData callback model maps directly to
 * Sunshine's ptree viewer use case.  We collect a small fixed set of paths
 * (one for each endpoint's shape) and return via out values.
 */

struct xml_state {
	const char *interest;
	char out[4096];
	int found;
};

static void XMLCALL char_data(void *ud, const XML_Char *s, int len)
{
	struct xml_state *st = ud;
	if (!st->interest || st->found || !len)
		return;
	int n = len < (int)sizeof(st->out) - 1 ? len : (int)sizeof(st->out) - 1;
	memcpy(st->out, s, n);
	st->out[n] = '\0';
	st->found = 1;
}

static void XMLCALL start_elem(void *ud, const XML_Char *name,
			       const XML_Char **attr)
{
	(void)attr;
	struct xml_state *st = ud;
	if (st->interest && strcmp(name, st->interest) == 0) {
		st->found = 0;
		st->out[0] = '\0';
	}
}

static int xml_look_for(const char *xml, const char *elem, char out[1024])
{
	struct xml_state st = {0};
	st.interest = elem;
	XML_Parser p = XML_ParserCreate(NULL);
	if (!p)
		return -1;
	XML_SetUserData(p, &st);
	XML_SetStartElementHandler(p, start_elem);
	XML_SetCharacterDataHandler(p, char_data);
	int len = (int)strlen(xml);
	if (len > 0 && !XML_Parse(p, xml, len, 0)) {
		XML_ParserFree(p);
		return -1;
	}
	XML_ParserFree(p);
	if (!st.found)
		return -1;
	snprintf(out, 4096, "%s", st.out);
	return 0;
}

static int xml_look_for_int(const char *xml, const char *elem, int *out)
{
	char buf[64];
	if (xml_look_for(xml, elem, buf) < 0)
		return -1;
	char *end = NULL;
	long v = strtol(buf, &end, 10);
	if (end == buf)
		return -1;
	if (v < INT_MIN || v > INT_MAX)
		return -1;
	*out = (int)v;
	return 0;
}

struct xml_applist {
	PAPP_LIST head, tail;
	int see_app;
	int depth;
	int in_id, in_name;
	char id_buf[32];
	char name_buf[256];
};

static void XMLCALL app_start(void *ud, const XML_Char *name,
			      const XML_Char **attr)
{
	struct xml_applist *a = ud;
	(void)attr;
	if (strcmp(name, "App") == 0) {
		a->see_app = 1;
		PAPP_LIST n = bzalloc(sizeof(*n));
		if (a->tail)
			a->tail->next = n;
		else
			a->head = n;
		a->tail = n;
	}
	if (a->see_app && strcmp(name, "ID") == 0)
		a->in_id = 1;
	if (a->see_app && strcmp(name, "AppTitle") == 0)
		a->in_name = 1;
}

static void XMLCALL app_end(void *ud, const XML_Char *name)
{
	struct xml_applist *a = ud;
	if (a->see_app) {
		if (strcmp(name, "ID") == 0) {
			a->in_id = 0;
			if (a->tail)
				a->tail->id = atoi(a->id_buf);
		}
		if (strcmp(name, "AppTitle") == 0) {
			a->in_name = 0;
			if (a->tail)
				snprintf(a->tail->name, sizeof(a->tail->name),
					 "%s", a->name_buf);
		}
		if (strcmp(name, "App") == 0)
			a->see_app = 0;
	}
}

static void XMLCALL app_char(void *ud, const XML_Char *s, int len)
{
	struct xml_applist *a = ud;
	if (a->in_id && len < (int)sizeof(a->id_buf)) {
		memcpy(a->id_buf, s, len);
		a->id_buf[len] = '\0';
	}
	if (a->in_name && len < (int)sizeof(a->name_buf)) {
		memcpy(a->name_buf, s, len);
		a->name_buf[len] = '\0';
	}
}

static int xml_collect_applist(const char *xml, PAPP_LIST *head)
{
	struct xml_applist a = {0};
	XML_Parser p = XML_ParserCreate(NULL);
	if (!p)
		return -1;
	XML_SetStartElementHandler(p, app_start);
	XML_SetEndElementHandler(p, app_end);
	XML_SetCharacterDataHandler(p, app_char);
	XML_SetUserData(p, &a);
	int len = (int)strlen(xml);
	if (len > 0 && !XML_Parse(p, xml, len, 0)) {
		XML_ParserFree(p);
		nvhttp_free_applist(a.head);
		return -1;
	}
	XML_ParserFree(p);
	*head = a.head;
	return 0;
}

/* ============================== PEM key/cert files ============================== */

static const char *cert_path(const char *key_dir)
{
	static char p[1024];
	snprintf(p, sizeof(p), "%s/client.pem", key_dir);
	return p;
}
static const char *key_path(const char *key_dir)
{
	static char p[1024];
	snprintf(p, sizeof(p), "%s/key.pem", key_dir);
	return p;
}
static const char *pkcs12_path(const char *key_dir)
{
	static char p[1024];
	snprintf(p, sizeof(p), "%s/client.p12", key_dir);
	return p;
}
static const char *uniq_path(const char *key_dir)
{
	static char p[1024];
	snprintf(p, sizeof(p), "%s/uniqueid.dat", key_dir);
	return p;
}
static const char *server_cert_path(const char *key_dir)
{
	static char p[1024];
	snprintf(p, sizeof(p), "%s/server.pem", key_dir);
	return p;
}

static void write_random_uniqueid(char out[33])
{
	/* Moonlight Qt uses uint64_t random → hex (16 chars, no dashes).
	 * e.g. "a3f1b2c4d5e67890" */
	unsigned char b[8];
	RAND_bytes(b, 8);
	static const char H[] = "0123456789abcdef";
	for (int i = 0; i < 8; i++) {
		out[2 * i] = H[(b[i] >> 4) & 0xf];
		out[2 * i + 1] = H[b[i] & 0xf];
	}
	out[16] = '\0';
}

/* Generate a random UUID hex string (32 chars, no dashes) for the &uuid= param.
 * Moonlight Qt: QUuid::createUuid().toRfc4122().toHex() */
static void write_random_uuid_hex(char out[33])
{
	unsigned char b[16];
	RAND_bytes(b, 16);
	static const char H[] = "0123456789abcdef";
	for (int i = 0; i < 16; i++) {
		out[2 * i] = H[(b[i] >> 4) & 0xf];
		out[2 * i + 1] = H[b[i] & 0xf];
	}
	out[32] = '\0';
}

static void write_uniqueid_to_file(const char *path, const char *id)
{
	FILE *f = fopen(path, "w");
	if (!f)
		return;
	fwrite(id, 1, strlen(id), f);
	fclose(f);
}

static bool read_uniqueid(const char *path, char out[64])
{
	FILE *f = fopen(path, "r");
	if (!f)
		return false;
	if (!fgets(out, 64, f)) {
		fclose(f);
		return false;
	}
	fclose(f);
	size_t len = strlen(out);
	while (len > 0 &&
	       (out[len - 1] == '\n' || out[len - 1] == '\r'))
		out[--len] = '\0';
	return len > 0;
}

static bool ensure_pair_files(const char *key_dir, char uniqueid[64])
{
	os_mkdir(key_dir);

	const char *cp = cert_path(key_dir);
	const char *kp = key_path(key_dir);
	const char *up = uniq_path(key_dir);
	const char *p12 = pkcs12_path(key_dir);

	bool have = os_file_exists(cp) && os_file_exists(kp) &&
		    os_file_exists(up);
	if (have && read_uniqueid(up, uniqueid)) {
		/* Generate .p12 from PEM if missing (needed for Schannel/curl) */
		if (!os_file_exists(p12)) {
			FILE *fc = fopen(cp, "r");
			FILE *fk = fopen(kp, "r");
			if (fc && fk) {
				fclose(fc);
				fclose(fk);
				X509 *x = NULL;
				EVP_PKEY *k = NULL;
				BIO *bc = BIO_new_file(cp, "r");
				BIO *bk = BIO_new_file(kp, "r");
				if (bc) { x = PEM_read_bio_X509(bc, NULL, NULL, NULL); BIO_free(bc); }
				if (bk) { k = PEM_read_bio_PrivateKey(bk, NULL, NULL, NULL); BIO_free(bk); }
				if (x && k) {
					BIO *bout = BIO_new_file(p12, "wb");
					if (bout) {
						i2d_PKCS12_bio(bout, PKCS12_create(
							NULL, "RizipMoonlightStream", k, x, NULL, 0, 0, 0, 0, 0));
						BIO_free(bout);
					}
				}
				if (x) X509_free(x);
				if (k) EVP_PKEY_free(k);
			} else {
				if (fc) fclose(fc);
				if (fk) fclose(fk);
			}
		}
		return true;
	}

	EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, NULL);
	EVP_PKEY_keygen_init(ctx);
	EVP_PKEY_CTX_set_rsa_keygen_bits(ctx, 2048);
	EVP_PKEY *pkey = NULL;
	EVP_PKEY_keygen(ctx, &pkey);
	EVP_PKEY_CTX_free(ctx);

	X509 *x509 = X509_new();
	ASN1_INTEGER *sn = ASN1_INTEGER_new();
	ASN1_INTEGER_set(sn, 1);
	X509_set_serialNumber(x509, sn);
	ASN1_INTEGER_free(sn);
	X509_gmtime_adj(X509_getm_notBefore(x509), 0);
	X509_gmtime_adj(X509_getm_notAfter(x509), 60L * 60 * 24 * 365 * 20);
	X509_set_version(x509, 2);
	X509_set_pubkey(x509, pkey);
	X509_NAME *name = X509_get_subject_name(x509);
	X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
				   (const unsigned char *)"RizipMoonlightStream",
				   -1, -1, 0);
	X509_set_issuer_name(x509, name);
	X509_sign(x509, pkey, EVP_sha256());

	/* Write cert via BIO (avoids OpenSSL file I/O / applink) */
	{
		BIO *bio = BIO_new(BIO_s_mem());
		PEM_write_bio_X509(bio, x509);
		char *pem_data;
		long pem_len = BIO_get_mem_data(bio, &pem_data);
		FILE *f = fopen(cp, "wb");
		if (f) {
			fwrite(pem_data, 1, (size_t)pem_len, f);
			fclose(f);
		}
		BIO_free(bio);
	}
	/* Write key via BIO (avoids OpenSSL file I/O / applink) */
	{
		BIO *bio = BIO_new(BIO_s_mem());
		PEM_write_bio_PrivateKey(bio, pkey, NULL, NULL, 0, NULL, NULL);
		char *pem_data;
		long pem_len = BIO_get_mem_data(bio, &pem_data);
		FILE *f = fopen(kp, "wb");
		if (f) {
			fwrite(pem_data, 1, (size_t)pem_len, f);
			fclose(f);
		}
		BIO_free(bio);
	}

	/* Write PKCS12 for Schannel/curl HTTPS client auth */
	{
		PKCS12 *p12cert = PKCS12_create(NULL, "RizipMoonlightStream",
						pkey, x509, NULL, 0, 0, 0, 0, 0);
		if (p12cert) {
			BIO *bio = BIO_new(BIO_s_mem());
			i2d_PKCS12_bio(bio, p12cert);
			char *p12_data;
			long p12_len = BIO_get_mem_data(bio, &p12_data);
			FILE *f = fopen(p12, "wb");
			if (f) {
				fwrite(p12_data, 1, (size_t)p12_len, f);
				fclose(f);
			}
			BIO_free(bio);
			PKCS12_free(p12cert);
		}
	}

	char idbuf[64];
	write_random_uniqueid(idbuf);
	snprintf(uniqueid, 64, "%s", idbuf);
	write_uniqueid_to_file(up, idbuf);

	X509_free(x509);
	EVP_PKEY_free(pkey);
	return true;
}

static char *slurp_file(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	if (n < 0) {
		fclose(f);
		return NULL;
	}
	fseek(f, 0, SEEK_SET);
	char *buf = bmalloc((size_t)n + 1);
	size_t got = fread(buf, 1, (size_t)n, f);
	buf[got] = '\0';
	fclose(f);
	return buf;
}

/* ============================== OpenSSL helpers ============================== */

static void sha256_buffer(const void *in, size_t len, unsigned char out[32])
{
	SHA256((const unsigned char *)in, len, out);
}

static void sha256_two(const void *a, size_t a_len, const void *b,
		       size_t b_len, unsigned char out[32])
{
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	EVP_DigestInit_ex(ctx, EVP_sha256(), NULL);
	EVP_DigestUpdate(ctx, a, a_len);
	EVP_DigestUpdate(ctx, b, b_len);
	unsigned int len = 0;
	EVP_DigestFinal_ex(ctx, out, &len);
	EVP_MD_CTX_free(ctx);
}

/* AES-128-ECB encrypt without padding -- exactly what Sunshine uses for
 * pairing phases 2/3. */
static int aes128_ecb_no_pad_encrypt(const unsigned char key[16],
				     const unsigned char *in, size_t in_len,
				     unsigned char *out, size_t out_cap)
{
	if (out_cap < ((in_len + 15) / 16) * 16)
		return -1;
	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
	if (!ctx)
		return -1;
	int r = -1;
	if (EVP_EncryptInit_ex(ctx, EVP_aes_128_ecb(), NULL, key, NULL) != 1)
		goto out;
	EVP_CIPHER_CTX_set_padding(ctx, 0);
	int written = 0, total = 0;
	if (EVP_EncryptUpdate(ctx, out, &written, in, (int)in_len) != 1)
		goto out;
	total += written;
	if (EVP_EncryptFinal_ex(ctx, out + total, &written) != 1)
		goto out;
	total += written;
	r = total;
out:
	EVP_CIPHER_CTX_free(ctx);
	return r;
}

static int aes128_ecb_no_pad_decrypt(const unsigned char key[16],
				     const unsigned char *in, size_t in_len,
				     unsigned char *out, size_t out_cap)
{
	if (in_len % 16 != 0 || out_cap < in_len)
		return -1;
	EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
	if (!ctx)
		return -1;
	int r = -1;
	if (EVP_DecryptInit_ex(ctx, EVP_aes_128_ecb(), NULL, key, NULL) != 1)
		goto out;
	EVP_CIPHER_CTX_set_padding(ctx, 0);
	int written = 0, total = 0;
	if (EVP_DecryptUpdate(ctx, out, &written, in, (int)in_len) != 1)
		goto out;
	total += written;
	if (EVP_DecryptFinal_ex(ctx, out + total, &written) != 1)
		goto out;
	total += written;
	r = total;
out:
	EVP_CIPHER_CTX_free(ctx);
	return r;
}

static int sign_sha256(EVP_PKEY *pkey, const void *data, size_t len,
		       unsigned char *out, size_t out_cap)
{
	EVP_MD_CTX *ctx = EVP_MD_CTX_new();
	if (!ctx)
		return -1;
	int r = -1;
	if (EVP_DigestSignInit(ctx, NULL, EVP_sha256(), NULL, pkey) != 1)
		goto out;
	if (EVP_DigestSignUpdate(ctx, data, len) != 1)
		goto out;
	size_t siglen = 0;
	if (EVP_DigestSignFinal(ctx, NULL, &siglen) != 1)
		goto out;
	if (siglen > out_cap)
		goto out;
	if (EVP_DigestSignFinal(ctx, out, &siglen) != 1)
		goto out;
	r = (int)siglen;
out:
	EVP_MD_CTX_free(ctx);
	return r;
}

static int signature_of_cert(X509 *x509, unsigned char *out, size_t out_cap)
{
	const ASN1_BIT_STRING *asn1 = NULL;
	X509_get0_signature(&asn1, NULL, x509);
	int n = ASN1_STRING_length(asn1);
	if (n <= 0 || (size_t)n > out_cap)
		return -1;
	memcpy(out, ASN1_STRING_get0_data(asn1), n);
	return n;
}

static X509 *x509_from_pem(const char *pem)
{
	BIO *bio = BIO_new_mem_buf(pem, -1);
	X509 *x = PEM_read_bio_X509(bio, NULL, NULL, NULL);
	BIO_free(bio);
	return x;
}

static EVP_PKEY *pkey_from_pem(const char *pem)
{
	BIO *bio = BIO_new_mem_buf(pem, -1);
	EVP_PKEY *p = PEM_read_bio_PrivateKey(bio, NULL, NULL, NULL);
	BIO_free(bio);
	return p;
}

/* ============================== /serverinfo ==============================

 * The endpoint lives at <base>-5 from the configured port and is plain
 * HTTP (we use the legacy 47984 HTTP endpoint -- no client cert -- for
 * reachability; full HTTPS /serverinfo over the paired-cert channel
 * returns `paired`=1 once authorized, mirroring GFE semantics).
 */

static void url_root(char out[512], const char *host, int port, bool https)
{
	snprintf(out, 512, "%s://%s:%d", https ? "https" : "http", host, port);
}

int nvhttp_connect(nvhttp_session_t *s, const char *host, const char *key_dir,
		   int port)
{
	if (!s || !host || !key_dir)
		return ERR_LAUNCH;

	memset(s, 0, sizeof(*s));
	snprintf(s->host, sizeof(s->host), "%s", host);
	snprintf(s->key_dir, sizeof(s->key_dir), "%s", key_dir);
	s->port = (port > 0) ? port : 47989;

	/* Read uniqueid from disk if cert files exist */
	bool have_certs = ensure_pair_files(key_dir, s->pair.device_unique_id);
	if (have_certs && s->pair.device_unique_id[0] == '\0') {
		FILE *f = fopen(uniq_path(key_dir), "r");
		if (f) {
			fgets(s->pair.device_unique_id,
			      sizeof(s->pair.device_unique_id), f);
			fclose(f);
		}
	}

	/* Step 1: HTTP /serverinfo to get basic server info (HttpsPort, etc.)
	 * Plain HTTP does NOT report paired status for Sunshine — it always
	 * returns paired=0. We need the HTTPS port from here first. */
	char url_root_http[512];
	url_root(url_root_http, s->host, s->port, false);
	char url_http[768];
	snprintf(url_http, sizeof(url_http), "%s/serverinfo", url_root_http);

	struct curl_buf buf = {0};
	obs_log(LOG_DEBUG, "[Rizip Moonlight] nvhttp_connect: HTTP GET %s", url_http);
	int rc = http_get(url_http, &buf, false, NULL, NULL, NULL, 8L);
	if (rc != ERR_OK) {
		obs_log(LOG_WARNING, "[Rizip Moonlight] nvhttp_connect: HTTP /serverinfo failed rc=%d", rc);
		bfree(buf.data);
		return rc;
	}

	if (!buf.data || buf.len == 0) {
		obs_log(LOG_WARNING, "[Rizip Moonlight] nvhttp_connect: empty HTTP response");
		bfree(buf.data);
		return ERR_HTTP;
	}

	obs_log(LOG_DEBUG, "[Rizip Moonlight] nvhttp_connect: HTTP /serverinfo (%zu bytes): %.500s",
		buf.len, buf.data);

	/* Parse basic info from HTTP response */
	char app_v[1024] = {0};
	if (xml_look_for(buf.data, "appversion", app_v) == 0) {
		if (s->server.serverInfo.serverInfoAppVersion)
			bfree((void *)s->server.serverInfo
				      .serverInfoAppVersion);
		s->server.serverInfo.serverInfoAppVersion = bstrdup(app_v);
	}

	int scm = 0;
	(void)xml_look_for_int(buf.data, "ServerCodecModeSupport", &scm);
	s->server.serverInfo.serverCodecModeSupport = scm;

	int https_port = 0;
	if (xml_look_for_int(buf.data, "HttpsPort", &https_port) == 0 &&
	    https_port > 0)
		s->https_port = https_port;
	else
		s->https_port = s->port - 5;

	bfree(buf.data);

	/* Step 2: Determine paired status.
	 * We trust LOCAL cert files rather than the server's /serverinfo
	 * paired flag. The server may report paired=0 over HTTP (Sunshine
	 * requires client cert over HTTPS to report paired=1, and PEM
	 * client certs may not work with all SSL backends).
	 * If cert files exist on disk, we were paired — proceed. */
	if (have_certs && os_file_exists(cert_path(key_dir)) &&
	    os_file_exists(key_path(key_dir)) &&
	    os_file_exists(server_cert_path(key_dir))) {
		s->server.paired = true;
		obs_log(LOG_INFO, "[Rizip Moonlight] nvhttp_connect: client certs + server cert found on disk, treating as paired");
	} else {
		s->server.paired = false;
		obs_log(LOG_INFO, "[Rizip Moonlight] nvhttp_connect: no client certs, treating as unpaired");
	}

	obs_log(LOG_INFO, "[Rizip Moonlight] nvhttp_connect: host=%s port=%d https_port=%d paired=%d certs=%d",
		host, s->port, s->https_port, s->server.paired, have_certs);

	s->server.serverInfo.address = bstrdup(host);

	return ERR_OK;
}

/* ============================== pairing flow ============================== */

/*
 * Sunshine pairing (4 phases).  All hex strings are lowercase hex of
 * the raw bytes -- Sunshine tolerates either case.
 *
 * NOTE: this code is DESIGNED against LizardByte/Sunshine's
 * 2026.x nvhttp.cpp + crypto.cpp, but the cryptographic handshake
 * has not been live-tested against a running Sunshine host.  The
 * salt/PIN -> AES-ECB -> challenges -> secret/signature paths
 * follow the reference source, but if pairing fails the most likely
 * culprits are: SSL_CTX options for the supplied client cert,
 * signature/padding mismatches, or carry-over of Sunshine's
 * requirement that pairing state be cached across HTTP requests.
 * Plan §4 step 5 -- "pair against your real Sunshine instance" --
 * is the in-the-loop test that proves these right.
 */

static int pair_phase1_getservercert(nvhttp_session_t *s,
				     const char *devicename,
				     char plaincert_hex_out[],
				     size_t plaincert_hex_cap)
{
	char salt_hex[65];
	hex_encode(s->pair.client_salt, 16, salt_hex);

	/* Moonlight sends the PEM certificate hex-encoded (ASCII PEM text → hex).
	 * Match Moonlight Qt: IdentityManager::get()->getCertificate().toHex() */
	char *my_cert_pem = slurp_file(cert_path(s->key_dir));
	if (!my_cert_pem)
		return ERR_PAIR_REJECTED;

	size_t pem_len = strlen(my_cert_pem);
	char *cert_hex = bmalloc(pem_len * 2 + 1);
	hex_encode((const unsigned char *)my_cert_pem, pem_len, cert_hex);
	bfree(my_cert_pem);

	/* Build URL - PEM hex can be ~4000 chars, so allocate generously */
	char uuid_hex[33];
	write_random_uuid_hex(uuid_hex);
	size_t url_cap = strlen(s->host) + strlen(devicename) + strlen(s->pair.device_unique_id) + strlen(salt_hex) + pem_len * 2 + 256;
	char *url = bmalloc(url_cap);
	snprintf(url, url_cap,
		 "http://%s:%d/pair?uniqueid=%s&uuid=%s&devicename=%s"
		 "&phrase=getservercert&salt=%s&clientcert=%s&updateState=1",
		 s->host, s->port, s->pair.device_unique_id, uuid_hex,
		 devicename, salt_hex, cert_hex);
	bfree(cert_hex);

	struct curl_buf b = {0};
	/* Sunshine holds this response until the user enters the PIN
	 * in the web UI.  Give them 120 seconds. */
	int rc = http_get(url, &b, false, NULL, NULL, NULL, 120L);
	bfree(url);
	if (rc != ERR_OK) {
		bfree(b.data);
		obs_log(LOG_ERROR, "[Rizip Moonlight] Phase 1 (getservercert): HTTP failed rc=%d", rc);
		return ERR_PAIR_REJECTED;
	}

	if (!plaincert_hex_out || plaincert_hex_cap == 0) {
		bfree(b.data);
		return ERR_PAIR_REJECTED;
	}
	xml_look_for(b.data, "plaincert", plaincert_hex_out);
	bfree(b.data);
	if (!plaincert_hex_out[0]) {
		obs_log(LOG_ERROR, "[Rizip Moonlight] Phase 1: no plaincert in response");
		return ERR_PAIR_REJECTED;
	}
	obs_log(LOG_INFO, "[Rizip Moonlight] Phase 1 (getservercert): OK");
	return ERR_OK;
}

static int pair_phase2_clientchallenge(nvhttp_session_t *s,
				      const char *devicename)
{
	/* Phase 2: Generate random 16-byte client challenge */
	RAND_bytes(s->pair.client_challenge, sizeof(s->pair.client_challenge));

	/* AES-128-ECB encrypt the client challenge with our derived key */
	unsigned char enc_challenge[16];
	int enc_len = aes128_ecb_no_pad_encrypt(
		s->pair.aes_key, s->pair.client_challenge,
		sizeof(s->pair.client_challenge), enc_challenge,
		sizeof(enc_challenge));
	if (enc_len <= 0)
		return ERR_PAIR_REJECTED;

	/* Hex encode the encrypted challenge */
	char challenge_hex[33];
	hex_encode(enc_challenge, sizeof(enc_challenge), challenge_hex);

	char uuid_hex[33];
	write_random_uuid_hex(uuid_hex);

	/* GET /pair?uniqueid=...&uuid=...&devicename=...&updateState=1&clientchallenge=<hex> */
	char url[4096];
	snprintf(url, sizeof(url),
		 "http://%s:%d/pair?uniqueid=%s&uuid=%s"
		 "&devicename=%s&updateState=1&clientchallenge=%s",
		 s->host, s->port, s->pair.device_unique_id, uuid_hex,
		 devicename, challenge_hex);

	struct curl_buf b = {0};
	int rc = http_get(url, &b, false, NULL, NULL, NULL, 30L);
	if (rc != ERR_OK) {
		obs_log(LOG_ERROR, "[Rizip Moonlight] Phase 2: HTTP failed rc=%d", rc);
		bfree(b.data);
		return ERR_PAIR_REJECTED;
	}

	/* Read <challengeresponse> from XML response */
	char resp_hex[256] = {0};
	rc = xml_look_for(b.data, "challengeresponse", resp_hex);
	if (rc == 0) {
		char status_msg[256] = {0};
		xml_look_for(b.data, "status_message", status_msg);
		int paired_val = 0;
		xml_look_for_int(b.data, "paired", &paired_val);
		obs_log(LOG_ERROR, "[Rizip Moonlight] Phase 2: paired=%d, status_message='%s', body='%.200s'",
			paired_val, status_msg, b.data);
	}
	bfree(b.data);
	if (rc != 0 || !resp_hex[0])
		return ERR_PAIR_REJECTED;

	/* Decode the hex response */
	unsigned char resp_bytes[256];
	int resp_len = hex_decode(resp_hex, resp_bytes, sizeof(resp_bytes));
	if (resp_len <= 0 || resp_len % 16 != 0)
		return ERR_PAIR_REJECTED;

	/* AES-128-ECB decrypt the response */
	unsigned char dec_resp[256];
	int dec_len = aes128_ecb_no_pad_decrypt(
		s->pair.aes_key, resp_bytes, (size_t)resp_len, dec_resp,
		sizeof(dec_resp));
	if (dec_len <= 0) {
		obs_log(LOG_ERROR, "[Rizip Moonlight] Phase 2: AES decrypt failed (len=%d)", dec_len);
		return ERR_PAIR_REJECTED;
	}

	/* The decrypted response contains (per Sunshine nvhttp.cpp clientchallenge):
	 * [0-31]:  SHA256 hash of (client_challenge || server_cert_sig || server_secret)
	 * [32-47]: server challenge (16 bytes) */
	if (dec_len < 48) {
		obs_log(LOG_ERROR, "[Rizip Moonlight] Phase 2: response too short (len=%d)", dec_len);
		return ERR_PAIR_REJECTED;
	}

	memcpy(s->pair.server_challenge, dec_resp + 32, 16);

	obs_log(LOG_INFO, "[Rizip Moonlight] Phase 2 (clientchallenge): OK, server_challenge=%02x%02x%02x%02x...",
		s->pair.server_challenge[0], s->pair.server_challenge[1],
		s->pair.server_challenge[2], s->pair.server_challenge[3]);
	return ERR_OK;
}

static int pair_phase3_serverchallengeresp(nvhttp_session_t *s,
					  const char *devicename)
{
	/* Phase 3 (Sunshine serverchallengeresp):
	 *
	 * The client must compute:
	 *   hash = SHA256(server_challenge || client_cert_signature || client_secret)
	 * Then AES-ECB encrypt the hash and send it.
	 *
	 * Sunshine decrypts it, stores as sess.clienthash, and later
	 * compares against the hash it computes in phase 4. */

	/* Generate random 16-byte client secret */
	RAND_bytes(s->pair.client_secret, sizeof(s->pair.client_secret));

	/* Sign the client secret with our private key (needed for phase 4) */
	EVP_PKEY *pkey = NULL;
	{
		char *key_pem = slurp_file(key_path(s->key_dir));
		if (!key_pem)
			return ERR_PAIR_REJECTED;
		pkey = pkey_from_pem(key_pem);
		bfree(key_pem);
		if (!pkey)
			return ERR_PAIR_REJECTED;
	}

	unsigned char secret_sig[512];
	int secret_siglen = sign_sha256(pkey, s->pair.client_secret,
					sizeof(s->pair.client_secret),
					secret_sig, sizeof(secret_sig));
	EVP_PKEY_free(pkey);
	if (secret_siglen <= 0)
		return ERR_PAIR_REJECTED;

	/* Get our client certificate signature (not the server's!).
	 * Moonlight Qt: challengeResponse.append(getSignatureFromCert(m_Cert))
	 * The server validates Phase 3 using the client cert signature it
	 * received in Phase 1 — so we must use OUR cert's signature, not the
	 * server's. */
	if (s->pair.client_cert_sig_len <= 0) {
		/* Should have been extracted during nvhttp_begin_pairing,
		 * but fall back to reading from disk if not. */
		char *cert_pem = slurp_file(cert_path(s->key_dir));
		if (!cert_pem)
			return ERR_PAIR_REJECTED;
		BIO *bio = BIO_new_mem_buf(cert_pem, -1);
		X509 *x509 = PEM_read_bio_X509(bio, NULL, NULL, NULL);
		BIO_free(bio);
		bfree(cert_pem);
		if (!x509)
			return ERR_PAIR_REJECTED;
		s->pair.client_cert_sig_len = signature_of_cert(
			x509, s->pair.client_cert_sig,
			sizeof(s->pair.client_cert_sig));
		X509_free(x509);
		if (s->pair.client_cert_sig_len <= 0)
			return ERR_PAIR_REJECTED;
	}

	/* Build hash = SHA256(server_challenge || client_cert_signature || client_secret) */
	unsigned char hash_input[16 + 512 + 16];
	int hash_input_len = 0;
	memcpy(hash_input + hash_input_len, s->pair.server_challenge, 16);
	hash_input_len += 16;
	memcpy(hash_input + hash_input_len, s->pair.client_cert_sig,
	       (size_t)s->pair.client_cert_sig_len);
	hash_input_len += s->pair.client_cert_sig_len;
	memcpy(hash_input + hash_input_len, s->pair.client_secret, 16);
	hash_input_len += 16;

	unsigned char hash[32];
	SHA256(hash_input, (size_t)hash_input_len, hash);

	/* AES-ECB encrypt the hash */
	unsigned char enc_hash[32];
	int enc_len = aes128_ecb_no_pad_encrypt(
		s->pair.aes_key, hash, sizeof(hash), enc_hash,
		sizeof(enc_hash));
	if (enc_len <= 0)
		return ERR_PAIR_REJECTED;

	char enc_hex[65];
	hex_encode(enc_hash, (size_t)enc_len, enc_hex);

	char uuid_hex[33];
	write_random_uuid_hex(uuid_hex);

	/* GET /pair?uniqueid=...&uuid=...&devicename=...&updateState=1&serverchallengeresp=<hex> */
	char url[4096];
	snprintf(url, sizeof(url),
		 "http://%s:%d/pair?uniqueid=%s&uuid=%s"
		 "&devicename=%s&updateState=1&serverchallengeresp=%s",
		 s->host, s->port, s->pair.device_unique_id, uuid_hex,
		 devicename, enc_hex);

	struct curl_buf b = {0};
	int rc = http_get(url, &b, false, NULL, NULL, NULL, 30L);
	if (rc != ERR_OK) {
		obs_log(LOG_ERROR, "[Rizip Moonlight] Phase 3: HTTP failed rc=%d", rc);
		bfree(b.data);
		return ERR_PAIR_REJECTED;
	}

	/* Read <pairingsecret> from XML response */
	char secret_hex[512] = {0};
	rc = xml_look_for(b.data, "pairingsecret", secret_hex);
	if (rc == 0) {
		char status_msg[256] = {0};
		xml_look_for(b.data, "status_message", status_msg);
		int paired_val = 0;
		xml_look_for_int(b.data, "paired", &paired_val);
		obs_log(LOG_ERROR, "[Rizip Moonlight] Phase 3: paired=%d, status_message='%s', body='%.200s'",
			paired_val, status_msg, b.data);
	}
	bfree(b.data);
	if (rc != 0 || !secret_hex[0])
		return ERR_PAIR_REJECTED;

	/* Decode the pairing secret */
	unsigned char secret_bytes[256];
	int secret_len = hex_decode(secret_hex, secret_bytes, sizeof(secret_bytes));
	if (secret_len <= 0)
		return ERR_PAIR_REJECTED;

	/* The pairing secret contains: serversecret(16) || server_signature(64) */
	if (secret_len < 80)
		return ERR_PAIR_REJECTED;

	memcpy(s->pair.server_pairing_secret, secret_bytes, (size_t)secret_len);
	s->pair.server_pairing_secret_len = secret_len;

	obs_log(LOG_INFO, "[Rizip Moonlight] Phase 3 (serverchallengeresp): OK, pairingsecret_len=%d", secret_len);
	return ERR_OK;
}

static int pair_phase4_clientpairingsecret(nvhttp_session_t *s,
					  const char *devicename)
{
	/* Phase 4: Send client_secret (same random value used in phase 3's hash).
	 * Moonlight Qt: clientPairingSecret.append(clientSecretData) */
	unsigned char client_pairing_secret[16];
	memcpy(client_pairing_secret, s->pair.client_secret, 16);

	/* Sign with our private key */
	EVP_PKEY *pkey = NULL;
	{
		char *key_pem = slurp_file(key_path(s->key_dir));
		if (!key_pem)
			return ERR_PAIR_REJECTED;
		pkey = pkey_from_pem(key_pem);
		bfree(key_pem);
		if (!pkey)
			return ERR_PAIR_REJECTED;
	}

	unsigned char sig[512];
	int siglen = sign_sha256(pkey, client_pairing_secret, 16, sig,
				 sizeof(sig));
	EVP_PKEY_free(pkey);
	if (siglen <= 0)
		return ERR_PAIR_REJECTED;

	/* Build the POST data: secret(16) + signature */
	unsigned char payload[16 + 512];
	memcpy(payload, client_pairing_secret, 16);
	memcpy(payload + 16, sig, (size_t)siglen);
	char payload_hex[(16 + 512) * 2 + 1];
	hex_encode(payload, (size_t)(16 + siglen), payload_hex);

	char uuid_hex[33];
	write_random_uuid_hex(uuid_hex);

	/* GET /pair?uniqueid=...&uuid=...&devicename=...&updateState=1&clientpairingsecret=<hex> */
	char url[4096];
	snprintf(url, sizeof(url),
		 "http://%s:%d/pair?uniqueid=%s&uuid=%s"
		 "&devicename=%s&updateState=1&clientpairingsecret=%s",
		 s->host, s->port, s->pair.device_unique_id, uuid_hex,
		 devicename, payload_hex);

	struct curl_buf b = {0};
	int rc = http_get(url, &b, false, NULL, NULL, NULL, 30L);
	if (rc != ERR_OK) {
		obs_log(LOG_ERROR, "[Rizip Moonlight] Phase 4: HTTP failed rc=%d", rc);
		bfree(b.data);
		return ERR_PAIR_REJECTED;
	}

	/* Check for <paired>1</paired> in response */
	int paired_val = 0;
	xml_look_for_int(b.data, "paired", &paired_val);
	if (paired_val != 1) {
		char status_msg[256] = {0};
		xml_look_for(b.data, "status_message", status_msg);
		obs_log(LOG_ERROR, "[Rizip Moonlight] Phase 4: paired=%d, status_message='%s', body='%.300s'",
			paired_val, status_msg, b.data);
	}
	bfree(b.data);

	if (paired_val != 1) {
		obs_log(LOG_ERROR, "[Rizip Moonlight] Phase 4: Sunshine returned paired=0 (hash/signature mismatch → check PIN or cert)");
		return ERR_PAIR_REJECTED;
	}

	obs_log(LOG_INFO, "[Rizip Moonlight] Phase 4 (clientpairingsecret): OK");
	return ERR_OK;
}

static int pair_phase5_pairchallenge(nvhttp_session_t *s,
				    const char *devicename)
{
	/* Phase 5 (pairchallenge): HTTPS GET — matches moonlight-qt which
	 * sends this over the encrypted channel. The server verifies the
	 * client cert is now trusted. */

	char uuid_hex[33];
	write_random_uuid_hex(uuid_hex);

	char url[2048];
	snprintf(url, sizeof(url),
		 "https://%s:%d/pair?uniqueid=%s&uuid=%s"
		 "&devicename=%s&updateState=1&phrase=pairchallenge",
		 s->host, s->https_port, s->pair.device_unique_id,
		 uuid_hex, devicename);

	struct curl_buf b = {0};
	int rc = http_get(url, &b, true, cert_path(s->key_dir),
			  key_path(s->key_dir),
			  server_cert_path(s->key_dir), 30L);
	if (rc != ERR_OK) {
		bfree(b.data);
		return ERR_OK;
	}

	int paired_val = 0;
	xml_look_for_int(b.data, "paired", &paired_val);
	bfree(b.data);

	if (paired_val != 1)
		return ERR_PAIR_REJECTED;

	return ERR_OK;
}

int nvhttp_begin_pairing(nvhttp_session_t *s, const char *pin,
			 const char *devicename, char status_out[256])
{
	if (!s || !pin || !pin[0])
		return ERR_PAIR_REJECTED;
	if (!devicename || !devicename[0])
		devicename = "RizipMoonlightStream";

	if (!ensure_pair_files(s->key_dir, s->pair.device_unique_id))
		return ERR_PAIR_REJECTED;

	/* Pre-extract our client certificate signature. Phase 3 hash uses
	 * client_cert_sig (not the server's), matching Moonlight Qt:
	 * challengeResponse.append(getSignatureFromCert(m_Cert)) */
	{
		char *cert_pem = slurp_file(cert_path(s->key_dir));
		if (!cert_pem)
			return ERR_PAIR_REJECTED;
		BIO *bio = BIO_new_mem_buf(cert_pem, -1);
		X509 *x509 = PEM_read_bio_X509(bio, NULL, NULL, NULL);
		BIO_free(bio);
		bfree(cert_pem);
		if (!x509)
			return ERR_PAIR_REJECTED;
		s->pair.client_cert_sig_len = signature_of_cert(
			x509, s->pair.client_cert_sig,
			sizeof(s->pair.client_cert_sig));
		X509_free(x509);
		if (s->pair.client_cert_sig_len <= 0) {
			obs_log(LOG_ERROR, "[Rizip Moonlight] Failed to extract client cert signature");
			return ERR_PAIR_REJECTED;
		}
		obs_log(LOG_INFO, "[Rizip Moonlight] Client cert signature extracted (%d bytes)",
			s->pair.client_cert_sig_len);
	}

	RAND_bytes(s->pair.client_salt, sizeof(s->pair.client_salt));

	obs_log(LOG_INFO, "[Rizip Moonlight] Pairing with PIN='%s', host=%s, uniqueid=%s",
		pin, s->host, s->pair.device_unique_id);

	unsigned char derived_aes[32];
	sha256_two(s->pair.client_salt, 16, pin, strlen(pin), derived_aes);
	memcpy(s->pair.aes_key, derived_aes, 16);

	char plaincert_hex[8192] = {0};
	int rc = pair_phase1_getservercert(s, devicename, plaincert_hex, sizeof(plaincert_hex));
	if (rc != ERR_OK) {
		snprintf(status_out, 256,
			 "Phase 1 (getservercert) failed; check connectivity");
		return rc;
	}

	/* Save Sunshine's server cert for TLS pinning.
	 * Like moonlight-qt, we pin the self-signed cert from Phase 1
	 * and compare it post-handshake. */
	{
		unsigned char cert_der[4096];
		int cert_der_len = hex_decode(plaincert_hex, cert_der,
					      sizeof(cert_der));
		if (cert_der_len > 0) {
			/* plaincert_hex is hex-encoded PEM text, decode to raw PEM */
			char pem_text[4096];
			int pem_len = 0;
			for (int i = 0; i < cert_der_len && pem_len < (int)sizeof(pem_text) - 1; i++)
				pem_text[pem_len++] = (char)cert_der[i];
			pem_text[pem_len] = '\0';

			const char *sp = server_cert_path(s->key_dir);
			FILE *f = fopen(sp, "w");
			if (f) {
				fwrite(pem_text, 1, (size_t)pem_len, f);
				fclose(f);
				obs_log(LOG_INFO, "[Rizip Moonlight] Saved Sunshine server cert to %s (%d bytes)",
					sp, pem_len);
			}
		}
	}

	rc = pair_phase2_clientchallenge(s, devicename);
	if (rc != ERR_OK) {
		snprintf(status_out, 256, "Phase 2 (clientchallenge) failed");
		return rc;
	}

	rc = pair_phase3_serverchallengeresp(s, devicename);
	if (rc != ERR_OK) {
		snprintf(status_out, 256, "Phase 3 (serverchallengeresp) failed");
		return rc;
	}

	rc = pair_phase4_clientpairingsecret(s, devicename);
	if (rc != ERR_OK) {
		snprintf(status_out, 256, "Phase 4 (clientpairingsecret) failed");
		return rc;
	}

	/* Phase 5: pairchallenge over HTTPS. Confirms the client cert is
	 * now accepted by Sunshine's HTTPS server. */
	rc = pair_phase5_pairchallenge(s, devicename);
	if (rc != ERR_OK) {
		snprintf(status_out, 256,
			 "Phase 5 (pairchallenge) failed -- pairing may "
			 "still have succeeded; try connecting");
		/* Don't treat phase 5 failure as fatal -- Sunshine may have
		 * already accepted the cert in phase 4. The user can try
		 * connecting to verify. */
	}

	s->pair.paired = true;
	s->server.paired = true;
	snprintf(status_out, 256, "Paired successfully");
	return ERR_OK;
}

/* ============================== /launch ============================== */

int nvhttp_launch(nvhttp_session_t *s, const STREAM_CONFIGURATION *cfg,
		  int app_id, const unsigned char (*rikey)[16], uint32_t rikeyid,
		  char status_out[256])
{
	if (!s || !cfg)
		return ERR_LAUNCH;

	blog(LOG_INFO, "[Rizip Moonlight] nvhttp_launch: host=%s https_port=%d app_id=%d %dx%d@%d",
	     s->host, s->https_port, app_id, cfg->width, cfg->height, cfg->fps);

	char rikey_qs[64] = {0};
	if (rikey && rikeyid) {
		char rikey_hex[33];
		hex_encode(*rikey, 16, rikey_hex);
		snprintf(rikey_qs, sizeof(rikey_qs), "&rikey=%s&rikeyid=%u",
			 rikey_hex, (unsigned)rikeyid);
	}

	char url_root_str[512];
	url_root(url_root_str, s->host, s->https_port, true);
	int hdr_mode = (cfg->supportedVideoFormats & VIDEO_FORMAT_MASK_10BIT)
			       ? 1
			       : 0;
	char url[4096];
	snprintf(url, sizeof(url),
		 "%s/launch?uniqueid=%s&appid=%d&mode=%dx%dx%d"
		 "&bitrate=%d&sops=1"
		 "&surroundAudioInfo=0&surroundParams=&continuousAudio=0"
		 "&audiosamplerate=48000&audiochannels=2"
		 "&localAudioPlayMode=0&gcmap=0&hdrMode=%d&corever=0%s",
		 url_root_str, s->pair.device_unique_id, app_id,
		 cfg->width, cfg->height, cfg->fps, cfg->bitrate,
		 hdr_mode, rikey_qs);

	blog(LOG_INFO, "[Rizip Moonlight] nvhttp_launch: URL %s", url);

	struct curl_buf b = {0};
	int rc = http_get(url, &b, true, cert_path(s->key_dir),
			  key_path(s->key_dir),
			  server_cert_path(s->key_dir), 30L);
	if (rc != ERR_OK) {
		blog(LOG_ERROR, "[Rizip Moonlight] nvhttp_launch: HTTP GET failed rc=%d", rc);
		bfree(b.data);
		snprintf(status_out, 256, "/launch HTTP error %d", rc);
		return ERR_LAUNCH;
	}

	blog(LOG_INFO, "[Rizip Moonlight] nvhttp_launch: response %.300s",
	     b.data ? b.data : "(null)");

	char session[1024];
	int s_ok = xml_look_for(b.data, "sessionUrl0", session);
	int gamesession = 0;
	xml_look_for_int(b.data, "gamesession", &gamesession);
	if (s_ok < 0 || gamesession != 1) {
		blog(LOG_ERROR, "[Rizip Moonlight] nvhttp_launch: no sessionUrl0 (s_ok=%d) or gamesession=%d",
		     s_ok, gamesession);
		char status_msg[256] = {0};
		xml_look_for(b.data, "status_message", status_msg);
		blog(LOG_ERROR, "[Rizip Moonlight] nvhttp_launch: status_message='%s'", status_msg);
		snprintf(status_out, 256, "/launch refused: %s", status_msg);
		bfree(b.data);
		return ERR_LAUNCH;
	}

	if (s->server.serverInfo.rtspSessionUrl)
		bfree((void *)s->server.serverInfo.rtspSessionUrl);
	s->server.serverInfo.rtspSessionUrl = bstrdup(session);

	char status_msg[256];
	if (xml_look_for(b.data, "status_message", status_msg) == 0)
		snprintf(status_out, 256, "%s", status_msg);
	else
		status_out[0] = '\0';

	bfree(b.data);
	return ERR_OK;
}

/* ============================== /cancel ============================== */

int nvhttp_cancel(nvhttp_session_t *s)
{
	if (!s)
		return ERR_HTTP;

	char url_root_str[512];
	url_root(url_root_str, s->host, s->https_port, true);

	char url[1024];
	snprintf(url, sizeof(url), "%s/cancel?uniqueid=%s",
		 url_root_str, s->pair.device_unique_id);

	blog(LOG_INFO, "[Rizip Moonlight] nvhttp_cancel: GET %s", url);

	struct curl_buf b = {0};
	int rc = http_get(url, &b, true, cert_path(s->key_dir),
			  key_path(s->key_dir),
			  server_cert_path(s->key_dir), 8L);
	bfree(b.data);

	if (rc != ERR_OK) {
		blog(LOG_WARNING, "[Rizip Moonlight] nvhttp_cancel: failed rc=%d (may be OK if no session)", rc);
		/* Ignore errors -- Sunshine may already have no active session */
	}
	return ERR_OK;
}

int nvhttp_get_applist(nvhttp_session_t *s, PAPP_LIST *out_list)
{
	if (!s || !out_list)
		return ERR_HTTP;
	*out_list = NULL;

	char url_root_str[512];
	url_root(url_root_str, s->host, s->https_port, true);
	char url[768];
	snprintf(url, sizeof(url), "%s/applist", url_root_str);

	struct curl_buf b = {0};
	int rc = http_get(url, &b, true, cert_path(s->key_dir),
			  key_path(s->key_dir),
			  server_cert_path(s->key_dir), 30L);
	if (rc != ERR_OK) {
		bfree(b.data);
		return rc;
	}

	if (!ensure_pair_files(s->key_dir, s->pair.device_unique_id)) {
		bfree(b.data);
		return ERR_PAIR_REJECTED;
	}

	blog(LOG_INFO, "[Rizip Moonlight] nvhttp_get_applist: raw response (%zu bytes): %.500s",
	     b.len, b.data ? b.data : "(null)");

	PAPP_LIST head = NULL;
	int ok = xml_collect_applist(b.data, &head);
	bfree(b.data);
	if (ok != 0) {
		blog(LOG_ERROR, "[Rizip Moonlight] nvhttp_get_applist: XML parse failed");
		nvhttp_free_applist(head);
		return ERR_XML;
	}
	PAPP_LIST cur = head;
	int idx = 0;
	while (cur) {
		blog(LOG_INFO, "[Rizip Moonlight] nvhttp_get_applist: [%d] id=%d name='%s'",
		     idx, cur->id, cur->name);
		cur = cur->next;
		idx++;
	}
	if (idx == 0)
		blog(LOG_WARNING, "[Rizip Moonlight] nvhttp_get_applist: NO apps returned by server");
	*out_list = head;
	return ERR_OK;
}

void nvhttp_free_applist(PAPP_LIST list)
{
	while (list) {
		PAPP_LIST next = list->next;
		bfree(list);
		list = next;
	}
}

int nvhttp_get_running_app(nvhttp_session_t *s, int *out_app_id)
{
	if (!s || !out_app_id)
		return ERR_HTTP;
	*out_app_id = 0;

	char url_root_str[512];
	url_root(url_root_str, s->host, s->https_port, true);
	char url[768];
	snprintf(url, sizeof(url), "%s/serverinfo", url_root_str);

	struct curl_buf b = {0};
	int rc = http_get(url, &b, true, cert_path(s->key_dir),
			  key_path(s->key_dir),
			  server_cert_path(s->key_dir), 8L);
	if (rc != ERR_OK) {
		bfree(b.data);
		return rc;
	}

	if (!b.data || b.len == 0) {
		bfree(b.data);
		return ERR_HTTP;
	}

	/* Sunshine reports state = SUNSHINE_SERVER_BUSY while an app is
	 * running, and currentgame = the running app ID. GFE 2.8+ keeps
	 * currentgame set to the last played game even after it exits, so
	 * we MUST gate on the state field like moonlight-qt does. */
	char state[64] = {0};
	xml_look_for(b.data, "state", state);
	int currentgame = 0;
	xml_look_for_int(b.data, "currentgame", &currentgame);

	bfree(b.data);

	if (strstr(state, "_SERVER_BUSY") != NULL)
		*out_app_id = currentgame;
	else
		*out_app_id = 0;

	return ERR_OK;
}
