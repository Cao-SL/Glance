package demo;

public class Circle implements Shape {
    private final double radius;

    public Circle(double radius) {
        this.radius = radius;
    }

    @Override
    public double area() {
        return radius * radius;
    }

    @Override
    public String toString() {
        return "Circle";
    }

    static class Inner {
    }
}
