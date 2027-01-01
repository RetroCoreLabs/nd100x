"""record.py ND100X FOLDER OUT.ev : one unbroken session on nd100x, every byte saved with its time.

Start, PED, LED on the ND-5000, S3-CONFIG, NOTIS-WP, NOTIS-BG, NOTIS-DRAW. See README.md for what FOLDER holds.
Events: '<' bytes from the machine, 't' caption, 'h' seconds to hold the picture, 's' name of a still, 'x' and 'c' cross
of the graphics board, 'z' 1 and 0 = not shown from here to there."""
import os,subprocess,threading,time,pickle,sys
from tdv import Tdv
EXE=os.path.abspath(sys.argv[1]);FOLDER=os.path.abspath(sys.argv[2]);OUT=os.path.abspath(sys.argv[3])
ev=[];lock=threading.Lock();T=Tdv();last=[time.time()];log=[]
P=subprocess.Popen([EXE,'--pipe','--config=m.ini','--boot=smd'],stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.DEVNULL,bufsize=0,cwd=FOLDER)
def pump():
    while 1:
        d=P.stdout.read(512)
        if not d: return
        with lock: ev.append((time.time(),'<',d));r=T.feed(d);last[0]=time.time();log.append(d.decode('latin1'))
        if r: P.stdin.write(r)
threading.Thread(target=pump,daemon=True).start()
def mark(x,v): ev.append((time.time(),x,v))
def quiet(q=.6,limit=30):
    t=time.time()
    while time.time()-max(last[0],t)<q:
        if time.time()-t>limit: print('still busy after',limit,'s');break
        time.sleep(.02)
def until(s,limit=60,q=.4):
    t=time.time()
    while s not in ''.join(log):
        if time.time()-t>limit: print('NOT SEEN',s);break
        time.sleep(.03)
    quiet(q)
def raw(s,q=.6,hold=0,limit=30):
    log.clear();P.stdin.write(s.encode('latin1'));quiet(q,limit)
    if hold: mark('h',hold)
def typ(s,q=.6,hold=0,limit=60,wait=None):
    for c in s: P.stdin.write(c.encode('latin1'));log.clear() if c=='\r' else None;time.sleep(.055)
    until(wait,limit) if wait else quiet(q,limit)
    if hold: mark('h',hold)
def cap2(x,v): mark(x,v)
def cap(s): mark('t',s)
def text(): 
    with lock: return T.text()
def shot(n): mark('s',n)
def cross(x,y,hold=.5):
    t=time.time()
    while not T.l.s_cross() and time.time()-t<8: time.sleep(.03)
    mark('h',hold)
    with lock: T.l.s_crossto(x,y);mark('x',(x,y))
    mark('h',hold)
    with lock: T.l.s_crosskey(32,0);r=T.feed(b'');mark('c',32)
    P.stdin.write(r);log.clear();last[0]=time.time()
HOME='\x1d';EXIT='\x1b[48_';HELP='\x1b[46_';PGDN='\x1b[32_';DRAW='\x1b[45_'
def login(u,first=False):
    if not first: typ('LOG\r',q=1.2)
    raw('\x1b',q=.4);until('ENTER',10);typ(u+'\r',q=.5);raw('\r',q=.8);raw('SET-TERMINAL-TYPE ,93\r',q=.6,hold=.3)
def run():
    cap('SINTRAN III/VSX-500 starts on nd100x');until('RUNNING',50);until('initiated and started',25,q=1.5);mark('h',1)
    shot('boot');cap2('z',1)   # off camera: the ND-5000 is set up at its first use
    raw('\x1b',q=.4);until('ENTER',10);raw('SYSTEM\r\r',q=1)
    until('OK',20,q=1);raw('SET-TERMINAL-TYPE ,93\r',q=1)
    for i in range(5):
        raw('ND-500\r',q=.5);until('ND-5000:',60,q=1.5);raw('EXIT\r',q=.5);until('@',60,q=1)
        raw('ND LED CHAT:PLNC\r',q=12,limit=60);r=''.join(log)
        if 'lines read' in r: raw(EXIT,q=2);print('ND-5000 ready, try',i,flush=True);break
        print('not ready',i,repr(r[-120:]),flush=True);time.sleep(4)
    else: raise SystemExit('ND-5000 never ready')
    raw('LOG\r',q=2);cap2('z',0)
    login('SYSTEM',True)
    cap('PED: editing a command file');typ('PED-ENG-J CHATTS:MODE\r',wait='PED:',q=1.2,hold=1);quiet(1.2)
    raw('\r',q=.4)
    for i in range(6): raw('\n',q=.15)
    typ('@cc Edited with PED on an emulated ND-100.',q=.6,hold=1.2);shot('ped')
    raw(EXIT,q=.8,hold=.8);typ('N',q=1.2,hold=.4)
    cap('LED on the ND-5000: a PLANC program');typ('ND LED CHAT:PLNC\r',wait='lines read',q=1,hold=1);quiet(1)
    typ('MOVE-TO\r',q=.8);typ('Main.%d\r'%264,q=1,hold=1.2);shot('led')
    for i in range(4): raw(PGDN,q=.5,hold=.7)
    cap('LED: the built-in help');raw(HELP,q=1,hold=1.5);shot('ledhelp')
    for i in range(3): raw(PGDN,q=.6,hold=1)
    raw(HELP,q=.8,hold=.5);raw(EXIT,q=1.5,hold=.4)
    if '(Y/N)' in text(): typ('N',q=1.2)
    cap('S3-CONFIG: the settings of SINTRAN III');typ('S3-CONFIG-E01\r',wait='CONFIG:',q=1,hold=.8);quiet(.8)
    for i,c in enumerate('BILSXNVDHP'):
        raw(c,q=.3,hold=.25);raw('\r',q=.7,hold=1 if i<6 else .8);shot('s3'+c);print('S3',c,text().split('\n')[9][:60]);raw(HOME if c=='P' else '.',q=.6)
    raw('E',q=.3,hold=.3);raw('\r',q=1.2,hold=.3);print(text()[-60:])
    if '(Y,N)' in text(): raw('N',q=.5);raw('\r',q=1.2,hold=.3);print('left:',text().rstrip()[-40:])
    login('NOTIS')
    cap('NOTIS-WP: word processing');typ('NOTIS-WP-EN\r',q=3,hold=.8)
    raw('D',q=.5);raw('F',q=.8);typ('WP-EX-1-EN-N04:TEXT\r',wait='lines fetched',q=1,hold=1.2)
    raw(HOME,q=.5)
    for i in range(3): raw('\n',q=.15)
    typ('Written with NOTIS-WP, on an emulated ND-100.',q=.8,hold=1.2);shot('wp')
    raw(PGDN,q=.8,hold=1)
    raw(EXIT,q=1.2,hold=.6);print(text()[:200])
    if '(Y/N)' in text(): typ('N',q=1.5,hold=.3)
    cap('NOTIS-BG: business graphics');typ('NOTIS-BG\r',q=3,hold=.4)
    first=True
    for c,d,n in(('BG-EX01-EN-C04:CDBG','BG-EX02-EN-C04:DABG','bg1'),('BG-EX03-EN-C04:CDBG','BG-EX04-EN-C04:DABG','bg2')):
        for f in(c,d):
            raw('A',q=.5);raw('F',q=.6)
            if first: typ('SINTRAN\r',q=.3);typ('NOTIS\r',q=.3);first=False
            else: raw('\r',q=.3);raw('\r',q=.3);raw('\x7f'*27,q=.4)
            typ(f+'\r',q=1.2,hold=.6)
        raw(DRAW,q=.7)
        for i in range(5): raw('\r',q=.4)
        raw('\r',q=6,hold=2.5,limit=40);shot(n);raw('\r',q=1)
    raw(EXIT,q=1.2,hold=.3)
    if '(Y/N)' in text(): typ('N',q=1.5)
    cap('NOTIS-DRAW: drawings and symbols');typ('NOTIS-DRAW-B\r',q=3,hold=.6)
    raw('L',q=.4);raw('V',q=.8);raw('\r',q=3,hold=3);shot('draw');raw(' ',q=1.5)
    raw('L',q=.4);raw('F',q=.8,hold=.3);typ('BUTTERFLY\r',q=1.2);cross(330,190);quiet(1.5);mark('h',2.5);shot('draw2')
try: run()
finally: pickle.dump(ev,open(OUT,'wb'));P.kill();P.wait();print('done',round(time.time()-ev[0][0]),'s',len(ev))
