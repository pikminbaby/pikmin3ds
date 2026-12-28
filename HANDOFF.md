# Pikmin 3DS port: handoff notes (written at Pikmin 1 build M40, updated for M91, 13 Dec 2026)

Read this first. It covers everything a new chat needs to carry on: the Pikmin 1 port (finished and released) and
the plan for a Pikmin 2 port that reuses it.

## The person
- Not a programmer. Windows PC with devkitPro (MSYS2 at C:\devkitPro\msys2), a New 3DS XL with custom firmware
  (FBI, Homebrew Launcher). Talks casually; give short, plain-language steps.
- Hard rules they set:
  - Never break what works ("we only want ups from here, no downs").
  - Never cost FPS.
  - No automatic screenshots (SELECT-only is fine).
  - Never draw Nintendo characters.
  - The watermark is "@ungernsternberglover".
  - Never bundle game data or a disc image. Players dump their own disc. A request to bundle their ISO into the QR
    download was declined.
- They publish releases themselves on GitHub: github.com/pikminbaby/pikmin3ds. The agent proxy blocks creating
  releases. Each release is tagged vNN, with the asset named exactly `pikmin3ds.cia`.
  The QR code points at https://github.com/pikminbaby/pikmin3ds/releases/latest/download/pikmin3ds.cia, so it never
  needs to change.

## Pikmin 1 port (this zip): how the update loop works
1. I edit the code here, bump the build number, and send `pikmin3ds_MNN_patch.zip`. It contains only changed files,
   under a top-level `pikmin3ds/` folder.
   - The build number is the "MNN" text in ctr_port/ctr_main.cpp plus `APP_VER_MINOR` in the Makefile. The Makefile
     line uses tabs.
   - Run `python3 tools/gen_sources.py` after adding or removing files.
2. They put the zip in Downloads and double-click `update_pikmin.bat` (included in this zip under tools/). It:
   - extracts the newest `pikmin3ds_*.zip` into C:\work3ds;
   - runs `make` in MSYS2, which builds the 3dsx and the CIA (tools/cia/make_cia.sh);
   - writes Desktop\pikmin_logs\build_log.txt and cia_log.txt;
   - copies the game logs off the SD card (pikmin_log.txt, watchdog.txt, gpuprobe.txt) into Desktop\pikmin_logs;
   - copies the new build onto the SD card. FBI installs the CIA from SD:/cias.
3. They play, then send the logs. The game log is sdmc:/pikmin/pikmin_log.txt, rewritten at every boot. It includes
   per-frame profile lines (fps, ms before first draw, state/replay/uniform/citro3d ms).
4. Next version is M92 / APP_VER_MINOR 92.

## Base code and layout
- The base is Open Nectar (github.com/SSunnKing/Open-Nectar---Pikmin-Native-PC-Mobile-Port). It is built on the
  projectPiki/pikmin decompilation (CC0) plus a native port layer (`game/pc_port`).
- `game/` is Open Nectar's Pikmin 1 tree, with small 3DS edits marked `__3DS__`.
- `ctr_port/` is my 3DS layer. It replaces Open Nectar's OpenGL/SDL window and graphics behind the same
  `pc_gfx_*` / `pc_window_*` API.
- The disc is `sdmc:/pikmin/<disc>.iso`, accepted as GPIE01 USA rev 1 or GPIP01 EU.

### Files in ctr_port/
| File | What it does |
|---|---|
| ctr_main.cpp | Startup, opens the disc image, redirects stdout to pikmin_log.txt, holds the build number |
| ctr_gfx.cpp + ctr_gfx_gpu.inc | GX state machine behind pc_gfx_*. Includes the display-list recorder/cache (GDl, GOP_* ops, "pure" lists reuse draw state) and gpu_build_state. Each state setter's body is an `impl_*` function; the pc_gfx_* function calls it, or records it when fast mode is on |
| ctr_rt.inc | M43 render thread ("fast mode"): command stream, worker thread, frame hand-over (see the M43 section) |
| ctr_gpu.cpp / ctr_gpu.h | PICA200 back end on citro3d: render targets, textures, state diffing, draws |
| ctr_gpu_tev.cpp | Maps the GX TEV to PICA texture combiners. Out-register stages are skipped; in-material written regs read as ZERO except the prev+prev*reg form; two-constant lerp uses a split |
| gx_vs.v.pica, ctr_gx_vs_shbin.cpp | The vertex shader (matrix palette, texgen) |
| ctr_raster.cpp | Old software rasterizer, now only a fallback |
| ctr_window.cpp | Buttons, circle pad, touch, camera drag; calls ctr_gyro_poll |
| ctr_gyro.cpp | Optional gyro camera with the GYRO button on the bottom screen. Speed constants kCamPerRad 1.5 and kCamDragPerRad 1/3.2: the user says the speed is PERFECT, do not change. M40 added calibration movement rejection and capped steady-drift correction |
| ctr_radar.cpp | Bottom screen: since M72 the game's own HUD + the game's radar map/icons (hudbottom=0: the old field radar with port art), GYRO button, toasts. Pikmin-1-specific (ogRader) |
| ctr_splash.cpp, ctr_splash_art.cpp | Boot splash. gCtrBootHold keeps the loader thread from rendering until "Title screen reached" |
| ctr_dvd.cpp | Disc image reads |
| ctr_dspfirm.cpp, ctr_sdl.cpp, game/pc_port/audio | Sound through ndsp (needs sdmc:/3ds/dspfirm.cdc) |
| ctr_mem.cpp | Memory safety net |
| ctr_shot.cpp | SELECT screenshots into watchdog.txt as base64, written with a single fwrite |
| ctr_trace.h, ctr_prof.h | Hang trace and profiling |
| tools/bottom_art/gen.py | Generates the bottom-screen art (original art only) |
| tools/cia/ | Builds the CIA: makerom, bannertool, icon and banner |

### M41: the end-of-day freeze and memory
- **Freeze cause:** at the end of day 1 the loading thread could not be created. libctru allocates a thread's stack
  from the heap, and the heap was full. `System::endLoading` then waited forever.
- **Thread fix (os_stubs.cpp):** game threads now run on a pool of permanent libctru threads. 3 are made at boot and
  reused. `endLoading` no longer waits for a thread that never started.
- **Why the heap was full:** the PC port sends every `new` to the C heap. On the console the game's heap resets
  (app/teki/movie) took a day's memory back; here nothing ever freed it.
- **Reclaim fix:**
  - The build renames `_Znaj` (operator new[]) in game/src objects to `ctr_game_new_array` (Makefile objcopy step,
    GAMEOBJS list from gen_sources.py).
  - That function tags main-thread arrays with the active heap and side. `StdSystem::resetHeap` and `AyuHeap::init`
    free that heap's tagged blocks.
  - The free is deferred until the game allocates in that heap side again (console behaviour), or until memory runs
    out (ctr_mem.cpp).
  - Containers never use new[], so port caches are never caught.
  - PC-added persistent new[] sites are wrapped in `PikiPersistentNew`.
  - Kill switch: `memreclaim=0` in sdmc:/pikmin/gfx.txt.
- **Logs:** `[mem] section loaded` / `[mem] day start` lines track memory across days. Teki, load and lang heap usage
  are logged so those PC-sized heaps can be shrunk for the 3DS later.
- **FPS:** TEV combiner programs are memoized (exact key, ctr_gfx_gpu.inc), and the alpha-test reduction is cached.
  The M40 pure-list state reuse had a bug with empty chunks, fixed.
- **The real FPS limit:** heavy scenes need about 64 ms/frame. Roughly 19 ms is game update, 15 ms is the game's
  draw traversal, and about 28 ms is the port's renderer on the main thread. A locked 30 needs the renderer moved to
  another core (render thread). That is the next big job.

### M42: the level drawn as a dark blue screen
- **Symptom:** after the title screen the static geometry arena (a bump allocator) was full of title lists that had
  since been dropped (state 0). Their room never came back, because the old "stale" check only looked at state-1
  lists.
- **What it caused:** every level list became state 2 (streamed) for good. The 1 MB stream arena overflowed and
  draws were skipped, so the level flashed between the game and a dark blue screen.
- **Fix:** `dl_try_reclaim` clears the cache when less than 3/4 of the arena belongs to lists drawn in the last 30
  frames. It is re-checked every 120 frames from streamed-because-full lists (`fullStream`). Lists that fail while a
  reset is pending are retried the next frame.

### Where a frame goes (M42 log, Impact Site opening, about 14 fps, 71 ms per frame)
- **Game update (before the first draw):** about 19.5 ms. This is the original game code.
- **Game's own draw traversal:** about 9 ms.
- **The port's renderer:** about 36 ms, all on the main thread:
  - display-list replay 26 ms, of which `gpu_build_state` 9.5 ms (TEV memo 3.9 ms of that), citro3d state, uniforms
    and draws 7.6 ms, BP/XF op handling about 9 ms
  - immediate mode 4 ms
  - lookup and signature 3.5 ms
  - ctx 2 ms
- **Volume:** about 470 display-list calls, 700 chunks and 450 material-context rebuilds per frame.
- **GPU:** draws a frame in 20–28 ms, so the GPU alone allows about 30 fps.
- **Conclusion:** a stable 30 cannot be reached on one core. The plan is a **render thread** ("fast mode", toggle
  `renderthread=1` in gfx.txt, keep the single-thread path as the fallback):
  - **Main thread (front end):** everything that reads game memory, plus the vertex-format state:
    - display-list lookup, signature check and recording into the static arena
    - resolving XFIDX (indexed matrix) loads into copied values
    - texture decode and creation (`tex_lookup`)
    - immediate-mode chunk building into a double-buffered stream arena
    - It emits a command stream: render-state setter calls with copied args, "replay tape #id" plus the resolved
      matrices, "draw chunk", and the bottom-screen ops with copied vertices.
  - **Worker on core 2 (or core 1 with APT_SetAppCpuTimeLimit raised):** owns the render state (TEV, channels,
    lights, matrices, pipeline). It does build_ctx, the TEV map, gpu_build_state, the palettes and all citro3d work,
    including frame begin and end.
  - **Synchronisation:**
    - at most 1 frame in flight
    - texture frees deferred until the worker is past them
    - after a static-arena reset, main waits for the worker
  - **Expected result:** main about 33–35 ms (game plus front end), worker about 30 ms, so roughly 25–30 fps in
    scenes like this and 18–22 fps with big squads.

### M43: the render thread ("fast mode"), off by default
- **Switch:** a line `renderthread=1` in sdmc:/pikmin/gfx.txt. Without it (or `=0`) the renderer is exactly M42's.
  `rtkick=N` sets how many draws go between kicks (default 48, `0` = no kicks).
- **Split:** the game's thread (front end) does everything that reads game memory: display-list lookup, signature and
  recording; indexed matrix loads (copied when the list is called); texture decode and creation; immediate-mode chunks;
  the bottom screen (radar). Every state setter is recorded with copied arguments. The worker (core 2, or core 1 with
  APT_SetAppCpuTimeLimit(80) if core 2 is refused) owns the GX state and does build_ctx, the TEV map, gpu_build_state,
  palettes and all citro3d work, frame begin and end included.
- **Command stream:** 32 KB blocks chained per frame, recycled (up to 32 spare kept). Display lists are replayed from
  their tape; tapes freed while the worker may still need them go to a per-frame graveyard.
- **Sync:** at most 1 frame in flight. GXCopyDisp records the bottom screen, waits until the worker finished the
  previous frame, hands this one over, then waits until the worker has *begun* it (= the GPU finished the frame
  before), because only then is that frame's stream-arena half free.
- **Arenas:** the stream arena is two 1 MB halves in fast mode (1 MB more linear memory). The static arena belongs to
  the front end; a reset asked for in frame R is applied when frame R+2 starts (`ctr_gpu_rt_fe_open`).
- **Textures:** created on the front end; frees and replacements are commands the worker runs in order. The worker keeps
  its own copies of the selected textures (`gWTex`), shared between texmaps like the front end's cache.
- **Kicks:** every N draws the worker hands the GPU the commands so far (C3D_FrameSplit + gxCmdQueueRun on citro3d's
  queue, the first member of `__C3D_Context`, sanity-checked; at most 16 a frame). Without them the GPU would only start
  when the worker finished the frame, and worker + GPU (about 30 + 25 ms) would run one after the other.
- **Other threads:** the linear allocator gets a recursive lock once fast mode starts (ctr_mem.cpp; linearSpaceFree is
  wrapped too). HOME menu / sleep: a hook before citro3d's waits for the worker to be between frames; one after
  citro3d's lets it continue.
- **Tested on the PC** (not in the zip): ctr_gfx.cpp built against a stub back end that logs every draw (full state,
  matrices, geometry, textures); a scripted scene (state setters, textures incl. update and eviction of a selected
  texture, cached, rebuilt, streamed and invalidated lists, indexed matrix loads, immediate mode, bottom draws, getters)
  gave identical logs single-threaded and recorded/replayed, also with the replay one frame late. The threading itself
  only runs on the console.
- **Log lines:** `[rt] fast mode on: render thread on core N`, and every ~2 s `[rt] front end per frame: waited for the
  worker X ms, for the GPU Y ms | commands ...` and `[rt] worker per frame: drawing X ms, waited for the GPU Y ms, kicks
  Z`. "lost" and "leaked" there must stay 0. `[rt] fast mode off: ...` means it could not start (M42 path used).
- **What to look at first in a fast-mode log:** fps; worker drawing ms (should be well under the frame time); front end
  waiting for the worker (high = worker is the bottleneck); waiting for the GPU (high = kicks not helping or the GPU is
  the limit).

### M44: fast mode measured, worker made cheaper
- First fast-mode log (M43): it works (no lost commands, no glitches reported), 15-22 fps in heavy scenes. The worker is
  the bottleneck: ~46 ms/frame on the title screen (600 draws), 25-70 ms in the Impact Site; the front end waits for it.
  The state was rebuilt for nearly every draw (ctx x ~600/frame) because each display list re-sends its whole material.
- Change (fast mode only): a display list's BP/XF register write that repeats the register's last value is skipped
  unless a state command ran since (`rt_bp` / `rt_xf`, generation `gWShGen`); applied writes and state commands bump
  `gWEpoch`; `gpu_draw_chunk` rebuilds the state only when the epoch moved (object matrices never move it: the state
  does not read them). PC test: draws identical, rebuilds halved in the test scene.
- New log line `[rt] worker split per frame`: display lists / immediate / other commands ms, state rebuilds, skipped
  writes, and the audio mixer's ms per frame (it runs on core 2 too, at a higher priority than the worker).
- Fixed: closing the game with fast mode froze it (the exit hook paused the worker while the game still drew).
- 30 fps also needs the game thread under 33 ms: in moderate scenes it is ~35 ms with ~6 ms of renderer front end, so
  the game's own update/traversal is the next target after the worker.

### M45: title ID, exit crash, sound off the drawing core, fast mode on by default
- **Title ID:** `UniqueId` in tools/cia/pikmin3ds.rsf is now `0xF91B7` (was `0xF7A3C`, which another homebrew,
  Tougelike, also uses: installing offered to replace it). Do not put the old one back.
- **Fast mode is on by default** (`renderthread=0` in gfx.txt switches it off).
- **Exit crash/freeze (M43/M44):** the game returned from its loop straight into gfxExit while the render thread could
  still be drawing. `ctr_gfx_shutdown()` (called in main before gfxExit) now finishes and ends the worker and waits for
  the GPU, all with time limits.
- **M44 log findings:** the M44 register-skip never fired (0 skipped): the game sets its materials through pc_gfx_*
  calls, not display-list registers, ~600 state rebuilds a frame. The audio mixer took 11-28 ms of each frame on
  core 2, the worker's core, at a higher priority. In gameplay the game thread itself is ~40 ms a frame.
- **Sound:** when the render thread is on core 2, the mixer thread goes to core 1 (APT_SetAppCpuTimeLimit(80));
  `audiocore=2` in gfx.txt keeps the old placement.
- **Unchanged state calls dropped on the front end** (`fe_skip` in ctr_rt.inc): a setter equal to the last call of the
  same setter and index is not recorded. Overlapping setters invalidate each other (pipeline vs z/blend/cull, the three
  names of a channel, light masks, TEV colour vs colour_s10); a display list with BP or non-matrix XF writes, an
  indexed load into non-matrix XF memory, the bottom pass or a lost command start a new generation. PC test: draws
  identical in all three modes, with trap cases for every overlap.
- **Game thread profile:** the game's tick profiler is switched on (`tickstats=0` turns it off): its 2-second report
  splits the game thread into update and render. Use it to go after the ~40 ms game thread next.
- New numbers in `[rt] front end per frame`: state calls sent / dropped as unchanged.

### M46: the close hang, log hitches, sound really off the drawing core
- **M45 test:** players reported constant stutter, worse than M44. The M45 log showed: the mixer never left core 2
  (`audio: core 1 not available`), 13-29 ms of mixing per frame there in gameplay; gameplay 17-23 fps with the game
  thread ~22 ms in update+render but ~45 ms per frame; title screen worker-bound (~45 ms, 12 ms of it kicks).
- **Close from HOME hung the console (M43-M45):** closing goes suspend -> exit with no resume. Suspend paused the worker,
  the game's next GXCopyDisp waited for it forever. Now APTHOOK_ONEXIT reaches `rt_apt` and sets `gRtDead`: the worker
  ends without touching the GPU, `rt_wait_*` stop waiting, `rt_submit_frame` hands nothing over, `rt_stop` only joins.
- **Log hitches:** stdout was line-buffered to the SD card, one card write per line from whatever thread printed, 40+
  lines in each 2 s report (more with the M45 tick profiler). Now a 32 KB buffer written once a second by the watchdog
  thread on core 1; `fflush(stdout)` is wrapped (`--wrap=fflush`) to only mark it due; aborts, terminate, exit and the
  watchdog's stall dump write at once. `logflush=1` in gfx.txt = old line-by-line log (for chasing a hard crash).
- **Tick profiler off again** by default (`tickstats=1` to switch on): its report sorts all samples since boot.
- **Core-1 share is set once, at startup** (ctr_main.cpp, `gCtrCore1Limit`): the system refused M45's second
  APT_SetAppCpuTimeLimit call. 80 when fast mode and `audiocore=1` (defaults), else 30. Log line `[3DS] core 1 share`.
- **Sound lock:** the mixer re-took the lock right after each chunk, so the game thread (every sound effect, every music
  step in `pc_audio_tick`) could wait a whole buffer. Waiters are counted in SDL_LockAudioDevice and the mixer pauses
  (at most 2 ms) between chunks while someone waits; chunk 256 -> 128 frames.
- Not measured on a console yet: what these do to the fps has to come from the next log.

### M47: closing for real, a cheaper sound mixer, core-1 share probed
- **M46 log:** `core 1 share 30%`: the system refused 80, so the mixer stayed on core 2. Title screen 22 fps (worker
  ~42 ms, mixer 8-10 ms on the same core); map screens a steady 30; Impact Site 14-28 fps, worker-bound in busy parts
  (worker 45-65 ms, of which the mixer took 15-31 ms). Close still hung: "quit" logged, then no frame and nothing of the
  shutdown. (`[rt] worker ... kicks N` is a count per frame, not ms.)
- **APT facts (libctru source):** closing from HOME comes back through aptWaitForWakeUp with WAKEUP_EXIT, which DOES
  reacquire the GPU and call APTHOOK_ONRESTORE; APTHOOK_ONEXIT is only called later from aptExit(). So M46's gRtDead
  never fired in a frame; it is kept (it runs in aptExit) but is not the fix.
- **Close fix:** the moment aptMainLoop() returns false (or L+R+START+SELECT), ctr_window.cpp calls `ctr_quit_now`
  (ctr_main.cpp): render thread stopped (`rt_quit_fast`, waits at most ~0.5 s for its frame), sound closed, log written,
  gfxExit if nothing is drawing, then `_exit(0)` = libctru's exit (aptExit closes properly) without the game's teardown or
  C++ destructors. The watchdog thread forces `_exit(0)` if that has not finished 3 s after the close began.
- **Mixer (3DS only, `mix_voices_3ds` in pc_audio.cpp):** voice by voice instead of sample by sample; per-voice gains
  taken once per callback, pan/fx/surround again only when the envelope steps; float interpolation; play position in
  32.32 fixed point inside a block. Host test against the old loop: identical voice lifetimes; non-looping voices differ by
  ~0.07 LSB on average; looping voices may restart their loop one sample apart (phase only). ~2x faster on x86, more
  expected on the ARM11 (no double math per sample). The PC build keeps the old loop (`#else`).
- **Core-1 share:** tried from 80 down to 30 (failed requests do not use up the one allowed setting); the mixer goes to
  core 1 only with 50 or more. The log line `[3DS] core 1 share N%` says what was granted.
- Not measured on a console yet.

### M48: where the game thread's frame goes; fewer kicks
- **M47 log:** close works (`[3DS] closing ... closed`). Core-1 share still 30% (80..35 all refused), mixer on core 2
  but now 3-9 ms a frame (was 8-31). Title screen 25 fps, worker-bound (worker ~38 ms: 606 draws, 606 rebuilds).
  Map screens 30. Impact Site steady part ~20 fps: frame ~50 ms, the worker waits 12-15 ms a frame for the game thread
  (worker busy ~36 ms), so the GAME THREAD (~50 ms) is the limit there; its renderer front end is ~11 ms of that
  (dl 4.9, tex 3.4, ctx 1.9, imm 0.8), the rest is unmeasured. M45's tick profiler had update+render ~22 ms in a
  lighter part, with ~20 ms per frame outside the tick unexplained.
- **Phase profile (ctr_phase.h):** `CTR_PHASE(p)` marks in system.cpp (loop top, input, after idle, sleep),
  plugPiki.cpp (update, draw, doneRender, messages, waitRetrace), newPikiGame.cpp (world sim, updateAI, back to draw),
  vi_stubs.cpp (overlays, present, poll) and dgxGraphics.cpp (GXCopyDisp). Each mark closes the running phase, so the
  phases add up to the frame. Printed every ~2 s as `[main] ms per frame: ...` (ctr_gfx.cpp phase_report).
  ctr_phase.h has no system headers on purpose (game files include it; <3ds.h> names clash risk).
- **Kicks:** every 96 draws (was 48), at most 8 a frame (was 16): the GPU needs ~5 ms a frame, each kick costs data
  cache flushes and GSP calls on the worker. `rtkick=48` in gfx.txt brings back the old interval.
- Next: target the biggest `[main]` phase; worker ~36 ms also needs ~4 ms off (state rebuilds ~11 ms/frame).

### M49: the SD card was being touched twice every frame
- **M48 log (Impact Site, many Pikmin, ~20 fps, frame ~50 ms):** the `[main]` phases were update 0.1, sim 0.1, ai ~4,
  draw ~29, poll ~1.5-4, copydisp ~0.8, input ~1, **loop ~13 ms**. The worker waited 0 ms for the game thread, so
  the game thread was the limit. "loop" is the top of System::run: Jac_Gsync, CARDProbe(0), CARDProbe(1), the window
  check and the scheduler.
- **Cause:** CARDProbe -> ensureCard -> `fs::create_directories(card folder)` for both slots every frame; on the SD
  card each walk is several ms. **Fix (card_stubs.cpp, 3DS only):** ensureCard remembers folders it has made (keyed by
  the full path, so speedrun/randomizer card folders still get made on first use) and returns at once after that.
- Expected: game thread ~37 ms in that scene (from ~50). Next: check `loop` is ~0 in the M49 log, then draw (~29 ms:
  front end ~9, game traversal ~20) and the worker (~30 ms, ~500 state rebuilds, mixer 3-9 ms on the same core).

### M50: measuring inside the world draw
- **M49 log:** `loop` went from ~13 ms to 0.1 (the card-folder fix works). Menus/file select now 37-45 fps, area map
  50-58. But in gameplay with a big squad both threads are ~45 ms: game thread ~48 (ai ~5, draw ~35 of which renderer
  front end ~11, copydisp ~5 = waiting for the GPU/worker, poll ~2.5) and worker ~42 (display lists ~31, immediate ~6,
  ~680 state rebuilds, mixer 4-8 ms on the same core). Title screen still worker-bound (~36 ms, 606 draws). So one
  fix on one thread does not show; both need ~15 ms off for 30.
- **Change (no behaviour change):** new marks in GameCoreSection::draw and ViewPiki::refresh split the world draw:
  `[main] world draw ms per frame: sound | map | enemies | pikmin (of it animation) | captains+boss |
  items/pellets/plants | shadows | water/effects`. "draw" in the main line is then only what is left.
- Next: cut the biggest world-draw part; for the worker, per-draw cost (~50 us per draw incl. state rebuild).
- Ideas not taken yet: mixer to core 1 at the 30% share (128 ms of ndsp buffering would cover it, but the mixer holds
  the audio lock and a core-1 preemption while holding it would stall the game thread = stutter).

### M51: mixer in the render thread's idle time; fewer texture checks
- **M50 log:** with the squad out and a normal view: ~30 fps (game thread 33 ms, world draw ~18: pikmin 6.5 of which
  animation 2.4, items 4.6, enemies 2). Dips to 20 fps come with the view: items/pellets/plants 9-14 ms and enemies
  5-8 ms on screen, and then the worker is also ~40 ms (display lists ~30, mixer 6-10 ms on the same core). The game
  thread's copydisp (~5 ms) is it waiting for the GPU to finish the frame before last, i.e. for the slow worker.
- **Mixer idle mode (ctr_sdl.cpp, gfx.txt audioidle=1 default):** mixer priority below the worker (game prio + 1), so
  it no longer cuts into worker frames; 128 ms is queued. Raised to its old priority when <= 2 of 4 buffers are queued
  (ctr_audio_worker_check at every kick and frame start) or when the game thread finds the sound lock taken
  (TryLock in SDL_LockAudioDevice, so no priority inversion); lowers itself when 3+ are queued. Log: `[rt] audio mixer
  raised above the worker N times`.
- **Textures (ctr_gfx.cpp tex_lookup):** the per-frame pixel signature check now runs every frame only for textures
  younger than 60 frames or seen to change (dynamic); others every 8th frame.
- **Profile:** "items/pellets/plants" split into items | gates/bridges | pellets | plants.
- If sound crackles: audioidle=0 in gfx.txt restores the old mixer priority.

### M52: mixer idle mode off again (default), texture change kept
- **M51 log:** texture checks: `tex` on the game thread went from ~2.5-3 ms to ~1 ms per frame (kept). Mixer idle mode
  did not pay: it was raised above the worker 30-50 times per 2 s (about once a frame), so it still ran over the
  worker, and the game thread's `poll` (pc_audio_tick, which takes the sound lock) went from ~2 to 4-10 ms (spikes
  16) waiting on a mixer that was preempted while holding the lock. The "audio mixer" figure (15-25 ms) is wall time
  stretched by those preemptions, not more work. Net: heavy views no better than M50.
- **Change:** audioidle now defaults to 0 (old mixer priority). The code stays; gfx.txt audioidle=1 turns it on.
- Next real targets (heavy view, both threads ~40-45 ms): worker per-draw cost (state rebuild ~8-9 ms incl. TEV
  mapping ~4 ms, uniforms ~3, citro3d draw ~4.5 for ~600 draws), game thread world draw (pikmin ~7 of which
  animation ~3, enemies 4-6, plants ~4.5, items 3-6) and ai ~4.5.

### M53: game keeps its real speed down to 20 fps
- System::updateSysClock capped a frame's game time at 1/30 s (original GameCube code), so every frame slower than
  33 ms played in slow motion: at 22 fps the whole game ran at ~73% speed. Testers' "general slowdown" was this.
- **Change (3DS only):** cap is now 1/20 s (gfx.txt maxdt_ms, 33..50, default 50). Below 20 fps it still slows down.
- Risk to watch: anything that misbehaves with a 1.5x larger step (fast objects passing through walls, AI timing).
  If seen: maxdt_ms=33 restores the old behaviour.
- The frame rate itself is unchanged by this; the per-draw work on both threads is still the next target.

### M54: renderer CPU cut, measured on a host benchmark
- **New tool:** /home/claude/work/bench (bench.cpp + bench_stub.cpp, build.sh): a Pikmin-like frame (200 objects x 3
  meshes = 600 display-list draws, 3 materials alternating, matrices per draw) through the render-thread path, citro3d
  stubbed. `./bench 200 200` prints front end / worker ms per frame; `valgrind --tool=callgrind ./bench 40 200` gives
  the hot spots. Equivalence: /home/claude/work/eqtest (build.sh vs build_m53.sh = M53 tree in /tmp/m53): logs of
  direct / rt / rtlag must stay identical to the M53 baseline (they are).
- **Found and fixed (instructions per frame 216 M -> 160 M on the bench; front end 0.416 -> 0.288 ms, worker
  0.348 -> 0.253 ms on x86):**
  - gpu_ctx_hash (vertex layout hash, every display-list call, ~2 k instructions): cached on gVtxSerial, bumped only
    when a vertex setter really changes something.
  - TEV memo key: hashed and compared all 16 stages (~800 instructions per material change); now head + stages in
    use only (TevKeyHead / TevKey, length stored in the memo entry).
  - display-list signature (sampling the list bytes): skipped for a list already checked this frame (same model's
    lists are called once per object); gpu_invalidate_range still drops a list the game rewrites.
  - fe_skip: inline word compare / copy instead of libc memcmp / memcpy for 2-6 words, ~20 calls per draw.
- Remaining big items (bench): fe_skip ~18% (inherent compares), gpu_draw_chunk ~14%, build_ctx ~12% (runs per
  rebuild; much of it is software-rasterizer set-up the GPU path does not need), rtw/rt_exec recording ~16%.
  On the device also: citro3d per draw (uniforms ~5 us, C3D_DrawElements ~7.5 us), mixer 6-11 ms on the worker core
  in busy scenes, game-side world draw ~22-27 ms.

### M55: far decoration not drawn (user-approved trade)
- **M54 log:** busy views still 17-21 fps (game thread 47-57 ms, worker 38-48 ms). The user chose, of four offered
  trades, "fewer far plants/grass" and "half-rate far animation".
- **Done:** ctr_detail.h / ctr_far_cull_dist2 (ctr_main.cpp). Draw-only distance culls from the camera:
  RockGen (pebble groups), GrassGen (grass tufts), Weed (world matrix still updated) at farcull_small=800 units,
  Plant::refresh at farcull_plant=1000 (returns before drawing, AI untouched, like the netplay presentation pass).
  gfx.txt farcull=0 turns it all off. Log: "[3DS] far decoration culling (...)".
- **Not done:** half-rate far animation. Pikmin, enemies and plants share one Shape per type and compute joint
  matrices into it right before drawing (updateAnim then drawshape), so a skipped update would draw another object's
  pose. Doing it needs per-object matrix storage (bigger change).

### M56: front end no longer waits for the GPU each frame
- **M55 log:** 26-29 fps with Pikmin out, 34-38 ms game thread, of it 3-5 ms in copydisp waiting for the worker to
  begin the next frame (= the GPU finishing the frame before), only to free a stream half.
- **Done:** stream arena split into 3 slots (1024 + 512 + 512 KB, same memory as before: the second 1 MB half is cut
  in two). ctr_gpu_rt_fe_open picks the slot not used by frames n-1/n-2, so the wait is gone in normal frames.
  A frame that outgrows its slot moves to another (fe_pick_slot) and waits for the GPU only then. Static-arena reset
  still applied at R+2 (it waits then). rt_submit_frame no longer calls rt_wait_begun; the waiter is passed with
  ctr_gpu_rt_set_waiter. GpuRtFrame gained used[3] (the worker flushes every slot the frame touched).
  gfx.txt rtdeep=0 = the old two halves. The [gpu] line now shows "slot moves N, GPU waits N".
- Far-cull defaults tightened: farcull_small 650, farcull_plant 850 (user-approved trade; gfx.txt can raise them).

### M57: GPU-idle kicks, smoothed game time
- **M56 log:** the 3 stream slots work (front end waits for the GPU 0.0 ms, slot moves 0). Light views 30 fps, busy
  views (squad out, enemies) 18-25 fps: both threads ~40 ms. Worker: display lists 26-29, mixer 8 (same core), and
  5-7 ms waiting at frame start for the GPU to finish the previous frame's last part (C3D "drawing" 5-7 ms = the GPU
  tail after FrameEnd). Front end waits 5-7 ms for the worker.
- **Done:** ctr_gpu.cpp kicks also when the GPU queue is empty (lastEntry >= numEntries) and >= rtkickidle (32) draws
  wait; kick cap 16 with it on (8 off). [gpu] line shows "idle kicks N". gfx.txt rtkickidle=0 = M56 behaviour.
- **Done:** system.cpp updateSysClock (3DS): mDeltaTime smoothed (EMA 0.35 + debt payback 0.25, debt clamped +-0.1 s,
  still capped by maxdt_ms), so 33/50 ms alternation moves the world evenly. gfx.txt dtsmooth=0 = off.
- Tried and dropped: hoisting voice fields into locals in mix_voices_3ds (bit-exact, but more instructions on host and
  ARM codegen; no proof of a win).

### M58: loading-screen flashes fixed, sound freezes
- **M57 log / user:** loading screen flashes black (since M56); busy gameplay 18-27 fps; poll phase 14-18 ms in some
  seconds (= the "random freezes"). Idle kicks fire (100-180 per report) but the worker still waits 3-8 ms for the GPU.
- **Bug (M56/M57):** a frame that spilled into a second stream slot could cover all memory; the next frame then found
  no free slot and fell back to slot 0 while the GPU still read it. **Fix:** a frame may never cover all memory
  (occupancy bits 7). Slot 3 = whole second half (slots 1+2); after a big frame (>384 KB or a spill) the next 60
  frames use whole 1 MB slots with the old timing ("big-frame spells" on the [gpu] line). Checked with a simulation.
- **Sound:** pc_audio.cpp decoded-wave cache was dropped whole when it hit 1.5 MB, so the following notes re-read their
  waves from the disc image on the game thread (DVDOpen + read per note). Now least-recently-played entries are
  dropped (to 3/4 of the cap), cap 2.5 MB; the low-memory guard drops the older half first.

### M91: discoverable map, fewer material misses (testers' top requests before the release)
- ctr_radar.cpp (game HUD on the bottom screen, the default): the map starts hidden and opens around the captain
  (fully within 340 units, fading out to 560). 64x128 cells over the map picture, one byte each; drawn as a 64x128 RGBA
  texture in the screen's background colour (alpha 255 - seen) over the map quad, remade at most 4x a second and only
  when something opened. Saved to sdmc:/pikmin/mapfog_<save slot>_<area>.bin ("PMF1", day, 8 KB) when play stops
  (pause, day end: the !inDay branch); loaded when area / slot / day changes. WorldClock day 1 = new game: hidden. A file
  from a later day than the one being played (an older game) is ignored. Challenge mode and gfx.txt mapfog=0: no fog.
- Day-start lag (testers: "the start of every day is rough"; M84 log: render thread 46 ms a frame for the first
  seconds, material lookups 8 ms of it, exact memo hit only 33%, ~30 patterns rebuilt a frame): ctr_gfx_gpu.inc exact
  memo 128 -> 512 entries, pattern memo 256 -> 512 and two places per pattern (was one: patterns kept being made
  again, ~13 a frame even in normal play). ~800 KB more heap. tevg t harness: 400k random materials, 0 differences.
  The GPU side of the landing cut-scene (36-43 ms in the first seconds) is not changed.

### M90: gyro tilt (swarm / aim) rewritten
- M89 tester: worse. Log: the smoothed "up" kept flipping sign (it was flipped whenever accel [1] crossed zero, i.e.
  every time the console passed upright, which is how this tester holds it), so the neutral was garbage and the squad
  pushed forward all the time.
- Now (ctr_gyro.cpp): accel = down, unit, ~70 ms smoothing, shakes (>35% off 1 g) skipped, never flipped.
  forward = neutral pitch - pitch, pitch = atan2(-d[2], -d[1]) (0 flat, 90 upright); right = roll change,
  roll = asin(d[0]). The [0] direction is learnt from the gyro: tip rate wr = w[1]*d[2] - w[2]*d[1] (turn about the
  level front-to-back axis, + = right side down) against the change of d[0]; -1 until shown otherwise.
  Neutral = average over 0.15-0.35 s after the mode / play starts, then follows the grip slowly inside the dead zone.
  Dead zone ~3.5 deg, full at ~17 deg, gentle curve. Log: "[gyro] tilt neutral ..." and "[gyro] tilt right .. side ..".
  gfx.txt gyrotiltx / gyrotilty = -1 still flip a direction.

### M89: gyro tilt (swarm / aim) the right way round, and smoother
- Tester (M88): swarm went the opposite way. Log: held normally, accel "up" [2] was +0.6, so [2] runs towards the
  hinge (not the player) and the old signs were reversed. ctr_gyro.cpp: tx = +(up[0]-level[0]), ty = -(up[2]-level[2])
  (gfx.txt gyrotiltx / gyrotilty = -1 still flip one direction). Aim mode uses the same tilt, so it is fixed too.
- Polish: neutral is taken again whenever play resumes (pause, menus, cut-scenes: no tilt there); inside the dead zone
  the neutral slowly follows the grip; full tilt at ~17 degrees (was 20) with a gentle curve for small tilts; output
  eased 50% a frame but zero at once on neutral. ctr_window.cpp: a real substick value wins over the tilt.

### M88: new HOME Menu banner and a different boot picture (user's choice)
- tools/cia/banner.png (256x128, the picture on the top screen when the game is selected in the HOME Menu): the user's
  "PIKMIN" logo picture (tools/cia/art/banner_source.jpg, 1920x1080), cropped to 2:1 around the logo and the line of
  Pikmin. Only shows in the CIA build (bannertool makebanner); banner.wav unchanged.
- Boot picture swapped for the user's three-Pikmin picture (tools/cia/art/splash_top_source.jpg, cropped to 5:3,
  400x240); the M87 picture is gone. tools/cia/gen_brand.py would overwrite both banner.png and the splash: don't rerun it.

### M87: new top-screen boot picture (user's choice)
- ctr_splash_art.cpp now holds only kSplashTop565: the user's picture (tools/cia/art/splash_top_source.png, 860x538),
  the small web watermark at its top right blended away, cropped to 5:3 and scaled to 400x240 RGB565. Shown at boot
  and faded out over the title screen as before (ctr_splash.cpp, gameflow.cpp ctrDrawSplash).
- kSplashBot565 removed (the bottom screen is black at boot since M86). Do not run tools/cia/gen_brand.py with its second (export) argument: it would write the old art back.

### M86: bottom screen: GYRO button moved, no port artwork outside a day (user's choice)
- User happy with M85 colours. GYRO button (game HUD on the bottom screen) overlapped the sun icon at top left: now at
  kCogX2/kCogY2 = 294,74 (right side, under the day counter); gyro_tap hit box follows it.
- Outside a day (boot, title, menus, loading) the bottom screen is just cleared black: draw_idle (background art,
  publisher tag, gyro) removed, the big background texture is freed / never made; no gyro tap there. In a day only the
  small atlas is created (gyro button). ctr_splash.cpp: the boot bottom card is now black (top title card unchanged).

### M85: pellets only come in colours of Onions you have (user's choice)
- M84 result (user, Impact Site, red Onion only): posies all red (good), but a big blue pellet still gave Red Pikmin
  (M84 only sends a pellet to its own Onion when you have it). User: the colour must always be the Pikmin you get.
- pelletMgr.cpp ctrOwnedPelletColour(c) (__3DS__): if you have no Onion of colour c (playerState->hasContainer) but
  have some Onion, returns a random colour you have; unchanged in VS / missions / gfx.txt pelletowned=0.
- PelletMgr::newPellet (no view): number pellets (decomposeNumberPellet) get the remapped id (same size), so level-placed
  pellets, enemy drops and posy drops are really that colour (display, Onion, seed bonus). Log "[pellet] colour a -> b".
- taipalm.cpp: level-coloured posies remap the same way at start.

### M84: pellet colour = the Pikmin you get (user's choice)
- M83 result (user): a blue pellet carried by Red Pikmin gave a Red Pikmin. Original rule (aiTransport.cpp decideGoal):
  the Onion is the colour most of the carriers are; a matching pellet only gives more seeds (1 pellet: 2 vs 1).
  User wants the pellet colour to say which Pikmin you get.
- aiTransport.cpp decideGoal (__3DS__, not VS): a number pellet (colour from decomposeNumberPellet of its id) goes to
  the Onion of its own colour when playerState->hasContainer(colour) and that Onion exists; otherwise the carriers'
  colour as before. gfx.txt pelletonion=0 = original.
- taipalm.cpp TaiPalmStrategy::start: posies the level doesn't fix pick only from colours of Onions you have
  (gfx.txt posyowned=0 = any colour). Level-fixed posies and enemy pellets keep the level's colour, so a pellet whose
  Onion you haven't found yet still goes to the carriers' Onion.

### M83: Pellet Posies keep one colour (user's choice)
- M82 result (user): frogs fixed; pellets now coloured but the posies "change colour" (rainbow). That is the original
  game: TaiPalmStrategy::start picks the personality colour when INT_Parameter0 == 1 (set per posy in the level's
  generator file), otherwise a random one, and TaiPalmChangingColorAction cycles blue -> red -> yellow every
  CHANGING_COLOR_PERIOD seconds (Pikipedia agrees). User wants every posy one colour.
- taipalm.cpp (__3DS__): the cycling action returns at once (gfx.txt posyfixed=0 = original cycling). Posies the
  level fixes keep that colour; the others keep the random colour they start the day with.
- Log "[posy] colour N (0 blue 1 red 2 yellow), fixed by the level / the level lets it change colour" (first 40).

### M82: TEV mapper: GX registers via the combiner buffer, bias, grey constants, exact x0.5; shorter view distance
- M81 log: the game computes the pellet / posy colours right (C0 251,17,0 red, 255,220,52 yellow, animated, in
  alpha-blended materials 0x401); the renderer's mapping was the suspect. Watchdog screenshots: black Yellow
  Wollywogs (Distant Spring), black pellet / white petals.
- New host harness work/tevg/r.cpp: the 67 materials the logs list as "unsupported" (realmats.h, from every uploaded
  log), random register values and inputs, GX TEV vs the mapped PICA program evaluated in floats (r.cpp gx_eval
  handles register outputs; pica_eval models the combiner buffer with Citra's one-stage delay). Before: 37 of 67 wrong
  (avg colour error > 0.02). After: 6 (604205c0 7 stages + 4 textures; 6f7e1ffb 4 textures; four 4-stage "0x300"
  materials needing > 6 PICA stages). work/tevg/v.cpp random materials (REGS=1 adds register outputs): mismatches
  only in rare bias+x0.5+subtract combinations. t.cpp pattern memo vs mapper: 0 of 400k.
- Black frogs: c5a12cf0 / b5d7acf0 / 99449830 (Distant Spring): stage 1 writes C2 = prev + RAS*T1, stage 2 outputs C2
  (lerp(RASC, C2, ONE) + RASC1). The register write was left out and C2 read as 0: black. Now exact.
- ctr_gpu_tev.cpp (gfx.txt tevregs=0 = all of this off):
  * GX register outputs through the PICA combiner buffer (GpuTev.bufMask, applied with C3D_TexEnvBufUpdate in
    apply_tev; a stage reads the buffer as written two stages back, so a reader right after the writing stage reads
    PREV instead (post-pass)). Mode A: register read only by the next stage, which writes PREV: the value is made as
    PREV, the old PREV kept in the buffer. Mode B: nothing reads PREV until it is written again: the value goes to the
    buffer for all later reads (level-ground lightmaps: prev + prev*C2 now reads the real value, not the stale
    register). Mode C: chains (register read only by the next register-writing stage).
  * A stage reading CPREV keeps it in the buffer (prevToBuf) when free, so its own splits (two constants, lerp with
    prev, bias) are exact.
  * Bias +-0.5: an extra ADD_SIGNED stage (scale moves onto it); b*c + d - 0.5 folded as MODULATE + ADD_SIGNED.
  * x0.5 of a sum folded as INTERPOLATE(x, d, 128) (exact; was halving a sum clamped at 1).
  * Grey constants (ONE, HALF, grey registers) that clash with the stage's colour constant read the alpha byte.
  * A constant argument needs the colour or the alpha byte by its operand (a colour "zero" took the alpha byte too).
- ctr_gfx_gpu.inc pattern memo: 128 is a fixed value class (the mapper's own HALF / 0.5 constants), tags avoid it.
  Unsupported-material log cap 48 (was 24), register log 64 (was 32). GpuTev.padBuf explicit (memcmp'd).
- FPS (approved "shorter view distance", "fewer far plants/grass"): mapview 70 (was 80), farcut 65 (was 75),
  farcull_small 550 (was 650), farcull_plant 750 (was 850). All gfx.txt keys as before.
- M81 per-draw diag after the colour log is off (gfx.txt diagdraws=N to get it). eqtest: direct/rt/rtlag agree with
  each other; with tevregs=0 tevhalf=0 every draw equals the M60 baselines except the state hash (GpuTev grew).

### M81: diagnostics for the grey pellets / black "frogs" (no behaviour change)
- M80 log + watchdog screenshot (decode: SHOT/BSHOT blocks, raw RGB565 little-endian 400x240 / 320x240): a pellet
  posy (palm) in Forest of Hope with white-grey petals and a black "1" pellet with grey number. GYRO button visible.
- Pellet / posy colour comes from ShapeDynMaterials::animate(&colourIndex): either the material colour (mColourInfo ->
  GXSetChanMatColor(COLOR0A0)) or a TEV colour register animation (mTevColRegs -> GXSetTevColorS10). Code read end to
  end (game -> rtw/fe_skip -> worker -> gpu_fill_chan -> uniforms -> gx_vs) without finding the fault.
- shapeBase.cpp ctrDiagDynMats (called from Pellet colour draw, BTeki animType 1 = posies, and every enemy type once):
  logs each animated material's colour / C0-C2 and frame counts once per (who, colour), then ctr_gfx_diag(10).
- ctr_gfx.cpp ctr_gfx_diag / ctr_rt.inc RC_DIAG: sets gCtrDiagNext in order with the draws (render thread), so the
  next 10 state builds print "[diag] draw" incl. a new chan0 / C0-C2 / colour-1 line and all PICA stages.
- per-C0 material log (M80) capped at 6 values per material (the title particles used all 64 entries).
- FPS: Forest day with enemies is GPU-bound (GPU processing 28-32 ms, worker waits 10-13 ms for it). Not changed.

### M80: GYRO button always visible, TEV x0.5, alpha constant clash, pellet colour log
- User (M79): GYRO button invisible (draw_gyro_ui2 drew it only while on) -> always drawn, dimmed when off.
  Pellets all grey (should be the Pikmin colours), "frog" enemies black. Long-standing (M68-M71 notes: grey pellets).
  Host mapper on the logged pellet material 11652efb (C0*RASC x0.5, + RASC1) gives MODULATE(primary, const C0):
  red, so the mapping itself is not grey. Not solved yet.
- ctr_gpu_tev.cpp: GX x0.5 (scale 3) = an extra PICA stage MODULATE(prev, const 128) (was x1 + note "scale0.5");
  differs from GX only when the stage's sum is over 1 before halving (GX halves first). An alpha whose constant
  clashes with the colour part's (N_CONST, e.g. RASC1-lerp stage of 05a7ab67/92adb407: alpha read A0) gets a stage of
  its own after the colour. gfx.txt tevhalf=0 = old for both. Host check work/tevg/v.cpp: random materials, GX vs
  PICA float evaluation, 0 mismatches over ~75k evaluations of clean mappings (with GX clamp-before-halve).
  eqtest identical to baselines.
- ctr_gfx_gpu.inc: log "[gpu] material X C0 r,g,b,a -> PICA constants ..." once per new (material, C0) pair, 64 max:
  shows whether each pellet colour reaches the renderer.

### M79: gyro modes and a fixed map (tester Nukularkoffee's ideas)
- GYRO button cycles: off -> CAMERA (the old peek) -> 360 CAMERA -> SWARM -> AIM -> off. The name shows on the bottom
  screen for ~1.6 s (ctr_hud_draw_text in drawGameInfo.cpp, console font). gyro.txt "enabled N" is the mode (old 1 =
  camera) and "map N" the fixed map. Drift is measured when leaving off; "level" is taken 0.5 s after each tap.
- 360 CAMERA: the turn is added up into an angle (slow leak 0.04/s, max 0.8 rad); past ~5 deg the camera turns, full
  C-stick speed at ~25 deg, until the console is turned back. Sign as the peek (left = view left).
- SWARM: accelerometer tilt from level (dead ~4 deg, full ~20 deg) -> pad[0].substickX/Y*74 (GC C-stick swarm,
  ctr_window.cpp). AIM: same tilt places the cursor at tilt*mCursorMaxRadius around the captain (navi.cpp mouse path,
  __3DS__); level -> the normal cursor. Tilt signs are derived, not measured: gfx.txt gyrotiltx=-1 / gyrotilty=-1
  reverse them; "[gyro] tilt right .. forward .." log lines show the first strong tilts.
- Map: a finger held ~0.6 s on the bottom screen (not on GYRO / END DAY) fixes the map (g = pi, the game's map up) or
  lets it turn again; "FIXED MAP" label while fixed. Zoom now changes on letting go of a short tap.

### M78: release build for testers
- M77 installed (log "build M77"); the user is happy and is sending it to testers.
- The END DAY button is off by default now (ctr_radar.cpp, gfx.txt dayskip=1 shows it again, for the user's own tests).
  The open-every-area setting was never in the build: it is the user's own sdmc:/pikmin/pikmin_settings.conf.

### M77: material patterns, sound loader stopped before closing
- M76 log: day 2 -> day 3 works (map screen, day 3 in Forest). User: closing the game now crashes the console; Forest
  still 19-27 fps in fights. Render thread in those fights: display lists 16-21 ms + immediate draws 13-25 ms, with
  200-300 material programs worked out per frame (~5-6 ms): particles / HUD draw one material with a new colour each.
- ctr_gfx_gpu.inc tevg_map (before the mapper on an exact-memo miss): pattern memo keyed on the trimmed key with each
  value replaced by its class (0, 255, or "equal to value n"; any value outside 0..255 -> exact path). A pattern is made
  by running gpu_map_tev on the real values and on two sets of stand-in values; kept only if the programs agree except
  the stage colours and every colour byte is either fixed or one value class. The mapper only tests values for 0, 255
  (>=255) and equality, so filling the bytes gives the exact program. Host test /home/claude/work/tevg (t.cpp, b.sh):
  400k random materials, 0 differences vs gpu_map_tev, 89% pattern hits; eqtest identical. gfx.txt tevpattern=0 = off.
  Log: "material programs reused N, new N (of them from patterns N, patterns made N, not patternable N)".
- ctr_sdl.cpp: the M73 sound loader thread is created joinable and stopped (ctr_bg_quit, threadJoin up to 1.5 s) in
  aud_close, which ctr_quit_now runs before _exit. It used to be left running mid-SD-read at exit (suspected cause of
  the console crash on closing; not confirmed).
- Seen, not fixed: game objects at day start grow day to day in the same area (Forest day 2 106k blocks / 43.7 MB,
  day 3 138k / 49.8 MB, heap spilling 3.7 MB into linear). Watch over more days; may be a leak.

### M76: the "day 3 crash" (end of day 2 quit to the title screen)
- M75 log: END DAY on day 2 -> sunset, results, diary -> "INITIALISE PHASE THREE / FOUR" -> title screen (m_select.blo,
  opening) instead of the map. Not a crash: the day-end sequence went into its ending phases.
- Cause (newPikiGame.cpp DayOverModeState): the end of day 2 shows an Olimar text (tu_tx37, from the sunset cutscene).
  An A press skipped the march/takeoff (Open Nectar's pc_day_end_skip) while the text was still open, so the text was
  still up during the results. Closing it ran handleTutorialWindow's "skip the cutscene that goes with this text",
  which ended the looping results background (demo36 + onion demos). With no movie left, phase two moved to phase three
  and four, which on a normal day returns ONEPLAYER_GameExit (title).
- Fixes (PIKI_PC_PORT): closing a text no longer skips movies while resultWindow / memcardWindow is open; the day-end
  skip is refused while a text window is open (A goes to the text, like pcSkipCutsceneOnStart); STATE_PhaseTwo never
  advances while resultWindow / memcardWindow is open (endings have neither).

### M75: END DAY test button on the bottom screen
- User asked for a real button to skip days (tester: crash at the start of day 3, no log yet). The stage unlock stays
  the settings-file route (pikmin_settings.conf `unlockZones = 1`).
- ctr_radar.cpp: "END DAY" in the game's console font under the gyro button (kSkipX 6, kSkipY 46; drawn by
  ctr_hud_draw_skip in drawGameInfo.cpp inside the bottom pass, 320x240 ortho). Tap once -> "TAP AGAIN" (2 s), tap again
  -> gCtrSkipDayRequest. Taps there no longer change the map zoom. gfx.txt dayskip=0 hides it. On by default: take it
  out (or default it to 0) before a public release if the user wants.
- gameCoreSection.cpp ctrApplyDaySkip (start of GameCoreSection::update): sets gameflow.mIsDayEndTriggered like Open
  Nectar's F7, so sunset, results and save run normally. Without the Main Engine (Impact Site day 1) it grants it and
  tops the red Onion up to 20, as F7 does. Log: "[3DS] END DAY button: ending day N".

### M74: textures into VRAM, bottom screen at half rate
- M73 log (Impact Site, then Forest of Hope): Forest 24-29 fps with enemies. Game thread 35-41 ms, of it 3-12 waiting
  for the render thread (copydisp); render thread 18-27 ms drawing + 4-12 ms waiting for the GPU (so the GPU is a limit
  too); bottom screen 1.9-2.1 ms of the game thread per update since the HUD moved there (M72). Linear memory free only
  ~1.6 MB in Forest, heap full and spilling into linear. All textures lived in linear (FCRAM); ~4.5 MB of VRAM was unused.
- Tester report (on the public "ver2" release = CIA 2.0.0 = **M64**, not current): Forest "almost really good", a few
  "out of vram" moments (= textures that did not fit, drawn white), crash right at the start of day 3 (no log yet),
  asked for frameskip (game speed is already kept down to 20 fps since M53) and a stage skip (Open Nectar already has
  it: sdmc:/pikmin/pikmin_settings.conf with `unlockZones = 1`; it is written into the save and turns achievements off).
- ctr_gpu.cpp: textures move into VRAM (prom_push on create, prom_forget on free, prom_run in begin_frame right after
  C3D_FrameBegin: one texture a frame, C3D_SyncTextureCopy (queued GX copy) into vramAlloc'd memory, tex_swap_storage,
  the linear copy is deferred-freed; counts 2 against the frame's kick cap because of the 32-entry GX queue). Textures
  >= 8 KB, keeps 192 KB of VRAM free, waits until the bottom target exists. Log: "[gpu] textures in VRAM: N (KB) ...".
  gfx.txt vramtex=0 = off.
- ctr_radar.cpp: in a day with the HUD on the bottom screen it is drawn every 2nd frame (gfx.txt botevery=1..4, 1 = old).
  citro3d swaps the bottom buffers only on frames that drew it, so the last picture stays up.

### M73: sound loading off the game thread, material keys trimmed
- M72 log: Forest of Hope now 29.9 fps in calm stretches; dips to 19-26 with enemies / effects on screen: game thread
  ~38-40 ms (ai up to 10, world draw 14-21, music sequencer 2-12), render thread display lists 10-23 ms + 8-15 ms
  waiting for the GPU (GPU 18-33 ms); "material programs worked out" 80-390 per frame (state 4-12 ms a frame).
  The view-distance cut seldom fires: the game's fog range follows the camera (0..2500 up to 464..6908).
- pc_audio.cpp: waves are read and decoded on a loader thread (ctr_thread_start in ctr_sdl.cpp: core 1 if the app has
  a share of it, else core 0 below the game thread). A note whose wave is not cached starts "pending" (active, no
  samples: both mixers skip it, it counts as playing) and gets its samples in the next tick (drain_decodes, game
  thread); a failed load ends it. Was ~14 ms of SD card reading on the game thread per new wave. gfx.txt
  `asyncwave=0` = old. The cache insert is decoded_wave_cache_add (shared by both paths).
- ctr_gfx_gpu.inc: TEV program memo keys hold only what the stages read (registers C0-C2/PREV by the args used,
  konst colours only with KONST args, channel-1 colour only with ras 1); the memo is 2-way (pairs). eqtest: identical
  to the M60 baselines. gfx.txt `tevkey=0` = old keys.
- ctr_gfx_gpu.inc: the view-distance floor of 2000 (M72) stays.

### M72: the HUD moves to the bottom screen, built only from the game's own pieces
- User: take everything off the top screen (day, Pikmin counts, ...) and put it on the bottom screen, only the game's
  own assets, nothing new.
- drawGameInfo.cpp / DrawGameInfo.h: on 3DS with gfx.txt `hudbottom=1` (default) DrawGameInfo::draw on the top
  screen draws only the damage flash and leaves `gCtrBottomHud = this`. New DrawGameInfo::drawBottom draws the three
  HUD screens (play09 sun meter, play10 captain/health, play_day day + counters) in their GameCube 640x480 layout.
- ctr_radar.cpp: in a day (hudbottom=1) the bottom screen is: the area's map from the game's radar, full screen,
  camera-forward up, with the radar's own icons (Pikmin by colour, sprouts, Olimar in the middle turned by facing,
  Onions / ship clamped to the edges, ship parts); then the HUD via ctr_gfx_bottom_pass(1) + ctr_hud_draw_bottom
  (the renderer's bottom pass maps 640x480 onto 320x240; first real use of it); then the GYRO button (now top left)
  and its messages. No port art otherwise; the big background texture is freed in a day. Tap = zoom as before.
  The HUD pointer is consumed (and cleared) every hook: the HUD lives in a heap reset at day end.
- ogRader BottomArt: 10 icons (adds blue/red/yellow Pikmin, seed, Olimar templates).
- ctr_gfx_gpu.inc: the view-distance cut is never closer than 2000 (2D screens are a plane ~900 in front of a
  perspective camera; a small fog range must not cut the HUD or menus).
- The standby (non-day) bottom screen is unchanged (port art + credit).
- Not seen on hardware yet: check the layout, and that nothing of the HUD is left on the top screen.

### M71: the real white-bulborb bug, faster mixer, view-distance cut in Forest
- **M70 log / user:** still white bulborbs, grey pellets, no fps change. The watchdog file has a screenshot (raw RGB565
  400x240 + 320x240 bottom, base64): the bulborb is a flat solid-white shape.
- Cause (reproduced on the host with the TEV mapper): the bulborb material ac52f31b's stage 1 is `CPREV + ONE*RASC1`
  (pellets 11652efb the same). decompose() turned it into one PICA stage MULT_ADD(ONE, RASC1, prev); ONE and RASC1
  (channel 1 colour, black) are both stage constants, a PICA stage has one, so RASC1 read ONE: prev + 1 = white.
  ctr_gpu_tev.cpp: ONE*x is x (b and c swapped so c is ONE -> L_B -> ADD(x, d)); a black constant is marked zero (it
  contributes nothing). Now that stage maps to REPLACE(prev) (with a shine colour: ADD(prev, const)), note 0.
  gfx.txt `tevone=0` = old. eqtest: with tevone=0 identical to the M60 baselines; with it on, direct/rt/rtlag agree.
- pc_audio.cpp mix_voices_3ds: fast runs between envelope steps (gains worked out once per run, tight sample loop);
  releases / stats / silent voices keep the per-sample path. Host test vs M70's loop (mixtest/t4.cpp): same state,
  outputs equal except 142 of 1M samples off by 1. gfx.txt `mixfast=0` = old.
- View-distance cut (M69/M70) never fired in Forest (no GX fog there). shapeBase.cpp drawculled publishes the game's fog
  range (gCtrGameFogStart/End + serial); the worker uses it when the map was drawn since its last frame
  (gGameFogFresh, ctr_rt.inc rt_execute). `farcut` default 75 (was 85).

### M70: white bulborbs / grey pellets (GXSetNumChans), view-distance cut in Forest
- **M69 log / user:** still white bulborbs, grey pellets; Forest 18-26 fps, micro stutters. The bulborb material
  (ac52f31b) is `TEXC*RASC`, then `CPREV + RASC1` (channel 1 = specular). Its material sets GXSetNumChans(1) when it has
  no specular, and GX then hands TEV zero for channel 1 (Dolphin VertexShaderGen: numColorChans <= 1 -> color_1 = 0).
  GXSetNumChans was a stub here (gx_stubs.cpp), so channel 1 was whatever an earlier draw left (often an unlit white
  register colour): + white = glowing white bulborb; pellets (`C0*RASC`, then `+ RASC1`) the same, grey-white.
- gx_stubs.cpp / pc_gfx.h / ctr_gfx.cpp / ctr_rt.inc: pc_gfx_set_num_chans -> RC_NUMCHANS (new op, deduplicated like
  RC_NUMTEV, group A on the worker) -> gNumChans; build_ctx makes channel 1 zero (col1Kind / a1Kind 2) when it is
  below 2. -1 until the game sets it (old behaviour). gfx.txt `numchans=0` = old (ignored).
- ctr_gfx_gpu.inc: the M69 view-distance cut used S.fogOn, which is off in Forest (fog not allowed to draw), so it cut
  nothing there ("0 of them past the view distance"); it now uses the game's current fog range (gFogReq) on any
  perspective draw. Title screen already cut with it in M69.
- M69 log notes: Forest frame ~40-47 ms; the game thread's own work is ~35-40 ms (world draw ~20: enemies 5-7,
  items 3-5, water/effects 3, map 3; ai 4; music sequencer 2-24 ms with spikes when waves are decoded), the worker
  25-37 ms (of it the mixer 8-10 ms) + 10-14 ms waiting for the GPU. Heap is full again in Forest (82 MB, wave cache
  ~8 MB): the wave cache trims and decodes again -> sequencer spikes = the micro stutters. Next: memory for the
  wave cache, half-rate far enemy animation (approved), the game thread's world draw.
- The `[gpu] material X registers` log (M69) stops after 32 materials; the title and Practice fill it before Forest.

### M69: specular-material colours, 1 light again, view-distance cut per piece
- **M68 log / user:** sound fixed, but slower (Forest of Hope 20-22 fps, the GPU the limit: the worker waits 15-17 ms a
  frame for it); bulborbs still white, pellets grey instead of red. Lists in this log are all "pure" (list register writes
  0), so M60/M61's register skipping never ran; lights=4 did not fix the colours either.
- ctr_gpu_tev.cpp (the TEV mapper): (1) GX feeds TEV inputs a, b and c only the low 8 bits of a C0-C2 / A0-A2 register
  (Dolphin: `tevin_a = ... & 255`, d unmasked); the mapper clamped, so e.g. 256 read as 255 instead of 0. Now wrapped
  (gfx.txt `tevwrap=0` = old). (2) The bulborb / pellet material's second stage, `RASC1 + lerp(A0, 1, CPREV)` with
  alpha `RASA1`, became two PICA stages whose first one's constant alpha held A0, and the alpha side was always put in
  the first: it read A0 ("two-consts"). A one-part alpha now goes with the colour part whose constant it can share,
  earlier parts passing the previous alpha on (`tevalpha=0` = old). Host check: that material maps with note 0 now.
- ctr_gfx_gpu.inc: log `[gpu] material X registers: C0 ... | colour 1 ...` once per material that reads C0-C2 / A0-A2
  (the values the bulborbs / pellets use). If they are still wrong, this line shows A0 and channel 1.
- ctr_gfx.cpp: channel 1 ambient colour marks the material dirty (its constant is material x ambient).
- ctr_rt.inc: setter -> register group map fixed for this port's list encoding (TEV order is BP 0x80-0x87 = group D,
  stage count 0xFE = C3, swap mode in the odd combiner registers = C1). No effect on this log (no list register writes).
- ctr_gpu.cpp: `lights` default 1 again (M65-M67). M68's 4 cost ~3 fps in Forest and was not the colour cause.
- ctr_gfx_gpu.inc: per-piece view-distance cut (approved "shorter view distance"): a piece whose box is wholly beyond
  85% of the fog range is not drawn (the 3DS draws no fog, kFogEnabled false, so this is only a distance). gfx.txt
  `farcut=N` (0 = off). Counted in the `[gpu] submitted` line ("past the view distance").
- eqtest: direct / rt / rtlag identical to the M60 baselines with chunkcull=0 (and with tevwrap=0 tevalpha=0).

### M68: two M65/M67 defaults taken back
- User on M67: smoother (Forest up to 27-29 fps at times), but crackly sound, random stutters, bulborbs white.
- Sound: on core 1 with the 30% share the mixer took 23-34 ms of each ~40 ms frame (it only gets 30% of that core), so it
  fell behind. Back on core 2 by default (audiocore1min=50). It costs the render thread little there: the worker mostly
  waits for the GPU anyway (M66: 23 ms work + 18 ms GPU wait).
- White bulborbs: the only change that alters how lit models are shaded is M65's lights=1 (strongest light only).
  Default back to 4 (all lights). Not proven to be the cause; if they are still white, look at M61's setter
  invalidation (konst / tev colour for the hit flash) and the M66 chunk test (chunkcull=0).
- Kept: M67 kicks every 32 draws (the GPU starts sooner; likely the source of the smoother frames), M66 chunk test.

### M67: mixer off the render core, GPU fed earlier
- M66 log (Forest): steady 23-24 fps. Off-screen test skips ~28% of chunks but only ~10% of triangles (the big ones are
  on screen). Frame ~42 ms: worker 23 ms + 18-19 ms waiting for the GPU; game thread ~31 ms of its own (world draw
  19 ms: enemies 6, water/effects 3, map 3, items 2.3) + ~11 waiting for the worker. Mixer 8-10 ms per frame on
  core 2, preempting the worker (it runs above it).
- ctr_sdl.cpp: mixer goes to core 1 when the app's core-1 share is >= gfx.txt audiocore1min (default 30; was a fixed 50,
  and the share granted is only 30 here). It needs ~22% of a core in Forest now. audiocore1min=50 or audiocore=2 = old.
  Risk: crackle if a scene needs more than 30% of core 1 for sound (128 ms of sound is queued).
- Kicks every 32 draws (gfx.txt rtkick, was 96) and up to 20 a frame (was 16): Forest has ~290 draws, so the GPU got
  work only 2-3 times a frame and did most of it after the worker had finished.
- Next if still short: game thread (~31 ms), e.g. half-rate animation for far enemies (approved earlier, not done),
  mipmaps for big textures (no mips at all now; Forest textures 14 MB, linear nearly full).

### M66: off-screen chunks are not sent to the GPU
- M65 log (Forest): 18-28 fps. "map parts: 8 per draw, 1 cut by view distance (fog 365..5970)": the Forest map is only
  8 joints, so the game's joint culling and the M65 view cut can't remove much; ~290 draws / ~40k tris / ~100k verts a
  frame, worker 25 ms + 17 ms waiting for the GPU.
- ctr_gfx_gpu.inc: GChunk now carries the bounding box of its positions (cb_emit, only when the chunk uses one matrix).
  gpu_draw_chunk transforms the 8 corners by the chunk's view matrix and projection; when all are beyond the same side
  of the clip volume (or all behind the camera) the chunk is skipped (no uniforms, no draw, no GPU work). gfx.txt
  chunkcull=0 = off. Log: "[gpu] submitted ... | off-screen skipped N of M tested (T tris)".
- eqtest: identical with chunkcull=0; with it on, only test quads that are really off screen (clip y > w) are skipped
  (checked by printing the corners). Harness gpu_stub.cpp got stubs for the M63/M64 audio counters.

### M65: Forest of Hope graphics-chip load (user-approved visual trades)
- M64 log: music fixed (sequencer ~3 ms, ~0 decodes, cache 6-8 MB). Forest still 16-25 fps: worker draws 30 ms then
  waits 22 ms for the GPU each frame -> the GPU needs ~50 ms a frame in Forest (Impact Site ~30). Vertex-heavy:
  ~106k verts / 46k tris a frame. User approved "shorter view distance" and "simpler lighting" (not: fewer far
  objects, no-visual-change only).
- shapeBase.cpp BaseShape::drawculled (map only, both the map pass and the boss shadow pass): joints whose nearest
  point (view depth) is past fogStart + 80% of (fogEnd - fogStart) are skipped. gfx.txt mapview=N (0 off, 100 = only
  past fog end). Log: "[3DS] map parts: N per draw, M cut by view distance (depth, fog a..b)" every 600 draws.
- ctr_gpu_uniforms.h: at most gCtrMaxLights (gfx.txt lights=1..4, default 1) lights per draw, strongest by colour sum.
  The vertex shader spends ~26 instructions per light. lights=4 = as before.
- Not measured on hardware. If Forest is still GPU bound, next: per-category vertex counts, vertex shader that skips
  unused texgen units (needs picasso), lower mapview.

### M64b: CIA step fixed
- makerom's minor version is 6 bits (0..63): APP_VER_MINOR 64 made the CIA step fail, and make_cia.sh then removed the
  old pikmin3ds.cia from the SD card (by design). Makefile now passes major 1 + N/64, minor N%64 (M64 = 2.0.0).

### M64: Forest of Hope music decoding the same waves over and over
- M63 log: Impact Site fine (40-55 fps in menus/area, 25 title). Forest 8-20 fps; the new "music sequencer" line shows
  6-86 ms a frame in Forest (1-4 ms elsewhere), and it is most of "poll" + "input". Lock waits are gone (one take per
  tick), so the time is in the tick itself: with play3 + boss2 + Forest sound effects the decoded-wave cache (2.5 MB)
  was too small, every evicted wave was ADPCM-decoded again at its next note, on the game thread. Longer frames mean
  more sequencer ticks per frame, which feeds itself.
- pc_audio.cpp: cache cap 8 MB (gfx.txt wavecachekb=N, 512..32768). Grows only while the regular heap keeps 3 MB free
  (new ctr_mem_heap_free_bytes in ctr_mem.cpp: heap without linear), so it never pushes the game into linear memory;
  drops the oldest quarter at a time when the heap gets short. Forest day start had ~9 MB heap free.
- Log: "[main] music sequencer ... | waves decoded N per frame (ms), wave cache N KB". In Forest decoded should go to
  ~0 after the first seconds and the sequencer back to a few ms.
- If the sequencer is still high with few decodes, next suspects: per-tick cost x catch-up ticks (sequencer runs
  ticks for the whole elapsed time; long frames = more ticks), and boss2 notes started while its layer is silent.

### M63: Forest of Hope game thread stuck on the sound lock
- M62 log: the memory fix worked (Forest day start heap 78.5 of 87 MB, no spill, static arena 5.8 of 8 MB, lists cached,
  radar textures ready). Forest still 5-15 fps: game thread "poll" 20-90 ms and "input" 7-50 ms a frame (Impact Site:
  1-4 ms). poll = pc_audio_tick (music sequencer) and every note / release / volume change in it took the mixer lock
  on its own; with Forest's two music tracks (play3 + boss2) that is hundreds of takes a frame, each waiting whenever the
  mixer was mid-block. Mixer on core 2 also 15-33 ms per frame.
- pc_audio.cpp: pc_audio_tick holds the lock once for the whole tick (recursive lock; 128 ms of sound is queued).
  gfx.txt audiolock=0 = old. New log line "[main] music sequencer (in poll) N ms per frame".
- mix_voices_3ds: voices whose static gain is exactly 0 (faded-out music track / layer, e.g. boss2 waiting in Forest)
  skip sample fetch, filter and accumulation; position and envelope still advance. Output identical while silent
  (only the one-pole filter state is stale when it fades back in). gfx.txt mixsilent=1 = old.
- Still open (Forest): GPU "processing" 30-40 ms a frame (vertex bound, ~100k verts/frame); worker waits for the GPU
  12-20 ms. Idea not done: vertex shader skips texgen units 1/2 and normal normalisation when unused (bool uniforms;
  set_bool masks are uint8_t, all 8 bits taken: widen first). Needs picasso to check, not available here.
- Late in the Forest log linear free fell to 1.6 MB (textures 14.2 MB): watch bigger areas.

### M62: Forest of Hope ran out of memory (4-8 fps, black bottom screen)
- M61 log + player video: Impact Site fine (40-55 fps in menus, 25 in the busy title), Forest of Hope 4-8 fps.
  Day start there: game heap full (89.9 MB of 93), 2.5 MB spilled into linear memory, linear free 1.4 MB ->
  "texture does not fit in memory", radar textures failed (black bottom screen), and the 4 MB static geometry arena
  full: ~150 display lists a frame streamed = recorded again every frame ("record" 770-990 ms per report, ~60 ms/frame).
- The PC port sized two game heaps far above use: teki 10 MB (GameCube 2.5 MB, ~250 KB used at day start) and load
  8 MB (GameCube 32 KB, ~26 KB used). On the 3DS now teki 4 MB (newPikiGame.cpp) and load 1 MB (gameflow.cpp):
  13 MB less heap. 6 MB of it moved to linear memory (LINEAR_MAX_BYTES 24 -> 30 MB, ctr_main.cpp) and the static
  arena cap raised 4 -> 8 MB (ctr_gpu.cpp). Expected Forest day start: heap ~77 of 87 MB, no spill, textures fit,
  lists cached.
- gfx.txt: bigheaps=1 = old heap sizes; staticmb=N = static arena cap in MB (default 8).
- Lang heap (8 MB, ~2.5 MB used) left alone: it lives inside the sys arena, shrinking it frees nothing.
- Check next log in Forest of Hope: "[mem] day start" heap/linear, no "texture does not fit", "dl ... stream" small,
  "record" ms small, static arena below 8192 KB.

### M61: display lists no longer make the game resend every material setting
- M60 log: GPU waits 0 (slot fix works), but ~560-640 draw-state rebuilds per frame on the worker (~8 ms) and the
  front end sending ~4,300-4,700 state calls a frame. Cause: any BP / XF register write inside a display list started
  a new front-end generation (gFeGen), so every setter after every list was sent again, and every sent setter bumps
  gWEpoch on the worker -> a full rebuild for nearly every object.
- Now (ctr_rt.inc, fe_forget_bp / fe_forget_xf): a list's register write only forgets the setters that write the same
  state on the worker (mirrors handle_bp_reg / handle_xf_regs; registers those ignore forget nothing). Per-op
  generation gFeOpGen[op] is part of each FE cache entry. Indexed XF loads and lost commands still reset everything.
- gfx.txt dlinval=0 = old behaviour. Log: "list register writes N (fine-grained)" on the [rt] front end line.
- eqtest: new list T (BP-only tev regs / blend + XF material) with "must apply again" / "may be dropped" setters;
  rt and rtlag identical to the M60 baseline; mutations (dropping the TEVCOLOR, BLEND or CHANMAT forget) are caught.
- Look at in the next log: "state calls sent" and "state rebuilds" should drop; worker "display lists" ms with them.

### M60: front-end GPU wait fixed, register writes skipped by group
- **M59 log:** raw draws work (title: ~95% of draws raw, citro3d time 10 ms -> ~3 ms; gameplay 25-30 fps). But the
  front end waited for the GPU every frame ("GPU waits" = frames, 5-9 ms): since M58 fe_pick_slot took the largest
  free slot, i.e. slot 3 (the whole second half) whenever both halves were free, so the next frame had nothing free.
  **Fix:** smallest slot that fits (rotation 0,1,2). Worker display-list time was still ~28 ms on the title with only
  ~3 ms in ctr_gpu: the rest is register replay + state rebuilds, because "register writes skipped" was always 0.
- **Register skip (ctr_rt.inc, gfx.txt regskip=1):** state setters no longer bump gWShGen (forget every register);
  each bumps only its register group's counter (BP A/B/D/C1/C2/C3, XF XM/XL/XC/XV/XT, see gWGrp); texture
  commands bump D. A display-list BP/XF write equal to the last one is skipped when its group is untouched, which
  also avoids the gWEpoch bump and so the state rebuild. eqtest direct/rt/rtlag output identical to the baseline.

### M59: renderer rework step 1 (raw draws + state grouping), ctr_gpu.cpp only
- **Raw draws** (gfx.txt rawdraw=1): when a draw's GpuState equals the previous draw's (memcmp), the texture epoch and
  bindings are unchanged, citro3d has no dirty uniforms, and no kick/frame/target switch happened since the last
  citro3d draw (sRawNeedC3d), draw_now skips citro3d: changed palette rows are shadowed into C3D_FVUnif (not marked
  dirty) and sent as one f32 uniform run, a vertex-buffer change sends what C3Di_BufInfoBind sends (base_paddr is the
  fixed 0x18000000 in every C3D_BufInfo, so citro3d's stale copy is harmless), then the exact C3D_DrawElements words.
  Kicks set sRawNeedC3d because C3D_FrameSplit clears citro3d's DrawUsed flag (the next draw must go through
  citro3d so the framebuffer flush is not lost).
- **State grouping** (gfx.txt reorder=1): opaque depth-tested draws (no blend, z write, LESS/LEQUAL, RGB written)
  are held (256 draws / 24 states) and sent grouped by state; blended/other draws, texture updates/frees and frame or
  bottom-screen ends flush first (batch_flush = window_flush + batch_flush_only). Tie order of exactly coplanar opaque
  draws can change.
- Log: "[gpu] cpu ms ... | raw draws N (ms), grouped N draws into N runs".

### Research (10 Dec 2026, after M58): how other 3DS ports got smooth
- kennyheidi/opennectar-3ds (r56): same design as ours (GPU T&L, render worker on core 2). Its own busy captures show
  7-20 fps; its notes say busy areas do not hold 30 and the game thread (AI, Pikmin manager) is the next limit. Its ideas:
  hide models under ~4 px on screen (lod_model_px), simpler far models, auto LOD, audio_rate default 11025, tex 256 max.
- F-Zero X 3DS (G-Diffuser, hypnotize.works/gdx-3ds/postmortem): 60 fps via a native renderer writing raw PICA200
  words: citro3d draw 10.9 us vs ~0.7 us raw (Old 3DS); models recorded at first sight and replayed as one
  GPU-transformed draw per material run with per-tick matrices; memoised register programs; hot loops sized to the
  16 KB L1 I-cache; each GX queue entry ~40 us GPU dead time on New 3DS; detail lever (+8-9 fps in crowds).
- Plan if the user agrees: (A) retained/compiled display lists replayed as raw PICA command blocks, citro3d out of
  the hot path, only matrix uniforms patched per frame; (B) game-thread cuts (pixel-size culling, Pikmin detail,
  half-rate far animation, leaner GX front end); (C) mixer stays as is (user declined lighter mixing).

### Lessons that cost a lot of time
- The Makefile's default goal used to be Padclamp.o, so the 3dsx was never rebuilt (stale builds). The Makefile now
  sets `.DEFAULT_GOAL`. Always check the "build MNN" line in the log matches what you sent.
- GXColor byte order is memory order. Use GXColor4u8.
- An `extern "C"` declaration is not allowed inside a function body. Put it at file scope.
- Display-list arena overflow: clear only stale lists; otherwise stream the list (state=2).
- Gyro: divide by the coefficient (14.375 steps per dps), don't multiply. Hardware axes are (x, z, y). Yaw comes from
  projecting ω onto gravity.
- Performance (Pikmin 1): gameplay runs about 25–28 fps. Busy scenes drop to 10–16 fps, and that is mostly game
  logic ("before first draw" at 40–60 ms), not rendering.

### Compile-checking in the cloud sandbox (no full devkitPro there)
- Ubuntu `gcc-arm-none-eabi` 13.2 plus libctru and citro3d headers were cloned into ~/work/3ds.
- Single files were syntax-checked with:
  `arm-none-eabi-g++ -c -std=gnu++17 -fpermissive -fsigned-char -fno-short-enums -w -mcpu=arm1176jzf-s -mfloat-abi=hard -mfpu=vfpv2 -D__3DS__ <defines> -include game/pc_port/pc_types.h -I<libctru>/include -I<citro3d>/include <game include dirs> -Ictr_port file.cpp`
- The defines and include dirs come from the Makefile. The defines are PIKI_PC_PORT=1, PIKI_USE_DGX=1,
  PIKI_USE_JAUDIO=0, DTK_CONFIG_NONMATCHING=1 and so on. A fake `dirent.h` was needed.
- The real link and CIA build only happen on the user's PC, so their build_log.txt is the ground truth.

## Pikmin 2 plan
- **Good news (Dec 2026):** Open Nectar now includes Pikmin 2. Its repo has `games/pikmin1/` and `games/pikmin2/`
  (the projectPiki/pikmin2 decompilation plus its own `pc_port/`), and shared code in `libs/`. The Pikmin 2 side is
  built the same way as Pikmin 1, so ctr_port should port over largely as is.
- **Other projects:**
  - Moonsprout (owallzz/moonsprout) is a separate Pikmin 2 PC port on Aurora/WebGPU. It is less suitable.
  - andersoncallesj2-cloud/Pikmin2-3ds is an early 3DS attempt and is not playable.
  - justinbug2 (kennyheidi/opennectar-3ds) did a Pikmin 1 3DS port and has hinted at Pikmin 2.
- Pikmin 2 needs the USA disc, GPVE01.
- **Keep it fully separate from Pikmin 1** so Pikmin 1 can never break:
  - Use a new folder (e.g. C:\work3ds2\pikmin2_3ds) and different zip names (`pikmin2_3ds_*.zip`). The Pikmin 1
    batch grabs any `pikmin3ds_*.zip`.
  - Write a separate `update_pikmin2.bat`.
  - Use a new CIA title ID and product code, plus its own name and icon.
  - Use a new SD folder (e.g. sdmc:/pikmin2/).
- **Suggested first steps:**
  1. Clone Open Nectar and look at games/pikmin2/pc_port. Compare its pc_gfx_* / pc_window_* API with what
     ctr_port implements.
  2. Get the Pikmin 2 game code compiling for ARM with the 3DS flags, stubbing what's missing. That shows how big
     the job is.
  3. Bring over ctr_port's generic parts first:
     - renderer
     - window/input
     - DVD
     - audio
     - memory
     - splash
     - CIA tools
     - gyro
  4. Leave the Pikmin-1-specific parts (radar/bottom screen, title hooks) for later.
- **Expected risks:**
  - Pikmin 2's J3D materials are heavier (more TEV stages, indirect textures) than Pikmin 1.
  - Game logic is heavier (more Pikmin, caves), so FPS will be below Pikmin 1 at first.
  - Memory is tighter.
