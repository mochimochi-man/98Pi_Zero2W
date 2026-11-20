/* SPDX-License-Identifier: MIT
 * Copyright (c) mochimochi-man / Uh
 *
 * settings.c - what the menu chooses, kept in the text file 98pi_zero2w.cfg beside the disk images ("name=value" lines).
 * The file is read once at start-up and written whole when something changed. */
#include <compiler.h>
#include <hostfile.h>
#include <stdio.h>
#include "settings.h"

#define CFG_FILE	"/98pi_zero2w.cfg"
#define MAX_ITEMS	32
#define NAME_MAX_LEN	16
#define VALUE_MAX_LEN	256

typedef struct {
	char	name[NAME_MAX_LEN];
	char	value[VALUE_MAX_LEN];
} Item;

static Item s_item[MAX_ITEMS];
static int s_count, s_dirty;

static Item *find(const char *name)
{
	int i;

	for (i = 0; i < s_count; i++) {
		if (!strcmp(s_item[i].name, name)) {
			return &s_item[i];
		}
	}
	return NULL;
}

void settings_load(void)
{
	HFILE f = hf_open(CFG_FILE);
	char *text, *line, *end;
	long size;

	s_count = 0;
	s_dirty = 0;
	if (f == NULL) {
		return;
	}
	size = hf_size(f);
	if (size <= 0 || size > 65536 || (text = (char *)malloc((size_t)size + 1)) == NULL) {
		hf_close(f);
		return;
	}
	size = (long)hf_read(f, text, (UINT)size);
	hf_close(f);
	text[size] = '\0';
	for (line = text; *line; line = end) {
		char *eq, *stop;

		end = strchr(line, '\n');
		if (end) {
			*end++ = '\0';
		}
		else {
			end = line + strlen(line);
		}
		stop = line + strlen(line);
		while (stop > line && (stop[-1] == '\r' || stop[-1] == ' ')) {
			*--stop = '\0';
		}
		eq = strchr(line, '=');
		if (eq == NULL || eq == line || line[0] == '#') {
			continue;
		}
		*eq = '\0';
		settings_set(line, eq + 1);
	}
	free(text);
	s_dirty = 0;
}

/* 1 when the name is in the file (an empty value counts: "chosen: nothing") */
int settings_has(const char *name)
{
	return find(name) != NULL;
}

const char *settings_get(const char *name, const char *otherwise)
{
	const Item *it = find(name);

	return it ? it->value : otherwise;
}

int settings_get_int(const char *name, int otherwise, int min, int max)
{
	const Item *it = find(name);
	char *e;
	long v;

	if (it == NULL || it->value[0] == '\0') {
		return otherwise;
	}
	v = strtol(it->value, &e, 10);
	if (*e != '\0' || v < min || v > max) {
		return otherwise;
	}
	return (int)v;
}

void settings_set(const char *name, const char *value)
{
	Item *it = find(name);

	if (it == NULL) {
		if (s_count >= MAX_ITEMS || strlen(name) >= NAME_MAX_LEN) {
			return;
		}
		it = &s_item[s_count++];
		snprintf(it->name, sizeof(it->name), "%s", name);
		it->value[0] = '\0';
		s_dirty = 1;
	}
	if (strcmp(it->value, value)) {
		snprintf(it->value, sizeof(it->value), "%s", value);
		s_dirty = 1;
	}
}

void settings_set_int(const char *name, int value)
{
	char buf[16];

	snprintf(buf, sizeof(buf), "%d", value);
	settings_set(name, buf);
}

/* write the file if anything changed since it was read or written */
void settings_save(void)
{
	HFILE f;
	int i;

	if (!s_dirty) {
		return;
	}
	f = hf_create(CFG_FILE);
	if (f == NULL) {
		return;
	}
	for (i = 0; i < s_count; i++) {
		char line[NAME_MAX_LEN + VALUE_MAX_LEN + 4];
		const int n = snprintf(line, sizeof(line), "%s=%s\r\n", s_item[i].name, s_item[i].value);

		hf_write(f, line, (UINT)n);
	}
	hf_close(f);
	s_dirty = 0;
}
