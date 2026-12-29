mod other;

macro_rules! shape {
    ($name:ident, $field:ident) => {
        #[derive(Clone, Debug)]
        pub struct $name { pub $field: u32 }
        impl $name {
            pub fn area(&self, scale: u32) -> u32 { self.$field * scale }
        }
    };
}

macro_rules! numbered {
    ($name:ident) => {
        pub fn $name() -> u32 { 1 }
        pub fn ${concat($name, _len)}() -> u32 { 2 }
    };
}

shape!(Square, side);
shape!(Circle, radius);
numbered!(first);

fn total(s: &Square, c: &Circle) -> u32 {
    s.area(2) + s.side + c.area(3) + c.radius
}

fn main() {
    let s = Square { side: 3 };
    let c = s.clone();
    println!("{} {}", total(&c, &Circle { radius: 1 }), first() + first_len());
    std::thread::current().id();
    KEY.with(|k| k.clone());
    other::run(s);
}

thread_local! { static KEY: u32 = 1; }
mod pair;
