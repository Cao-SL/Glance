use crate::shapes::{Area, Circle};

pub fn sum(c: &Circle) -> u32 {
    let d = c.clone();
    d.area(1) + c.r + d.r
}
