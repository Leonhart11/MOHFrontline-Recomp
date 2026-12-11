# incremental Linux build in <180 s steps: run repeatedly until it prints LINKED
set -e
cd $HOME/nb
R=$HOME/mnt/Recomp/MOHFrontline-Recomp-mouse/native
if [ "$1" = sync ]; then rm -rf native; cp -r $R native; CH=$(python3 native/apply_inject.py pristine generated/chunks native/inject_native.txt); for c in $CH; do rm -f obj/${c%.c}.o; done; echo synced; exit 0; fi
timeout 160 make -s -j4 -f native/Makefile.chunks || { echo "make not finished: $(ls obj | wc -l) objs"; exit 0; }
for f in native/host/*.c native/gx/*.c; do o=obj/host_$(basename $f .c).o; [ $o -nt $f ] || gcc -O1 -g -Wall -Wno-unused-function -Wno-misleading-indentation -Wno-unused-variable -std=gnu11 '-DDOLRECOMP_CPU_HEADER="core/cpu.h"' -Igenerated -Igx/include -Iabi -Inative/host -DMOHF_HAVE_FRAME -c $f -o $o; done
gcc -O1 -g -Wall -Wno-unused-function -std=gnu11 -c $R/../kit/module-src/mod/mohf_frame.c -o obj/host_mohf_frame.o
[ -f obj/module_tables.inc ] || python3 mod/gen_module_tables.py generated/generated.h.orig generated/generated_smc.txt generated/main.dol obj/module_tables.inc
[ -f obj/mod_module_export.o ] || gcc -O1 -w -std=gnu11 '-DDOLRECOMP_CPU_HEADER="core/cpu.h"' -DMODULE_GAME_ID=\"GMFE69\" -Igenerated -Igx/include -Iabi -Iobj -c mod/module_export.c -o obj/mod_module_export.o   # staticrecomp_get_module
gcc -no-pie -o host obj/*.o -lpthread -lm -lz -lX11 /usr/lib/x86_64-linux-gnu/libGL.so.1
echo LINKED
