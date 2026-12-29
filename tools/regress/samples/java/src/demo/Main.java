package demo;

import java.util.ArrayList;
import java.util.List;

public class Main {
    static <T extends Shape> T biggest(List<T> items) {
        T best = items.get(0);
        for (T it : items) {
            if (it.area() > best.area()) best = it;
        }
        return best;
    }

    public static void main(String[] args) {
        List<Circle> all = new ArrayList<>();
        all.add(new Circle(2, "round"));
        Circle b = biggest(all);
        System.out.println(b.describe() + b.label().trim());
        all.stream().map(c -> c.label()).forEach(System.out::println);

    }
}
