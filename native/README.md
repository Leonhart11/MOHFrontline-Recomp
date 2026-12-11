# Native runtime (no Dolphin)

Goal: run the recompiled game on its own runtime instead of ModernGekko/Dolphin: graphics on a modern GPU
API, audio mixed natively, disc read straight from the extracted files, the PC clock for timing, SDL3 input.

## Status: boots to a mission and renders it (Linux test build)

`host/` boots the recompiled module with no Dolphin at all and runs the game at full speed, headless
(developed on Linux, gcc -O1). It reaches the shell's memory card check screen and draws it every frame
(about 300 draws and 2 frame copies per frame), with the audio microcode's command lists flowing.

What the host does:
- `main.c`: loads the DOL, sets up memory the way the IPL/apploader leave it (globals, FST at the top of
  RAM), runs the module's `dispatch()` with an interpreter fallback, and emulates just enough hardware:
  PI interrupts, VI timing (59.94 Hz retrace interrupts), DI disc commands (reads mapped back to the
  extracted `files/` through the disc's FST), SI (one standard pad), EXI (RTC and SRAM), ARAM and AI DMA,
  the DSP mailbox, the CPU-side GX FIFO and PE draw-done/tokens, the locked cache and its DMA,
  decrementer and timebase.
- `dsp_hle.inc`: the DSP boot ROM handshake and the AX mail protocol.
- `ax.c`: the AX audio microcode's work done natively: voices decoded from ARAM (ADPCM/PCM8/PCM16), resampled,
  enveloped, mixed into main/aux buses (this game uses the older mixer-control layout), aux send/return, output
  to RAM; the audio DMA then hands each 5 ms buffer to the PC (`plat_audio`: waveOut on Windows, `MOHF_WAV=1`
  writes out.wav on Linux).
- `plat_win32.c`: the Windows window (WGL 3.3 core), keyboard/mouse/XInput pad, real-time pacing, audio.
- `gxfifo.c`: the GX command stream parser (CP/XF/BP registers, vertex sizes from the VCD/VAT, display
  lists). The renderer will hang off it.
- `interp.c`: a small PowerPC interpreter for the low-memory exception vectors and the instructions the
  generated code hands back (system registers, mtdec, cache ops).
- `stubs.c`: neutral versions of the enhancement hooks (mouse, uncapped...) for headless runs.

Debug options: `-t <emulated seconds>`, `-press` (taps A/Start from 6 s), `-watch <addr> <len>` (report
writes), `-v`. It writes `mmio.log` (each hardware register the first times it is touched), `dsp.log`
(DSP mail) and `samples.txt` (pc samples; `prof.py samples.txt 0.5` gives a function profile using the
symbols from the disc's `Moh2RelGC.elf`, which has a full symbol table).

Build (Linux): compile the generated chunks with `Makefile.chunks` (from the build folder's `generated`,
`gx`, `abi`, `mod`), then `build_linux.sh`. Run: `host -dol generated/main.dol <game folder with sys/ files/>`.

`gx/` is the renderer (OpenGL 3.3 core, functions loaded at run time):
- `gx_render.c`: CP/XF/BP state, vertex decoding (all formats, direct and indexed), transform, GX lighting
  and texgen on the CPU, the GX viewport mapped to GL clip space, pipeline state (cull, depth, blend,
  scissor), EFB copies (to textures kept on the GPU, to the XFB = a frame) and clears.
- `gx_tex.inc`: every texture format (I4/I8/IA4/IA8/565/5A3/RGBA8/CI4/CI8/CI14/CMPR) with palettes, a cache
  keyed by RAM address and content hash.
- `gx_shader.inc`: a GLSL fragment shader per TEV configuration (stages, all inputs, konst, swap tables,
  compare modes, alpha test).
- `glplat_x11.c`: the Linux test context (Xvfb + Mesa). `-render -dump <from s> <every n frames>` writes
  PNG frames.

Headless with `-press` it goes through the memory card message, the menus, starts a new game and plays
into the first mission (D-Day), rendering menus and the 3D level correctly so far.

## Next

1. Not done in the renderer yet: indirect texturing, fog, lines/points, z-textures, logic ops, EFB peeks,
   EFB copy formats/filters, mipmaps, per-pixel precision details. Compare frames against Dolphin.
2. Memory card (EXI ch0 dev0) for saves.
3. Windows: `build-native.cmd [build folder]` builds `mohf_native.exe` with the kit's clang, loading the kit's
   own game module DLL. Untested so far.
3. Audio: run the AX command lists natively (voice mixing, ADPCM, the music streams) and output with SDL3.
4. Windows build with the user's llvm-mingw, SDL3 window/input, the enhancements wired back in.
