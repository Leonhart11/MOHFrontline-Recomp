# MOHF Native Runtime: Change Log and TODO

Medal of Honor: Frontline (GameCube) recompiled to run natively on PC, without Dolphin.

- **Fork:** Leonhart11/MOHFrontline-Recomp, branch `enhancements` (upstream: goodshepherd23/MOHFrontline-Recomp).
- **Local repo:** `C:\Users\Jesus\Projects\Recomp\MOHFrontline-Recomp-mouse`.
- **Build folder:** `E:\Recomps\MOHFrontline-Recomp-v0.2.4-windows-x64\build\MOHFrontline-Recomp`.
- **Build:** run `claude_build.cmd` there, which calls `native\build-native.cmd`.
- **Test run:** `claude_run.cmd`, using `claude_env.cmd` (environment) and `claude_args.txt` (arguments, e.g. `-keys`, `-t`).

Status as of 2026-12-09. The last build is from 20:47 that day. Everything under "Not built yet" is written and passes a syntax check, but has never been compiled on Windows or tested.

---

## How it works

- **Game code.** DolRecomp turned the game's PowerPC code into C "chunks". On top of the generated code:
  - `kit/inject.txt`: enhancement hooks such as mouse aim, settings, the Dolphin-era uncap and HQ music.
  - `native/inject_native.txt`: hooks for the native host.
  - `native/optimize_chunks.py`: removes bookkeeping and adds the idle skip at 8001BACC (`VERSION mohf-opt-10`).
- **Host** (`native/host/`):
  - `main.c`: cycle-count clock and event scheduler; VI, SI, DI, AI, EXI, memory card and DSP.
  - `ax.c`: AX audio carried out on the PC's CPU.
  - `plat_win32.c`: window, WASAPI audio, fullscreen.
  - `input_win32.c`: XInput, DirectInput, keyboard and mouse.
  - `menu.c`: the F1 "PC Settings" screen.
  - `gxfifo.c`: splits the GX command stream into commands.
  - `gxthread.c`: GX worker thread.
- **Renderer** (`native/gx/`):
  - `gx_render.c`: GX to OpenGL 3.3.
  - `glq.c`: render thread with timed swaps.
- **Clock.** The game's clock counts instructions (486 MHz) and is held level with real time by sleeping at VI fields. The game code itself is native x86. What is still GameCube-shaped:
  - registers kept in a structure;
  - big-endian memory;
  - the instruction-count clock;
  - GX commands translated to OpenGL;
  - AX audio carried out on the PC.

---

## Change log

### Done earlier (before the 2026-12-09 sessions)

- Native runtime brought up without Dolphin: boots, menus, missions, memory card saves (MOHF_CARD_DIR), save states (F5/F7, F6 picks the slot).
- **Audio:**
  - WASAPI shared mode with a short queue and a gentle drift resampler, which fixed the half-second gunshot delay. waveOut is the fallback (MOHF_WAVEOUT).
  - DSP and AX audio carried out on the PC's CPU.
- **Widescreen:**
  - The camera FOV is widened through a kit hook.
  - The weapon/hands projection is narrowed, so the gun is not stretched.
  - 2D HUD narrowing.
  - Shell and menu screens forced to 4:3 (mohf_ws_off).
- **Culling:** wider side culling planes and a draw distance setting (host_cull hooks at 800DA718/800DA71C).
- **Walk (Shift):** fixed for diagonal movement.
- **Input:**
  - Auto-detects Xbox (XInput), PlayStation and Nintendo (DirectInput) controllers and keyboard/mouse, with hot-swapping.
  - The cursor shows only in menus and pause.
  - Mouse works on the pause menu, the main menu sign and the end-of-level list.
  - Full remapping pages for keyboard/mouse and controller, saved to launcher.ini [Controls].
- **F1 PC Settings screen:**
  - **Options:** resolution, widescreen, FOV, draw distance, crosshair, mouse settings, volume, skip intro, auto-save, save-state slot, button remapping.
  - **Opening it:** an "F1 PC SETTINGS" corner hint, the controller's View/Share/− button, and auto-pause in gameplay.
- **Menus:**
  - Auto-save after missions, which skips the save screens.
  - The GameCube controller-scheme screen is skipped: Options > Controller goes to the remap page, and the new-game scheme pick is answered automatically.
- **HQ music:** the soundtrack replaces the game's decoded music sample for sample (hqmusic\, 115 pieces, kit mohf_music.c).
- **Performance:**
  - GX worker thread: the game thread frames commands and the worker renders.
  - Geometry cache; render thread with batching.
  - Idle skip; timers sampled instead of read every call; no PGO by default.
  - Native sin/cos/math.
  - Debug logs are opt-in only.
- **Pacing:** timed swaps (`glq_present_at`) give even 16.7 ms frame gaps.

### 2026-12-09 session (built and tested on Windows)

- **Scope in widescreen:**
  - Found from the user's video: the lens halves were each anchored to their own screen edge, so the lens became a wide oval and the crosshair split into two lines.
  - New 2D placement rule (`hud_anchor` / `hud_map` in gx_render.c):
    - pieces lying along a screen edge are pinned to it;
    - tall or centred pieces are narrowed about the centre;
    - otherwise a piece follows the side it is aligned to.
  - The scope fix is not confirmed in game: no scoped rifle was available in the test runs.
- **Pause menu:** the objectives line up; CONTINUE and QUIT sit at the edges; the button prompts stay together.
- **F1 menu mid-game:** the overlay narrows as one piece (`gxr_ov_anchor`); the corner hint is anchored right.
- **144 Hz judder:** in fullscreen (Alt+Enter) the display switches to 120 Hz so 60 fps divides evenly, and switches back on leaving fullscreen. `MOHF_REFRESH=0` turns this off, e.g. for G-Sync.
- **Debug log:** `MOHF_HUDLOG=1` logs the 2D draw boxes.
- **Test navigation found:**
  - Main menu LT opens the Mission Log; D-pad Down×3 then A selects "Several Bridges Too Far"; Down×3 then A selects "Arnhem Knights". Three A presses get through the briefing.
  - In -keys, `RT`/`LT` are the D-pad right/left.

### Not built yet (written 2026-12-11): menu prompts and mouse menus

- Menu button prompts follow the current device (keyboard keycaps, Xbox, PlayStation, Nintendo, generic) instead of GameCube icons; new host/prompts.c. `MOHF_PROMPTS=gc` restores the old icons.
- Menu mouse: click prompts to press them, hover/click desk objects on the main menu and Options, wheel browses, right-click backs out; Esc backs out in the front end.
- Hover not yet on Personal Records and nested option screens (see HANDOFF open issues).

### Not built yet (written 2026-12-09 night)

- **Compass:**
  - Small pieces whose middle is in the outer quarter now follow the compass (the needle, radar dots and hit marks had drifted out).
  - A rotating piece is no longer mistaken for one along the screen edge; a piece must have two or more points on the edge to count.
- **Fried sound:**
  - Soft limiter on the final mix, in place of hard clipping. `MOHF_LIMITER=0` gives the old behaviour. The log reports how often the mix went over full scale.
  - AX resampling changed from linear to cubic. `MOHF_AXLINEAR=1` gives the old one.
  - The WASAPI drift resampler is cubic too.
  - The HQ music files themselves are fine: only one of 115 has more than 1% of its peaks limited.
- **Uncapped frame rate (native):**
  - `mohf_frame.c` gained an emulated-time mode (`MOHF_UNCAP_EMU=1`, which native always sets): the step and the frame cap come from the game's timebase, and there is no time-sync burn.
  - `optimize_chunks.py`: the frame-cap hold returns to the host, which sleeps in `host_uncap_wait`.
  - Each finished XFB copy is shown at once, at its time on the PC clock (`host_uncap_frame`, called from gxthread.c on BP 0x52 with the copy-to-XFB bit set). Field presents are skipped while uncapped frames are being shown.
  - The game's CPU counts as `MOHF_UNCAP_OC`× faster during uncapped mission frames: 3 when launcher.ini UncapOverclock=1.
  - If the PC falls behind, it drops to 60 Hz for 10 s.
  - Cap: the monitor refresh, or launcher.ini `MaxFps=`.
  - New F1 setting "Frame Rate" (60 original / Uncapped), saved as launcher.ini `Uncapped`.
  - The 120 Hz fullscreen switch is skipped while uncapped.
- **Process:**
  - Cheaper Sonnet/Haiku helpers are used for searches and analysis.
  - Don't build or test on Windows while the user is playing.
  - A local LLM bridge was looked at and rejected: it would cost more Opus tokens than it saves.

---

## TODO

### Next (in order)

1. **Build and test tonight's changes.**
   - Compass: check it with enemies on radar and while taking hits.
   - Audio: the limiter (watch for the "audio: mix over full scale" log line), the cubic resamplers, and whether it still sounds fried.
   - Uncapped:
     - fps reaches the cap;
     - smoothness; the start of a mission;
     - the pause menu; menus back at 60 Hz;
     - timers, AI and animation speed;
     - grenade fuse; crouch speed;
     - sound in step;
     - the fall-behind fallback;
     - the Frame Rate toggle mid-mission.
   - Scope: confirm the fix in widescreen. Get a scoped Gewehr 43 or Springfield, e.g. in Arnhem Knights after picking it up, and if needed log with MOHF_HUDLOG.
2. **"Game still feels weird":** recheck after uncapping and the 120 Hz switch. Pads are still polled at 60 Hz (once per VI field); poll at frame rate when uncapped.
3. **Game clock on real time** (more truly native): drive the timebase and hardware events from the PC clock instead of the instruction count. That removes the overclock trick and limits the frame rate only by the PC. The cost is repeatability of scripted tests, and the audio interrupt timing needs care.

### Open items

- **Button icons:** the GameCube A/B/D-pad icons on the level select, Mission Log and other screens should match the active device (keyboard keys, Xbox, PlayStation, Nintendo).
- **Main menu desk:** hovering desk items with the mouse should play their hover animations and browse the carousel; clicking selects.
- **Widescreen:** a black sky strip at the left edge in a night level.
- **Mouse on remaining menus:** the Options carousel and the save screens.
- **Controllers:** verify the DirectInput layouts on real PlayStation and Nintendo controllers.
- **Resolution:** pick the internal resolution automatically from the window size.
- **Uncapped follow-ups:** frame interpolation is not needed with the variable step. Possibly vsync or tearing options, and a G-Sync note.
- **Repo:** commit and push (the user does this himself; no credentials or tokens are to be used or requested).

### Useful switches (environment)

- **Testing:**
  - `MOHF_SHOTS="t1 t2"`, `MOHF_SHOT_EVERY=s`: window screenshots to shots\.
  - `MOHF_HOLDL="t0 t1"`, `MOHF_STICK`, `MOHF_CSTICK`: held inputs.
  - `-keys "t:BTN ..."` (A B X Y S Z R L U D RT LT), `-t seconds`: scripted presses and run length.
- **Logs:** `MOHF_HUDLOG`, `MOHF_XFBLOG`, `MOHF_PACELOG`, `MOHF_AUDLOG`, `MOHF_UILOG`, `MOHF_REPORT`.
- **Behaviour:**
  - `MOHF_GXTHREAD=0`, `MOHF_GXSYNC=1`: GX threading.
  - `MOHF_LIMITER=0`, `MOHF_AXLINEAR=1`: audio.
  - `MOHF_REFRESH=0`: no 120 Hz switch.
  - `MOHF_UNCAP`, `MOHF_UNCAP_OC`, `MOHF_MAX_FPS`: uncapped frame rate.

---

## 2026-12-10 (built and played on Windows; details in HANDOFF.md)

- **Widescreen:**
  - Compass fixed: the card stays with the compass at every angle, HUD pieces drawn with per-vertex matrices are narrowed, and small side viewports are moved (`vp_apply`).
- **Uncapped frame rate (native):**
  - 144 fps, with enemy AI kept at 60 Hz.
  - When uncapped, the pad is read live every time the game asks for it.
- **Real clock:** the game's time follows the PC's clock in window mode.
- **Sound:**
  - float envelope and mix, windowed-sinc voice resampling and a soft limiter;
  - the full-precision mix goes to WASAPI as 48 kHz float through its own sinc 32→48 kHz resampler.
- **Freezes fixed:**
  - the CPU charge stays 1:1 outside uncapped frames;
  - SNDI_gettag guard (8015E29C);
  - DirectInput enumeration on its own thread.
- **Diagnostics:** native.log is written beside the exe.
- **Speed:** psq_l/psq_st and fcmp fast paths (optimize_chunks VERSION mohf-opt-11).

- 2026-12-10 (audio): real-clock catch-up stops at the next event and waits while interrupts are off (MOHF_RCSTEP=0 old); fixes the audio DMA slipping in missions (the fried/crackly sound). WASAPI queue refill safety net (MOHF_AUDIOREFILL=0 off) and `audio out:` queue stats in native.log.
- 2026-12-10 (audio 2): 48 kHz output filter 64 taps, cut-off 10.6 kHz (MOHF_AUDIOLP), removing the game's own 22->32 kHz linear-interpolation images.
- 2026-12-10 (audio 3): filter reverted to 15.4 kHz; MOHF_OUTDUMP + play_audiodump.cmd; real-clock catch-up capped at 1 cycle per game instruction (MOHF_RCRATIO), fixing repeated 5 ms sound blocks (the mission crackle).
- 2026-12-10 (audio 4): HQ music crackle fixed: the EA-XA decoder wrote the game's own last samples over the resampler's saved (soundtrack) samples at out[-2..-1]; native injects 80168A60/80168E80 + mohf_music_pre/fixpre put them back.
