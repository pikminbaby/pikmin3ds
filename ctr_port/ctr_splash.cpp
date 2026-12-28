// Boot splash: the port's title card on the top screen and the publisher card on the bottom screen, faded in right
// after the disc image is found. Both pictures are baked artwork (ctr_splash_art.cpp, tools/cia/gen_brand.py) and stay
// on screen while the game loads, until the game's first frame replaces them -- no extra waiting.
//
// Pikmin 3DS port - published by @ungernsternberglover
#include <3ds.h>
#include <cstdint>
#include <cstdio>
#include <cstring>

extern const uint16_t kSplashTop565[400 * 240];

extern "C" const char kCtrPublisher[] = "@ungernsternberglover";

// 1 from boot until the title screen is up: the loading thread keeps the splash on screen instead of drawing.
extern "C" volatile int gCtrBootHold = 1;
extern "C" void pc_vi_fake_retrace(void);
extern volatile unsigned gCtrFrame;

// one boot-hold "frame": wait a 60th of a second, then tick the retrace the game's loading loop waits on
extern "C" void ctr_boot_hold_wait(void)
{
	svcSleepThread(16666667LL);
	++gCtrFrame;   // keeps the stall watchdog quiet
	pc_vi_fake_retrace();
}
extern "C" const char kCtrCredit[] = "Pikmin 3DS port - published by @ungernsternberglover";

namespace {

uint16_t sConsoleSink[320 * 240];   // the text console draws here once the splash is up (not on the screen)

inline void px565(uint16_t v, unsigned k, uint8_t& r, uint8_t& g, uint8_t& b)
{
	const unsigned R = (v >> 11) & 31, G = (v >> 5) & 63, B = v & 31;
	r = (uint8_t)((((R << 3) | (R >> 2)) * k) >> 8);
	g = (uint8_t)((((G << 2) | (G >> 4)) * k) >> 8);
	b = (uint8_t)((((B << 3) | (B >> 2)) * k) >> 8);
}

// k: brightness 0..256
void blit_top(unsigned k)
{
	u16 fw = 0, fh = 0;
	u8* fb = gfxGetFramebuffer(GFX_TOP, GFX_LEFT, &fw, &fh);   // 240 x 400, columns, BGR8
	if (!fb || fw != 240 || fh != 400 || gfxGetScreenFormat(GFX_TOP) != GSP_BGR8_OES) return;
	for (int x = 0; x < 400; ++x) {
		u8* col = fb + (size_t)x * 240 * 3;
		for (int y = 0; y < 240; ++y) {
			uint8_t r, g, b;
			px565(kSplashTop565[y * 400 + x], k, r, g, b);
			u8* p = col + (size_t)(239 - y) * 3;
			p[0] = b; p[1] = g; p[2] = r;
		}
	}
}

// M86 (user): no port artwork on the bottom screen at boot any more, it stays black
void blit_bottom(unsigned)
{
	u16 fw = 0, fh = 0;
	u8* fb = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, &fw, &fh);   // 240 x 320, columns, RGB565
	if (!fb || fw != 240 || fh != 320 || gfxGetScreenFormat(GFX_BOTTOM) != GSP_RGB565_OES) return;
	memset(fb, 0, (size_t)240 * 320 * 2);
}

} // namespace

extern "C" void ctr_splash_show(PrintConsole* con)
{
	// The bottom screen belongs to the splash and then the radar now: the text console keeps working, but into a
	// buffer nobody sees (before this, its text could end up drawn over the bottom screen).
	if (con) con->frameBuffer = sConsoleSink;

	const int kFade = 18;   // ~0.3 s
	for (int i = 1; i <= kFade; ++i) {
		const unsigned k = (unsigned)(i * 256 / kFade);
		blit_top(k);
		blit_bottom(k);
		gfxFlushBuffers();
		gfxSwapBuffers();
		gspWaitForVBlank();
	}
	// full brightness in the other top buffer as well, whichever one is on screen when the game takes over
	blit_top(256);
	blit_bottom(256);
	gfxFlushBuffers();
	gfxSwapBuffers();
	gspWaitForVBlank();
	blit_top(256);
	gfxFlushBuffers();
}
