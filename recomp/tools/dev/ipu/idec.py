import re, sys, math
from PIL import Image
import os; src=open(os.path.join(os.path.dirname(os.path.abspath(__file__)),'mpeg12data.c')).read()
def arr(name):
    m=re.search(name+r'\[[^\]]*\](\[2\])?\s*=\s*\{(.*?)\};',src,re.S)
    body=m.group(2); body=re.sub(r'/\*.*?\*/','',body)
    return [int(x,0) for x in re.findall(r'-?0x[0-9a-fA-F]+|-?\d+',body)]
t1=arr('ff_mpeg1_vlc_table'); t2=arr('ff_mpeg2_vlc_table')
lev=arr('ff_mpeg12_level'); run=arr('ff_mpeg12_run')
mba=arr('ff_mpeg12_mbAddrIncrTable')
intra=arr('ff_mpeg1_default_intra_matrix')[:64]
def mk(t):
    d={}
    for i in range(len(t)//2):
        code,bits=t[2*i],t[2*i+1]
        d[(bits,code)]=i
    return d
B14=mk(t1); B15=mk(t2); NRL=len(lev)
dclum={(b,c):i for i,(c,b) in enumerate(zip([0x4,0x0,0x1,0x5,0x6,0xe,0x1e,0x3e,0x7e,0xfe,0x1fe,0x1ff],[3,2,2,3,3,4,5,6,7,8,9,9]))}
dcchr={(b,c):i for i,(c,b) in enumerate(zip([0x0,0x1,0x2,0x6,0xe,0x1e,0x3e,0x7e,0xfe,0x1fe,0x3fe,0x3ff],[2,2,2,3,4,5,6,7,8,9,10,10]))}
MBA={}
for i in range(len(mba)//2):
    MBA[(mba[2*i+1],mba[2*i])]=i
zig=[0,1,8,16,9,2,3,10,17,24,32,25,18,11,4,5,12,19,26,33,40,48,41,34,27,20,13,6,7,14,21,28,35,42,49,56,57,50,43,36,29,22,15,23,30,37,44,51,58,59,52,45,38,31,39,46,53,60,61,54,47,55,62,63]
nlq=[0,1,2,3,4,5,6,7,8,10,12,14,16,18,20,22,24,28,32,36,40,44,48,52,56,64,72,80,88,96,104,112]
data=open(sys.argv[1],'rb').read()
class BR:
    def __init__(s,d,pos): s.d=d; s.p=pos
    def peek(s,n):
        v=0
        for i in range(n):
            b=s.p+i; byte=s.d[b>>3] if (b>>3)<len(s.d) else 0
            v=(v<<1)|((byte>>(7-(b&7)))&1)
        return v
    def get(s,n): v=s.peek(n); s.p+=n; return v
    def vlc(s,tab,maxb=17):
        for b in range(1,maxb+1):
            k=(b,s.peek(b))
            if k in tab: s.p+=b; return tab[k]
        raise Exception('bad vlc at %d: %s'%(s.p,bin(s.peek(16))))
C=[[ (math.sqrt(0.5) if u==0 else 1)*math.cos((2*x+1)*u*math.pi/16)/2 for u in range(8)] for x in range(8)]
def idct(blk):
    out=[0]*64
    tmp=[[0]*8 for _ in range(8)]
    for y in range(8):
        for x in range(8):
            s=0
            for v in range(8):
                for u in range(8):
                    c=blk[v*8+u]
                    if c: s+=C[x][u]*C[y][v]*c
            out[y*8+x]=max(0,min(255,int(math.floor(s+0.5))))
    return out
def decode(bitpos, qsc, ivf=0, out_w=320, out_h=240):
    br=BR(data,bitpos); tab=B15 if ivf else B14
    q=nlq[qsc]; pred=[128,128,128]
    mbs=[]
    while True:
        if br.peek(1): br.get(1); quant=False
        elif br.peek(2)==1: br.get(2); quant=True
        else: raise Exception('bad mbtype at %d (%d mbs)'%(br.p,len(mbs)))
        if quant: q=nlq[br.get(5)]
        blocks=[]
        for b in range(6):
            blk=[0]*64
            cc=0 if b<4 else b-3
            size=br.vlc(dclum if b<4 else dcchr)
            diff=0
            if size:
                v=br.get(size)
                diff = v if v>=(1<<(size-1)) else v-((1<<size)-1)
            pred[cc]+=diff
            blk[0]=pred[cc]*8; s=blk[0]
            i=1
            while True:
                if br.peek(6)==1:
                    br.get(6); r=br.get(6); l=br.get(12)
                    if l>=2048: l-=4096
                else:
                    idx=br.vlc(tab)
                    if idx==NRL+1: break   # EOB
                    r=run[idx]; l=lev[idx]
                    if br.get(1): l=-l
                i+=r
                if i>63: raise Exception('coef overflow')
                pos=zig[i]
                val=(abs(l)*q*intra[pos]*2)//32
                if l<0: val=-val
                val=max(-2048,min(2047,val))
                blk[pos]=val; s+=val
                i+=1
            if (s&1)==0: blk[63]^=1
            blocks.append(idct(blk))
        mbs.append(blocks)
        if br.peek(23)==0 or len(mbs)>=(out_w//16)*(out_h//16): break
        inc=br.vlc(MBA,11)+1
        if inc!=1: print('mba inc',inc,'at mb',len(mbs))
    return mbs, br.p
import os
if os.environ.get("LINQ"): nlq=[2*i for i in range(32)]
mbs,end=decode(8,1,1)
print(len(mbs),'macroblocks, end bit',end,'of',len(data)*8)
W=320;H=240
img=Image.new('RGB',(W,H))
px=img.load()
for n,blocks in enumerate(mbs):
    mx=(n%(W//16))*16; my=(n//(W//16))*16
    for y in range(16):
        for x in range(16):
            Y=blocks[(y//8)*2+(x//8)][(y%8)*8+(x%8)]
            Cb=blocks[4][(y//2)*8+x//2]; Cr=blocks[5][(y//2)*8+x//2]
            lum=max(Y-16,0)*0x95
            r=(lum+(Cr-128)*0xcc)>>7; g=(lum-0x68*(Cr-128)-0x32*(Cb-128))>>7; b=(lum+0x102*(Cb-128))>>7
            px[mx+x,my+y]=(max(0,min(255,r)),max(0,min(255,g)),max(0,min(255,b)))
img.save(sys.argv[2])
