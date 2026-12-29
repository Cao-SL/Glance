package demo;

import lombok.*;

@Data
@Builder
public class User {
    private String name;
    private boolean active;
    @With private final int id;
}
