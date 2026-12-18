import sys,math
sys.path.insert(0,'lib')
import cadquery as cq
W=cq.Workplane
def cyl(r,a,b):return W().circle(r).extrude(b-a).translate((0,0,a))
knob=cyl(10.5,-17,-4.25).edges('<Z').fillet(1.6).edges('>Z').fillet(.6)
flutes=[]
for j in range(28):
 t=math.pi*(j+.5)/14
 flutes.append(cyl(.88,-17.2,-4).translate((10.95*math.cos(t),10.95*math.sin(t),0)).val())
knob=knob.cut(cq.Compound.makeCompound(flutes))
knob=knob.cut(cyl(3.7,-7.45,-3))
hole=cyl(3.13,-14.65,-7.4).intersect(W().box(10,10,10).translate((3.36,0,-11)))
knob=knob.cut(hole).cut(W().center(0,6.6).slot2D(5.2,1.15,90).extrude(.75).translate((0,0,-17.1)))
key=cyl(3.18,-5.45,-1.82).edges('<Z').fillet(.85).union(cyl(4.04,-1.94,-1.12).edges().fillet(.12))
ass=cq.Assembly(name='V3_controls')
origin=(83.811298507,-118.164579506,-124.89579787)
def insert(obj,n,x,y,col):
 assert obj.val().isValid() and len(obj.solids().vals())==1
 ass.add(obj.translate((x,y,0)).translate(origin),name=n,color=cq.Color(*col))
insert(knob,'Encoder_D6',-24.03332,39.84072,(.08,.135,.19))
for i in range(5):insert(key,'Button_'+str(i+1),-26.33,-29.55+i*12.205,(.99,.39,.045) if i==0 else (.10,.16,.22))
ass.save('V3_controls.step')
knob.translate((0,0,17)).val().exportStl('V3_encoder.stl',tolerance=.015,angularTolerance=.08)
key.rotate((0,0,0),(1,0,0),180).translate((0,0,-1.12)).val().exportStl('V3_button_5x.stl',tolerance=.015,angularTolerance=.08)
