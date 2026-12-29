package own;

import lombok.*;

@Data
class Plain { private int size; }
class UsePlain { int f(Plain p) { return p.getSize(); } }
