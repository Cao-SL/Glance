package shop;

public class Engine {
    private int speed;

    /** Turns it on. */
    public void start() { speed = 1; }
    public void stop() { speed = 0; }
    public int speed() { return speed; }
    void tune() {}
    public static Engine make() { return new Engine(); }
    @Override
    public String toString() { return "engine"; }
}
