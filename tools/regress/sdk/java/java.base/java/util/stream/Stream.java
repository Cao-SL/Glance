package java.util.stream;

import java.util.function.Consumer;
import java.util.function.Function;

public interface Stream<T> {
    /** The results of a function on every element. */
    <R> Stream<R> map(Function<? super T, ? extends R> mapper);
    void forEach(Consumer<? super T> action);
}
