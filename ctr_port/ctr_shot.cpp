// Automatic screenshots for remote debugging: at a few fixed times after start-up the top screen is saved as a PNG,
// base64-encoded into sdmc:/pikmin/watchdog.txt (one of the files the updater already collects).
#include <3ds.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Only on request now (pressing SELECT): the automatic ones at start-up each stalled the game for a moment.
static u64 sStart = 0;
static unsigned sCount = 0;
static uint16_t sPix[400 * 240];
static volatile bool sRequested = false;
static unsigned sReqCount = 0;
static unsigned sBotCount = 0;
static uint16_t sBotPix[320 * 240];
extern "C" void ctr_shot_request(void) { sRequested = true; }

// One block: the header line, the picture in base64 (76 characters a line) and END, written with a single fwrite.
// (Line by line through fprintf it took about ten seconds on the SD card, and the game stood still meanwhile.)
static void write_block(const char* header, const unsigned char* d, int n)
{
	static const char* T = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	const size_t cap = (size_t)n / 3 * 4 + (size_t)n / 57 + 256;
	char* out = (char*)malloc(cap);
	if (!out) return;
	size_t k = (size_t)snprintf(out, 200, "%s\n", header);
	int col = 0;
	for (int i = 0; i < n; i += 3) {
		const unsigned v = (unsigned)d[i] << 16 | (i + 1 < n ? (unsigned)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
		out[k++] = T[(v >> 18) & 63];
		out[k++] = T[(v >> 12) & 63];
		out[k++] = i + 1 < n ? T[(v >> 6) & 63] : '=';
		out[k++] = i + 2 < n ? T[v & 63] : '=';
		if ((col += 4) >= 76) { out[k++] = '\n'; col = 0; }
	}
	if (col) out[k++] = '\n';
	memcpy(out + k, "END\n", 4); k += 4;
	FILE* f = fopen("watchdog.txt", "a");
	if (f) { fwrite(out, 1, k, f); fclose(f); }
	free(out);
}

extern "C" void ctr_shot_reset_file(void)
{
	FILE* f = fopen("watchdog.txt", "w");
	if (f) { fprintf(f, "screenshots (base64 png)\n"); fclose(f); }
}

// Call while the GPU is idle (right after the previous frame finished). Half-resolution RGB565, uncompressed:
// cheap enough (a few ms) not to disturb the game.
extern "C" void ctr_shot_maybe(unsigned frame)
{
	const u64 now = osGetTime();
	if (!sStart) sStart = now;
	const unsigned t = (unsigned)((now - sStart) / 1000);
	bool take = sRequested;
	const bool asked = take;
	sRequested = false;
	if (take && sReqCount >= 8) take = false;    // cap the file size
	if (take) ++sReqCount;
	if (!take) return;

	u16 fw = 0, fh = 0;
	u8* fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fw, &fh);   // fw = 240 (column height), fh = 400
	if (!fb || fw != 240 || fh != 400) return;
	GSPGPU_InvalidateDataCache(fb, 240 * 400 * 3);
	for (int y = 0; y < 240; ++y)
		for (int x = 0; x < 400; ++x) {
			const u8* p = fb + ((size_t)x * 240 + (239 - y)) * 3;   // BGR, bottom of the screen first
			sPix[y * 400 + x] = (uint16_t)(((p[2] >> 3) << 11) | ((p[1] >> 2) << 5) | (p[0] >> 3));
		}
	++sCount;
	char hdr[96];
	snprintf(hdr, sizeof(hdr), "SHOT %u t=%us frame=%u raw565 400x240", sCount, t, frame);
	write_block(hdr, (const unsigned char*)sPix, (int)sizeof(sPix));
	// SELECT also saves the bottom screen, full size (RGB565 already)
	if (asked && sBotCount < 12) {
		u16 bw = 0, bh = 0;
		u8* bfb = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &bw, &bh);   // bw = 240, bh = 320
		if (bfb && bw == 240 && bh == 320 && gfxGetScreenFormat(GFX_BOTTOM) == GSP_RGB565_OES) {
			GSPGPU_InvalidateDataCache(bfb, 240 * 320 * 2);
			const u16* bp = (const u16*)bfb;
			for (int y = 0; y < 240; ++y)
				for (int x = 0; x < 320; ++x) sBotPix[y * 320 + x] = bp[(size_t)x * 240 + (239 - y)];
			++sBotCount;
			snprintf(hdr, sizeof(hdr), "BSHOT %u t=%us frame=%u raw565 320x240", sBotCount, t, frame);
			write_block(hdr, (const unsigned char*)sBotPix, (int)sizeof(sBotPix));
		}
	}
	printf("[shot] screenshot %u saved (t=%us frame %u)\n", sCount, t, frame);
	fflush(stdout);
}
