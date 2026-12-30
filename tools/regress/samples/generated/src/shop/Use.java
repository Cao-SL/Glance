package shop;

import java.util.ArrayList;
import java.util.function.Function;
import lombok.Cleanup;
import lombok.val;

class Use {
    void run(Car car, Item item, ArrayList<Item> all, Engine e) {
        car.start();
        car.title();
        car.speed();
        val names = new ArrayList<String>();
        val first = names.get(0);
        for (val one : all) one.getName();
        for (var two : all) two.getCount();
        final lombok.val far = first.trim();
        var basket = new Basket<String>();
        val head = basket.get(0);
        head.trim();
        Item b = item.withNameBy(n -> n.trim()).withCountBy(c -> c + 1).withActiveBy(a -> !a).withPriceBy(p -> p * 2);
        String key = Item.Fields.name;
        b.toBuilder().active(false).build();
        throw new ShopException("text", null);
    }
    int more(Ping p, Pong q, Garage g) {
        p.pong();
        q.ping();
        g.speed();
        @Cleanup val in = Engine.make();
        in.stop();
        return Prices.gross(Prices.TAX);
    }
}
