from PIL import Image, ImageEnhance
import numpy as np, sys, json
W,H=840,500
L=json.load(open(sys.argv[1])); out=sys.argv[2]
canvas=Image.new('RGBA',(W,H),(0,0,0,255))
bg=Image.open('cut_bg.png').convert('RGBA')
x0,y0,x1=L['bgcrop']; y1=y0+(x1-x0)*H/W
bgc=bg.crop((int(x0),int(y0),int(x1),int(y1))).resize((W,H),Image.LANCZOS)
if 'bgadj' in L:
    bgc=ImageEnhance.Brightness(bgc).enhance(L['bgadj'][0]); bgc=ImageEnhance.Color(bgc).enhance(L['bgadj'][1])
canvas.alpha_composite(bgc)
for name,cx,top,h in L['chars']:
    im=Image.open('cut_%s.png'%name)
    w=int(round(im.width*h/im.height))
    a=np.asarray(im).astype(np.float32); a[...,:3]*=a[...,3:4]/255
    r=np.asarray(Image.fromarray(np.uint8(np.clip(a,0,255)),'RGBA').resize((w,int(h)),Image.LANCZOS)).astype(np.float32)
    al=np.maximum(r[...,3:4],1e-3); r[...,:3]=np.clip(r[...,:3]/al*255,0,255)
    im2=Image.fromarray(np.uint8(np.clip(r,0,255)),'RGBA')
    layer=Image.new('RGBA',(W,H),(0,0,0,0)); layer.paste(im2,(int(cx-w/2),int(top)),im2)
    canvas.alpha_composite(layer)
canvas.convert('RGB').save(out)
