package app;

import lombok.val;

class Use {
    void run(Car car, Van van, Item item, Startable s, java.util.List<Item> all) {
        car.start();
        s.start();
        van.title();
        val b = item.withUserNameBy(n -> n.trim()).withOpenBy(o -> !o);
        b.getUserName();
        String key = Item.Fields.userName;
        for (val one : all) one.getUserName();
    }
}
