package app;

public record Pt(int left, int right) {
    public Pt {
        if (left < 0) throw new IllegalArgumentException("left");
    }
    public int left() { return left; }
}
