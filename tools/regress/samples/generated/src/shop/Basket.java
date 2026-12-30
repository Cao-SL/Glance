package shop;

import java.util.ArrayList;
import java.util.List;
import lombok.experimental.Delegate;

public class Basket<T> {
    @Delegate
    private final List<T> items = new ArrayList<>();
}

class Ping {
    @Delegate private Pong pong;
    public void ping() {}
}

class Pong {
    @Delegate private Ping ping;
    public void pong() {}
}

class Garage {
    @Delegate
    public Engine engine() { return Engine.make(); }
}
