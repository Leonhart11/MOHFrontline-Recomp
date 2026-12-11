# MOHF Native: Handoff for the Next Claude Session

Read this first; it is everything needed to pick the project up. The full history is in `native/CHANGELOG-native.md`. Update the "State", "Open issues" and "Session log" sections before you stop.

---

## 1. What this project is

Medal of Honor: Frontline (GameCube, USA, GMFE69), recompiled to a native Windows program. There is no Dolphin.

The user, Jesus (GitHub: Leonhart11), wants:
- as little emulation as possible;
- great performance, including on weak PCs (don't skip optimisations because his PC is a 4090 rig);
- the game's own UI style;
- later, Linux and Mac (SDL2) and a Vulkan renderer.

- **Fork:** `Leonhart11/MOHFrontline-Recomp`, branch `enhancements`. Upstream is goodshepherd23/MOHFrontline-Recomp.
- **Local repo:** `C:\Users\Jesus\Projects\Recomp\MOHFrontline-Recomp-mouse`. All the native work is uncommitted: `native/` is untracked, plus edits in `kit/`.
- **Build/play folder:** `E:\Recomps\MOHFrontline-Recomp-v0.2.4-windows-x64\build\MOHFrontline-Recomp`.
  - `mohf_native.exe`
  - `game\` (the extracted disc)
  - `user\GC\USA\Card A` (his saves)
  - `launcher.ini` (settings)
- **Tools folder he offered:** `C:\Users\Jesus\Projects\Recomp\Claude`. It's unused so far.

## 2. Standing rules from the user

- **Credentials and git:** never use or ask for credentials or tokens. He commits and pushes himself.
- **His PC:** don't build or test on Windows while he is playing; ask first. Use the Linux shell for testing whenever possible (section 4).
- **Cheaper helpers:** use Sonnet or Haiku helpers on your own for searches, large reads and analysis.
- **Screenshots:** they cost a lot of tokens. Check logs and text first.
- **Planning:** do every step, including ones that only help weaker PCs.
- **Lock:** only one session builds or tests at a time. Put your name and the time under "Lock" below; clear it when done.

## Lock

(free)

---

## 3. How it works (architecture)

- **Game code.** DolRecomp turned the game's PowerPC code into C "chunks" in `build\generated\chunks`, which the kit generates; don't edit those. On top of them:
  - `kit/inject.txt`: enhancement hooks, already compiled into the generated chunks: mouse aim, uncap, HQ music, settings.
  - `native/inject_native.txt`: native-host hooks. `native/apply_inject.py` applies them to copies of the chunks.
  - `native/optimize_chunks.py`: text rewrites (`VERSION = "mohf-opt-11"`; bumping it recompiles every chunk):
    - fast RAM loads and stores;
    - inline float conversions;
    - idle skip at 8001BACC;
    - the uncapped frame-cap hold;
    - psq_l/psq_st and fcmp fast paths;
    - a register-promotion pass, which exists but is unused (REGIONS is empty; it measured only ~3%).
- **Host** (`native/host/`):
  - `main.c`: the clock, events, VI/SI/DI/AI/EXI/DSP/memory card, the main loop, uncap hooks, test switches.
  - `ax.c`: AX audio carried out on the CPU (float mix, sinc resampler, limiter, float output copy).
  - `plat_win32.c`: window, WASAPI 48 kHz float with its own sinc 32→48 kHz resampler, 120 Hz fullscreen switch, Alt+Enter.
  - `input_win32.c`:
    - XInput; DirectInput (with enumeration on its own thread); keyboard and mouse;
    - remapping and hot-swap;
    - cursor only in menus.
  - `menu.c`: the F1 PC Settings screen.
  - `gxfifo.c`: splits the GX command stream into commands.
  - `gxthread.c`: GX worker thread.
  - `memcard.inc`, `dsp_hle.inc`, `savestate.inc`.
  - `stubs.c`: Linux stand-ins for kit functions.
- **Renderer** (`native/gx/`):
  - `gx_render.c`: GX to OpenGL 3.3, plus the widescreen code:
    - `proj_apply` narrows 4:3 perspective projections (the gun);
    - `hud_narrow` / `hud_anchor` / `hud_group` place 2D HUD pieces;
    - `vp_apply` handles small viewports;
    - `gxr_ov_*` draws overlays.
  - `glq.c`: render thread, timed swaps.
  - `glplat_x11.c`: Linux test platform (pbuffer, no input).
- **Kit mod sources** (`kit/module-src/mod/`), compiled into the exe by build_native.py:
  - `mohf_frame.c`: uncapped frame rate. Native mode is `MOHF_UNCAP_EMU=1`: steps and cap come from the game timebase.
  - `mohf_mouse.c`, `mohf_settings.c`.
  - `mohf_music.c`: HQ music; replaces decoded music with the soundtrack from `runtime\hqmusic`.
- **Clock.** Emulated time is an instruction-count cycle counter (486 MHz). In window mode, the "real clock" (`g_realclock`) moves it up to the PC clock after every slice. CPU charge:
  - normal: 1:1;
  - uncapped mission frames: `MOHF_UNCAP_OC` (3).
  - Don't make the CPU much faster relative to the hardware: at 16:1 the sound code raced its own data loads and froze the game.

## 4. How to build and test

### Windows (the real thing; only when the user isn't playing)

- **Build:** double-click `claude_build.cmd` in the build folder. It calls `native\build-native.cmd` and logs to `claude_build.log`. A chunk-only change takes about 1 minute; a VERSION bump takes several.
- **Scripted test run:** `claude_run.cmd`, which reads `claude_env.cmd` (environment) and `claude_args.txt` (arguments) and logs to `claude_run.log`.
- **Normal play:** the game writes `native.log` beside the exe by itself. `play_logged.cmd` also exists.
- **Computer use:** File Explorer is the only app, at click tier (no typing).
  - Screenshot the LG ULTRAGEAR monitor.
  - Explorer may be minimized: click its taskbar icon, then the thumbnail.
  - The file list re-sorts by date, so zoom before double-clicking.
  - Release the lock afterwards.

### Linux shell on his PC (preferred for testing; doesn't touch his screen)

- **Workspace:** `$HOME/nb`. It does not survive between sessions. To set it up again: copy `generated gx abi mod` from the build folder's `build\` into `$HOME/nb`, copy `generated/chunks` to `pristine`, `mkdir obj run`.
- **Background jobs die** when a device_bash call ends, and a call lasts at most 180 s. Build with `native/build_linux_step.sh` instead: run `bash build_linux_step.sh sync` once, then `bash build_linux_step.sh` repeatedly until it prints LINKED.
- **Build folder path** in this shell: `~/mnt/MOHFrontline-Recomp-v0.2.4-windows-x64/build/MOHFrontline-Recomp` (the `build--...` name below was an older mount).
- **Build:** `bash ~/mnt/Recomp/MOHFrontline-Recomp-mouse/native/build_linux.sh` (about 1–3 min). It produces `$HOME/nb/host`, built with `-DMOHF_HAVE_FRAME` and including mohf_frame.c.
- **Headless run** (instruction clock, repeatable):
  `cd $HOME/nb/run; B=$HOME/mnt/build--MOHFrontline-Recomp; MOHF_CARD_DIR=$B/claude_card ../host -keys "..." -t 50 $B`
- **Into a mission** ("Several Bridges Too Far" → Arnhem Knights, in gameplay at about 30 s):
  `-keys "4:LT 7:A 8.5:D 9:D 9.5:D 10.5:A 13:D 13.5:D 14:D 15:A 20:A 22:A 24:A"`
  - In -keys, `RT`/`LT` are the D-pad right/left, `U`/`D` the D-pad up/down, `S` is Start, and `R`/`L` are the triggers.
  - Held inputs: `MOHF_STICK="t0 t1 dx dy"`, `MOHF_CSTICK=...`, `MOHF_HOLDL="t0 t1"`.
  - Arnhem Knights starts with only a silenced pistol and grenades (no scope to test there).
- **Rendered frames:** `xvfb-run -a -s "-screen 0 1280x1024x24" ../host -render -dump <from_s> <every_n> -t <s> $B`. This writes `frame_*.png` (640x528 EFB; the picture is the top 640x480). Set `MOHF_WIDESCREEN=1` for widescreen.
- **Window-mode timing test** (real clock, presents): add `MOHF_WINDOW=1` under xvfb-run.
- **Profile:** `../host -prof 30 ... -t 50 $B` writes prof.bin; map it with `nm -n ../host`. Note: the Linux build is -O1, so its profile overstates small helpers.
- **Viewing images:** copy them to `~/mnt/build--MOHFrontline-Recomp/shots/` and use device_stage_files.

## 5. State (2026-12-10 morning)

- **Built and played on Windows** (build of 08:42 UTC). The user's last session ran 291 s:
  - mostly 143–144 fps;
  - no freezes after the sound-bank guard;
  - HQ music on; the 48 kHz float audio path active; auto-save works.
- **Working:**
  - **Widescreen:** HUD, compass (user confirmed fixed), pause menu, F1 overlay, scope surround, gun not stretched, 4:3 shell menus.
  - **Frame rate:** uncapped (F1 "Frame Rate"; launcher.ini `Uncapped=1`; cap = monitor Hz or `MaxFps=`). 120 Hz fullscreen switch for 60 fps on 144 Hz screens.
  - **Input:** auto-detect, remapping, hot-swap.
  - **Sound:** precise float mixing, sinc resampling, limiter, 48 kHz float output.
  - **Clock:** real clock.
  - **AI:** enemy AI at 60 Hz when uncapped (hooks at 8004F8CC/80052200; enemies had reacted too fast).
  - **Freeze:** the 2–5 s freeze is gone, thanks to the SNDI_gettag guard (8015E29C).
- **Logs:** `native.log` holds a perf line every second (fps; game, gx and render thread times) and `[ Ns] pc ...` beat lines. A freeze shows as `0 fps` lines; look at the pc in the beat lines next to them.

## 6. Open issues (do these first)

1. **Enemy hats sometimes float above or clip through heads.**
   - First question for the user: does it also happen at Frame Rate 60?
   - Suspect: in uncapped mode the animation counters advance in whole ticks (kit hooks 800ADE68 / 8010A36C give `mohf_uncap_ticks()`) while attachments follow the real step.
2. **Root cause of the garbage sound-bank parse.** The guard stops the freeze; the data being garbage is probably a load-timing race. A sound may be missing at that moment.
   - Session B added logging: when the guard fires, native.log gets `SNDGUARD` lines with the header being parsed, which parser (8015E3A4 / 8015F120) and caller, a stack, the header bytes and the last 16 DVD reads. `MOHF_SNDLOG=1` logs every header parse.
   - Not reproduced in 6 Linux runs (headless 400 s; uncapped; uncapped at 16:1 CPU; real-clock window) or a Windows scripted run. Next: get SNDGUARD lines from real play.
   - Suspects to check against those lines: DI reads copy data at command start (main.c di_start), ARAM DMA is instant with an immediate interrupt (ar_dma).
3. **Scope in widescreen.** Not confirmed in game yet; it needs a scoped rifle (Gewehr 43 or Springfield). Use `MOHF_HUDLOG=2` if it looks wrong.
4. **"Fried" sound:** three causes fixed 2026-12-10 (audio DMA slip, repeated 5 ms blocks, HQ music decoder writing over the resampler's last samples; see session log). User confirmed the crackle is gone (2026-12-11). Closed.
5. **Smaller items:**
   - Menu prompts/mouse (2026-12-11, built 00:54 UTC): waiting for the user's test. Hover does nothing on Personal Records (screen 3) and nested screens (Passwords 7, Audio 8, Bonus 9, Difficulty 10, Subtitles 37) because root ctrl +0x74 only tracks screens 0 and 1; clicks on prompts, wheel, right-click=B still work there. Next: find PR's selection word (RAM-diff candidates 0x80194fc4, 0x801fca84) and the focus block at 0x80600500+0x24 for Passwords.
   - black sky strip at the left edge of a widescreen night level;
   - mouse on the Options carousel and save screens;
   - DirectInput layouts unverified on real PlayStation and Nintendo pads.

## 7. Roadmap (the user's order: weaker-PC performance, then portability)

1. **CPU-side speed-ups** (step 4, continued). Done so far: psq/fcmp fast paths. Next:
   - call `advance()` less often;
   - cheaper write-gather pipe (`mohf_wgp_write`) and the GX parse (`gxfifo.c`, about 6%);
   - quantised psq types (u8/s16 vertex data).
2. **Graphics at the game's render level** (step 5): hook CDMRenderBin / CSprite::Render / display-list calls and feed OpenGL directly, skipping FIFO decoding. Keep the FIFO path as the fallback. Several sessions.
3. **Vulkan backend.** The render thread uses ~720 ms/s at 144 fps (driver overhead), so AMD/Intel GPUs gain the most. Vulkan also covers Linux, and Mac via MoltenVK.
4. **SDL2 platform layer** for Linux and Mac: a window, GameController input, 48 kHz audio and build scripts. 1–2 sessions.
5. **The GameCube OS** (step 6): replace OSAlarm/thread waits with host waits. Low gain, risky; do it last.

## 8. Gotchas

- **Save states** from an older build are rejected; make new ones after each rebuild.
- **Real clock vs scripted tests.** The real clock is on in window mode, so Windows `-keys` test timings follow real time. Headless Linux runs use the instruction clock and are bit-repeatable: compare frames with PIL ImageChops for regressions.
- **The 2D widescreen placement rules are delicate:**
  - Edge mode needs ≥2 vertices on the edge and a height above 1.2.
  - Tall pieces (h > 0.9) and centred pieces are narrowed about the centre.
  - Otherwise a piece follows a side (`lo < -0.5 || mid < -0.45`).
  - Pieces touching, or within 0.12 of, a side group join that group.
  - Change carefully and re-render a compass and a pause frame.
- **Generated chunks:** never edit `build\generated` by hand. Use the inject files or optimize_chunks.py.
- **Paths:** `apply_inject.py` / `build_native.py` read the kit's generated chunks from the build folder. The Linux build uses `$HOME/nb/pristine`.
- **Linux stubs:** `stubs.c` must define any new kit function that Linux calls (wrap it in `#ifndef MOHF_HAVE_FRAME` if mohf_frame.c provides it).

## 9. Useful switches (environment)

- **Behaviour:**
  - frame rate: `MOHF_UNCAP`, `MOHF_UNCAP_OC`, `MOHF_MAX_FPS`;
  - clock and display: `MOHF_REALCLOCK=0`, `MOHF_REFRESH=0` (no 120 Hz switch);
  - sound: `MOHF_AUDIO32=1` (old 16-bit output), `MOHF_AXSINC=0`, `MOHF_AXINT=1`, `MOHF_AXLINEAR=1`, `MOHF_LIMITER=0`, `MOHF_SNDGUARD=0`;
  - GX threading: `MOHF_GXTHREAD=0`, `MOHF_GXSYNC=1`, `MOHF_GXRAW=0` (game thread decodes again); `MOHF_TEXMERGE=0`, `MOHF_GCHASH=1`, `MOHF_GXHLE=1|2`, `MOHF_GPULOG=0`.
- **Logs:** `MOHF_HUDLOG=1|2`, `MOHF_PROJLOG`, `MOHF_XFBLOG`, `MOHF_PACELOG`, `MOHF_AUDLOG`, `MOHF_UILOG`, `MOHF_REPORT`, `MOHF_WAVDUMP=file` (raw 32 kHz output).
- **Tests:**
  - `MOHF_SHOTS="t1 t2"`, `MOHF_SHOT_EVERY=s` (window screenshots to shots\);
  - `-keys`, `-t`, `-render`, `-dump`, `-prof`;
  - `MOHF_WINDOW=1` (Linux), `MOHF_CARD_DIR`.

## 10. Session log (newest first; keep entries short)

- **2026-12-11 (menus thread):** dynamic button prompts + mouse menus. Windows build 00:54 UTC (previous exe kept as `mohf_native.1851.exe`); waiting for the user's test.
  - New host/prompts.c/.h (added to build_native.py): matches the GC prompt icon textures (X/Tri/Cir/Squ_button, DPad*, DPad*HL from shell.viv, CMPR) by their first 64 bytes and replaces them with drawn pictures for the current device: keycaps (Enter/Esc/bound keys, arrow-key T), Xbox, PlayStation, Nintendo, generic. gx_tex.inc re-uploads icon textures when `prompts_version()` changes (needs texture merging on). F1 menu uses the same pictures. `MOHF_PROMPTS=gc` turns it off; on Linux `MOHF_PROMPTS=kbm|xbox|ps|nin|pad` picks a style.
  - gx_render.c records icon boxes (`gxr_icon_boxes`); main.c pairs them with nearby DrawText labels (`host_note_text`). Front-end EFB is 640x448: convert cursor y with last_copy[3]/480.
  - Mouse (input_win32.c menu_mouse): click a prompt = press its button; D-pad prompt = browse; hover a desk object on main menu (screen 0) or Options (screen 1) moves the selection there (selection = root ctrl +0x74; root = first p in UIS 0x805FF400+0x1110..0x1120 with p[0]==p[1]==1); click an unselected object selects then presses A; wheel browses; right-click = B; Esc = B in the front end. Spot rectangles are hand-made in main.c `spots[]`.
  - Debug: `MOHF_SELLOG=1` (SEL/ICON/HITS/SPOTS lines), `MOHF_RAMDUMP`, `MOHF_DUMPAT`, `MOHF_TEXDUMP`.

- **2026-12-10 (audio thread):** root cause of the "fried" mission sound found and fixed (build 21:24 UTC; previous exe kept as `mohf_native.2054.exe`). Waiting for the user's play test.
  - Cause: the real-clock catch-up in main.c jumped past due events; events then ran late, and `aid_done` schedules the next audio DMA block from *now*, so every catch-up lost audio time. Linux window-mode mission (xvfb, uncapped): 420 of 2000 DMA blocks per 10 s; VI also slipped (48 fields/s). The WASAPI queue ran dry many times a second = crackle. Headless (instruction clock) runs never showed it.
  - Fix: catch-up stops at the next hardware event (`next_hw_event`, no 40 us cap) and waits while MSR[EE] is off. After: 2000/2000 blocks, 60 fields/s. `MOHF_RCSTEP=0` = old jump.
  - Safety net in plat_win32.c `wasapi_write_f`: if the queue is under a quarter of the target, one faded stretch of quiet refills it (`MOHF_AUDIOREFILL=0` off). native.log now has an `audio out: queue avg/min, ran dry, refilled, dropped` line every 10 s.
  - Play test 1: queue never ran dry (`audio out:` lines), but crackle remained and "follows the music". HQ tracks checked on Linux (mohf_music.c made to mmap on Linux in a scratch copy): continuous across blocks, not clipping, level similar to the original decode. Test tone through the HQ hook showed the game's own CPU mixer resamples 22.05 -> 32 kHz with straight-line interpolation (image of 3 kHz at 12.95 kHz, -32 dB). Fix (build 22:05 UTC, previous exe `mohf_native.2124.exe`): plat_win32.c output filter now 64 taps, cut-off 10.6 kHz (-75 dB at 12 kHz); `MOHF_AUDIOLP=<Hz>`, `=0` old 15.4 kHz. Waiting on play test 2. If still crackly: the limiter in ax.c output() is instant-attack per sample (distorts sustained overloads; harmonics at -41 dB with a full-scale tone), and the game's mixer itself is the next suspect.
  - Play test 2: 10.6 kHz filter sounded worse; reverted (default 15.4 kHz again, MOHF_AUDIOLP still there). Added `MOHF_OUTDUMP=file` (48 kHz float, what goes to the card) and build-folder `play_audiodump.cmd` (sets MOHF_WAVDUMP=audio_game.raw + MOHF_OUTDUMP=audio_out.raw).
  - **Real root cause (from the recording):** 26% of the game's 160-sample blocks were exact repeats of the previous block (Linux window mode: 1189 repeats; headless: 0; window with MOHF_REALCLOCK=0: 0). The AI DMA restarted at the same address: AX replays the last buffer when the frame's CPU work (the game's own software mixer) isn't done by the next AI interrupt. The real-clock catch-up let game time jump ahead while the game was busy, so that work missed its 5 ms deadline.
  - Fix (build 22:36 UTC, previous exe `mohf_native.2215.exe`): catch-up may let at most `MOHF_RCRATIO` (default 1) cycles pass per instruction the game ran (ran * OC); `g_rc_last += d` so catch-up isn't counted as running. With OC off this means no catch-up beyond the instruction clock. Linux window, uncapped: 0 repeats, 0 silent blocks. Side effect: a busy PC slows the game slightly (uncapped 60 Hz fallback may trigger) instead of skipping. Analysis scripts: count repeats with a 160-sample block compare of the raw dump.
  - Play tests 3-5 (22:38-23:08 UTC): repeated blocks are gone, but the user still hears crackle, and it is in the recorded output (`recording_mission.wav`). **A/B: no crackle with HQ music off** (`play_audiodump_nohq.cmd`, sets MOHF_HQMUSIC=0). So the remaining crackle comes from the HQ music path.
  - Checked and clean: HQ .pcm files (no clicks, peaks < 23k on 3_2_01), index coverage (no gaps), mohf_music.c feed (diagnostic lines in mohf_music.log every 2000 decoder calls: no fallbacks, no position jumps on Windows either), decoder output not affected by the overwrite (original decode identical with HQ on/off), no lookahead sample past `n`.
  - Symptom: with HQ, short ~3-sample blips (1 bad 22 kHz sample after the game's linear resampler) about 4-5 per second, clustered at the start of the 160-sample AX frames (phase 0-9 of 160). Linux Arnhem reproduces it: impulses 5/s with HQ vs 1/s without (`/tmp/ab.py`-style metric: >6 kHz 1 ms envelope > 4x the 25 ms local level). The Windows HQ run also has +10 dB more 4-15 kHz broadband content than the no-HQ run.
  - Decoder layout (80168A60): state+164 = write cursor (starts at *out), state+36 = 28-sample stash for partial EA-XA frames, state+4 = stash leftover count, state+16 = stash read pointer; 80168EA0/80168EC4 get/set the predictor history at state+152/156 (called from 8016449C / 8016451C / 80164744). Six decoder states run in missions; the music is two of them; all share the output buffer 801F9250.
  - Next idea: find where the stream code (8016420C onwards, callers of 80168A60) keeps the resampler's previous sample. It probably comes from somewhere the HQ overwrite doesn't reach, and that would make the blip at each frame start. Workaround for the user meanwhile: HQMusic=0.
  - **HQ crackle root cause (found 23:30 UTC):** music streams are read by 80164644 (disk-streamed EA-XA) from the resampler 801671B8 (obj+44..56 = its last 4 input samples, copied in front of the new input at 801F9240; data goes to 801F9250 = out). The EA-XA frame decoder 80168828 first stores its predictor history (state+152/156, the game's own last two decoded samples) at cursor[-2]/cursor[-1] and decodes from there. When a call starts on a fresh frame (stash leftover 0 or 1), that is out[-2]/out[-1] = the resampler's saved last samples, which with HQ are the soundtrack's: the game's own samples got back into the music (~7% of calls; harmless without HQ since the values are equal).
  - Fix: native injects at 80168A60 / 80168E80 (inject_native.txt) note out[-2..-1] when the decoder starts and put them back if it changed them while HQ plays for that state (mohf_music.c `mohf_music_pre` / `mohf_music_fixpre`; stubs in host/stubs.c). Linux Arnhem, impulses 32-68 s: 302 -> 41 (HQ off: 36). The Dolphin kit path would need the same two lines in kit/inject.txt (not added: it needs a kit regeneration). Windows build 23:30 UTC, previous exe `mohf_native.2330.exe`. **User confirmed 2026-12-11: crackle gone.**
  - Findings: in missions no AX voices run; the game mixes on the CPU and feeds the mix through the aux return buffer (cmd 04/05 `dl`), so ax.c's voice resampling doesn't touch mission sound. Float-copy matching (ax_float_out) is fine (no stale picks in steady play). No SNDGUARD lines in the 21:10 play log.

- **2026-12-10 (graphics thread):** GX command decoding moved off the game thread ("raw" mode, on by default; `MOHF_GXRAW=0` = old path).
  - The game thread now only frames the FIFO (lengths, vertex formats, draw done, tokens) and passes the raw 32-byte writes to the GX thread (gxthread.c `gxt_raw`, record R_RAW). The GX thread decodes them itself, display lists included (`rcmd`/`rdl`, RAM via new `gxr_ramp` in gx_render.c). Before, every CP/XF/BP inside every display list became a queue record on the game thread (67M CP + 29M BP in 42 s uncapped).
  - Save-state load re-sends the half-arrived command bytes (R_RAWSET). gxfifo.c: `g_raw` skips the gxt_* pushes; BP still calls `gxt_bp_sync` (uncap frame + draw-done/token waits).
  - Gotcha found: holding raw bytes back until a 4 KB record filled let the GX thread fall asleep (Sleep(1)); on 1 core a menu ran 30 fps instead of 60. Now `gxt_flush` publishes every write again, as before.
  - Linux: mission frames 30-35 s identical, batch totals identical; widescreen menus identical (one 27x1 px diff that also differs between two old-path runs: run variance).
  - Windows, same 42 s script, uncapped (`MOHF_MAX_FPS=1000`): old 320 fps (game-thread "graphics" ~288 ms/s) -> raw ~410-420 fps ("graphics" ~130-150). Capped at 144 on 1 core (`MOHF_AFF=1`): same total load (idle ~350 ms/s both), menus 60 fps both. The gain shows wherever the game thread is the limit (2+ cores, high refresh).
  - glq.c: per-second "render: ... gpu X ms/s" line on stderr (GL_TIME_ELAPSED; meaningful only uncapped; `MOHF_GPULOG=0` off). GPU ~3 ms a frame on his PC.
  - claude_run.cmd: `MOHF_AFF=<hex mask>` in claude_env.cmd runs on those cores only. Exe backup: `mohf_native.2039.exe` (before raw mode).
- **2026-12-10 (CPU thread, account 2):** game thread 346 → 229 ms/s at 144 fps in the scripted mission (-34%).
  - optimize_chunks mohf-opt-13: store slow paths out of line (`mohf_wN_slow`; game code 26% smaller) and write-gather stores appended in place (`mohf_wgp_buf/n`).
  - main.c: real clock read at most every 10 us of game time (`g_rc_last`; it was a QueryPerformanceCounter per dispatch); 32-bit divide in advance().
  - PGO: `claude_pgo.cmd` (build folder) builds an instrumented exe (native_obj_pgogen), plays 110 s, merges `native_pgo.profdata`, rebuilds. build_native.py uses that profile automatically when it exists (`MOHF_PGO=0` turns it off). Re-run it after big chunk changes; a stale profile only costs speed.
  - `claude_bench.cmd` + `claude_bench.txt` (exe names): the same 110 s run per exe, logs `bench_<name>.log`.
  - Tried and dropped: removing per-instruction `ctx->pc` stores (1% slower). Measured and skipped: quantised psq fast paths (<0.2%), OS wait replacement (the game thread doesn't spin in missions; interrupt entry in the interpreter is ~4% of slices).
  - Weak-PC bench (claude_bench2.cmd: `start /affinity`, lines "exe mask tag" in claude_bench2.txt), exe of 20:23 UTC, ms/s: 4 cores 143.5 fps, game 254, gx 154; 2 cores 143.8 fps, game 237; 1 core 144.4 fps, game 206 + graphics (GX decode inline) 314, idle 487. The CPU side has headroom; on one core GX decoding is the largest cost.
  - Exes kept: `mohf_native.0842.exe` (before today), `.cpu.exe` (CPU changes + texture merging, no PGO), `.pgo.exe` (= current).
- **2026-12-10 (graphics thread, account 2):**
  - **Texture merging** (gx_render.c / gx_tex.inc / gx_shader.inc; `MOHF_TEXMERGE=0` = old path). When the TEV reads one texture map, a texture change no longer ends the batch: the draw's texture is resolved at draw time (`tex_resolve`) into one of 16 slots per batch; the slot (bit 4 = EFB copy, flipped) rides in GV.idx[6] / attribute 9 .w; slotted fragment shaders pick the sampler with a switch. A texture re-decoded while in the pending batch flushes first. BP 0x30-0x3F (texcoord scales, unused by GL) no longer flush.
  - Result: Linux headless 123 -> 12.5 batches/frame, frames pixel-identical (mission, menus, widescreen). Windows scripted run at 144 fps: 48,000 -> 6,000 batches/s, render thread 122 -> ~90 ms/s.
  - **glq.c:** "render thread" in the perf line now excludes the frame hold and the swap (`glq_swap()` has those). The old ~750 ms/s was mostly waiting for the swap; real GL work is ~90-120 ms/s. Nothing on the graphics side is near saturated on his PC now (game ~340 ms/s, gx thread ~225 ms/s, idle ~550 ms/s at the 144 cap).
  - Remaining flushes: slot full/param conflict (XF 0x129 in the stats = code 597), fog BP 0xEE, genmode BP 0x00, zmode 0x40.
  - **Render-level hooks, step 1** (user chose this over pausing/Vulkan). Measured game-thread profile (Linux, no GL, `-prof` with cpu.pc sampling): GX library (8012A000-80131000) ~12%, command stream (parse/wgp) ~9%. Biggest single game function: 8007D704 (1133 instrs, 6.4% of samples, 10% of FIFO bytes; a world renderer, not yet identified). 8007C320 (2D quad/text emitter, s16 positions) writes 41% of FIFO bytes but costs little CPU.
  - Hottest GX library functions by samples: 8012D828 GXSetChanCtrl 2.1%, 8012DE90 0.8%, 8012F5B8 GXSetTevOrder 0.8% (shadow state only, no FIFO write), 8012E33C 0.7%, 8012F120 0.5%, 8012FF1C 0.5%, 8012C3D0 0.4% (GXBegin is 8012C3C8), 8012D7A4/8012D63C 0.3%, 8012E410 0.4%.
  - Done: `native/gx/gx_hle.c`, native GXSetChanCtrl hooked at 8012D828 (inject_native.txt; check hook at its blr 8012DA08). `MOHF_GXHLE=0` off, `=2` check mode compares with the emulated bytes: 234k calls identical, 0 different; headless GX totals identical with it on. Added gx_hle.c to build_native.py. Windows (PGO build 20:10 UTC), scripted run A/B, mean over the 12 s at 144 fps: MOHF_GXHLE=0 game 288 / gx 202 / render 94 ms/s; on: game 284 / 202 / 94 (about 1%, near noise). It runs 75,000 times a second on Windows (3.08M calls in 40 s).
  - Next: the same pattern for the functions above (transcribe from `native/_dbg/dis.sh START END`; function starts from `native/_dbg/fn.py`; my build/test scripts are there too: b.sh, t.sh, cmp.py), then a direct path that hands state to the renderer without FIFO bytes when the pipe and parser are idle.
  - **gx_hle, step 2:** seven library functions native (GXSetChanCtrl, GXSetChanMatColor/AmbColor tails 8012D7A4/8012D63C, GXCallDisplayList 8012FF1C and GXBegin 8012C3C8 when no dirty state is pending, 8012E33C, 8012F120). Check mode: every compared call identical (about 1.9M calls); headless GX totals and frames identical. **Windows A/B: no gain** (game 290 off vs 304 on, within noise or slightly worse). The cpu.pc-sampled profile was misleading: ctx->pc is only set at stores and calls, so time piles onto functions that store to the pipe. Recompiled library code is already cheap. So gx_hle is now **off by default** (`MOHF_GXHLE=1` on, `=2` check); the hooks stay in place.
  - Lesson for the bigger idea (8007D704, ~6% by host-RIP samples of its chunk): re-writing recompiled code by hand gains little, because it already runs as C. Real game-thread gains need doing less work (skipping or caching), not the same work natively.
  - Exe backup before this: `mohf_native.1604.exe`. My Linux workspace: `$HOME/nbg` (b.sh / t.sh / cmp.py), separate from `$HOME/nb`.

- **2026-12-10 (session B, account 2):**
  - Rebuilt the Linux workspace; added the module_export step to build_linux.sh and build_linux_step.sh.
  - Sound-bank guard logging (host_sndparse / host_sndguard in main.c, hooks in inject_native.txt). Windows build 16:04 UTC; the 08:42 exe is kept as `mohf_native.0842.exe`.

- **2026-12-10 (session A, account 1):**
  - **Widescreen:** scope and HUD rules, F1 overlay, compass card grouping, per-vertex-matrix HUD.
  - **Uncapped:** native uncapped frame rate; AI at 60 Hz.
  - **Clock and display:** real clock; 120 Hz switch.
  - **Sound:** precision, sinc, limiter, 48 kHz float.
  - **Input:** live pad reads when uncapped; DirectInput enumeration on its own thread.
  - **Diagnostics:** native.log.
  - **Fixes:** the freeze (16:1 CPU charge removed; SNDI_gettag guard).
  - **Speed:** psq/fcmp fast paths.
  - The user confirmed: compass fixed, 144 fps, no freeze in a 291 s session.
