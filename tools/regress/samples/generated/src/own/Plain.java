package own;

import lombok.*;

class Plain {
    @Getter private val held;
    int f() {
        val v = null;
        return v.size() + getHeld().size();
    }
}
