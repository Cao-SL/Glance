package app;

import java.util.List;
import lombok.*;

@Data
@Builder
@ToString(exclude = {"secret", "label"})
@EqualsAndHashCode(of = "id")
public class User implements Named {
    private int id;
    private String name;
    private String secret;
    private String label;
    private boolean isAdmin;
    private boolean open;
    @Singular private List<String> tags;
    private int size;
    @Getter(AccessLevel.NONE) private int hidden;

    public int getWidth() { return size; }

    void test() {
        this.label = getLabel() + "label";
        setLabel(label);
    }
}
