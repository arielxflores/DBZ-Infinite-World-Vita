import re, glob, sys, numpy as np
sys.path.insert(0,'..')
from pam import readpam
from PIL import Image, ImageDraw
LOG='../h31/la1/run.out'; TEX='../h31/la1/tex'
def load_ops(lst):
    lines=open(LOG).read().split('\n'); ops=[]
    for i,l in enumerate(lines):
        m=re.match(r'area: list %d op (\d+): fbp (\w+) fbw \d+ tex (-?\d+) prim \d+ (\d+) vertices( \(sprites\))?,.*abe (\d) tfx (\d).*rgba (\d+) (\d+) (\d+) (\d+)'%lst,l)
        if not m: continue
        vs=[]
        for k in range(1,200):
            mm=re.match(r'  v\d+: (-?[\d.]+) (-?[\d.]+)  st (-?[\d.]+) (-?[\d.]+) q ([\d.]+)',lines[i+k])
            if not mm: break
            vs.append(tuple(float(x) for x in mm.groups()))
        ops.append(dict(op=int(m.group(1)),fbp=m.group(2),tex=int(m.group(3)),n=int(m.group(4)),sprites=bool(m.group(5)),abe=int(m.group(6)),rgba=tuple(int(m.group(j)) for j in (8,9,10,11)),v=vs))
    return ops
def tex_image(slot):
    fs=glob.glob('%s/*_slot%d.pam'%(TEX,slot))
    if not fs: return None
    im=readpam(fs[0]); a=np.asarray(im).copy(); a[...,3]=np.minimum(255,a[...,3].astype(int)*2)
    return Image.fromarray(a,'RGBA')
def render_tris(canvas, tex, tris, k, ox, oy):
    W,H=tex.size
    for tri in tris:
        P=np.array([[ (x-ox)*k, (y-oy)*k] for x,y,s,t,q in tri]); T=np.array([[s*W, t*H] for x,y,s,t,q in tri])
        A=np.hstack([P,np.ones((3,1))])
        try: M=np.linalg.solve(A,T)   # dest->src affine (3x2)
        except np.linalg.LinAlgError: continue
        x0,y0=np.floor(P.min(axis=0)).astype(int); x1,y1=np.ceil(P.max(axis=0)).astype(int)
        w,h=x1-x0,y1-y0
        if w<=0 or h<=0: continue
        a,b,c=M[0,0],M[1,0],M[2,0]+M[0,0]*x0+M[1,0]*y0
        d,e,f=M[0,1],M[1,1],M[2,1]+M[0,1]*x0+M[1,1]*y0
        piece=tex.transform((w,h),Image.AFFINE,(a,b,c,d,e,f),resample=Image.BICUBIC)
        mask=Image.new('L',(w,h),0); ImageDraw.Draw(mask).polygon([(px-x0,py-y0) for px,py in P],fill=255)
        pa=np.asarray(piece).copy(); pa[...,3]=(pa[...,3].astype(int)*np.asarray(mask)//255).astype(np.uint8)
        layer=Image.new('RGBA',canvas.size,(0,0,0,0)); layer.paste(Image.fromarray(pa,'RGBA'),(x0,y0))
        canvas.alpha_composite(layer)
def quads(op):
    v=op['v']; tris=[v[i:i+3] for i in range(0,len(v)-2,3)]
    return tris
