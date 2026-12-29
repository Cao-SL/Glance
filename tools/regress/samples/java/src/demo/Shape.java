package demo;

/** A thing with an area. */
public interface Shape {
    double area();

    default String describe() {
        return name().toUpperCase() + " " + area();
    }

    String name();
}
