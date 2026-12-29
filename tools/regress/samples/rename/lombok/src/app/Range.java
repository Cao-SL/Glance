package app;

public record Range(int from, int to) implements Starts {
    public Range(int from, int to) {
        this.from = from;
        this.to = Math.max(from, to);
    }
    public static int of(Starts s, Range r) {
        return s.from() + r.from() + r.to;
    }
}

record Tail(int end) implements Ends {}

interface Starts {
    int from();
}
interface Ends { int end(); }

record Later(int length) implements CharSequence {
    static int of(Later l) { return l.length(); }
}
