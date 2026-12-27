"""Scene animations (camera, bodies): the PC's _A2G (packed) to the PS4's _A1G. check() compares source and result."""
import struct, numpy as np
NC={2:4,4:7,6:10,8:3,0x66:9}
def g2a(x):
    """-> frames, fps, [(bone, {opcode:(first frames, coef[n,3 comps,4])})]"""
    assert x[:8]==b'_A2G0300'; size,fps,pi,ts,ne=struct.unpack_from('<IfIII',x,8); nb=pi>>20; L=pi&0x3fff; o=28+4*nb; dat=np.frombuffer(x,'<u8',ne*4,o+ts).reshape(ne,4); R=[]
    for b in range(nb):
        v=struct.unpack_from('<I',x,28+4*b)[0]; n=v&15; bid=(v>>4)&0x3ff; q=o+(v>>14); C={}
        for _ in range(n):
            op,cnt,first=struct.unpack_from('<HHI',x,q); t=np.frombuffer(x,'<u2',cnt,q+8).astype(int); q+=8+2*(cnt+(cnt&1))
            if op in C: raise ValueError('channel twice')
            if q>o+ts or first+cnt>ne: raise ValueError('channel outside the data')
            C[op]=(t,unq(dat[first:first+cnt]))
        R.append((bid,C))
    return L,fps,R,(pi>>14)&63
def unq(d):
    """rows d,c,b,a; each 3 x 20 bit (z,y,x) with a shared 4 bit exponent -> [n, xyz, abcd]"""
    e=((d>>np.uint64(37))&np.uint64(0x7800000)).astype(np.uint32)+np.uint32(0x32000000); s=e.view(np.float32).astype(np.float64); r=[]
    for k in range(3):
        v=((d>>np.uint64(20*k))&np.uint64(0xfffff)).astype(np.int64); v=np.where(v>=1<<19,v-(1<<20),v)<<12; r.append(v*s)
    return np.stack(r,1)[:,::-1,::-1]
def g1a(y):
    """-> (type bytes, seconds, constants, [(bone, opcode, [(end times, coef[n,4])...])])"""
    assert y[:8]==b'_A1G2400'; dur=struct.unpack_from('<f',y,16)[0]; n,mx=struct.unpack_from('<HH',y,48); B=[]
    for i in range(n):
        bid,o=struct.unpack_from('<II',y,52+8*i); q=48+16*o; op=struct.unpack_from('<I',y,q)[0]; c=[]
        for k in range(NC[op]):
            m,o=struct.unpack_from('<II',y,q+4+8*k); p=q+16*o; c.append((np.frombuffer(y,'<f4',m,p+16*m),np.frombuffer(y,'<f4',4*m,p).reshape(m,4)))
        B.append((bid,op,c))
    return y[12:16],dur,struct.unpack_from('<11I',y,20)[:7],B
pad=lambda b:b+b'\0'*(-len(b)%16)
def pack_g1a(typ,dur,B):
    """bone table, then all curve tables, then all curves; the layout of the PS4 files"""
    n=len(B); t=len(pad(b'\0'*(4+8*n))); T=[]; tab=t
    for bid,op,c in B: T.append(tab); tab+=len(pad(b'\0'*(4+8*len(c))))
    data=tab; blk=[]; body=[]; o=data
    for (bid,op,c),q in zip(B,T):
        idx=[]
        for e,co in c:
            b=pad(np.asarray(co,'<f4').tobytes()+np.asarray(e,'<f4').tobytes()); idx+=[len(e),(o-q)//16]; body.append(b); o+=len(b)
        blk.append(pad(struct.pack('<I%dI'%len(idx),op,*idx)))
    bt=pad(struct.pack('<HH',n,max(b[0] for b in B))+b''.join(struct.pack('<II',b[0],q//16) for b,q in zip(B,T)))
    tot=48+o; return struct.pack('<8sI4sf7I',b'_A1G2400',tot//16,typ,dur,(48+data)//16,0,0,1,0,0,0)+bt+b''.join(blk)+b''.join(body)
def ev(t,ends,co):
    ends=ends.astype(float); st=np.r_[0,ends[:-1]]; i=np.clip(np.searchsorted(ends,t,side='left'),0,len(ends)-1); s=(t-st[i])/np.maximum(ends[i]-st[i],1e-9); a=co[i].astype(float); return ((a[...,0]*s+a[...,1])*s+a[...,2])*s+a[...,3]
def ev2(fr,L,ch):
    t,co=ch; e=np.r_[t[1:],L].astype(float); i=np.clip(np.searchsorted(t,fr,side='right')-1,0,len(t)-1); u=((fr-t[i])/np.maximum(e[i]-t[i],1e-9))[:,None]; a=co[i]; return ((a[...,0]*u+a[...,1])*u+a[...,2])*u+a[...,3]
# ---- conversion ------------------------------------------------------------------------------------
def quat(v,dv):
    """rotation vector and its change -> quaternion x y z w and its change"""
    th=np.sqrt((v*v).sum(-1)); sm=th<1e-3; h=th/2; t=np.where(sm,1.0,th)
    f=np.where(sm,0.5-th*th/48,np.sin(h)/t); g=np.where(sm,-1/24.0,(np.cos(h)*t/2-np.sin(h))/t**3)   # g = f'(th)/th
    dot=(v*dv).sum(-1); q=np.concatenate([v*f[...,None],np.cos(h)[...,None]],-1); d=np.concatenate([dv*f[...,None]+v*(g*dot)[...,None],(-f*dot/2)[...,None]],-1); return q,d
def cub(c,s): return ((c[...,0]*s+c[...,1])*s+c[...,2])*s+c[...,3]
def dcub(c,s): return (3*c[...,0]*s+2*c[...,1])*s+c[...,2]
TOL=3e-4; TOLR=2e-3; TOLP=0.03
def rot(own,t0,t1,co):
    """rotation segments (all bones of a file at once) -> quaternion segments, split where a cubic is not exact enough"""
    a=np.zeros(len(own)); b=np.ones(len(own)); src=np.arange(len(own)); out=[]
    for depth in range(7):
        w=(b-a)[:,None]; c=co[src]; q0,d0=quat(cub(c,a[:,None]),dcub(c,a[:,None])*w); q1,d1=quat(cub(c,b[:,None]),dcub(c,b[:,None])*w)
        k=np.stack([2*(q0-q1)+d0+d1,3*(q1-q0)-2*d0-d1,d0,q0],-1); err=np.zeros(len(a))
        for s in (0.25,0.5,0.75):
            m=(a+(b-a)*s)[:,None]; q,_=quat(cub(c,m),dcub(c,m)); err=np.maximum(err,np.abs(cub(k,s)-q).max(-1))
        ok=(err<TOL)|(depth==6); out.append((src[ok],a[ok],b[ok],k[ok])); n=~ok
        if not n.any(): break
        m=(a[n]+b[n])/2; a,b,src=np.r_[a[n],m],np.r_[m,b[n]],np.r_[src[n],src[n]]
    src=np.concatenate([o[0] for o in out]); a=np.concatenate([o[1] for o in out]); b=np.concatenate([o[2] for o in out]); k=np.concatenate([o[3] for o in out]); i=np.lexsort((a,src)); src,a,b,k=src[i],a[i],b[i],k[i]
    return own[src],t0[src]+(t1-t0)[src]*b,k
def thin(own,t1,k,tol):
    """join neighbouring segments of each curve while one cubic still follows the original within tol; own = curve number, t1 = end times"""
    f=np.r_[True,own[1:]!=own[:-1]]; t0=np.where(f,0,np.r_[0,t1[:-1]]); BIG=1e4; O=own*BIG+t1; ok,ot,oe=k,t0,t1
    def orig(c,t):
        i=np.searchsorted(O,c*BIG+t-1e-7); s=((t-ot[i])/(oe[i]-ot[i])); a=ok[i]; return ((a[:,0]*s+a[:,1])*s+a[:,2])*s+a[:,3]
    still=np.zeros(len(own),bool)
    for r in range(24):
        n=len(own)
        if n<2: break
        i=np.arange(n-1); st=np.maximum.accumulate(np.where(np.r_[True,own[1:]!=own[:-1]],np.arange(n),0)); i=i[(own[1:]==own[:-1])&((i-st[:-1])%2==r%2)]
        if len(i):
            a,b=t0[i],t1[i+1]; w=b-a; p0=k[i,3]; m0=k[i,2]/(t1[i]-t0[i])*w; q=k[i+1]; p1=q.sum(1); m1=(3*q[:,0]+2*q[:,1]+q[:,2])/(t1[i+1]-t0[i+1])*w
            c=np.stack([2*(p0-p1)+m0+m1,3*(p1-p0)-2*m0-m1,m0,p0],1); e=np.zeros(len(i))
            for s in np.linspace(0,1,14)[1:-1]: e=np.maximum(e,np.abs(((c[:,0]*s+c[:,1])*s+c[:,2])*s+c[:,3]-orig(own[i],a+w*s)))
            g=e<tol[own[i]]; j=i[g]; k=k.copy(); t1=t1.copy(); k[j]=c[g]; t1[j]=t1[j+1]; keep=np.ones(n,bool); keep[j+1]=False; own,t0,t1,k=own[keep],t0[keep],t1[keep],k[keep]
            if len(j): idle=0; continue
        idle=idle+1 if r else 1
        if idle>1: break
    return own,t1,k
def bone0(R):
    """The still bone 0 is listed the way the PS4 files do it"""
    ids=[b for b,_ in R]; n=len(ids); still=lambda C:all(len(v[0])==1 and np.abs(v[1]).max()<1e-6 for v in C.values())
    if ids[0]==0 and n in (81,80,59) and still(R[0][1]): return R[1:]
    if ids[0]==1 and n in (80,79) and ids[-1]==n: z=(np.zeros(1,int),np.zeros((1,3,4))); return [(0,{0:z,1:z})]+R
    return R
def convert(x):
    L,fps,R,_=g2a(x); dur=L/fps; end=lambda t:np.r_[t[1:],L]/fps; cam=len(R)==1 and sorted(R[0][1])==[0,1,2]
    for bid,C in R:
        for op,(t,co) in C.items():
            if len(t)==0 or t[0]!=0 or (np.diff(t)<=0).any() or (t[-1]>=L and len(t)>1): raise ValueError('key times %r of %d'%(t.tolist()[:20],L))
    if cam: return pack_g1a(b'\1\1\1\0',dur,[(R[0][0],0x66,[(end(R[0][1][op][0]),R[0][1][op][1][:,k]) for op in (0,1,2) for k in range(3)])])
    if any(sorted(C)!=[0,1] for _,C in R): raise ValueError('channels %r'%({tuple(sorted(C)) for _,C in R},))
    R=bone0(R); nr=[len(C[0][0]) for _,C in R]; own=np.repeat(np.arange(len(R)),nr); t0=np.concatenate([C[0][0]/fps for _,C in R]); t1=np.concatenate([end(C[0][0]) for _,C in R]); o,e,k=rot(own,t0,t1,np.concatenate([C[0][1] for _,C in R]))
    # the sign of a quaternion is free: keep neighbours alike
    s=np.ones(len(o)); en=k.sum(-1); f=np.r_[True,o[1:]!=o[:-1]]; s[1:]=np.where((k[1:,:,3]*en[:-1]).sum(-1)<0,-1,1); s[f]=1; c=np.cumprod(s); c*=c[np.maximum.accumulate(np.where(f,np.arange(len(f)),0))]; k=k*c[:,None,None]
    # one row per curve segment: curve = bone*7 + part
    np_=[len(C[1][0]) for _,C in R]; po=np.repeat(np.arange(len(R)),np_); pe=np.concatenate([end(C[1][0]) for _,C in R]); pk=np.concatenate([C[1][1] for _,C in R])
    W=np.concatenate([o*7+j for j in range(4)]+[po*7+4+j for j in range(3)]); E=np.concatenate([e]*4+[pe]*3); K=np.concatenate([k[:,j] for j in range(4)]+[pk[:,j] for j in range(3)]); i=np.lexsort((E,W)); tol=np.tile([TOLR]*4+[TOLP]*3,len(R)); W,E,K=thin(W[i],E[i],K[i],tol)
    at=np.searchsorted(W,np.arange(len(R)*7+1)); return pack_g1a(b'\0\x21\1\0',dur,[(bid,4,[(E[at[7*n+j]:at[7*n+j+1]],K[at[7*n+j]:at[7*n+j+1]]) for j in range(7)]) for n,(bid,C) in enumerate(R)])
def check(x,z):
    """largest difference between the source and the result over all frames: angle, position, camera, length"""
    L,fps,R,_=g2a(x); _,d,_,B=g1a(z); D={b[0]:b for b in B}; fr=np.arange(0,L+0.01,1.0); m=[0,0,0,abs(d-L/fps)]
    for bid,C in R:
        if bid not in D: continue
        P=np.stack([ev(fr/fps,*c) for c in D[bid][2]],1); near=np.zeros(len(fr),bool)
        if len(R)==1 and 2 in C:
            Q=np.concatenate([ev2(fr,L,C[o]) for o in (0,1,2)],1); hit=np.isin(fr,np.concatenate([C[o][0] for o in (0,1,2)])); e=np.abs(P-Q).max(1); m[2]=max(m[2],e[~hit].max(initial=0)); continue
        v=ev2(fr,L,C[0]); q,_=quat(v,v); p=P[:,:4]; a=np.degrees(2*np.arccos(np.clip(np.abs((p*q).sum(1))/np.linalg.norm(p,axis=1),0,1))); m[0]=max(m[0],a[~np.isin(fr,C[0][0])].max(initial=0)); m[1]=max(m[1],np.abs(P[:,4:]-ev2(fr,L,C[1]))[~np.isin(fr,C[1][0])].max(initial=0))
    return m
