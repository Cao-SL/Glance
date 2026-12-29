macro_rules! getters {
    ($t:ident { $($f:ident: $ty:ty),* }) => {
        impl $t {
            $(pub fn $f(&self) -> $ty { self.$f })*
        }
    };
}

pub struct Point { pub x: i32, pub y: i32 }
pub struct Other { pub x: i32 }

// given to a macro: the name of a method, and of the field it reads
getters!(Point { x: i32, y: i32 });

pub fn sum(p: &Point, o: &Other) -> i32 {
    p.x() + p.x + p.y() + o.x
}
