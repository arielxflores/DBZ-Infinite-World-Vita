import sys; sys.path.insert(0,'.')
from ops import *
def render_clean(tex, tris, k):
    # each triangle samples only its own UV box (no neighbours from the atlas)
    W,H=tex.size
    allP=np.array([[x,y] for tri in tris for x,y,s,t,q in tri])
    ox,oy=allP.min(axis=0); ex,ey=allP.max(axis=0)
    canvas=Image.new('RGBA',(int(np.ceil((ex-ox)*k))+2,int(np.ceil((ey-oy)*k))+2),(0,0,0,0))
    seen=[]
    for tri in tris:
        P=np.array([[(x-ox)*k,(y-oy)*k] for x,y,s,t,q in tri]); T=np.array([[s*W,t*H] for x,y,s,t,q in tri])
        u0,v0=T.min(axis=0); u1,v1=T.max(axis=0)
        cu0,cv0,cu1,cv1=int(np.floor(u0+0.5)),int(np.floor(v0+0.5)),int(np.ceil(u1-0.5)),int(np.ceil(v1-0.5))
        if cu1<=cu0 or cv1<=cv0: continue
        src=tex.crop((cu0,cv0,cu1,cv1))
        T2=T-np.array([cu0,cv0])
        A=np.hstack([P,np.ones((3,1))])
        try: M=np.linalg.solve(A,T2)
        except np.linalg.LinAlgError: continue
        x0,y0=np.floor(P.min(axis=0)).astype(int); x1,y1=np.ceil(P.max(axis=0)).astype(int)
        w,h=x1-x0,y1-y0
        a,b,c=M[0,0],M[1,0],M[2,0]+M[0,0]*x0+M[1,0]*y0
        d,e,f=M[0,1],M[1,1],M[2,1]+M[0,1]*x0+M[1,1]*y0
        # premultiplied resampling to avoid dark/white fringes
        sa=np.asarray(src).astype(np.float32); pm=sa.copy(); pm[...,:3]*=sa[...,3:4]/255.0
        pmi=Image.fromarray(np.uint8(np.clip(pm,0,255)),'RGBA')
        piece=np.asarray(pmi.transform((w,h),Image.AFFINE,(a,b,c,d,e,f),resample=Image.BICUBIC)).astype(np.float32)
        mask=Image.new('L',(w,h),0); ImageDraw.Draw(mask).polygon([(px-x0,py-y0) for px,py in P],fill=255)
        m=np.asarray(mask).astype(np.float32)/255.0
        piece[...,3]*=m; piece[...,:3]*=m[...,None]
        # composite premultiplied "over" into canvas (canvas kept premultiplied in a float buffer)
        if not hasattr(render_clean,'buf') or render_clean.buf.shape[:2]!=(canvas.size[1],canvas.size[0]): pass
        seen.append((x0,y0,piece))
    buf=np.zeros((canvas.size[1],canvas.size[0],4),np.float32)
    for x0,y0,piece in seen:
        h,w=piece.shape[:2]; reg=buf[y0:y0+h,x0:x0+w]; p=piece[:reg.shape[0],:reg.shape[1]]
        a=p[...,3:4]/255.0
        reg[...]=p+reg*(1-a)
    out=buf.copy(); al=np.maximum(out[...,3:4],1e-3); out[...,:3]=out[...,:3]/al*255.0
    out=np.clip(out,0,255).astype(np.uint8)
    return Image.fromarray(out,'RGBA'), (ox,oy)
def dedupe(op):
    # the title draws some characters more than once (a glow under them): keep each texture region once
    tris=quads(op); keep=[]; boxes=[]
    for i in range(0,len(tris),2):
        q=tris[i:i+2]
        st=np.array([[s,t] for tri in q for x,y,s,t,qq in tri]); bx=tuple(np.round(np.r_[st.min(0),st.max(0)],2))
        if any(np.allclose(bx,b,atol=0.02) for b in boxes): continue
        boxes.append(bx); keep+=q
    return keep
if __name__=='__main__':
    ops=load_ops(4250)
    names={490:'buu',792:'cell',26:'frieza',749:'piccolo',181:'hercule',999:'goten',310:'trunks',227:'gohan',344:'videl',473:'vegeta',521:'goku',988:'bg'}
    for o in ops:
        if o['fbp']!='070' or o['tex'] not in names: continue
        tex=tex_image(o['tex'])
        im,org=render_clean(tex, dedupe(o) if o['tex']!=988 else quads(o), 4)
        im=im.crop(im.getbbox()); im.save('cut_%s.png'%names[o['tex']])
        print(names[o['tex']], im.size, 'quads', len(dedupe(o))//2)
