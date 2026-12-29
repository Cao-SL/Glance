package app;

import lombok.*;

@Builder
@With
public record Rec(int count, String text) {
    int twice() { return count() + count; }
}
