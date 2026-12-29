import math
from dataclasses import dataclass


class Shape:
    """A thing with an area."""

    def __init__(self, name: str):
        self.name = name

    def area(self) -> float:
        raise NotImplementedError

    def describe(self) -> str:
        return self.name.upper() + " " + str(self.area())


class Circle(Shape):
    def __init__(self, r: float):
        super().__init__("circle")
        self.r = r

    def area(self) -> float:
        return math.pi * self.r ** 2


@dataclass
class Point:
    x: float
    y: float
