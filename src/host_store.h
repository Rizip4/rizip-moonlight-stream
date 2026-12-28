/* RizipMoonlightStream -- host persistence.
   SPDX-License-Identifier: GPL-3.0-or-later */

#pragma once

#define HOST_STORE_MAX 64
#define HOST_NAME_MAX_LEN 256

struct host_store_entry {
	char name[HOST_NAME_MAX_LEN];
};

struct host_store {
	int count;
	struct host_store_entry hosts[HOST_STORE_MAX];
};

void host_store_load(struct host_store *store);
void host_store_add(const char *name);
void host_store_remove(const char *name);
void host_store_save(const struct host_store *store);
const char *host_store_path(void);
