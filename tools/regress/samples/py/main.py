import os
from pkg import Circle, Shape
from pkg.shapes import Point


def biggest(items: list[Shape]) -> Shape:
    best = items[0]
    for it in items:
        if it.area() > best.area():
            best = it
    return best


c = Circle(2.0)
print(c.describe())
p = Point(1, 2)
names = [s.name for s in [c]]
path = os.path.join("a", "b")
text = path.strip()
b = biggest([c])

