import bisect,sys,os,collections
syms=[]
for l in open(os.path.expanduser('~/w/syms.txt')):
    p=l.split()
    if len(p)>=3: syms.append((int(p[0],16),p[2]))
syms.sort(); addrs=[a for a,_ in syms]
c=collections.Counter()
L=[int(x,16) for x in open(sys.argv[1])]
for a in L[int(len(L)*float(sys.argv[2]) if len(sys.argv)>2 else 0):]:
    i=bisect.bisect_right(addrs,a)-1; c[syms[i][1] if a>=0x80000000 else 'lowmem']+=1
n=sum(c.values())
for k,v in c.most_common(15): print('%5.1f%% %s'%(100*v/n,k))
