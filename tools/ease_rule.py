# Steady patterns (camera 1,2 / sky 1,0 / train 2 and 7 px) through the moving-average
# easing with and without the "room for the next step" rule; prints picture-to-picture
# moves at 240 (4x px). python3 tools/ease_rule.py
import os
EASE_N,EASE_MAX,MAXS=4,10,8
class M:
    def __init__(s): s.x=s.d0=s.v=0.0; s.h=[0.0]*EASE_MAX; s.valid=False
def ease(m,d,win,fix):
    if not m.valid:
        m.x=0; m.d0=-d*(win-1)/2 if d else 0; m.h=[d]*EASE_MAX; m.valid=True
    else: m.d0+=m.v
    m.x+=d; m.h=m.h[1:]+[d]; avg=sum(m.h[-win:])/win
    e=m.x-m.d0; v=avg
    v=min(max(v,0),e) if e>=0 else max(min(v,0),e)
    lim=MAXS
    if fix: lim=MAXS-max(abs(m.h[-1]),abs(m.h[-2]))   # room for next frame's step
    if e-v>lim: v=e-lim
    if e-v<-lim: v=e+lim
    m.v=v
def run(steps,win,fix,clampv=8):
    m=M();game=0;shown=[]
    for d in steps:
        game+=d; ease(m,d,win,fix)
        for ph in (0,.25,.5,.75):
            off=max(-clampv,min(clampv,m.x-(m.d0+m.v*ph))); shown.append(game-off)
    st=[round((b-a)*4,2) for a,b in zip(shown,shown[1:])]
    return st
pats={'camera 1,2':[0]*12+[1,2]*40,'sky 1,0':[1,0]*40,'mid 2':[2]*80,'ground 7':[7]*80,'stop':[1,2]*30+[0]*20}
for win in (8,10):
  for fix in (0,1):
    print(f"win {win} fix {fix}")
    for k,p in pats.items():
        s=run(p,win,fix); tail=s[-16:] if k!='stop' else s[-110:-50]
        print(f"   {k:11s} max jump {max(tail):5.2f} min {min(tail):5.2f}  {tail[:12] if k!='stop' else ''}")
