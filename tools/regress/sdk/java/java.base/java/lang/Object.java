package java.lang;

/** The root of the class hierarchy. */
public class Object {
    public Object() {}
    public final native Class<?> getClass();
    public native int hashCode();
    public boolean equals(Object obj) { return this == obj; }
    public String toString() { return ""; }
}
