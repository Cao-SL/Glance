package java.util;

import java.util.stream.Stream;

public interface Collection<E> extends Iterable<E> {
    int size();
    boolean isEmpty();
    boolean add(E e);
    /** The elements as a stream. */
    default Stream<E> stream() { return null; }
}
