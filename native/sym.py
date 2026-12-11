import bisect,sys
syms=[]
for l in open('/sessions/'+__import__('os').environ['USER']+'/w/syms.txt') if False else open(__import__('os').path.expanduser('~/w/syms.txt')):
    p=l.split()
    if len(p)>=3: syms.append((int(p[0],16),p[2]))
syms.sort(); addrs=[a for a,_ in syms]
for x in sys.argv[1:]:
    a=int(x,16); i=bisect.bisect_right(addrs,a)-1; print(x, syms[i][1], hex(a-syms[i][0]))
