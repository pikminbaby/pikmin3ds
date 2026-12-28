// Pikmin 3DS port - milestone 2: disc file system + read speed (v4).
// Finds a supported disc image in sdmc:/pikmin/, opens it with the GameCube
// disc reader, lists what is inside and measures how fast the SD card reads.
// Supported discs: USA Rev 1 (GPIE01, rev 1) and Europe (GPIP01, rev 0).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <3ds.h>

#include "gc_iso.h"

#define DISC_DIR "sdmc:/pikmin"
#define READ_TEST_BYTES (8u * 1024u * 1024u)
#define READ_CHUNK (256u * 1024u)

static int has_iso_extension(const char* name)
{
	size_t n = strlen(name);
	if (n < 5)
		return 0;
	const char* ext = name + n - 4;
	return (ext[0] == '.') &&
	       (ext[1] == 'i' || ext[1] == 'I') &&
	       (ext[2] == 's' || ext[2] == 'S') &&
	       (ext[3] == 'o' || ext[3] == 'O');
}

static int is_supported(const GcIso* iso)
{
	if (strcmp(iso->game_id, "GPIE01") == 0 && iso->revision == 1)
		return 1;
	if (strcmp(iso->game_id, "GPIP01") == 0 && iso->revision == 0)
		return 1;
	return 0;
}

// Opens the first supported disc image found. Returns 1 on success.
static int open_supported_disc(GcIso* iso)
{
	DIR* d = opendir(DISC_DIR);
	if (!d) {
		printf("Cannot open %s\n  %s\n", DISC_DIR, strerror(errno));
		return 0;
	}

	struct dirent* e;
	int seen = 0;
	while ((e = readdir(d)) != NULL) {
		char path[512];
		if (e->d_type == DT_DIR || !has_iso_extension(e->d_name))
			continue;
		snprintf(path, sizeof(path), "%s/%s", DISC_DIR, e->d_name);
		seen++;

		int r = gciso_open(iso, path);
		if (r != 0) {
			printf("%s: not a disc image (%d)\n", e->d_name, r);
			continue;
		}
		if (is_supported(iso)) {
			printf("Disc: %s\n", e->d_name); // print before closedir frees the name
			closedir(d);
			return 1;
		}
		printf("%s: %s rev %d - unsupported\n", e->d_name, iso->game_id, iso->revision);
		gciso_close(iso);
	}
	closedir(d);

	if (seen == 0)
		printf("No .iso files in %s\n", DISC_DIR);
	return 0;
}

static void show_disc(GcIso* iso)
{
	uint32_t i, files = 0, dirs = 0;
	uint32_t biggest_size = 0, biggest_off = 0;
	const char* biggest_name = "";

	printf("Title: %s\n", iso->title);
	printf("ID %s  Rev %d\n", iso->game_id, iso->revision);

	for (i = 1; i < iso->num_entries; i++) {
		int is_dir;
		uint32_t a, b;
		const char* name;
		gciso_entry(iso, (int)i, &is_dir, &a, &b, &name);
		if (is_dir) {
			dirs++;
		} else {
			files++;
			if (b > biggest_size) {
				biggest_size = b;
				biggest_off = a;
				biggest_name = name;
			}
		}
	}
	printf("%lu files in %lu folders\n", (unsigned long)files, (unsigned long)dirs);

	// Top-level entries.
	printf("Top level:");
	{
		uint32_t end = iso->num_entries;
		int shown = 0;
		i = 1;
		while (i < end && shown < 6) {
			int is_dir;
			uint32_t a, b;
			const char* name;
			gciso_entry(iso, (int)i, &is_dir, &a, &b, &name);
			printf(" %s%s", name, is_dir ? "/" : "");
			shown++;
			i = is_dir ? b : i + 1;
		}
		printf("\n");
	}

	printf("Biggest file: %s\n  %lu KB\n", biggest_name, (unsigned long)(biggest_size / 1024));

	// Read speed test on the biggest file.
	if (biggest_size > 0) {
		uint32_t total = biggest_size < READ_TEST_BYTES ? biggest_size : READ_TEST_BYTES;
		uint8_t* buf = (uint8_t*)malloc(READ_CHUNK);
		if (!buf) {
			printf("Out of memory for test\n");
			return;
		}
		uint32_t done = 0;
		u64 t0 = osGetTime();
		while (done < total) {
			uint32_t want = total - done;
			if (want > READ_CHUNK)
				want = READ_CHUNK;
			int got = gciso_read(iso, biggest_off + done, buf, want);
			if (got <= 0)
				break;
			done += (uint32_t)got;
		}
		u64 ms = osGetTime() - t0;
		free(buf);
		if (ms == 0)
			ms = 1;
		printf("Read %lu KB in %lu ms\n  = %lu KB/s\n", (unsigned long)(done / 1024),
		       (unsigned long)ms, (unsigned long)((done / 1024) * 1000 / ms));
	}
}

int main(int argc, char* argv[])
{
	(void)argc;
	(void)argv;

	gfxInitDefault();
	consoleInit(GFX_TOP, NULL);

	printf("Pikmin 3DS port - test build v4\n");
	printf("-------------------------------\n\n");

	GcIso iso;
	if (open_supported_disc(&iso)) {
		show_disc(&iso);
		gciso_close(&iso);
	}

	printf("\nPress START to exit.\n");

	while (aptMainLoop())
	{
		gspWaitForVBlank();
		gfxSwapBuffers();
		hidScanInput();

		if (hidKeysDown() & KEY_START)
			break;
	}

	gfxExit();
	return 0;
}
