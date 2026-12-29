impl<T> Foo for Vec<T>
where
    T: Tr<T, { 1 }>,
{
}
