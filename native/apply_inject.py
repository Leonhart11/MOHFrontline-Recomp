"""Insert the native host's own hooks (native/inject_native.txt, same format as kit/inject.txt:
'<hex addr> <C statement>') into the generated chunks, the way DolRecomp applies kit/inject.txt.
usage: apply_inject.py <pristine chunks dir> <output chunks dir> <inject file>   (prints changed chunks)"""
import sys, os, glob, shutil
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import optimize_chunks
src, dst, inj = sys.argv[1:4]
lines = [l.rstrip('\n') for l in open(inj) if l[:1] in '0123456789ABCDEFabcdef']
by_addr = {}
for l in lines:
    a, code = l.split(' ', 1); by_addr.setdefault(a.upper(), []).append(code)
want = set(by_addr)
changed = set()
for f in sorted(glob.glob(os.path.join(src, '*.c'))):
    name = os.path.basename(f); s = open(f).read(); hit = False
    for a in list(want):
        k = s.find('    // %s:' % a)
        if k >= 0:
            s = s[:k] + ''.join('    /* native inject */ %s\n' % c for c in by_addr[a]) + s[k:]; want.discard(a); hit = True
    s = optimize_chunks.chunk(s)
    out = os.path.join(dst, name)
    old = open(out).read() if os.path.exists(out) else None
    if old != s:
        open(out, 'w').write(s); changed.add(name)
# the chunks include "../generated.h": a patched copy next to the output chunks takes precedence
gh_out = os.path.join(dst, '..', 'generated.h')
gh_src = os.path.join(src, '..', 'generated.h')
if not os.path.exists(gh_src) or (os.path.exists(gh_out) and os.path.samefile(gh_src, gh_out)):
    gh_src = gh_out + '.orig'
    if not os.path.exists(gh_src): shutil.copyfile(gh_out, gh_src)
gs = optimize_chunks.header(open(gh_src).read())
if not os.path.exists(gh_out) or open(gh_out).read() != gs:
    open(gh_out, 'w').write(gs); changed.update(os.path.basename(f) for f in glob.glob(os.path.join(src, '*.c')))
if want: print('NOT FOUND:', ' '.join(sorted(want)), file=sys.stderr)
print(' '.join(sorted(changed)))
