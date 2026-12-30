macro_rules! list {
    ($shop:expr; $($name:literal, $price:expr);* $(;)?) => {
        $( $shop.add($crate::shop::Item::new($name, $price)); )*
    };
}
macro_rules! pick {
    ($shop:ident, $n:expr) => { $shop.items[$n].clone() };
}
macro_rules! strings {
    ($($s:expr),* $(,)?) => { vec![$(String::from($s)),*] };
}
macro_rules! make_let {
    ($name:ident, $e:expr) => { let $name = $e; };
}
macro_rules! shadow {
    ($name:ident) => { let $name = "text"; };
}
macro_rules! ensure_some {
    ($e:expr, $err:expr) => {
        match $e {
            Some(v) => v,
            None => return Err($err),
        }
    };
}
macro_rules! guard {
    ($c:expr, $err:expr) => { if !$c { return Err($err); } };
}
macro_rules! sum_all {
    ($a:expr) => { $a };
    ($a:expr, $($rest:expr),+) => { $a + sum_all!($($rest),+) };
}
macro_rules! twice {
    ($a:expr) => { $a * 2 };
}
macro_rules! hygienic {
    ($a:expr) => { let sum = "hidden"; let _ = (sum.len(), $a); };
}
macro_rules! each {
    ($items:expr, |$x:ident| $body:expr) => {{
        let mut out = Vec::new();
        for $x in $items.iter() { out.push($body); }
        out
    }};
}
macro_rules! helper_fn {
    ($name:ident) => { fn $name(n: usize) -> u64 { n as u64 } };
}
macro_rules! same {
    ($($t:tt)*) => { $($t)* };
}
