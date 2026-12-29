from pkg import area
from pkg.shapes import Shape as Sh, Box, Point, twice
import pkg.shapes as shapes

s = Sh(width=3, label="q")
print(area(width=2), area(3, height=4), shapes.area(width=1))
b = Box(1)
print(b.scale(factor=2), s.scale(1), s.width)
p = Point(left=1)
print(p.left, f"{s.width}")


def dyn(x):
    return x.width
