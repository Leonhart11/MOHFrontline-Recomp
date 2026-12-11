# Build the native host on Linux: the generated chunks (with native/inject_native.txt applied), native/host and
# native/gx. Expects $HOME/nb with generated/ gx/ abi/ mod/ copied from the build folder, and pristine/ = untouched chunks.
set -e
cd $HOME/nb
R=$HOME/mnt/Recomp/MOHFrontline-Recomp-mouse/native
rm -rf native; cp -r $R native
CH=$(python3 native/apply_inject.py pristine generated/chunks native/inject_native.txt)
for c in $CH; do rm -f obj/${c%.c}.o; done
make -s -j4 -f native/Makefile.chunks
for f in native/host/*.c native/gx/*.c; do gcc -O1 -g -Wall -Wno-unused-function -Wno-misleading-indentation -Wno-unused-variable -std=gnu11 '-DDOLRECOMP_CPU_HEADER="core/cpu.h"' -Igenerated -Igx/include -Iabi -Inative/host -DMOHF_HAVE_FRAME -c $f -o obj/host_$(basename $f .c).o; done
gcc -O1 -g -Wall -Wno-unused-function -std=gnu11 -c $R/../kit/module-src/mod/mohf_frame.c -o obj/host_mohf_frame.o     # the uncapped frame rate
[ -f obj/module_tables.inc ] || python3 mod/gen_module_tables.py generated/generated.h.orig generated/generated_smc.txt generated/main.dol obj/module_tables.inc
[ -f obj/mod_module_export.o ] || gcc -O1 -w -std=gnu11 '-DDOLRECOMP_CPU_HEADER="core/cpu.h"' -DMODULE_GAME_ID=\"GMFE69\" -Igenerated -Igx/include -Iabi -Iobj -c mod/module_export.c -o obj/mod_module_export.o   # staticrecomp_get_module
gcc -no-pie -o host obj/*.o -lpthread -lm -lz -lX11 /usr/lib/x86_64-linux-gnu/libGL.so.1
