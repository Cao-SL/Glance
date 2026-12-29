impl<T> Foo for Vec<T>
where
    for<'a> &'a T: Tr<&'a T, { Assume::SAFETY }>,
{
}
