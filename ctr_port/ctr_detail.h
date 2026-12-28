// M55: distance culling of small decoration on the 3DS (pebbles, grass tufts, plants). The 400x240 screen shows them
// as a few pixels far away, while each one costs a full draw on both CPU threads. gfx.txt: farcull=0 turns it off,
// farcull_small / farcull_plant set the distances (game units, from the camera). No system headers here: the game
// code includes this.
#pragma once
#ifdef __3DS__
extern "C" float ctr_far_cull_dist2(int kind);   // 0 = pebbles / grass / weeds, 1 = plants; 0 = never cull
static inline bool ctr_far_cull(float camX, float camY, float camZ, float x, float y, float z, int kind)
{
	const float d2 = ctr_far_cull_dist2(kind);
	if (d2 <= 0.f) return false;
	const float dx = x - camX, dy = y - camY, dz = z - camZ;
	return dx * dx + dy * dy + dz * dz > d2;
}
#endif
