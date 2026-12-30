#[macro_use]
mod macros;

struct Item {
    price: u32,
}

fn main() {
    let item = Item { price: 3 };
    declare!(copy, item.price);
    copy;
}
