/// A thing to buy.
#[derive(Debug, Clone)]
pub struct Item {
    pub name: String,
    pub price: u32,
}

impl Item {
    pub fn new(name: &str, price: u32) -> Item {
        Item { name: name.to_string(), price }
    }
}

#[derive(Debug)]
pub enum ShopError {
    Missing,
    Empty,
}

pub struct Shop {
    pub items: Vec<Item>,
}

impl Shop {
    pub const START: u32 = 0;
    pub fn new() -> Shop {
        Shop { items: vec![] }
    }
    pub fn add(&mut self, item: Item) {
        self.items.push(item);
    }
    pub fn find(&self, name: &str) -> Option<&Item> {
        self.items.iter().find(|i| i.name == name)
    }
    pub fn sum(&self) -> u32 {
        sum_all!(self.items[0].price, Self::START)
    }
}
