import glob,re,sys,statistics as st
import os
# Replays every scroll log in a folder through NG2's old easing and NG1's moving
# average (EASE_ON=3 Softest+, 2 Softest): camera trail and speed changes.
# python3 tools/ease_sim.py build-play/diagnostics/measure
EASE_ON=int(os.environ.get("EASE_ON","3"))
EASE_N,EASE_MAX,GAIN,MAXS=4,10,0.15,8
def wrap(d,s):
    d%=s
    return d-s if d>=s//2 else d
def step_x(d):
    a,b=wrap(d,512),wrap(d,256); return b if abs(b)<abs(a) else a
class M:
    def __init__(s): s.x=s.d0=s.v=0.0; s.h=[0.0]*EASE_MAX; s.valid=False; s.run=0.0
def ease_old(m,d,jump):
    if jump or not m.valid:
        m.x=0; m.d0=0 if jump else -d; m.h=[0 if jump else d]*EASE_MAX; m.valid=True
        if jump: m.v=0; return
    else: m.d0+=m.v
    m.x+=d; m.h=m.h[1:]+[d]; avg=sum(m.h[-EASE_N:])/EASE_N
    e=m.x-m.d0; v=avg+GAIN*(e-avg)
    v=min(max(v,0),e) if e>=0 else max(min(v,0),e)
    if e-v>MAXS: v=e-MAXS
    if e-v<-MAXS: v=e+MAXS
    m.v=v
def ease_new(m,d,jump,on=EASE_ON):
    win={3:10,2:8,1:6}.get(on,EASE_N)
    if jump or not m.valid:
        m.x=0; m.d0=0
        sp=abs(d) if on else (1.5 if abs(d)<=2 else abs(d))
        m.h=[0 if (jump or d==0) else (sp if d>0 else -sp)]*EASE_MAX
        if on and not jump: m.d0=-d*(win-1)/2
        m.valid=True
        if jump: m.v=0; return
    else:
        m.d0+=m.v
    m.x+=d; m.h=m.h[1:]+[d]; avg=sum(m.h[-win:])/win
    if all(h!=0 and (h>0)==(m.h[-1]>0) for h in m.h[-EASE_N:]) and not jump: m.run=abs(sum(m.h[-EASE_N:])/EASE_N)
    e=m.x-m.d0; v=avg if on else avg+GAIN*(e-avg)
    v=min(max(v,0),e) if e>=0 else max(min(v,0),e)
    if e-v>MAXS: v=e-MAXS
    if e-v<-MAXS: v=e+MAXS
    m.v=v
res={}
for name,fn in (('old4',ease_old),('softest+',ease_new)):
    trail=[];clamp=0;dv=[];frames=0;bandframes=0;camtrail=[]
    for f in sorted(glob.glob(sys.argv[1]+'/*.scroll')):
        prev={};pm={};pv={}
        for l in open(f):
            if l.startswith('#'): prev={};pm={};continue
            p=l.split()
            bands=[t for t in p[4:] if re.match(r'^\d+:(\d+,\d+|off)$',t)]
            if len(bands)>=9 or not bands: prev={};pm={};continue
            cur={};ms={}
            big=None;most=-1
            starts=[int(t.split(':')[0]) for t in bands]
            for i,t in enumerate(bands):
                y0,v=t.split(':')
                if v=='off': continue
                y0=int(y0);x=int(v.split(',')[0]);cur[y0]=x
                y1=starts[i+1] if i+1<len(starts) else 240
                if y1-y0>most: most=y1-y0;big=y0
                m=pm.get(y0) or M()
                if y0 in prev:
                    d=step_x(x-prev[y0]); j=abs(d)>MAXS
                    fn(m,0 if j else d,j)
                elif name!='old4': fn(m,0,False)   # new band starts at rest
                ms[y0]=m
                if m.valid:
                    e=m.x-m.d0; trail.append(abs(e)); bandframes+=1
                    if abs(e)>MAXS-0.01: clamp+=1
                    if y0==big: camtrail.append(abs(e))
                    if y0 in pv and y0==big: dv.append(abs(m.v-pv[y0]))
            pv={k:m.v for k,m in ms.items()}
            prev=cur;pm=ms;frames+=1
    q=st.quantiles(camtrail,n=100)
    print(f"{name:9s} frames {frames}  camera trail p50 {q[49]:.2f} p99 {q[98]:.2f} max {max(camtrail):.2f}  | all bands at 8px clamp {clamp} of {bandframes}  | camera speed change mean {st.mean(dv):.3f} p99 {st.quantiles(dv,n=100)[98]:.3f}")
