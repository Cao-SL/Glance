package app;

import lombok.*;
import lombok.experimental.*;

@Getter
@WithBy
@AllArgsConstructor
@FieldNameConstants
public class Item {
    private final String userName;
    private final boolean open;
    private final Object lock = new Object();

    @Synchronized("lock")
    void run() {}
}
