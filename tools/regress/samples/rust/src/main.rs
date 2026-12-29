mod shape;

use shape::{Circle, Shape};
use std::collections::HashMap;

fn biggest<T: Shape>(items: &[T]) -> &T {
    let mut best = &items[0];
    for it in items {
        if it.area() > best.area() {
            best = it;
        }
    }
    best
}

fn main() {
    let c = Circle::new(2.0, "round");
    let all = vec![c];
    let b = biggest(&all);
    println!("{}", b.describe());
    let mut m: HashMap<String, f64> = HashMap::new();
    m.insert(b.label.trim().to_string(), b.area());
    let n = all.len();

}
