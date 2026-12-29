pub trait Area {
    fn area(&self) -> i32;
}
pub struct Rect {
    pub width: i32,
    pub height: i32,
}
impl Area for Rect {
    fn area(&self) -> i32 {
        self.width * self.height
    }
}
pub fn make(width: i32, height: i32) -> Rect {
    Rect { width, height }
}
