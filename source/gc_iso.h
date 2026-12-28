// Minimal GameCube disc image (.iso / GCM) reader.
// Parses the disc header and the file system table (FST) so game files can be
// looked up by path and read directly out of the image.

#ifndef GC_ISO_H
#define GC_ISO_H

#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
	FILE* f;
	char game_id[7];      // e.g. "GPIP01"
	uint8_t revision;     // disc version byte
	uint8_t disc_number;  // header byte 6
	uint8_t audio_streaming;   // header byte 8
	uint8_t stream_buf_size;   // header byte 9
	char title[65];       // internal game name
	uint32_t fst_offset;
	uint32_t fst_size;
	uint8_t* fst;         // the file system table, loaded into memory
	uint32_t num_entries; // including the root entry
	const char* names;    // start of the name string table inside fst
} GcIso;

// Error codes returned by gciso_open (0 = success).
#define GCISO_ERR_OPEN   (-1)
#define GCISO_ERR_HEADER (-2)
#define GCISO_ERR_FST    (-3)
#define GCISO_ERR_MEMORY (-4)

int  gciso_open(GcIso* iso, const char* path);
void gciso_close(GcIso* iso);

// Finds a file or directory by path such as "/user/file.bin" (case-insensitive).
// Returns the entry index, or -1 if not found. The root directory is index 0.
int gciso_find(const GcIso* iso, const char* path);

// Reads details of an entry. For a file, a = offset on disc and b = size in bytes.
// For a directory, a = parent index and b = index just past its last child.
// Returns 0 on success, -1 for a bad index.
int gciso_entry(const GcIso* iso, int index, int* is_dir, uint32_t* a, uint32_t* b,
                const char** name);

// Reads len bytes from an absolute offset on the disc. Returns bytes read, or -1.
int gciso_read(GcIso* iso, uint32_t disc_offset, void* buf, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif
