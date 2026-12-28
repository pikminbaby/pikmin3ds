// Gyro (optional, off by default). The GYRO button on the bottom screen (ctr_radar.cpp) goes through the modes
// (M79, a tester's ideas): off -> CAMERA (turning the console turns the camera with it, a "peek"; the original mode)
// -> 360 CAMERA (turn the console away from where it was and the camera keeps turning until it is back) -> SWARM (tilt
// the console: the squad moves that way, like the GameCube C-stick; level = nothing) -> AIM (tilt: the cursor goes
// that far from the captain; level = it comes back) -> off. "Level" is how the console is held when the mode starts.
// The choice, the measured sensor drift and the fixed-map choice are kept in sdmc:/pikmin/gyro.txt.
//
// Pikmin 3DS port - published by @ungernsternberglover
#include <3ds.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

extern "C" bool ctr_gameplay_active(void);             // ctr_window.cpp
extern "C" void pc_window_add_camera_drag(float normalizedDx);
extern "C" float ctr_camera_drag_pending(void);

namespace {

const float kCalibSeconds   = 1.5f;     // drift measurement when the gyro is switched on (console held still)
const float kDeadZone       = 0.02f;    // rad/s left after the drift: below this nothing moves
const float kSoftZone       = 0.07f;    // up to this, turns count partly (hand tremor fades out instead of jittering)
const float kStillRate      = 0.05f;    // slower than this the console counts as held still: the drift is re-learnt
const float kDriftSeconds   = 3.0f;     // how quickly the drift estimate follows (the sensor drifts as it warms up)
const float kSteadyVar      = 0.0009f;  // (rad/s)^2: the reading wobbles less than this when the console is put down
const float kMaxDrift       = 0.35f;    // rad/s: a steady reading up to this is taken as drift (larger is a real turn)
const float kSteadySeconds  = 0.6f;     // steady this long = held still
const float kMaxFix         = 0.12f;    // rad/s: how far the steady fix may move the drift from the measured one
const float kDriftFix       = 0.04f;    // rad/s per second: the most a steady leftover moves the drift estimate
const float kCalibWobble    = 0.06f;    // rad/s: a sample further than this from the average restarts "hold still"
const float kCamPerRad      = 1.5f;     // camera turn per console turn (1 = the same angle)
const float kCamDragPerRad  = 1.0f / 3.2f;   // PcamCamera turns 3.2 rad per unit of drag

bool sOn = false;          // the player's choice (any mode)
int sMode = 0;             // 0 off, 1 camera (peek), 2 360 camera, 3 swarm, 4 aim
int sMapFixed = 0;         // the bottom-screen map does not turn with the camera
// tilt modes: "level" is captured a moment after the mode starts (the tap moved the console)
float sLevelWait = 0.f;
bool sHaveLevel = false;
float sLevel[3] = { 0.f, 1.f, 0.f };
float sUp[3] = { 0.f, 1.f, 0.f };     // quickly smoothed "up" in the console's frame (for tilting)
float sTiltX = 0.f, sTiltY = 0.f;     // -1..1: right / forward, 0 inside the dead zone
float sYawAngle = 0.f;                // 360 camera: how far the console is turned from where the mode started (rad)
int sTiltSignX = 0, sTiltSignY = 0;   // gfx.txt gyrotiltx / gyrotilty = -1 reverses a direction
bool sHw = false;          // the sensor is running
bool sLoaded = false;
float sCoef = 0.f;         // raw -> degrees per second
float sBias[3] = { 0.f, 0.f, 0.f };   // per sensor axis, rad/s
float sBiasRef[3] = { 0.f, 0.f, 0.f };   // the measured drift (hold still / saved): the steady fix stays near it
bool sHaveBias = false;
float sCalibLeft = 0.f;
double sCalibSum[3] = { 0.0, 0.0, 0.0 };
int sCalibN = 0;
float sCalibTotal = 0.f;   // seconds since "hold still" began, restarts included
u64 sLastTick = 0;

void save()
{
	FILE* f = fopen("gyro.txt", "w");
	if (!f) return;
	fprintf(f, "gyro3\nenabled %d\nbias %.6f %.6f %.6f %d\nmap %d\n", sMode, sBias[0], sBias[1], sBias[2], sHaveBias ? 1 : 0, sMapFixed);
	fclose(f);
}

void load()
{
	sLoaded = true;
	FILE* f = fopen("gyro.txt", "r");
	if (!f) return;
	int en = 0, have = 0;
	float b0 = 0.f, b1 = 0.f, b2 = 0.f;
	char tag[8] = { 0 };
	// "gyro3": the drift of each sensor axis in rad/s. Older files keep their on/off choice and the drift is measured
	// again (M31-M35 stored it 200 times too big, M36-M37 for one axis only).
	if (fscanf(f, "%7s", tag) == 1 && strcmp(tag, "gyro3") == 0) {
		if (fscanf(f, " enabled %d bias %f %f %f %d", &en, &b0, &b1, &b2, &have) >= 1) {
			sOn = en != 0;
			sMode = en >= 1 && en <= 4 ? en : (en ? 1 : 0);
			if (have) { sBias[0] = sBiasRef[0] = b0; sBias[1] = sBiasRef[1] = b1; sBias[2] = sBiasRef[2] = b2; sHaveBias = true; }
			int m = 0;
			if (fscanf(f, " map %d", &m) == 1) sMapFixed = m ? 1 : 0;
		}
	} else if (tag[0] == 'g') {
		if (fscanf(f, " enabled %d", &en) == 1) sOn = en != 0;
		sMode = sOn ? 1 : 0;
	} else {
		rewind(f);
		if (fscanf(f, "enabled %d", &en) == 1) sOn = en != 0;
		sMode = sOn ? 1 : 0;
	}
	fclose(f);
}

void start_calibration()
{
	sCalibLeft = kCalibSeconds;
	sCalibSum[0] = sCalibSum[1] = sCalibSum[2] = 0.0;
	sCalibN = 0;
	sCalibTotal = 0.f;
}

inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

void mode_started()
{
	sLevelWait = 0.5f; sHaveLevel = false;
	sTiltX = sTiltY = 0.f;
	sYawAngle = 0.f;
}

} // namespace

extern "C" int ctr_cfg_int(const char* key, int def);
extern "C" float pc_settings_get_free_camera_pad_scale(void);

// 0 off, 1 on, 2 on and measuring the drift (hold still)
extern "C" int ctr_gyro_state(void)
{
	if (!sLoaded) load();
	if (!sOn) return 0;
	return sCalibLeft > 0.f ? 2 : 1;
}

// off -> camera -> 360 camera -> swarm -> aim -> off
extern "C" void ctr_gyro_toggle(void)
{
	if (!sLoaded) load();
	const bool wasOn = sOn;
	sMode = (sMode + 1) % 5;
	sOn = sMode != 0;
	if (sOn && !wasOn) start_calibration();   // the drift changes with temperature: measured again each time it is switched on
	mode_started();
	save();
	static const char* kName[5] = { "off", "camera", "360 camera", "swarm", "aim" };
	printf("[gyro] %s\n", kName[sMode]);
}
extern "C" int ctr_gyro_mode(void) { if (!sLoaded) load(); return sMode; }
extern "C" const char* ctr_gyro_mode_name(void)
{
	static const char* kName[5] = { "GYRO OFF", "GYRO: CAMERA", "GYRO: 360 CAMERA", "GYRO: SWARM", "GYRO: AIM" };
	return kName[ctr_gyro_mode()];
}
// swarm mode: the squad's direction (-1..1, x right, y forward), false when level / not in that mode
extern "C" int ctr_gyro_swarm(float* x, float* y)
{
	if (sMode != 3 || !sHw || !sHaveLevel || (sTiltX == 0.f && sTiltY == 0.f)) return 0;
	*x = sTiltX; *y = sTiltY;
	return 1;
}
// aim mode: where the cursor goes (unit disk, x right, y forward; 1 = the cursor's reach), false when level
extern "C" int ctr_gyro_reticle(float* x, float* y)
{
	if (sMode != 4 || !sHw || !sHaveLevel || !ctr_gameplay_active() || (sTiltX == 0.f && sTiltY == 0.f)) return 0;
	*x = sTiltX; *y = sTiltY;
	return 1;
}
extern "C" int ctr_gyro_map_fixed(void) { if (!sLoaded) load(); return sMapFixed; }
extern "C" void ctr_gyro_set_map_fixed(int on) { if (!sLoaded) load(); sMapFixed = on ? 1 : 0; save(); }

// once per frame, after hidScanInput
extern "C" void ctr_gyro_poll(void)
{
	if (!sLoaded) {
		load();
		if (sOn && !sHaveBias) start_calibration();
	}
	if (sOn && !sHw) {
		if (R_SUCCEEDED(HIDUSER_EnableGyroscope())) {
			sHw = true;
			HIDUSER_EnableAccelerometer();   // gravity: which way is "up" however the console is held
			// The system reports how many raw steps make one degree per second (14.375 on the consoles we know of):
			// raw / coefficient = degrees per second. (Multiplying by it, as M31-M35 did, made the cursor 200 times
			// too fast.) A value below 1 would be the other way round.
			if (R_FAILED(HIDUSER_GetGyroscopeRawToDpsCoefficient(&sCoef)) || !(sCoef > 0.f)) sCoef = 14.375f;
			if (sCoef < 1.f) sCoef = 1.f / sCoef;
			sLastTick = 0;
			printf("[gyro] sensor on (%.3f steps per degree/s)\n", sCoef);
		}
	} else if (!sOn && sHw) {
		HIDUSER_DisableGyroscope();
		HIDUSER_DisableAccelerometer();
		sHw = false;
	}
	if (!sHw) return;

	const u64 now = svcGetSystemTick();
	float dt = sLastTick ? (float)(now - sLastTick) / (float)SYSCLOCK_ARM11 : 0.f;
	sLastTick = now;
	if (dt > 0.1f) dt = 0.1f;   // after a load or a pause: no jump
	if (dt <= 0.f) return;

	const float k = (float)M_PI / 180.f / sCoef;   // raw steps -> rad/s
	// The sensor axes in the order the hardware stores them (libctru names the second one z): across the console,
	// out of the bottom screen, along the screen towards you. The accelerometer uses the same frame.
	// The system keeps the last 32 gyro samples (several per game frame): all the new ones are averaged, so a turn is
	// measured over the whole frame, not from one instant of it (that made the camera jerky at low frame rates).
	float wNow[3] = { 0.f, 0.f, 0.f };
	{
		static int sLastIdx = -1;
		const int cur = (int)(hidSharedMem[86 + 4] & 31);
		int n = sLastIdx < 0 ? 1 : ((cur - sLastIdx) & 31);
		if (n == 0) n = 1;           // nothing new: the latest sample again
		if (n > 24) n = 24;
		const angularRate* ring = (const angularRate*)&hidSharedMem[86 + 8];
		for (int i = 0; i < n; ++i) {
			const angularRate& e = ring[(cur - i) & 31];
			wNow[0] += (float)e.x; wNow[1] += (float)e.z; wNow[2] += (float)e.y;
		}
		for (int i = 0; i < 3; ++i) wNow[i] *= k / (float)n;
		sLastIdx = cur;
	}
	if (sCalibLeft > 0.f) {   // measuring the drift: the raw rates, nothing else
		// the console moved: start the second again (a drift measured while moving made the camera creep), unless
		// it has been tried for a long time already
		sCalibTotal += dt;
		if (sCalibN >= 4 && sCalibTotal < 8.f) {
			bool moved = false;
			for (int i = 0; i < 3; ++i) moved |= fabsf(wNow[i] - (float)(sCalibSum[i] / sCalibN)) > kCalibWobble;
			if (moved) {
				sCalibSum[0] = sCalibSum[1] = sCalibSum[2] = 0.0;
				sCalibN = 0;
				sCalibLeft = kCalibSeconds;
				return;
			}
		}
		for (int i = 0; i < 3; ++i) sCalibSum[i] += wNow[i];
		++sCalibN;
		sCalibLeft -= dt;
		if (sCalibLeft <= 0.f) {
			sCalibLeft = 0.f;
			if (sCalibN > 0) {
				for (int i = 0; i < 3; ++i) sBias[i] = sBiasRef[i] = (float)(sCalibSum[i] / sCalibN);
				sHaveBias = true;
				save();
				printf("[gyro] drift %.4f %.4f %.4f rad/s\n", sBias[0], sBias[1], sBias[2]);
			}
		}
		return;
	}
	for (int i = 0; i < 3; ++i) wNow[i] -= sBias[i];
	// Held still: let the drift estimate follow the sensor. "Still" is judged by how steady the reading is, not by
	// how small: a hand never turns at a perfectly even rate for long, but a wrong drift estimate reads perfectly
	// even. (Judging by size alone, a drift estimate that was off by more than the threshold, e.g. from moving during
	// the hold-still second, was never corrected and the camera kept creeping to one side.)
	{
		static float sMean[3] = { 0.f, 0.f, 0.f }, sVar = 0.f, sSteady = 0.f;
		const float a = dt / 0.35f > 1.f ? 1.f : dt / 0.35f;
		float dev = 0.f;
		for (int i = 0; i < 3; ++i) {
			const float d = wNow[i] - sMean[i];
			sMean[i] += d * a;
			dev += d * d;
		}
		sVar += (dev - sVar) * a;
		const float meanMag = sqrtf(sMean[0] * sMean[0] + sMean[1] * sMean[1] + sMean[2] * sMean[2]);
		const bool steady = sVar < kSteadyVar && meanMag < kMaxDrift;
		sSteady = steady ? sSteady + dt : 0.f;
		const float mag = sqrtf(wNow[0] * wNow[0] + wNow[1] * wNow[1] + wNow[2] * wNow[2]);
		const float k2 = dt / kDriftSeconds > 1.f ? 1.f : dt / kDriftSeconds;
		if (mag < kStillRate) {
			for (int i = 0; i < 3; ++i) { sBias[i] += wNow[i] * k2; wNow[i] -= wNow[i] * k2; }
		} else if (sSteady > kSteadySeconds) {
			// a larger but perfectly even reading: drift the earlier estimate missed. Corrected at a limited pace
			// (kDriftFix rad/s each second), so a slow smooth pan of the console is not swallowed.
			const float lim = kDriftFix * dt;
			for (int i = 0; i < 3; ++i) {
				float c = wNow[i] * k2 * 2.f;
				c = c > lim ? lim : (c < -lim ? -lim : c);
				// never more than kMaxFix away from the measured drift: a long slow pan can't teach it a wrong one
				const float nb = sBias[i] + c;
				if (nb > sBiasRef[i] + kMaxFix || nb < sBiasRef[i] - kMaxFix) c = 0.f;
				sBias[i] += c; wNow[i] -= c;
			}
		}
	}
	accelVector a;
	hidAccelRead(&a);
	static float sG[3] = { 0.f, 1.f, 0.f };   // smoothed gravity direction (starts as "lying flat")
	{
		const float av[3] = { (float)a.x, (float)a.y, (float)a.z };
		const float len = sqrtf(av[0] * av[0] + av[1] * av[1] + av[2] * av[2]);
		if (len > 1.f)
			for (int i = 0; i < 3; ++i) sG[i] += (av[i] / len - sG[i]) * 0.1f;
	}
	const float gl = sqrtf(sG[0] * sG[0] + sG[1] * sG[1] + sG[2] * sG[2]);
	// M90 tilt (swarm / aim), rewritten. The accelerometer reads "down" in the console's frame ([1] out of the bottom
	// screen, [2] along it towards the hinge; checked against the gyro camera, whose turn sign is right). Two angles:
	//  forward = how much flatter the bottom screen is than at neutral (top of the console tipped away),
	//  right   = how much the right side is lower.
	// Neither depends on how upright the console is held. (M79-M89 flipped the whole vector whenever the console
	// passed the vertical, which held upright happened all the time: the squad jumped and pushed one way.) Which way
	// [0] runs is learnt from the gyro: tipping right is a turn about the level front-to-back axis, so that turn and
	// the change of [0] have to agree.
	if (sMode == 3 || sMode == 4) {
		if (!sTiltSignX) { sTiltSignX = ctr_cfg_int("gyrotiltx", 1) < 0 ? -1 : 1; sTiltSignY = ctr_cfg_int("gyrotilty", 1) < 0 ? -1 : 1; }
		static float sD[3] = { 0.f, -1.f, 0.f };    // smoothed down (unit)
		static float sPrevAx = 0.f;
		static float sCorr = 0.f;                     // tip rate x change of [0]: < 0 = [0] runs to the left
		static float sPitch0 = 0.f, sRoll0 = 0.f;     // neutral
		static float sNeutralAcc[2] = { 0.f, 0.f };
		static int sNeutralN = 0;
		{
			const float av[3] = { (float)a.x, (float)a.y, (float)a.z };
			const float len = sqrtf(av[0] * av[0] + av[1] * av[1] + av[2] * av[2]);
			static float sLen = 0.f;
			if (sLen <= 0.f) sLen = len;
			sLen += (len - sLen) * clampf(dt * 0.5f, 0.f, 1.f);
			// shakes (well away from 1 g) are left out; otherwise ~70 ms smoothing
			if (len > 1.f && fabsf(len - sLen) < 0.35f * sLen) {
				const float k = clampf(1.f - expf(-dt / 0.07f), 0.f, 1.f);
				for (int i = 0; i < 3; ++i) sD[i] += (av[i] / len - sD[i]) * k;
				const float dl = sqrtf(sD[0] * sD[0] + sD[1] * sD[1] + sD[2] * sD[2]);
				if (dl > 0.f) for (int i = 0; i < 3; ++i) sD[i] /= dl;
			}
		}
		// learn which way [0] runs: only from clear tips (turning about [2] while [0] moves)
		{
			const float dax = sD[0] - sPrevAx;
			sPrevAx = sD[0];
			// the tip axis: level, across the console's front-to-back, pointing away from the player
			// ([2] when flat, into the screen when upright); turning about it the right-hand way = right side down
			const float wr = wNow[1] * sD[2] - wNow[2] * sD[1];
			if (fabsf(wr) > 0.6f && fabsf(dax) > 0.002f) {
				sCorr += wr * dax;
				sCorr = clampf(sCorr, -2.f, 2.f);
			}
		}
		const float learnt = sCorr > 0.15f ? 1.f : (sCorr < -0.15f ? -1.f : -1.f);   // -1 (to the left) until shown otherwise
		const float pitch = atan2f(-sD[2], -sD[1]);   // 0 flat, ~1.57 upright
		const float roll  = asinf(clampf(sD[0], -1.f, 1.f));

		static bool sWasPlaying = false;
		const bool playing = ctr_gameplay_active();
		if (!playing) { sTiltX = sTiltY = 0.f; sWasPlaying = false; return; }
		if (!sWasPlaying) { sWasPlaying = true; sLevelWait = 0.35f; sHaveLevel = false; }
		if (sLevelWait > 0.f) {
			// neutral = the average over the wait (after the first 0.15 s, so the smoothing has caught up)
			sTiltX = sTiltY = 0.f;
			if (sLevelWait < 0.2f) { sNeutralAcc[0] += pitch; sNeutralAcc[1] += roll; ++sNeutralN; }
			sLevelWait -= dt;
			if (sLevelWait <= 0.f) {
				if (sNeutralN > 0) { sPitch0 = sNeutralAcc[0] / sNeutralN; sRoll0 = sNeutralAcc[1] / sNeutralN; }
				else { sPitch0 = pitch; sRoll0 = roll; }
				sNeutralAcc[0] = sNeutralAcc[1] = 0.f; sNeutralN = 0;
				sHaveLevel = true;
				printf("[gyro] tilt neutral: %.0f degrees from flat, roll %.0f\n", sPitch0 * 57.3f, sRoll0 * 57.3f);
			}
			return;
		}
		if (!sHaveLevel) return;
		float fwd = (sPitch0 - pitch) * sTiltSignY;                 // radians, + = tipped away
		float rgt = (roll - sRoll0) * learnt * sTiltSignX;           // radians, + = right side down
		const float kDead = 0.06f, kFull = 0.30f;                  // ~3.5 and ~17 degrees
		const float m = sqrtf(fwd * fwd + rgt * rgt);
		if (m < kDead) {
			sTiltX = sTiltY = 0.f;
			// held inside the dead zone: neutral follows the grip slowly (a few seconds), so it never creeps
			const float k = clampf(0.35f * dt, 0.f, 1.f);
			sPitch0 += (pitch - sPitch0) * k;
			sRoll0 += (roll - sRoll0) * k;
		} else {
			float t = clampf((m - kDead) / (kFull - kDead), 0.f, 1.f);
			t = t * (0.4f + 0.6f * t);                              // gentle for small tips, full at kFull
			sTiltX = rgt / m * t;
			sTiltY = fwd / m * t;
		}
		static int sTiltLogs = 0;
		static u64 sTiltLast = 0;
		if (sTiltLogs < 24 && (sTiltX * sTiltX + sTiltY * sTiltY) > 0.3f && now - sTiltLast > (u64)SYSCLOCK_ARM11) {
			++sTiltLogs; sTiltLast = now;
			printf("[gyro] tilt right %.2f forward %.2f | %.0f deg from flat (neutral %.0f), roll %.0f (neutral %.0f), side %s\n",
			       sTiltX, sTiltY, pitch * 57.3f, sPitch0 * 57.3f, roll * 57.3f, sRoll0 * 57.3f,
			       sCorr > 0.15f ? "learnt +" : (sCorr < -0.15f ? "learnt -" : "default"));
		}
		return;   // no camera turning in these modes
	}
	// Turning left / right = turning around the real vertical, whatever angle the console is held at: the rotation
	// taken along gravity. (Only the screen-normal axis, as before, was right for a console lying flat and lost most
	// of the turn when it is held up.) The sign follows the screen-normal axis, which had the right direction.
	float yawNow;
	if (gl > 0.5f) {
		const float s = sG[1] >= 0.f ? 1.f : -1.f;
		yawNow = s * (wNow[0] * sG[0] + wNow[1] * sG[1] + wNow[2] * sG[2]) / gl;
	} else {
		yawNow = wNow[1];
	}
	// the mean of this reading and the last one: one sample per frame is all we get, so this evens out the jitter
	static float sPrevY = 0.f;
	const float pitch = 0.f;
	const float yaw = 0.5f * (yawNow + sPrevY);
	sPrevY = yawNow;
	{   // a few readings into the log, to check the axes
		static int sLogs = 0;
		static u64 sLastLog = 0;
		if (sLogs < 24 && fabsf(yawNow) > 0.5f && now - sLastLog > (u64)SYSCLOCK_ARM11 / 2) {
			++sLogs; sLastLog = now;
			printf("[gyro] w %.2f %.2f %.2f  g %.2f %.2f %.2f  -> turn %.2f rad/s\n", wNow[0], wNow[1], wNow[2], sG[0] / gl, sG[1] / gl,
			       sG[2] / gl, yawNow);
		}
	}

	(void)pitch;
	if (sMode == 2) {
		// 360 camera: the turn adds up into an angle; past a few degrees the camera turns, faster the further the
		// console is turned, until it is back (a slow pull back to zero keeps sensor drift from piling up)
		if (sLevelWait > 0.f) { sLevelWait -= dt; sYawAngle = 0.f; return; }
		if (fabsf(yaw) > kDeadZone) sYawAngle += yaw * dt;
		sYawAngle -= sYawAngle * clampf(0.04f * dt, 0.f, 1.f);
		sYawAngle = clampf(sYawAngle, -0.8f, 0.8f);
		const float kDead = 0.09f, kFull = 0.44f;   // ~5 degrees, ~25 degrees
		const float aa = fabsf(sYawAngle);
		if (aa < kDead) return;
		const float f = clampf((aa - kDead) / (kFull - kDead), 0.f, 1.f) * (sYawAngle > 0.f ? 1.f : -1.f);
		if (!ctr_gameplay_active() || fabsf(ctr_camera_drag_pending()) > 0.25f) return;
		// at full turn as fast as the C-stick pushed all the way (0.03 a frame at 30 fps); turned left = view left
		pc_window_add_camera_drag(clampf(f * 0.9f * dt * pc_settings_get_free_camera_pad_scale(), -0.05f, 0.05f));
		return;
	}
	float y = yaw;
	const float ay = fabsf(y);
	if (ay < kDeadZone) return;
	if (ay < kSoftZone) y *= (ay - kDeadZone) / (kSoftZone - kDeadZone);   // fades in instead of a jump at the edge
	// only while a day is being played, and never piling up while nothing takes it (a pause, a cut-scene)
	if (!ctr_gameplay_active() || fabsf(ctr_camera_drag_pending()) > 0.25f) return;
	// the camera follows the console: turning it left turns the view left (the drag's sign is the C-stick's)
	pc_window_add_camera_drag(clampf(y * dt * kCamPerRad * kCamDragPerRad, -0.05f, 0.05f));
}

// no mouse on the 3DS: the cursor is the circle pad's, as on the GameCube
extern "C" float pc_window_get_mouse_cursor_delta_x(void) { return 0.f; }
extern "C" float pc_window_get_mouse_cursor_delta_y(void) { return 0.f; }
extern "C" void pc_window_clear_mouse_cursor_delta(void) {}
