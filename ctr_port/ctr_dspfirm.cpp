// Sound on the 3DS goes through the DSP, and homebrew has to hand the DSP its firmware itself: libctru's ndsp loads
// it from sdmc:/3ds/dspfirm.cdc. That file is normally made once with the "DSP1" app or Rosalina's "Dump DSP
// firmware". If it is missing, make it here the same way DSP1 does: the firmware is embedded in the HOME Menu's code,
// which is read from the system (read-only), decompressed, and the "DSP1" block copied out to the SD card.
#include <3ds.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>

namespace {

const char* kFirmPath = "sdmc:/3ds/dspfirm.cdc";

u32 le32(const u8* p) { return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24); }

// ExeFS ".code" compression (backwards LZSS), as in ctrtool
u32 lzss_size(const u8* c, u32 n) { return le32(c + n - 4) + n; }

bool lzss_decompress(const u8* c, u32 n, u8* out, u32 outSize)
{
	const u8* footer = c + n - 8;
	const u32 topBottom = le32(footer);
	u32 index = n - ((topBottom >> 24) & 0xFF);
	const u32 stop = n - (topBottom & 0xFFFFFF);
	u32 o = outSize;
	if (index > n || stop > n || n > outSize) return false;
	memset(out, 0, outSize);
	memcpy(out, c, n);
	while (index > stop) {
		u8 control = c[--index];
		for (int i = 0; i < 8; ++i) {
			if (index <= stop || index == 0 || o == 0) break;
			if (control & 0x80) {
				if (index < 2) return false;
				index -= 2;
				u32 off = c[index] | (c[index + 1] << 8);
				const u32 size = ((off >> 12) & 15) + 3;
				off = (off & 0x0FFF) + 2;
				if (o < size) return false;
				for (u32 j = 0; j < size; ++j) {
					if (o + off >= outSize) return false;
					const u8 v = out[o + off];
					out[--o] = v;
				}
			} else {
				if (o < 1) return false;
				out[--o] = c[--index];
			}
			control <<= 1;
		}
	}
	return true;
}

bool dump_from(u64 tid)
{
	u32 archivePath[4] = { (u32)(tid & 0xFFFFFFFF), (u32)(tid >> 32), 0 /* NAND */, 0 };
	static const u32 filePath[5] = { 0, 0, 2 /* ExeFS */, 0x646F632E, 0x00000065 }; // ".code"
	Handle h = 0;
	Result rc = FSUSER_OpenFileDirectly(&h, (FS_ArchiveID)0x2345678a, (FS_Path){ PATH_BINARY, 0x10, archivePath },
	                                    (FS_Path){ PATH_BINARY, 0x14, filePath }, FS_OPEN_READ, 0);
	if (R_FAILED(rc)) return false;
	u64 size = 0;
	bool ok = false;
	u8* comp = nullptr;
	u8* code = nullptr;
	do {
		if (R_FAILED(FSFILE_GetSize(h, &size)) || size < 16 || size > 16u * 1024 * 1024) break;
		comp = (u8*)malloc((size_t)size);
		if (!comp) break;
		u32 got = 0;
		if (R_FAILED(FSFILE_Read(h, &got, 0, comp, (u32)size)) || got != (u32)size) break;
		const u32 outSize = lzss_size(comp, (u32)size);
		if (outSize < (u32)size || outSize > 32u * 1024 * 1024) break;
		code = (u8*)malloc(outSize);
		if (!code) break;
		if (!lzss_decompress(comp, (u32)size, code, outSize)) break;
		free(comp); comp = nullptr;
		// the firmware's header has the magic "DSP1" at 0x100 and the total size right after it
		for (u32 at = 0x100; at + 8 <= outSize; ++at) {
			if (memcmp(code + at, "DSP1", 4) != 0) continue;
			const u32 fwSize = le32(code + at + 4);
			const u32 start = at - 0x100;
			if (fwSize < 0x1000 || fwSize > 0x80000 || start + fwSize > outSize) continue;
			mkdir("sdmc:/3ds", 0777);
			FILE* f = fopen(kFirmPath, "wb");
			if (!f) break;
			const bool wrote = fwrite(code + start, 1, fwSize, f) == fwSize;
			fclose(f);
			if (!wrote) { remove(kFirmPath); break; }
			printf("[3DS] audio: made %s from the HOME Menu (%lu bytes)\n", kFirmPath, (unsigned long)fwSize);
			ok = true;
			break;
		}
	} while (0);
	free(comp);
	free(code);
	FSFILE_Close(h);
	return ok;
}

} // namespace

// Call once at start-up, before anything opens the sound device.
extern "C" void ctr_dspfirm_ensure(void)
{
	FILE* f = fopen(kFirmPath, "rb");
	if (f) { fclose(f); return; }
	static const u64 kHomeMenu[] = {
		0x0004003000008F02ULL, // USA
		0x0004003000009802ULL, // EUR
		0x0004003000008202ULL, // JPN
		0x000400300000A102ULL, // CHN
		0x000400300000A902ULL, // KOR
		0x000400300000B102ULL, // TWN
	};
	for (u64 tid : kHomeMenu)
		if (dump_from(tid)) return;
	printf("[3DS] audio: no %s and could not make it (sound stays off; Rosalina menu > Miscellaneous > Dump DSP firmware makes it)\n",
	       kFirmPath);
}
