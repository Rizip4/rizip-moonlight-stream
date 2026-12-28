#pragma once

#define MDNS_MAX_HOSTS 16
#define MDNS_HOSTNAME_MAX 256

typedef struct {
	char hostname[MDNS_HOSTNAME_MAX];
	char display_name[MDNS_HOSTNAME_MAX];
} mdns_host_t;

typedef struct {
	mdns_host_t hosts[MDNS_MAX_HOSTS];
	int count;
} mdns_result_t;

int mdns_discover_hosts(mdns_result_t *result, int timeout_ms);
