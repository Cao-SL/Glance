package java.util;

/** An ordered collection. */
public interface List<E> extends Collection<E> {
    /** Appends an element. */
    boolean add(E e);
    void add(int index, E element);
    /** The element at a position. */
    E get(int index);
    static <E> List<E> of(E... elements) { return null; }
}
