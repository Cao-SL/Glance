package shop;

import lombok.Getter;
import lombok.RequiredArgsConstructor;
import lombok.experimental.Delegate;

@RequiredArgsConstructor
public class Car implements Startable {
    private interface Titled { String title(); }
    private interface Stops { void stop(); }

    @Delegate(excludes = Stops.class)
    private final Engine engine;
    @Delegate(types = {Titled.class}) @Getter
    private final Plate plate;

    public int speed() { return 2 * engine.speed(); }
    void test() { start(); }
}

class Plate {
    public String title() { return "AB"; }
    public int digits() { return 12; }
}
