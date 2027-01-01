"""render.py TOUR.ev OUT.gif [STILLS-FOLDER] : draw the saved bytes with the terminal library."""
import os,pickle,sys
from PIL import Image,ImageDraw,ImageFont
from tdv import Tdv
ev=pickle.load(open(sys.argv[1],'rb'));out=sys.argv[2]
SPEED=2.0;GAP=.10;FPS=12.5;SW,SH,BAR=960,700,44
stills=sys.argv[3] if len(sys.argv)>3 else None
ev.sort(key=lambda e:e[0])
T=Tdv();font=ImageFont.truetype('/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf',21)
frames=[];durs=[];shots={}
cap='';now=0.;prev=None;shown=-1
def frame():
    im=T.image(3,2).resize((SW,SH),Image.BOX)
    c=Image.new('RGB',(SW,SH+BAR),(0,26,15));c.paste(im,(0,0));d=ImageDraw.Draw(c)
    d.rectangle((0,SH,SW,SH+BAR),fill=(16,20,18));d.text((18,SH+9),cap,font=font,fill=(232,238,234));return c
def emit(until):
    """close the picture that is on the screen: it stays until 'until'"""
    global shown
    if shown<0: shown=0
    d=until-shown
    if d<=0: return
    f=frame()
    if frames and f.tobytes()==frames[-1].tobytes(): durs[-1]+=d
    else: frames.append(f);durs.append(d)
    shown=until
tick=1/FPS
hid=False
for t,x,v in ev:
    if x=='z':
        hid=bool(v);prev=t
        if not hid: T.feed(b'\x1b[2J\x1b[H')
        continue
    if hid:
        if x=='<': T.feed(v)
        prev=t;continue
    g=0 if prev is None else min(t-prev,GAP*SPEED)/SPEED
    prev=t
    if x in '<xct': now+=g
    if now-shown>=tick: emit(now)
    if x=='<': T.feed(v)
    elif x=='x': T.l.s_crossto(*v)
    elif x=='c': T.l.s_crosskey(v,0)
    elif x=='t':
        emit(now+.001);cap=v;now+=.001
    elif x=='h': emit(now);now+=v;emit(now)
    elif x=='s': shots[v]=frame()
emit(now+2)
# the bar chart comes first, so that a still of the file shows something worth seeing
if stills:
    for n,im in shots.items(): im.crop((0,0,SW,SH)).quantize(16).save(os.path.join(stills,n+'.png'),optimize=True)
frames.insert(0,shots.get('bg1',frames[-1]));durs.insert(0,1.2)
pal=Image.new('P',(1,1));st=Image.new('RGB',(SW,(SH+BAR)*4))
for i,k in enumerate((0,len(frames)//3,len(frames)//2,len(frames)-1)): st.paste(frames[k],(0,i*(SH+BAR)))
q=st.quantize(24,method=Image.Quantize.MEDIANCUT)
P=[f.quantize(palette=q,dither=Image.Dither.NONE) for f in frames]
P[0].save(out,save_all=True,append_images=P[1:],duration=[max(20,round(d*100)*10) for d in durs],loop=0,optimize=True,disposal=1)
print(len(frames),'pictures',round(sum(durs),1),'s',os.path.getsize(out)//1024,'kB')
