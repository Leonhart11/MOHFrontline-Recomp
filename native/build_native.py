"""Build mohf_native.exe on Windows with the kit's own clang and Python: the recompiled game (the generated
chunks and the kit's enhancement hooks, compiled straight into the exe, no DLL) plus the native host.
usage: <build>\\tools\\python\\python.exe build_native.py [build folder]
Objects are kept in <build>\\native_obj, so later builds only recompile what changed."""
import os, sys, glob, subprocess, concurrent.futures, time

here = os.path.dirname(os.path.abspath(__file__))
build = sys.argv[1] if len(sys.argv) > 1 else r"E:\Recomps\MOHFrontline-Recomp-v0.2.4-windows-x64\build\MOHFrontline-Recomp"
B = os.path.join(build, "build")
clang = os.path.join(build, "tools", "llvm-mingw", "bin", "clang.exe")
py = sys.executable
# MOHF_PGO_GEN=1: an instrumented build for a fresh profile (claude_pgo.cmd), in its own object folder and exe
pgo_gen = os.environ.get("MOHF_PGO_GEN") == "1"
objdir = os.path.join(build, "native_obj_pgogen" if pgo_gen else "native_obj")
os.makedirs(objdir, exist_ok=True)
if not os.path.exists(clang):
    sys.exit("no clang at " + clang)

tables = os.path.join(objdir, "module_tables.inc")
if not os.path.exists(tables):
    subprocess.run([py, "-I", os.path.join(B, "mod", "gen_module_tables.py"), os.path.join(B, "generated", "generated.h"),
                    os.path.join(B, "generated", "generated_smc.txt"), os.path.join(B, "generated", "main.dol"), tables], check=True)

common = ["-std=gnu11", "-w", '-DDOLRECOMP_CPU_HEADER="core/cpu.h"', '-DMODULE_GAME_ID="GMFE69"', "-DgGMFE69_recomp_EXPORTS",
          "-I" + os.path.join(B, "generated"), "-I" + os.path.join(B, "gx", "include"), "-I" + os.path.join(B, "abi"),
          "-I" + objdir, "-I" + os.path.join(here, "host"), "-I" + os.path.join(B, "generated", "chunks")]
# the kit's mod code from this repository (kit/module-src/mod, the source of the build folder's copy), so changes
# made here (e.g. the settings setters the native settings screen uses) are built without rebuilding the kit
MOD = os.path.join(here, "..", "kit", "module-src", "mod")
if not os.path.exists(os.path.join(MOD, "mohf_settings.c")): MOD = os.path.join(B, "mod")
# the native host's own hooks (inject_native.txt) go into copies of the chunks; unchanged copies keep their dates
nchunks = os.path.join(objdir, "chunks"); os.makedirs(nchunks, exist_ok=True)
subprocess.run([py, "-I", os.path.join(here, "apply_inject.py"), os.path.join(B, "generated", "chunks"), nchunks,
                os.path.join(here, "inject_native.txt")], check=True, stdout=subprocess.DEVNULL)
game = sorted(glob.glob(os.path.join(nchunks, "*.c"))) + \
       [os.path.join(B, "gx", "src", "core", f) for f in os.listdir(os.path.join(B, "gx", "src", "core")) if f.endswith(".c")] + \
       [os.path.join(MOD, f) for f in ("module_export.c", "mohf_mouse.c", "mohf_prof.c", "mohf_frame.c", "mohf_settings.c", "mohf_music.c")
        if os.path.exists(os.path.join(MOD, f))]
host = [os.path.join(here, "host", f) for f in ("main.c", "interp.c", "gxfifo.c", "ax.c", "plat_win32.c", "menu.c", "input_win32.c", "gxthread.c", "prompts.c")] + [os.path.join(here, "gx", f) for f in ("gx_render.c", "glq.c", "gx_hle.c")]
deps = glob.glob(os.path.join(here, "host", "*.h")) + glob.glob(os.path.join(here, "host", "*.inc")) + glob.glob(os.path.join(here, "gx", "*"))

def obj_of(src):
    return os.path.join(objdir, os.path.basename(os.path.dirname(src)) + "_" + os.path.basename(src)[:-2] + ".o")
def build_one(args):
    src, opt, is_host = args
    o = obj_of(src)
    newest = max([os.path.getmtime(src)] + ([os.path.getmtime(d) for d in deps] if is_host else []))
    if os.path.exists(o) and os.path.getmtime(o) >= newest:
        return o, None
    r = subprocess.run([clang, opt, *([] if is_host else pgo), *common, "-c", src, "-o", o], capture_output=True, text=True)
    return o, (r.stderr if r.returncode else None)

# the game code as the kit builds it: -O3 with the kit's profile (PGO), so hot paths are laid out the same
prof = os.path.normpath(os.path.join(build, "..", "..", "kit", "profile", "merged.profdata"))
# a profile measured on this native build (claude_pgo.cmd writes it) is used instead of the kit's, which was measured
# on the chunks before the native post-processing and no longer fits them
native_prof = os.path.join(build, "native_pgo.profdata")
if os.path.exists(native_prof): prof = native_prof
game_opt = "-O3"
pgo = ["-fprofile-use=" + prof.replace("\\", "/"), "-Wno-profile-instr-unprofiled", "-Wno-profile-instr-out-of-date"] if os.path.exists(prof) else []
# the kit's profile was made from the chunks before the native post-processing: measured on the game thread it now costs
# about 6% (160 -> 150 ms a second in play), so it is left out unless MOHF_PGO=1. MOHF_MARCH=<-march value> targets newer
# CPUs (x86-64-v2 measured no faster); MOHF_GAME_OPT overrides -O3.
if os.environ.get("MOHF_PGO") != "1" and not (prof == native_prof and os.environ.get("MOHF_PGO") != "0"): pgo = []
if pgo_gen: pgo = ["-fprofile-instr-generate"]
if os.environ.get("MOHF_GAME_OPT"): game_opt = os.environ["MOHF_GAME_OPT"]
if os.environ.get("MOHF_MARCH"): common = common + ["-march=" + os.environ["MOHF_MARCH"]]
stamp = os.path.join(objdir, "flags.txt"); flags = " ".join([game_opt] + pgo + common)
if not os.path.exists(stamp) or open(stamp).read() != flags:
    for o in glob.glob(os.path.join(objdir, "*.o")): os.remove(o)
    open(stamp, "w").write(flags)
print("game code: %s%s" % (game_opt, " instrumented for a profile" if pgo_gen else (" with the profile " + prof) if pgo else " (no profile)"), flush=True)
jobs = [(s, game_opt, False) for s in game] + [(s, "-O2", True) for s in host]
start = time.time(); objs = []; done = 0
print("compiling %d files (only changed ones; the first build takes several minutes)" % len(jobs), flush=True)
with concurrent.futures.ThreadPoolExecutor(os.cpu_count() or 4) as pool:
    for o, err in pool.map(build_one, jobs):
        if err:
            sys.exit("compile failed for %s:\n%s" % (o, err[-4000:]))
        objs.append(o); done += 1
        if done % 25 == 0: print("  %d/%d  %.0fs" % (done, len(jobs), time.time() - start), flush=True)
rsp = os.path.join(objdir, "link.rsp")
open(rsp, "w").write("\n".join('"%s"' % o.replace("\\", "/") for o in objs) + "\n")
out = os.path.join(build, "mohf_native_pgogen.exe" if pgo_gen else "mohf_native.exe")
r = subprocess.run([clang, *(["-fprofile-instr-generate"] if pgo_gen else []), "-o", out, "@" + rsp, "-luser32", "-lgdi32", "-lwinmm", "-lole32", "-lopengl32", "-ldinput8", "-ldxguid", "-lcomctl32"])
if r.returncode: sys.exit("link failed")
print("built %s in %.0fs" % (out, time.time() - start))
