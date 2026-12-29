use std::f64::consts::PI;

/// A thing with an area.
pub trait Shape {
    fn area(&self) -> f64;
    fn name(&self) -> String;
    fn describe(&self) -> String {
        format!("{} {}", self.name().to_uppercase(), self.area())
    }
}

pub struct Circle {
    pub r: f64,
    pub label: String,
}

impl Circle {
    pub fn new(r: f64, label: &str) -> Self {
        Circle { r, label: label.to_string() }
    }
}

impl Shape for Circle {
    fn area(&self) -> f64 {
        PI * self.r * self.r
    }
    fn name(&self) -> String {
        self.label.clone()
    }
}
