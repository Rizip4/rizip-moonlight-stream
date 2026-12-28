#include "mdns_discovery.h"

/*
 * mDNS service discovery using raw UDP multicast (224.0.0.251:5353).
 * We send a standard DNS-SD query for _nvstream._tcp.local. and parse
 * the multicast responses to discover Sunshine hosts on the LAN.
 */

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <windns.h>
#include <stdio.h>
#include <string.h>

#include <obs-module.h>

#pragma comment(lib, "ws2_32.lib")

#define MDNS_ADDR "224.0.0.251"
#define MDNS_PORT 5353
#define MDNS_BUF_SIZE 4096

/* ==================== DNS wire format helpers ==================== */

/* Encode a domain name like "_nvstream._tcp.local" into DNS wire format.
 * Labels are length-prefixed, name is terminated by a zero byte. */
static int dns_encode_name(const char *name, unsigned char *out, size_t out_cap)
{
	size_t out_pos = 0;
	const char *p = name;

	while (*p && out_pos < out_cap - 1) {
		const char *dot = strchr(p, '.');
		size_t label_len = dot ? (size_t)(dot - p) : strlen(p);

		if (label_len > 63 || out_pos + 1 + label_len >= out_cap)
			return -1;

		out[out_pos++] = (unsigned char)label_len;
		memcpy(out + out_pos, p, label_len);
		out_pos += label_len;

		if (dot)
			p = dot + 1;
		else
			break;
	}

	if (out_pos >= out_cap)
		return -1;

	out[out_pos++] = 0; /* root label */
	return (int)out_pos;
}

/* Skip past a DNS name in a packet (handles compression pointers). */
static int dns_skip_name(const unsigned char *pkt, int pkt_len, int offset)
{
	if (offset >= pkt_len)
		return -1;

	int jumped = 0;
	int max_jumps = 128;

	while (offset < pkt_len && max_jumps-- > 0) {
		unsigned char len = pkt[offset];

		if (len == 0) {
			return jumped ? offset : offset + 1;
		} else if ((len & 0xC0) == 0xC0) {
			/* Compression pointer — skip 2 bytes total */
			if (!jumped)
				return offset + 2;
			offset += 2;
		} else {
			offset += 1 + len;
		}
	}
	return -1;
}

/* Read a DNS name from packet into a string (with compression support). */
static int dns_read_name(const unsigned char *pkt, int pkt_len, int offset,
			  char *out, size_t out_cap)
{
	size_t out_pos = 0;
	int initial_offset = offset;
	int jumps_done = 0;

	if (offset >= pkt_len)
		return -1;

	while (offset < pkt_len) {
		unsigned char len = pkt[offset];

		if (len == 0) {
			if (out_pos > 0 && out_pos < out_cap)
				out[out_pos - 1] = '\0';
			else if (out_pos == 0)
				out[0] = '\0';
			return jumps_done ? initial_offset + 2 : offset + 1;
		} else if ((len & 0xC0) == 0xC0) {
			/* Compression pointer */
			if (offset + 1 >= pkt_len)
				return -1;
			int ptr = ((len & 0x3F) << 8) | pkt[offset + 1];
			if (ptr >= pkt_len)
				return -1;
			if (!jumps_done)
				initial_offset = offset + 2;
			offset = ptr;
			jumps_done = 1;
		} else {
			offset++;
			if (offset + len > pkt_len)
				return -1;
			if (out_pos > 0 && out_pos < out_cap) {
				out[out_pos++] = '.';
			}
			size_t copy_len = len;
			if (out_pos + copy_len >= out_cap)
				copy_len = out_cap - out_pos - 1;
			memcpy(out + out_pos, pkt + offset, copy_len);
			out_pos += copy_len;
			offset += len;
		}
	}

	return -1;
}

/* ==================== mDNS query/response ==================== */

static int build_mdns_ptr_query(const char *service, unsigned char *buf,
				size_t buf_cap)
{
	/* DNS header */
	unsigned short id = (unsigned short)(GetTickCount64() & 0xFFFF);
	unsigned short flags = 0x0000; /* standard query */
	unsigned short qdcount = 1;
	unsigned short ancount = 0;
	unsigned short nscount = 0;
	unsigned short arcount = 0;

	size_t pos = 0;
	memcpy(buf + pos, &id, 2); pos += 2;
	memcpy(buf + pos, &flags, 2); pos += 2;
	memcpy(buf + pos, &qdcount, 2); pos += 2;
	memcpy(buf + pos, &ancount, 2); pos += 2;
	memcpy(buf + pos, &nscount, 2); pos += 2;
	memcpy(buf + pos, &arcount, 2); pos += 2;

	/* Question: QNAME */
	int name_len = dns_encode_name(service, buf + pos, buf_cap - pos);
	if (name_len < 0)
		return -1;
	pos += name_len;

	/* QTYPE = PTR (12), QCLASS = IN (1) with unicast-response bit */
	unsigned short qtype = 12; /* PTR */
	unsigned short qclass = 0x8001; /* IN + unicast-response */
	memcpy(buf + pos, &qtype, 2); pos += 2;
	memcpy(buf + pos, &qclass, 2); pos += 2;

	return (int)pos;
}

static int parse_mdns_response(const unsigned char *pkt, int pkt_len,
				mdns_result_t *result)
{
	if (pkt_len < 12)
		return 0;

	unsigned short ancount;
	memcpy(&ancount, pkt + 6, 2);

	/* Skip header (12 bytes) */
	int offset = 12;

	/* Skip question section */
	unsigned short qdcount;
	memcpy(&qdcount, pkt + 10, 2);
	for (int i = 0; i < qdcount; i++) {
		offset = dns_skip_name(pkt, pkt_len, offset);
		if (offset < 0)
			return 0;
		offset += 4; /* QTYPE + QCLASS */
		if (offset > pkt_len)
			return 0;
	}

	/* Parse answer section */
	for (int i = 0; i < ancount && result->count < MDNS_MAX_HOSTS; i++) {
		if (offset >= pkt_len)
			break;

		/* Read the name (which might be the instance name for PTR) */
		char name[256];
		int name_end = dns_read_name(pkt, pkt_len, offset, name, sizeof(name));
		if (name_end < 0)
			break;
		offset = name_end;

		if (offset + 10 > pkt_len)
			break;

		unsigned short rtype, rclass;
		unsigned int ttl;
		unsigned short rdlen;
		memcpy(&rtype, pkt + offset, 2); offset += 2;
		memcpy(&rclass, pkt + offset, 2); offset += 2;
		memcpy(&ttl, pkt + offset, 4); offset += 4;
		memcpy(&rdlen, pkt + offset, 2); offset += 2;

		if (offset + rdlen > pkt_len)
			break;

		if (rtype == 12 && result->count < MDNS_MAX_HOSTS) {
			/* PTR record: rdata is a domain name */
			char ptr_target[256];
			int name_end2 = dns_read_name(pkt, pkt_len, offset,
						      ptr_target, sizeof(ptr_target));
			if (name_end2 > 0) {
				/* Extract display name from instance like
				 * "Sunshine (hostname)._nvstream._tcp.local" */
				char inst_utf8[256];
				strncpy(inst_utf8, ptr_target, sizeof(inst_utf8) - 1);
				inst_utf8[sizeof(inst_utf8) - 1] = '\0';

				/* Try to extract hostname from parentheses */
				const char *a = strchr(inst_utf8, '(');
				const char *b = strrchr(inst_utf8, ')');
				if (a && b && b > a + 1) {
					size_t len = (size_t)(b - a - 1);
					if (len >= sizeof(result->hosts[0].display_name))
						len = sizeof(result->hosts[0].display_name) - 1;
					memcpy(result->hosts[result->count].display_name,
					       a + 1, len);
					result->hosts[result->count].display_name[len] = '\0';
				} else {
					strncpy(result->hosts[result->count].display_name,
						inst_utf8,
						MDNS_HOSTNAME_MAX - 1);
				}

				/* Extract the SRV target name for later A-record lookup */
				/* The instance name (ptr_target) is used to look up SRV */
				strncpy(result->hosts[result->count].hostname,
					ptr_target, MDNS_HOSTNAME_MAX - 1);
				result->hosts[result->count].hostname[MDNS_HOSTNAME_MAX - 1] = '\0';
				result->count++;

				blog(LOG_INFO, "[Rizip Moonlight] mDNS: PTR -> %s (%s)",
				     result->hosts[result->count - 1].display_name,
				     result->hosts[result->count - 1].hostname);
			}
		}

		offset += rdlen;
	}

	return 0;
}

/* ==================== Socket I/O ==================== */

static int mdns_send_and_receive(SOCKET sock, const unsigned char *query,
				 int query_len, unsigned char *resp,
				 int resp_cap, int timeout_ms)
{
	struct sockaddr_in dest;
	memset(&dest, 0, sizeof(dest));
	dest.sin_family = AF_INET;
	dest.sin_port = htons(MDNS_PORT);
	dest.sin_addr.s_addr = inet_addr(MDNS_ADDR);

	if (sendto(sock, (const char *)query, query_len, 0,
		   (struct sockaddr *)&dest, sizeof(dest)) == SOCKET_ERROR) {
		blog(LOG_ERROR, "[Rizip Moonlight] mDNS: sendto failed: %d",
		     WSAGetLastError());
		return -1;
	}

	/* Set receive timeout */
	int tv = timeout_ms;
	setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, (const char *)&tv, sizeof(tv));

	int total_received = 0;

	for (;;) {
		struct sockaddr_in from;
		int from_len = sizeof(from);
		int n = recvfrom(sock, (char *)resp + total_received,
				 resp_cap - total_received, 0,
				 (struct sockaddr *)&from, &from_len);

		if (n <= 0) {
			int err = WSAGetLastError();
			if (err == WSAETIMEDOUT || err == WSAEWOULDBLOCK)
				break;
			blog(LOG_DEBUG, "[Rizip Moonlight] mDNS: recvfrom err=%d", err);
			break;
		}

		total_received += n;

		if (total_received >= resp_cap)
			break;
	}

	return total_received;
}

/* ==================== Public API ==================== */

int mdns_discover_hosts(mdns_result_t *result, int timeout_ms)
{
	result->count = 0;

	WSADATA wsa;
	if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
		blog(LOG_ERROR, "[Rizip Moonlight] mDNS: WSAStartup failed");
		return -1;
	}

	SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if (sock == INVALID_SOCKET) {
		blog(LOG_ERROR, "[Rizip Moonlight] mDNS: socket() failed");
		WSACleanup();
		return -1;
	}

	/* Allow multiple sockets on the same port (required for mDNS) */
	int reuse = 1;
	setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, (const char *)&reuse, sizeof(reuse));

	/* Bind to MDNS_PORT to receive responses */
	struct sockaddr_in bind_addr;
	memset(&bind_addr, 0, sizeof(bind_addr));
	bind_addr.sin_family = AF_INET;
	bind_addr.sin_port = htons(MDNS_PORT);
	bind_addr.sin_addr.s_addr = INADDR_ANY;

	if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) == SOCKET_ERROR) {
		/* Not fatal — we might still receive responses */
		blog(LOG_DEBUG, "[Rizip Moonlight] mDNS: bind failed: %d",
		     WSAGetLastError());
	}

	/* Join multicast group to receive mDNS responses */
	struct ip_mreq mreq;
	mreq.imr_multiaddr.s_addr = inet_addr(MDNS_ADDR);
	mreq.imr_interface.s_addr = INADDR_ANY;
	setsockopt(sock, IPPROTO_IP, IP_ADD_MEMBERSHIP, (const char *)&mreq, sizeof(mreq));

	/* Set TTL */
	unsigned char ttl = 255;
	setsockopt(sock, IPPROTO_IP, IP_TTL, (const char *)&ttl, sizeof(ttl));

	/* Build and send query */
	unsigned char query[MDNS_BUF_SIZE];
	int query_len = build_mdns_ptr_query("_nvstream._tcp.local",
					     query, sizeof(query));
	if (query_len < 0) {
		blog(LOG_ERROR, "[Rizip Moonlight] mDNS: failed to build query");
		closesocket(sock);
		WSACleanup();
		return -1;
	}

	blog(LOG_INFO, "[Rizip Moonlight] mDNS: sending query for _nvstream._tcp.local (%d bytes)",
	     query_len);

	/* Send query and collect responses */
	unsigned char resp[MDNS_BUF_SIZE];
	int resp_len = mdns_send_and_receive(sock, query, query_len,
					    resp, sizeof(resp), timeout_ms);

	blog(LOG_INFO, "[Rizip Moonlight] mDNS: received %d bytes of response", resp_len);

	if (resp_len > 0) {
		parse_mdns_response(resp, resp_len, result);
	}

	blog(LOG_INFO, "[Rizip Moonlight] mDNS: discovered %d hosts", result->count);

	/* Cleanup */
	closesocket(sock);
	WSACleanup();

	return 0;
}
