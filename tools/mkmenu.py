#!/usr/bin/env python3
"""The look of the menus: makes menuart.h (colours, two fonts, the buttons, the titles, the click). The buttons are drawn here
after the Saturn's pad. The frame (in the colours of an NES controller), the boxes and all text are drawn by ui.c.
Run it by hand after a change (the Makefile does not): python3 tools/mkmenu.py
With a file name behind it, a picture of what is in menuart.h is written there too (needs Pillow)."""
import math, os, sys
FONT = r"""
A .##. #..# #..# #### #..# #..# #..# ....
B ###. #..# #..# ###. #..# #..# ###. ....
C .### #... #... #... #... #... .### ....
D ###. #..# #..# #..# #..# #..# ###. ....
E #### #... #... ###. #... #... #### ....
F #### #... #... ###. #... #... #... ....
G .### #... #... #.## #..# #..# .### ....
H #..# #..# #..# #### #..# #..# #..# ....
I ### .#. .#. .#. .#. .#. ### ...
J ..## ...# ...# ...# ...# #..# .##. ....
K #..# #..# #.#. ##.. #.#. #..# #..# ....
L #... #... #... #... #... #... #### ....
M #...# ##.## #.#.# #.#.# #...# #...# #...# .....
N #...# ##..# ##..# #.#.# #..## #..## #...# .....
O .##. #..# #..# #..# #..# #..# .##. ....
P ###. #..# #..# ###. #... #... #... ....
Q .##. #..# #..# #..# #..# #.#. .#.# ....
R ###. #..# #..# ###. #.#. #..# #..# ....
S .### #... #... .##. ...# ...# ###. ....
T ##### ..#.. ..#.. ..#.. ..#.. ..#.. ..#.. .....
U #..# #..# #..# #..# #..# #..# .##. ....
V #...# #...# #...# #...# .#.#. .#.#. ..#.. .....
W #...# #...# #...# #.#.# #.#.# ##.## #...# .....
X #...# #...# .#.#. ..#.. .#.#. #...# #...# .....
Y #...# #...# .#.#. ..#.. ..#.. ..#.. ..#.. .....
Z #### ...# ..#. .#.. .#.. #... #### ....
a .... .... .##. ...# .### #..# .### ....
b #... #... ###. #..# #..# #..# ###. ....
c ... ... .## #.. #.. #.. .## ...
d ...# ...# .### #..# #..# #..# .### ....
e .... .... .##. #..# #### #... .### ....
f .## #.. ##. #.. #.. #.. #.. ...
g .... .... .### #..# #..# .### ...# .##.
h #... #... ###. #..# #..# #..# #..# ....
i # . # # # # # .
j .# .. .# .# .# .# .# #.
k #... #... #..# #.#. ##.. #.#. #..# ....
l # # # # # # # .
m ..... ..... ##.#. #.#.# #.#.# #.#.# #.#.# .....
n .... .... ###. #..# #..# #..# #..# ....
o .... .... .##. #..# #..# #..# .##. ....
p .... .... ###. #..# #..# ###. #... #...
q .... .... .### #..# #..# .### ...# ...#
r ... ... #.# ##. #.. #.. #.. ...
s .... .... .### #... .##. ...# ###. ....
t .#. .#. ### .#. .#. .#. .## ...
u .... .... #..# #..# #..# #..# .### ....
v ..... ..... #...# #...# .#.#. .#.#. ..#.. .....
w ..... ..... #...# #...# #.#.# #.#.# .#.#. .....
x ..... ..... #...# .#.#. ..#.. .#.#. #...# .....
y .... .... #..# #..# #..# .### ...# .##.
z .... .... #### ..#. .#.. #... #### ....
0 .##. #..# #..# #..# #..# #..# .##. ....
1 .# ## .# .# .# .# .# ..
2 .##. #..# ...# ..#. .#.. #... #### ....
3 ###. ...# ...# .##. ...# ...# ###. ....
4 #..# #..# #..# #### ...# ...# ...# ....
5 #### #... ###. ...# ...# #..# .##. ....
6 .##. #... #... ###. #..# #..# .##. ....
7 #### ...# ...# ..#. ..#. .#.. .#.. ....
8 .##. #..# #..# .##. #..# #..# .##. ....
9 .##. #..# #..# .### ...# ...# .##. ....
SP ... ... ... ... ... ... ... ...
! # # # # # . # .
" #.# #.# ... ... ... ... ... ...
# .#.#. .#.#. ##### .#.#. ##### .#.#. .#.#. .....
$ ..#.. .#### #.#.. .###. ..#.# ####. ..#.. .....
% ##..# ##..# ...#. ..#.. .#... #..## #..## .....
& .##.. #..#. #.#.. .#... #.#.# #..#. .##.# .....
' # # . . . . . .
( .# #. #. #. #. #. .# ..
) #. .# .# .# .# .# #. ..
* ..... ..#.. #.#.# .###. #.#.# ..#.. ..... .....
+ ..... ..... ..#.. ..#.. ##### ..#.. ..#.. .....
, .. .. .. .. .. .. .# #.
- ... ... ... ... ### ... ... ...
. . . . . . . # .
/ ...# ...# ..#. ..#. .#.. .#.. #... #...
: . . # . . . # .
; .. .. .# .. .. .. .# #.
< ...# ..#. .#.. #... .#.. ..#. ...# ....
= .... .... #### .... #### .... .... ....
> #... .#.. ..#. ...# ..#. .#.. #... ....
? .##. #..# ...# ..#. .#.. .... .#.. ....
@ .###. #...# #.### #.#.# #.### #.... .###. .....
[ ## #. #. #. #. #. ## ..
\ #... #... .#.. .#.. ..#. ..#. ...# ...#
] ## .# .# .# .# .# ## ..
^ .#. #.# ... ... ... ... ... ...
_ .... .... .... .... .... .... .... ####
` #. .# .. .. .. .. .. ..
{ ..# .#. .#. #.. .#. .#. ..# ...
| # # # # # # # #
} #.. .#. .#. ..# .#. .#. #.. ...
~ ..... ..... .#... #.#.# ...#. ..... ..... .....
"""
FT={}
for l in FONT.strip().split("\n"):
    q=l.rstrip().split(' '); assert len(q)==9 and len({len(r) for r in q[1:]})==1,l
    FT[' ' if q[0]=='SP' else q[0]]=[len(q[1]),[sum(1<<i for i,k in enumerate(r) if k=='#') for r in q[1:]]]
assert len(FT)==95
far=lambda a,b,f: tuple(a[i]+(b[i]-a[i])*f for i in range(3))
# ---- smooth drawing: lines of a round pen, 4 x 4 looks at each dot ----
def dist(px,py,l):
    b=1e9
    for (x1,y1),(x2,y2) in zip(l,l[1:]):
        dx,dy=x2-x1,y2-y1; n=dx*dx+dy*dy; t=0 if n==0 else max(0,min(1,((px-x1)*dx+(py-y1)*dy)/n)); b=min(b,math.hypot(px-x1-t*dx,py-y1-t*dy))
    return b
def cover(x,y,lines): return sum(any(dist(x+(i+.5)/4,y+(j+.5)/4,l)<=pen/2 for pen,l in lines) for i in range(4) for j in range(4))/16
def bent(pts,r):
    """a line through pts; the corners without a mark are round, r wide at most. pts: (x, y, sharp); closed if the first is the last"""
    if len(pts)<3: return [p[:2] for p in pts]
    n=len(pts); closed=pts[0][:2]==pts[-1][:2]; o=[]
    for i,(x,y,s) in enumerate(pts):
        if (i in(0,n-1) and not closed) or s: o.append((x,y)); continue
        a=pts[i-1] if i else pts[-2]; b=pts[i+1] if i<n-1 else pts[1]
        da,db=math.hypot(a[0]-x,a[1]-y),math.hypot(b[0]-x,b[1]-y); q=min(r,da/2,db/2)
        p1=(x+(a[0]-x)*q/da,y+(a[1]-y)*q/da); p2=(x+(b[0]-x)*q/db,y+(b[1]-y)*q/db)
        o+=[((1-t)**2*p1[0]+2*t*(1-t)*x+t*t*p2[0],(1-t)**2*p1[1]+2*t*(1-t)*y+t*t*p2[1]) for t in (0,.25,.5,.75,1)]
    return o+([o[0]] if closed and o[0]!=o[-1] else [])
# each: how wide (dots), then its lines; x from 0 to 4, y from 0 (top) over 2 (top of an x) to 6 (foot) and 8; ' = a sharp corner
GLYPHS=r"""
A 5|0,6 0,1.6 2,0 4,1.6 4,6|0,4 4,4
B 5|0,3' 3.6,3 3.6,0 0,0' 0,6' 4,6 4,3 0,3'
C 5|4,1.2 4,0 0,0 0,6 4,6 4,4.8
D 5|0,0' 4,0 4,6 0,6' 0,0'
E 5|4,0 0,0' 0,6' 4,6|0,3 3.4,3
F 5|4,0 0,0' 0,6|0,3 3.4,3
G 5|4,1.2 4,0 0,0 0,6 4,6 4,3.2' 2.4,3.2
H 5|0,0 0,6|4,0 4,6|0,3 4,3
I 2|2,0 2,6
J 4|4,0 4,6 0,6 0,4.6
K 5|0,0 0,6|4,0 0.6,3.2' 4,6
L 4|0,0 0,6' 4,6
M 6|0,6 0,0' 2,3.4' 4,0' 4,6
N 5|0,6 0,0' 4,6' 4,0
O 5|0,0 4,0 4,6 0,6 0,0
P 5|0,6 0,0' 4,0 4,3.4 0,3.4
Q 5|0,0 4,0 4,6 0,6 0,0|2.6,4.6 4.2,6.6
R 5|0,6 0,0' 4,0 4,3.3 0,3.3|2,3.3 4,6
S 5|4,1.1 4,0 0,0 0,3 4,3 4,6 0,6 0,4.9
T 5|0,0 4,0|2,0 2,6
U 5|0,0 0,6 4,6 4,0
V 5|0,0 2,6' 4,0
W 7|0,0 1,6' 2,1' 3,6' 4,0
X 5|0,0 4,6|4,0 0,6
Y 5|0,0 2,3.2' 4,0|2,3.2 2,6
Z 5|0,0 4,0' 0,6' 4,6
a 5|0.4,2 4,2 4,6|4,3.9 0,3.9 0,6 4,6
b 5|0,0 0,6|0,2 4,2 4,6 0,6
c 4|4,2.9 4,2 0,2 0,6 4,6 4,5.1
d 5|4,0 4,6|4,2 0,2 0,6 4,6
e 5|0,4 4,4' 4,2 0,2 0,6 3.8,6
f 4|4,0 1.3,0 1.3,6|0,2.2 3.6,2.2
g 5|4,2 0,2 0,6 4,6|4,2 4,8 0.4,8
h 5|0,0 0,6|0,2 4,2 4,6
i 2|2,2 2,6|2,0 2,0
j 3|4,2 4,8 0,8|4,0 4,0
k 5|0,0 0,6|3.8,2 0.6,4.2' 4,6
l 2|2,0 2,6
m 7|0,6 0,2' 2,2 2,6|2,2 4,2 4,6
n 5|0,6 0,2' 4,2 4,6
o 5|0,2 4,2 4,6 0,6 0,2
p 5|0,8 0,2' 4,2 4,6 0,6
q 5|4,8 4,2' 0,2 0,6 4,6
r 4|0,6 0,2|0,3.4 0,2 4,2
s 5|4,2 0,2 0,4 4,4 4,6 0,6
t 4|1.3,0.4 1.3,6 4,6|0,2 4,2
u 5|0,2 0,6 4,6|4,2 4,6
v 5|0,2 2,6' 4,2
w 7|0,2 1,6' 2,2.6' 3,6' 4,2
x 5|0,2 4,6|4,2 0,6
y 5|0,2 0,6 4,6|4,2 4,8 0.4,8
z 5|0,2 4,2' 0,6' 4,6
0 5|0,0 4,0 4,6 0,6 0,0
1 5|0.6,1.4 2.2,0' 2.2,6|0.6,6 3.8,6
2 5|0,1.2 0,0 4,0 4,2.6 0,6' 4,6
3 5|0,0 4,0 4,3 1.2,3' 4,3 4,6 0,6
4 5|3,6 3,0' 0,4.4' 4,4.4
5 5|4,0 0,0' 0,2.6' 4,2.6 4,6 0,6
6 5|3.6,0 0,0 0,6 4,6 4,2.8 0,2.8
7 5|0,0 4,0' 1.6,6
8 5|0.2,0 3.8,0 3.8,3 0.2,3 0.2,0|0,3 4,3 4,6 0,6 0,3
9 5|4,3.2 0,3.2 0,0 4,0 4,6 0.4,6
! 2|2,0 2,4|2,6 2,6
" 4|0.6,0 0.6,1.6|3.4,0 3.4,1.6
# 6|1.2,0.4 0.8,5.6|3.2,0.4 2.8,5.6|0,2 4,2|0,4 4,4
$ 5|4,1.2 0,1.2 0,3 4,3 4,4.9 0,4.9|2,0 2,6
% 6|0.5,1 0.5,1|3.5,5 3.5,5|3.8,0 0.2,6
& 6|4,3 2.2,6 0,6 0,3.4 2.6,2 2.6,0 0.6,0 0.6,1.6 4,6
' 2|2,0 2,1.6
( 3|4,0 0.6,1 0.6,5 4,6
) 3|0,0 3.4,1 3.4,5 0,6
* 5|2,1 2,5|0.4,2 3.6,4|3.6,2 0.4,4
+ 5|2,1.4 2,5|0,3.2 4,3.2
, 2|2,6 1.4,7.4
- 4|0,3.2 4,3.2
. 2|2,6 2,6
/ 5|4,0 0,6.4
: 2|2,2.4 2,2.4|2,5.4 2,5.4
; 2|2,2.4 2,2.4|2,5.6 1.4,7
< 4|4,1 0,3.2' 4,5.4
= 5|0,2.2 4,2.2|0,4.4 4,4.4
> 4|0,1 4,3.2' 0,5.4
? 5|0,1.1 0,0 4,0 4,2.8 2,2.8 2,4.2|2,6 2,6
@ 7|3,4 3,2.2 1.4,2.2 1.4,4.2 4,4.2 4,0 0,0 0,6 3.6,6
[ 3|4,0 0.6,0' 0.6,6' 4,6
\ 5|0,0 4,6.4
] 3|0,0 3.4,0' 3.4,6' 0,6
^ 5|0.4,1.8 2,0' 3.6,1.8
_ 5|0,7.4 4,7.4
` 3|1,0 3,1.4
{ 4|4,0 1.6,0 1.6,3 0,3' 1.6,3 1.6,6 4,6
| 2|2,0 2,7.4
} 4|0,0 2.4,0 2.4,3 4,3' 2.4,3 2.4,6 0,6
~ 5|0,3.8 0.4,2.6 2,3.2 3.6,3.8 4,2.6
"""
def font(pen,r,h=7,slant=0):
    """h = how high a capital is -> letter: (dots wide, rows of how much of each dot is covered)"""
    k=h/7; rows=math.ceil(9*k); F={' ':(round(3*k),[[0]*round(3*k)]*rows)}
    for l in GLYPHS.strip('\n').split('\n'):
        ch=l[0]; q=l[2:].split('|'); w=round(int(q[0])*k); lines=[]
        X=lambda x: pen/2+x*(w-pen)/4; Y=lambda y: pen/2+y*(h-pen)/6
        for t in q[1:]:
            p=[]
            for c in t.split(): a,b=c.rstrip("'").split(','); p.append((X(float(a)),Y(float(b)),c.endswith("'")))
            lines.append((pen,[(x+(h-1-y)*slant,y) for x,y in (bent(p,r) if len(p)>1 else p*2)]))
        W=w+math.ceil((h-1)*slant); F[ch]=(w,[[cover(i,j,lines) for i in range(W)] for j in range(rows)])
    return F
SMALL=font(1.25,2.4); TALLF=font(2.2,3.8,11,.2)   # all but the list of games; the titles
# ---- the colours: 15 bits, so a shade is a step of 8. Smooth shades are made of two of them, dot by dot (ui.c) ----
g=lambda v: (v*8,)*3
P=[(0,0,0)]*256
BODY,BODYN=16,16                             # the frame: an NES's light grey, darker towards the edges: 9 ... 24
for k in range(BODYN): P[BODY+k]=g(9+k)
DARK,DARKN=32,5                              # its black parts
for k in range(DARKN): P[DARK+k]=g(4+k)
PAN,PANN=40,5                                # the boxes, top to bottom
for k in range(PANN): P[PAN+k]=g(1+k)
SEL=48                                       # the chosen line: an NES's red, 11 rows
for k in range(11): P[SEL+k]=far((224,40,40),(152,8,16),k/10)
BLACK,WHITE,TXT,DIM,INK,HI,LO=1,2,3,4,5,6,7
for c,v in ((BLACK,(6,6,8)),(WHITE,(255,255,255)),(TXT,(228,228,228)),(DIM,(148,148,148)),(INK,(36,36,40)),(HI,(240,240,240)),(LO,(60,60,64))): P[c]=v
TONE=64                                      # smooth text: 1/3 and 2/3 of it over what it stands on, 2 each: WHITE on red, TXT, DIM on a box, INK on the frame
for k,(c,b) in enumerate(((WHITE,(188,24,28)),(TXT,(20,20,22)),(DIM,(20,20,22)),(INK,g(24)))):
    for q,f in enumerate((.36,.7)): P[TONE+2*k+q]=far(b,P[c],f)
FREE=80                                      # from here on: the pictures' colours, 15 each
TOP=8
def body(y):
    """the frame's grey in the middle of row y (as `body` in ui.c)"""
    d=min(y-TOP,240-TOP-1-y); return g(24-max(0,(22-d)**2*13/484)) if d<22 else g(24)
# ---- the buttons ----
LETTERS={ # lines: (pen, x y x y ...) in a box from -1 to 1 both ways
 'A':[(.9,'-.72 1 0 -1'),(1.7,'0 -1 .7 1'),(.8,'-.45 .35 .45 .35'),(.8,'-1 1 -.42 1'),(.8,'.35 1 1 1')],
 'B':[(1.7,'-.6 -1 -.6 1'),(.9,'-1 -1 .4 -1 .8 -.8 .8 -.25 .4 -.05 -.6 -.05'),(.9,'.4 -.05 1 .15 1 .75 .5 1 -1 1')],
 'C':[(.9,'.85 -.95 .85 -.35'),(1.1,'.85 -.55 .4 -1 -.4 -1 -.9 -.5'),(1.7,'-.9 -.4 -.95 0 -.9 .4'),(1.1,'-.9 .5 -.4 1 .45 1 .95 .55')],
 'X':[(1.6,'-.7 -1 .7 1'),(.9,'.65 -1 -.65 1'),(.8,'-1 -1 -.35 -1'),(.8,'.35 -1 1 -1'),(.8,'-1 1 -.35 1'),(.8,'.35 1 1 1')],
 'Y':[(1.5,'-.7 -1 0 .1'),(.9,'.7 -1 0 .1'),(1.5,'0 .1 0 1'),(.8,'-1 -1 -.35 -1'),(.8,'.35 -1 1 -1'),(.8,'-.4 1 .4 1')],
 'Z':[(.9,'-.85 -.55 -.85 -1 .8 -1'),(1.6,'.8 -1 -.8 1'),(.9,'-.8 1 .9 1 .9 .5')]}
def ball(ch,big,down):
    """-> dots of a button: (i, j) -> (colour, how much of it)"""
    n=17 if big else 15; c=n/2; R=c-.1; r=R-(2.1 if down else 1.15); o={}; hw,hh=(4.6,2.75) if big else (3.9,2.0)
    L=[]
    for pen,t in LETTERS[ch]: v=[float(q) for q in t.split()]; L.append((pen*(1 if big else .92),[(c+v[k]*hw,c+(.7 if down else 0)+v[k+1]*hh) for k in range(0,len(v),2)]))
    for j in range(n):
        for i in range(n):
            s=[0,0,0]; k=0
            for a in range(4):
                for b in range(4):
                    x,y=i+(a+.5)/4-c,j+(b+.5)/4-c; d=math.hypot(x,y)
                    if d>R: continue
                    k+=1
                    if d>r: v=6
                    else:                                   # a ball: the light comes from the upper left; below right a weak light from the ground
                        nx,ny=x/r,y/r; nz=math.sqrt(max(0,1-nx*nx-ny*ny)); l=max(0,-.45*nx-.6*ny+.66*nz)
                        v=30+(98 if not down else 62)*l; v+=150*max(0,l)**22*(0 if down else 1); v+=55*max(0,.5*nx+.65*ny-.45)*(1-nz)
                    s=[q+v for q in s]
            if k: o[i,j]=(tuple(min(255,q/k*(1,1,1.03)[z]) for z,q in enumerate(s)),k/16)
    for (i,j),(col,a) in list(o.items()):
        e=cover(i-.8,j-.8,L)
        if not down and e: col=far(col,(190,190,198),e*.55)
        e=cover(i,j,L)
        if e: col=far(col,(2,2,5),e)
        o[i,j]=(col,a)
    return o
def shoulder(ch,down):
    """L, R: long and round as well, the outer end cut"""
    w,h=21,13; o={}
    for j in range(h):
        for i in range(w):
            n=k=0
            for a in range(4):
                for b in range(4):
                    u,v=i+(a+.5)/4,j+(b+.5)/4; u=u if ch=='L' else w-u; q=5 if u<6 and v<6.5 else 3; cx=min(max(u,q),w-3); cy=min(max(v,q),h-3)
                    d=math.hypot(u-cx,v-cy)-(q if u<q or v<q else 3)
                    if d>0: continue
                    k+=1; e=min(u,w-u,v,h-v,-d+0.0 if d>-3 and (cx!=u and cy!=v) else 9); f=v/h
                    n+=6 if e<1.1 else (42+120*max(0,1-abs(f-.3)*1.7)+30*max(0,f-.75))*(.62 if down else 1)
            if k: o[i,j]=((n/k,n/k,n/k*1.03),k/16)
    cw,gl=SMALL[ch]
    for d,c in ((1,(140,140,148)),(0,(2,2,5))):
        if d and down: continue
        for j,l in enumerate(gl):
            for i,a in enumerate(l):
                p=(8+i+d,3+down+j+d)
                if p in o and a: o[p]=(far(o[p][0],c,a),1)
    return o
# ---- the name: lines of a round pen, with smooth edges ----
def arc(cx,cy,rx,ry,a,b,n=14): return [(cx+rx*math.cos(math.radians(a+(b-a)*k/n)),cy-ry*math.sin(math.radians(a+(b-a)*k/n))) for k in range(n+1)]
def word(H,x0,y0,small,big,much,gap,gap2,mid,slant=.22):
    """satur + NES, H = how high the t is, `much` of that the capitals; small, big = the pens. -> (letter 0 or 1-3, its lines, pen)"""
    out=[]; x=x0; xh=round(H*.7); s=H-xh; e=xh-small
    def put(lines,w,pen,kind,top,g):
        nonlocal x
        out.append((kind,[[(x+px+(y0+H-y0-top-py)*slant,y0+top+py) for px,py in l] for l in lines],pen)); x+=w+pen+g
    def S(w,h): r=h/4; return [arc(w-r,r,r,r,35,90,6)+arc(r,r,r,r,90,270)+arc(w-r,3*r,r,r,90,-90)+arc(r,3*r,r,r,-90,-145,6)]
    w=e*.92; t=H-small; q=s+small/2
    put(S(e*.86,e),e*.86,small,0,q,gap)
    put([arc(w/2,e/2,w/2,e/2,0,360,24),[(w,0),(w,e)]],w,small,0,q,gap)
    put([[(0,0),(0,t*.8)]+arc(t*.2,t*.8,t*.2,t*.2,180,270,6)+[(t*.34,t)],[(-t*.18,s),(t*.34,s)]],t*.34,small,0,small/2,gap)
    put([[(0,0),(0,e*.55)]+arc(w/2,e*.55,w/2,e*.45,180,360)+[(w,0)],[(w,0),(w,e)]],w,small,0,q,gap)
    put([[(0,0),(0,e)],[(0,e*.45)]+arc(e*.45,e*.45,e*.45,e*.45,180,90,8)+[(e*.55,0)]],e*.55,small,0,q,mid)
    h=H*much-big; top=H-H*much+big/2; w=h*.78
    put([[(0,h),(0,0),(w,h),(w,0)]],w,big,1,top,gap2)
    put([[(w*.92,0),(0,0),(0,h),(w*.92,h)],[(0,h/2),(w*.8,h/2)]],w*.92,big,2,top,gap2); put(S(w,h),w,big,3,top,0)
    return out
SHINE=(240,240,240)                          # under dark letters on the frame, one dot further down
def name():
    """"saturNES", white and red: place on the screen -> (colour, 1)"""
    letters=word(13,21,15,2.3,2.3,.85,1,.9,.3); o={}
    cols=[((255,255,255),(232,232,232))]+[(far((248,44,46),(250,58,56),f),far((206,14,26),(218,20,30),f)) for f in (0,.5,1)]
    def cov(x,y,which,d=0,wide=0): return sum(any(dist(x+(i+.5)/4-d,y+(j+.5)/4-d,l)<=pen/2+wide for k,ls,pen in which for l in ls) for i in range(4) for j in range(4))/16
    for y in range(13,32):
        for x in range(16,130):
            near=[q for q in letters if any(abs(x-p[0])<9 for l in q[1] for p in l)]
            if not near: continue
            c=b=body(y); c=far(c,(22,22,26),max(cov(x,y,near,0,.95),cov(x,y,near,.8,.5)))   # a dark edge, or the white is lost on the grey
            for k,ls,pen in near:           # (each with a thin line of its own, where it touches the one before)
                c=far(c,(22,22,26),.55*cov(x,y,[(k,ls,pen)],0,.55)); c=far(c,far(*cols[k],max(0,min(1,(y-14)/13))),cov(x,y,[(k,ls,pen)]))
            if c!=b: o[x,y]=(c,1)
    return o
def title(t):
    o={}; x=20
    for ch in t:
        w,gl=TALLF[ch]
        for d,c in ((1,SHINE),(0,(36,36,42))):
            for j,l in enumerate(gl):
                for i,a in enumerate(l):
                    if a: p=(x+i+d,16+j+d); o[p]=(far(o.get(p,(body(p[1]),))[0],c,a),1)
        x+=w+2
    return o
# ---- pictures: 4 bits a dot, two dots a byte, 0 = what is there stays; each has 15 colours, some share them ----
def picture(o,x0,y0):
    """dots -> (x, y, w, h, {place: colour}), over the frame"""
    o={(x+x0,y+y0):far(body(y+y0),c,a) for (x,y),(c,a) in o.items() if a>.05}
    xs=[p[0] for p in o]; ys=[p[1] for p in o]; x,y=min(xs),min(ys)
    return (x,y,max(xs)-x+1,max(ys)-y+1,{(p[0]-x,p[1]-y):c for p,c in o.items()})
SETS=[[],[],[],[],[]]; PIC=[]                # (name, picture, its colours' number)
def add(n,p,s): PIC.append((n,p,s)); SETS[s].append(p)
add('NAME',picture(name(),0,0),0); add('SETTINGS',picture(title('Settings'),0,0),1); add('SAVES',picture(title('Saves'),0,0),1)
for down in (0,1):                           # (the pressed ones: UI_DOWN behind the others)
    for ch in 'ABC': add(ch+'_DOWN'*down,picture(ball(ch,True,down),0,210),2)
    add('X'+'_DOWN'*down,picture(ball('X',False,down),0,211),3)
    for ch in 'YZ': add(ch+'_DOWN'*down,picture(ball(ch,False,down),0,13),3)
    for ch in 'LR': add(ch+'_DOWN'*down,(lambda o:(0,0,21,13,{p:c for p,(c,a) in o.items() if a>.4}))(shoulder(ch,down)),4)
err=lambda a,b: 2*(a[0]-b[0])**2+4*(a[1]-b[1])**2+(a[2]-b[2])**2
def choose(ps):
    """15 colours for these pictures: each new one where it helps most, then to the middle of those that use it"""
    n={}
    for p in ps:
        for c in p[4].values(): c=tuple(round(v) for v in c); n[c]=n.get(c,0)+1
    o=[max(n,key=n.get)]; best={c:err(c,o[0]) for c in n}
    while len(o)<15:
        c=max(n,key=lambda c:best[c]*n[c]**.5); o.append(c)
        for k in n: best[k]=min(best[k],err(k,c))
    for again in range(8):
        u=[[] for c in o]
        for c in n: u[min(range(15),key=lambda i:err(c,o[i]))].append(c)
        o=[tuple(sum(c[i]*n[c] for c in q)/sum(n[c] for c in q) for i in range(3)) if q else o[k] for k,q in enumerate(u)]
    return o
for k,ps in enumerate(SETS): P[FREE+16*k+1:FREE+16*k+16]=choose(ps)
five=lambda v: max(0,min(31,round(v/8.2258)))
def packed(p,s):
    x,y,w,h,o=p; d=[]
    for j in range(h):
        r=[]
        for i in range(w):
            c=o.get((i,j)); r.append(0 if c is None else 1+min(range(15),key=lambda q:err(c,P[FREE+16*s+1+q])))
        r+=[0]*(w&1); d+=[r[i]<<4|r[i+1] for i in range(0,len(r),2)]
    return d
def click():
    """a short burst that a low knock ends (8 bits, 22 kHz)"""
    r=1; w=[]
    for i in range(600):
        r=(r*1103515245+12345)&0x7fffffff; t=i/22050
        w.append(max(-127,min(127,round(127*(.55*(r/0x40000000-1)*math.exp(-t*900)+.8*math.sin(2*math.pi*(190+900*math.exp(-t*400))*t)*math.exp(-t*190))))))
    return w
def table(f,kind,name,v,fmt='%d'):
    f.write('static const %s %s = {\n'%(kind,name))
    for i in range(0,len(v),20): f.write('    '+', '.join(fmt%x for x in v[i:i+20])+',\n')
    f.write('};\n')
def table2(f,kind,name,rows):
    f.write('static const %s %s = {\n'%(kind,name)+''.join('    { '+', '.join('%d'%v for v in r)+' },\n' for r in rows)+'};\n')
def main(argv):
    here=os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),'menuart.h')
    with open(here+'.new','w') as f:
        f.write('/* menuart.h - made by tools/mkmenu.py: do not edit */\n#ifndef SATURNES_MENUART_H\n#define SATURNES_MENUART_H\n#include <stdint.h>\n\n')
        for n in 'BODY BODYN DARK DARKN PAN PANN SEL BLACK WHITE TXT DIM INK HI LO TONE FREE'.split(): f.write('#define C_%s %d\n'%(n,globals()[n]))
        f.write('\nenum { '+', '.join('ART_'+n for n,p,s in PIC)+' };\n#define UI_DOWN 8          /* from a button to its pressed picture */\n\n')
        table(f,'uint16_t','art_colour[256]',[0x8000|five(b)<<10|five(gg)<<5|five(r) for r,gg,b in P],'0x%04X')
        f.write('/* where it stands (x: buttons are put anywhere), its size, its colours, where its dots are in art_dots: two in a byte, 0 = nothing */\n')
        f.write('typedef struct { uint8_t x, y, w, h, colours; uint16_t at; } art_t;\nstatic const art_t art[] = {\n'); dots=[]
        for n,p,s in PIC: f.write('    { %d, %d, %d, %d, %d, %d },   /* %s */\n'%(p[0],p[1],p[2],p[3],FREE+16*s,len(dots),n)); dots+=packed(p,s)
        f.write('};\n'); table(f,'uint8_t','art_dots[]',dots)
        f.write('/* the list of games: 95 characters, width and 8 rows; bit 0 is the left dot */\n'); table2(f,'uint8_t','font_list[95][9]',[[FT[chr(c)][0]]+FT[chr(c)][1] for c in range(32,127)])
        f.write('/* everything else, smooth: width and 9 rows of 2 bits a dot, the lowest is the left one */\n')
        table2(f,'uint16_t','font_text[95][10]',[[SMALL[chr(c)][0]]+[sum(min(3,int(a*3+.6))<<(2*i) for i,a in enumerate(l)) for l in SMALL[chr(c)][1]] for c in range(32,127)])
        table(f,'int8_t','art_click[]',click()); f.write('\n#endif\n')
    os.replace(here+'.new',here); print('menuart.h: %d pictures, %d bytes of dots'%(len(PIC),len(dots)))
    if len(argv)>1:
        from PIL import Image
        im=Image.new('RGB',(330,100),tuple(int(v) for v in g(24))); x=y=0
        for n,p,s in PIC:
            if x+p[2]>320: x,y=0,y+22
            for (i,j),c in p[4].items(): im.putpixel((x+i,y+j),tuple(five(v)*255//31 for v in P[FREE+16*s+1+min(range(15),key=lambda q:err(c,P[FREE+16*s+1+q]))]))
            x+=p[2]+4
        im.resize((1320,400),0).save(argv[1])
if __name__=='__main__': main(sys.argv)
