package app;

import lombok.experimental.Delegate;

public class Car implements Startable {
    private interface Stops { void stop(); }
    private interface Titled { String title(); }

    @Delegate(excludes = Stops.class)
    private final Engine engine = new Engine();

    void test() { start(); }
}

class Van {
    private interface Titled { String title(); }
    @Delegate(types = Titled.class)
    private final Engine engine = new Engine();
}

interface Startable {
    void start();
}
