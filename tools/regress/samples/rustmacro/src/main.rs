mod other;
mod shapes;

use shapes::{Area, Circle, Square};

fn helper(x: u32) -> u32 { x + 1 }

macro_rules! getters {
    ($t:ty { $($field:ident : $ft:ty),* }) => {
        impl $t {
            $(pub fn $field(&self) -> &$ft { &self.$field })*
        }
    };
}

pub struct Point { x: i32, y: i32 }
getters!(Point { x: i32, y: i32 });

macro_rules! counters {
    ($($name:ident = $start:expr;)*) => {
        $(pub struct $name { count: u32 }
        impl $name {
            pub fn make() -> Self { let first = $start; $name { count: helper(first) } }
            pub fn next(&mut self) -> u32 { self.count += 1; self.count }
        })*
    };
}
counters! { Hits = 1 + 2; Misses = helper(3); }

fn main() {
    let c = Circle { r: 2 };
    let s = Square { r: 3 };
    println!("{} {}", c.area(2), s.area(3));
    let mut h = Hits::make();
    let mut m = Misses::make();
    h.next();
    m.next();
    let p = Point { x: 1, y: 2 };
    println!("{} {} {}", p.x(), p.y(), other::sum(&c));
}
