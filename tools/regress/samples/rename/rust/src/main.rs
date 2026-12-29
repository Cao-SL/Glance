mod shape;
use shape::{make, Area, Rect as R};

fn main() {
    let width = 3;
    let r = R { width, height: 2 };
    let R { width: w, height } = r;
    let q = make(w, height);
    if let shape::Rect { ref width, .. } = q {
        println!("{width} {}", width);
    }
    println!("{}", q.area() + Area::area(&q));
}
