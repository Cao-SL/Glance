package shop;

import java.util.List;
import lombok.*;
import lombok.experimental.*;

@Value
@Builder(toBuilder = true)
@WithBy
@FieldNameConstants
public class Item {
    String name;
    int count;
    @Builder.Default boolean active = true;
    double price;
    @FieldNameConstants.Exclude List<String> tags;
}
