import sys,os
sys.path.insert(0,'lib')
import cadquery as c
W=c.Workplane
def box(x,y,z,w,h,t,r=0):
 a=W().box(w,h,t,centered=(True,True,False))
 if r:a=a.edges('|Z').fillet(r)
 return a.translate((x,y,z))
def pin(x,y,z,r,h):return W().circle(r).extrude(h).translate((x,y,z))
def cut(a,tools):return a.cut(c.Compound.makeCompound([t.val() for t in tools]))
def tube(x,y,z,r,h,bore):return pin(x,y,z,r,h).cut(pin(x,y,z-1,bore,h+2))
def slots(a,tools):
 for t in tools:a=a.cut(t)
 return a
parts=[]
def add(a,name):
 assert a.val().isValid() and len(a.solids().vals())==1,name
 parts.append((a,name))
 print(name,round(a.val().Volume()),flush=True)
p=box(0,0,-3,100,108,17,6).edges('<Z').fillet(1).cut(box(0,0,0,94.8,102.8,17,3.4))
q=box(0,0,14,100,108,37,6).edges('>Z').fillet(1.5).cut(box(0,0,12,94.8,102.8,36,3.4))
# raised pillars supporting the controller and removable inter-board sleeves
for i,x in enumerate([-35.209,35.25]):
 for j,y in enumerate([-46.90,46.927]):
  p=p.union(pin(x,y,-.1,3.45,6.1)).cut(pin(x,y,-1.5,1.3,9))
  add(tube(x,y,6.823,2.95,14.588,1.7),f'Spacer_{i}{j}')
for x in [-44,44]:
 for y in [-48.8,48.8]:
  p=p.union(pin(x,y,-.1,4,14.1)).cut(pin(x,y,1,1.3,14))
  q=q.union(pin(x,y,14,4,34.2)).cut(pin(x,y,13,1.7,40)).cut(pin(x,y,43,3.25,10))
# front panel
for x in [-25.1,-8.31]:p=p.cut(pin(x,-42.48,-4,6.15,6))
p=p.cut(pin(22.21,-42.33,-4,8.25,6))
p=p.cut(pin(-24.03,39.84,-4,4.6,6)).cut(box(-24.03,39.84,-1.35,14.6,14.8,3,1))
p=p.cut(box(8.75,5.9,-4,44,64,6,1.8))
p=p.cut(pin(-17.94,-29.7,-4,2,6))
for i,y in enumerate([-29.55,-17.35,-5.14,7.06,19.27]):
 x=-26.33
 p=p.cut(pin(x,y,-4,3.25,6)).cut(pin(x,y,-2,4.55,3))
 add(pin(x,y,-4.1,2.9,2.3).union(pin(x,y,-1.82,4,.65)),f'Key_{i+1}')
p=cut(p,[pin(x,y,-4,.85,6) for x,y in [(-9.1,-30.9),(-6.5,-30.9),(-11.7,-30.9),(-9.1,-33.5),(-9.1,-28.3)]])
p=p.cut(box(-6,44.98,-4,10,5.5,6,1))
# USB, power terminal and service access
p=p.cut(box(6.12,-53,1,15,8,8,1))
p=p.cut(box(-49,28.8,5.8,7,16,10,1))
q=q.cut(box(48,36.41,13,9,17.4,23,1))
q=q.cut(box(37.5,36.41,46,8,16,8,2))
# opposed air paths
q=cut(q,[box(0,y,27,104,2.8,15,1.25) for y in range(-36,25,6)])
q=cut(q,[box(x,y,47,27,3,6,1.45) for x in [-16,16] for y in range(-36,37,6)])
add(p,'Control_face')
add(q,'Vented_cover')
ass=c.Assembly(name='BB_case')
for a,n in parts:
 a.val().exportStl(n+'.stl',tolerance=.02,angularTolerance=.12)
 ass.add(a.translate((83.811298507,-118.164579506,-124.89579787)),name=n,color=c.Color(*((.10,.19,.26) if n=='Control_face' else (.73,.79,.82) if n=='Vented_cover' else (.97,.49,.10))))
ass.save('BB_case.step')

