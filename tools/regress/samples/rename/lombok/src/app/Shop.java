package app;

import lombok.Builder;

public class Shop {
    private final String code;

    @Builder(builderMethodName = "make")
    Shop(String sku, int price) {
        this.code = sku + price;
    }
}
