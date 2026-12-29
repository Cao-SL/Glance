from dataclasses import dataclass


class Shape:
    def __init__(self, width, label="x"):
        self.width = width
        self.label = label

    def scale(self, factor):
        return self.width * factor


class Box(Shape):
    def scale(self, factor):
        return super().scale(factor) + 1


@dataclass
class Point:
    left: int = 0
    top: int = 0


def area(width, height=1):
    """width of the area"""
    return width * height


def twice(shape: "Shape"):
    return area(width=shape.width, height=2)
