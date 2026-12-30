#[macro_use]
mod macros;
mod shop;

use shop::{Item, Shop, ShopError};
use std::fmt::Write;

fn main() {
    let mut shop = Shop::new();
    list![shop; "apple", 3; "pear", 5];
    let first = pick!(shop, 0);
    first.price.count_ones();
    let names = strings!["a", "b"];
    names.len();
    names[0].as_str().len();
    make_let!(total, shop.sum());
    total.leading_zeros();
    let y = 1u8;
    shadow!(y);
    y.to_uppercase();
    println!("{} {total} {first:?}", first.name.len());
    assert_eq!(first.price, total, "not {}", names.len());
    let found = matches!(shop.find("apple"), Some(i) if i.price > 2);
    found.then_some(1);
    let v = vec![Item::new("fig", 1)];
    v.first().unwrap().price.pow(2);
    let mut text = String::new();
    write!(text, "{}", v.len()).unwrap();
    let t = format!("{}", text.len());
    t.trim();
    let _ = run(&shop);
}

fn run(shop: &Shop) -> Result<u32, ShopError> {
    let one = ensure_some!(shop.find("pear"), ShopError::Missing);
    guard!(one.price > 0, ShopError::Empty);
    let sum = sum_all!(one.price, shop.sum(), twice!(one.price));
    hygienic!(sum);
    let r = each!(shop.items, |it| it.price.count_ones());
    r.len();
    Ok(sum.pow(1))
}

fn inner() -> usize {
    macro_rules! local {
        ($a:expr) => {{
            let kept = $a;
            kept.len() + OFFSET
        }};
    }
    const OFFSET: usize = 2;
    let kept = String::from("x");
    let n = local!(kept.as_str());
    n.count_ones();
    helper_fn!(helper);
    helper(n).to_string();
    n
}

impl Shop {
    pub fn total(&self) -> u32 {
        let me = same!(self);
        me.sum() + same!(self.sum()) + same!(Self::START)
    }
}
