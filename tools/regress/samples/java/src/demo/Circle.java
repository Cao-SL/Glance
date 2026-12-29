package demo;

public record Circle(double r, String label) implements Shape {
    @Override
    public double area() {
        return Math.PI * r * r;
    }

    @Override
    public String name() {
        return label;
    }
}
