#include "gc_iso.h"

#include <stdlib.h>
#include <string.h>

#define HEADER_SIZE      0x440
#define GC_MAGIC         0xC2339F3Du
#define MAX_FST_SIZE     (16u * 1024u * 1024u)

static uint32_t be32(const uint8_t* p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static int lower(int c)
{
	return (c >= 'A' && c <= 'Z') ? (c + 32) : c;
}

int gciso_open(GcIso* iso, const char* path)
{
	uint8_t hdr[HEADER_SIZE];

	memset(iso, 0, sizeof(*iso));

	iso->f = fopen(path, "rb");
	if (!iso->f)
		return GCISO_ERR_OPEN;

	if (fread(hdr, 1, HEADER_SIZE, iso->f) != HEADER_SIZE || be32(hdr + 0x1C) != GC_MAGIC) {
		gciso_close(iso);
		return GCISO_ERR_HEADER;
	}

	memcpy(iso->game_id, hdr, 6);
	iso->game_id[6] = '\0';
	iso->revision = hdr[7];
	iso->disc_number = hdr[6];
	iso->audio_streaming = hdr[8];
	iso->stream_buf_size = hdr[9];
	memcpy(iso->title, hdr + 0x20, 64);
	iso->title[64] = '\0';

	iso->fst_offset = be32(hdr + 0x424);
	iso->fst_size = be32(hdr + 0x428);
	if (iso->fst_size < 12 || iso->fst_size > MAX_FST_SIZE) {
		gciso_close(iso);
		return GCISO_ERR_FST;
	}

	iso->fst = (uint8_t*)malloc(iso->fst_size);
	if (!iso->fst) {
		gciso_close(iso);
		return GCISO_ERR_MEMORY;
	}

	if (fseek(iso->f, (long)iso->fst_offset, SEEK_SET) != 0 ||
	    fread(iso->fst, 1, iso->fst_size, iso->f) != iso->fst_size) {
		gciso_close(iso);
		return GCISO_ERR_FST;
	}

	// The root entry is a directory whose "next" field is the total entry count.
	iso->num_entries = be32(iso->fst + 8);
	if (iso->fst[0] != 1 || iso->num_entries < 1 ||
	    (uint64_t)iso->num_entries * 12u > iso->fst_size) {
		gciso_close(iso);
		return GCISO_ERR_FST;
	}

	iso->names = (const char*)(iso->fst + (size_t)iso->num_entries * 12u);
	return 0;
}

void gciso_close(GcIso* iso)
{
	if (iso->f)
		fclose(iso->f);
	if (iso->fst)
		free(iso->fst);
	iso->f = NULL;
	iso->fst = NULL;
	iso->names = NULL;
	iso->num_entries = 0;
}

static const char* entry_name(const GcIso* iso, uint32_t index)
{
	uint32_t off = be32(iso->fst + (size_t)index * 12u) & 0x00FFFFFFu;
	uint32_t table_size = iso->fst_size - iso->num_entries * 12u;
	if (off >= table_size)
		return "";
	return iso->names + off;
}

int gciso_entry(const GcIso* iso, int index, int* is_dir, uint32_t* a, uint32_t* b, const char** name)
{
	if (index < 0 || (uint32_t)index >= iso->num_entries)
		return -1;
	const uint8_t* e = iso->fst + (size_t)index * 12u;
	if (is_dir)
		*is_dir = (e[0] == 1);
	if (a)
		*a = be32(e + 4);
	if (b)
		*b = be32(e + 8);
	if (name)
		*name = entry_name(iso, (uint32_t)index);
	return 0;
}

static int name_equals(const char* a, const char* b, size_t b_len)
{
	size_t i;
	for (i = 0; i < b_len; i++) {
		if (a[i] == '\0' || lower((unsigned char)a[i]) != lower((unsigned char)b[i]))
			return 0;
	}
	return a[b_len] == '\0';
}

int gciso_find(const GcIso* iso, const char* path)
{
	uint32_t dir = 0;
	uint32_t end = iso->num_entries; // root covers every entry

	while (*path == '/' || *path == '\\')
		path++;
	if (*path == '\0')
		return 0;

	for (;;) {
		const char* comp = path;
		size_t len = 0;
		int found = -1;
		uint32_t i;

		while (comp[len] != '\0' && comp[len] != '/' && comp[len] != '\\')
			len++;

		i = dir + 1;
		while (i < end && i < iso->num_entries) {
			const uint8_t* e = iso->fst + (size_t)i * 12u;
			int is_dir = (e[0] == 1);
			if (name_equals(entry_name(iso, i), comp, len)) {
				found = (int)i;
				break;
			}
			i = is_dir ? be32(e + 8) : i + 1; // skip over a whole subdirectory
		}
		if (found < 0)
			return -1;

		path = comp + len;
		while (*path == '/' || *path == '\\')
			path++;
		if (*path == '\0')
			return found;

		// More path to go: this entry has to be a directory.
		{
			const uint8_t* e = iso->fst + (size_t)found * 12u;
			if (e[0] != 1)
				return -1;
			dir = (uint32_t)found;
			end = be32(e + 8);
		}
	}
}

int gciso_read(GcIso* iso, uint32_t disc_offset, void* buf, uint32_t len)
{
	size_t n;
	if (!iso->f || fseek(iso->f, (long)disc_offset, SEEK_SET) != 0)
		return -1;
	n = fread(buf, 1, len, iso->f);
	return (int)n;
}
