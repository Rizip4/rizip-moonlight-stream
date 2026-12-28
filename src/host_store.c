/* RizipMoonlightStream -- host persistence.
   SPDX-License-Identifier: GPL-3.0-or-later */

#include "host_store.h"

#include <obs-module.h>
#include <util/platform.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HOSTS_FILENAME "hosts.txt"

const char *host_store_path(void)
{
	static char path[1024];
	snprintf(path, sizeof(path), "%s/RizipMoonlightStream/%s",
		 os_get_config_path_ptr(""), HOSTS_FILENAME);
	return path;
}

static const char *host_store_dir(void)
{
	static char path[1024];
	snprintf(path, sizeof(path), "%s/RizipMoonlightStream",
		 os_get_config_path_ptr(""));
	return path;
}

static void ensure_dir(void)
{
	os_mkdir(host_store_dir());
}

static bool find_index(const struct host_store *store, const char *name,
		       int *out_index)
{
	for (int i = 0; i < store->count; i++) {
		if (strcmp(store->hosts[i].name, name) == 0) {
			*out_index = i;
			return true;
		}
	}
	return false;
}

void host_store_load(struct host_store *store)
{
	store->count = 0;

	char path[1024];
	snprintf(path, sizeof(path), "%s", host_store_path());

	if (!os_file_exists(path))
		return;

	FILE *fp = fopen(path, "r");
	if (!fp)
		return;

	char line[HOST_NAME_MAX_LEN];
	while (fgets(line, sizeof(line), fp)) {
		size_t len = strlen(line);
		while (len > 0 &&
		       (line[len - 1] == '\n' || line[len - 1] == '\r'))
			line[--len] = '\0';
		if (len == 0)
			continue;
		if (store->count >= HOST_STORE_MAX)
			break;
		int existing;
		if (find_index(store, line, &existing))
			continue;
		snprintf(store->hosts[store->count].name,
			 HOST_NAME_MAX_LEN, "%s", line);
		store->count++;
	}

	fclose(fp);
}

void host_store_save(const struct host_store *store)
{
	ensure_dir();

	char path[1024];
	snprintf(path, sizeof(path), "%s", host_store_path());

	FILE *fp = fopen(path, "w");
	if (!fp)
		return;

	for (int i = 0; i < store->count; i++)
		fprintf(fp, "%s\n", store->hosts[i].name);

	fclose(fp);
}

void host_store_add(const char *name)
{
	if (!name || name[0] == '\0')
		return;

	struct host_store store;
	host_store_load(&store);

	int existing;
	if (find_index(&store, name, &existing))
		return;

	if (store.count >= HOST_STORE_MAX)
		return;

	snprintf(store.hosts[store.count].name, HOST_NAME_MAX_LEN, "%s", name);
	store.count++;
	host_store_save(&store);
}

void host_store_remove(const char *name)
{
	if (!name || name[0] == '\0')
		return;

	struct host_store store;
	host_store_load(&store);

	int idx;
	if (!find_index(&store, name, &idx))
		return;

	for (int i = idx; i < store.count - 1; i++)
		store.hosts[i] = store.hosts[i + 1];
	store.count--;
	host_store_save(&store);
}
