/// What has an area.
pub trait Area {
    fn area(&self, scale: u32) -> u32;
}

macro_rules! shape {
    ($name:ident, $field:ident) => {
        /// A shape.
        #[derive(Clone, Debug)]
        pub struct $name { pub $field: u32 }
        impl Area for $name {
            fn area(&self, scale: u32) -> u32 { twice(self.$field) * scale }
        }
    };
}

macro_rules! shapes {
    ($($n:ident)*) => { $(shape!($n, r);)* };
}

fn twice(n: u32) -> u32 { n * 2 }

shapes!(Circle Square);
