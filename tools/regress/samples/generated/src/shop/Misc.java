package shop;

import lombok.*;
import lombok.experimental.*;

@StandardException
class ShopException extends RuntimeException {}

@UtilityClass
class Prices {
    int TAX = 3;
    int gross(int net) { return net + TAX; }
}

class Store {
    private final Object guard = new Object();
    private String owner;

    @Synchronized("guard")
    void open(@NonNull String by) { owner = by; }
    @Locked
    @SneakyThrows
    String close() { return owner; }
    @Tolerate
    Store() {}
}
