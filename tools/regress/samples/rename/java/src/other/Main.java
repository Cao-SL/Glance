package other;

import demo.Circle;
import demo.Shape;

class Main {
    /** Uses {@link Circle}. */
    static double run(Shape s) {
        Circle c = new Circle(2);
        Shape t = () -> 3;
        Circle.Inner i = null;
        return c.area() + s.area() + t.area();
    }
}
