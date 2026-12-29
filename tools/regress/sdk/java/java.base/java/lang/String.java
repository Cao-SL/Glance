package java.lang;

/** Character strings. */
public final class String implements Comparable<String>, CharSequence {
    public int length() { return 0; }
    public char charAt(int index) { return 0; }
    public int compareTo(String other) { return 0; }
    /** Without the white space at both ends. */
    public String trim() { return this; }
    /** In upper case. */
    public String toUpperCase() { return this; }
    public boolean isEmpty() { return length() == 0; }
    public static String valueOf(Object obj) { return obj.toString(); }
    public static String join(CharSequence delimiter, CharSequence... elements) { return null; }
}
