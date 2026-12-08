# Shadow fit test scene
#
# A wide ground disk (radius 60) with casters spread across it, well past the
# 20-unit box the shadow map used to cover. Every object should cast a shadow
# onto the ground, including the ones far from the origin. Z-up.
Display "Shadow fit" "Screen" "rgbdouble"
Format 1280 800
CameraEye 0 -70 35
CameraAt 0 0 0
CameraUp 0 0 1
CameraFOV 45
Clipping 0.5 300
Background 0.04 0.05 0.09
WorldBegin
AmbientLight 0.3 0.32 0.38 1.0
FarLight 0.5 -0.4 0.8  1.0 0.98 0.92  1.6
Surface "plastic"
Ka 0.3
Kd 0.75
Ks 0.2
Specular 1 1 1 20
Color 0.6 0.6 0.6
Disk 0 60 360
Color 0.85 0.3 0.25
XformPush
Translate 0 0 3
Sphere 3 -3 3 360
XformPop
Color 0.3 0.6 0.9
XformPush
Translate -35 10 4
Sphere 4 -4 4 360
XformPop
Color 0.3 0.85 0.4
XformPush
Translate 35 15 0
Cylinder 2 0 10 360
XformPop
Color 0.9 0.8 0.3
XformPush
Translate 10 -25 2
Sphere 2 -2 2 360
XformPop
WorldEnd
