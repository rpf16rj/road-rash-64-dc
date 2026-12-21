"""Generate the Road Rash 64 VMU screen: src/dc_vmu_art.h (48x32 frame drawn on every VMU), the
DreamColor Plus colour version under dreamcolor_vmu/, and previews under art/.
Run: python tools/make_vmu_art.py [cover image]   (default art/road_rash_64.jpeg)"""
import sys
W,H=48,32
g=[[0]*W for _ in range(H)]
F3={ # 3x5
'R':["##.","#.#","##.","#.#","#.#"],'O':[".#.","#.#","#.#","#.#",".#."],'A':[".#.","#.#","###","#.#","#.#"],
'D':["##.","#.#","#.#","#.#","##."],'S':[".##","#..",".#.","..#","##."],'H':["#.#","#.#","###","#.#","#.#"],
'E':["###","#..","##.","#..","###"],'M':["#.#","###","###","#.#","#.#"],'C':[".##","#..","#..","#..",".##"],
'T':["###",".#.",".#.",".#.",".#."],'N':["#.#","###","###","###","#.#"],' ':["...","...","...","...","..."],
'P':["##.","#.#","##.","#..","#.."]}
F5={'6':[".###.","#....","#....","####.","#...#","#...#",".###."],'4':["...#.","..##.",".#.#.","#..#.","#####","...#.","...#."]}
def text3(s,y):
    w=len(s)*4-1; x0=(W-w)//2
    for i,ch in enumerate(s):
        for r,row in enumerate(F3[ch]):
            for c,p in enumerate(row):
                if p=='#': g[y+r][x0+i*4+c]=1
def big(s,x0,y0,sc=2):
    for i,ch in enumerate(s):
        for r,row in enumerate(F5[ch]):
            for c,p in enumerate(row):
                if p=='#':
                    for dy in range(sc):
                        for dx in range(sc): g[y0+r*sc+dy][x0+i*(5*sc+2)+c*sc+dx]=1
def ring(cx,cy,r):
    for y in range(H):
        for x in range(W):
            d=((x-cx)**2+(y-cy)**2)**.5
            if r-0.8<=d<=r+0.4: g[y][x]=1
    g[cy][cx]=1
def line(x0,y0,x1,y1):
    n=max(abs(x1-x0),abs(y1-y0),1)
    for k in range(n+1):
        g[round(y0+(y1-y0)*k/n)][round(x0+(x1-x0)*k/n)]=1
# Pixel version of the Road Rash 64 logo: the metal plate with its spike, ROADRASH in bold
# block letters across it and the 64 hanging below (the full colour logo is the DreamColor one).
L={ # 5x11, 2-pixel strokes
'R':["####.","#####","##.##","##.##","##.##","#####","####.","##.##","##.##","##.##","##.##"],
'O':[".###.","#####","##.##","##.##","##.##","##.##","##.##","##.##","##.##","#####",".###."],
'A':[".###.","#####","##.##","##.##","##.##","#####","#####","##.##","##.##","##.##","##.##"],
'D':["####.","#####","##.##","##.##","##.##","##.##","##.##","##.##","##.##","#####","####."],
'S':[".####","#####","##...","##...","####.",".####","...##","...##","...##","#####","####."],
'H':["##.##","##.##","##.##","##.##","#####","#####","##.##","##.##","##.##","##.##","##.##"]}
D={ # 6x10
'6':["..###.",".##...","##....","#####.","######","##..##","##..##","##..##","######",".####."],
'4':["...##.","..###.",".####.","##.##.","##.##.","######","######","...##.","...##.","...##."]}
def put(glyph,x0,y0):
    for r,row in enumerate(glyph):
        for c,p in enumerate(row):
            if p=='#' and 0<=y0+r<H and 0<=x0+c<W: g[y0+r][x0+c]=1
# Layout follows the cover logo: a dark metal plate with light letters, the spike crown on top,
# the 64 hanging under the middle with the chain running diagonally behind it.
P0,P1=5,19                                         # plate rows
for y in range(P0,P1+1):
    for x in range(W): g[y][x]=1
for y,(cut) in ((P0,2),(P0+1,1),(P1-1,1),(P1,2)):  # bevelled plate corners
    for x in list(range(cut))+list(range(W-cut,W)): g[y][x]=0
# spike crown: a tall centre spike with a smaller one either side
crown=["......##......",
       "......##......",
       ".....####.....",
       ".#..######..#.",
       "##############"]
for r,row in enumerate(crown):
    for c,p in enumerate(row):
        if p=='#': g[r][17+c]=1
# letters cut out of the plate (light metal on the dark plate)
for i,ch in enumerate("ROADRASH"):
    x0=i*6
    for r,row in enumerate(L[ch]):
        for c,p in enumerate(row):
            if p=='#': g[P0+2+r][x0+c]=0
# chain from under the R of ROAD down to the lower right, behind the 64: links drawn as
# alternating open ovals (seen flat) and short bars (seen edge-on) along the diagonal
x,y=3,P1+1
k=0
while x<W-3 and y<H-1:
    if k%2==0:
        for dx,dy in ((1,0),(2,0),(0,1),(3,1),(1,2),(2,2)):
            if y+dy<H: g[y+dy][x+dx]=1
        x+=4; y+=1
    else:
        for dx,dy in ((0,1),(1,1),(1,2),(2,2)):
            if y+dy<H and x+dx<W: g[y+dy][x+dx]=1
        x+=3; y+=1
    k+=1
# the 64 with a clear 1-pixel border so it reads over the chain
six=D['6']; four=D['4']
for (gl,x0) in ((six,17),(four,24)):
    for r in range(-1,len(gl)+1):
        for c in range(-1,7):
            y,x=P1+2+r,x0+c
            if 0<=y<H and 0<=x<W and y>P1: g[y][x]=0
for (gl,x0) in ((six,17),(four,24)):
    put(gl,x0,P1+2)
for y in range(H): print(''.join('#' if v else '.' for v in g[y]), file=sys.stderr)
# Outputs: the frame for vmu_draw_lcd, the DreamColor Plus colour version (the cover image given
# as the first argument, or the default below) and previews. See tools/vmu_out.py.
import os
here = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, here)
import vmu_out
root = os.path.dirname(here)
color_src = sys.argv[1] if len(sys.argv) > 1 else os.path.join(root, "art", "road_rash_64.jpeg")
os.makedirs(os.path.join(root, "art"), exist_ok=True)
h = vmu_out.write_header(os.path.join(root, "src", "dc_vmu_art.h"), g, "k_vmu_lcd", "Road Rash 64")
vmu_out.write_dreamcolor(os.path.join(root, "dreamcolor_vmu"), "ROAD_RASH_64_DC", h, color_src, os.path.join(root, "art"))
# Save-file icon: the colour image reduced to 32x32, 16 colours (vmu_out.write_icon_header).
icon = vmu_out.write_icon_header(os.path.join(root, "src", "dc_vmu_icon.h"), color_src, "Road Rash 64")
vmu_out.write_icon_preview(icon, os.path.join(root, "art", "vmu_icon_preview.png"))
vmu_out.write_mono_preview(g, os.path.join(root, "art", "vmu_mono_preview.png"))
print(f"hash 0x{h:08X}")
