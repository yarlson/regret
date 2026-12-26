"""Every rewound frame must equal its forward twin. usage: roundtrip.py LOG..."""
import re,sys
d={}
for p in sys.argv[1:]:
    last=None; rng=re.search(r'_(\d+)_(\d+)\.',p); a,b=int(rng[1]),int(rng[2])
    seen={int(m[1]):m[2] for l in open(p,errors='replace') for m in re.finditer(r'frame-sha256 (\d+) ([0-9a-f]{64})',l)}
    if seen and min(seen)<a: seen={k+a:v for k,v in seen.items()}   # clip-relative numbering
    for i in range(a,b):
        last=seen.get(i,last); d[i]=last
def tape(f):
    if f<2460: return 1920-(f-2310)*4
    if f<2580: return 1320-(f-2460)*3
    if f<2880: return 960-(f-2580)*2
    return 360-(f-2880)*3
cuts={240,360,840,960,1080,1320,1680}
bad=[];edge=0;ok=0
for f in range(2311,3000):
    w=tape(f)
    if w in cuts: edge+=1; continue
    if d.get(f) and d[f]==d.get(w): ok+=1
    else: bad.append((f,w))
print(f'exact {ok}/{ok+len(bad)}, on-cut frames skipped {edge}, distinct forward pictures {len({d[i] for i in range(1920) if d.get(i)})}, mismatches {bad[:12]}')
sys.exit(bool(bad))
