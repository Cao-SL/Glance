pub struct Node {
    pub id: u32,
    pub kids: Vec<Node>,
}

fn leaf(id: u32) -> Node {
    Node { id, kids: Vec::new() }
}

macro_rules! node {
    ($id:expr $(, $kid:expr)*) => {{
        let mut made = $crate::leaf($id);
        $( made.kids.push($kid); )*
        made
    }};
}
macro_rules! take {
    ($from:expr, $field:ident) => { let $field = $from.$field; };
}
macro_rules! lets {
    ($($name:ident = $e:expr);*) => { $( let $name = $e; )* };
}

fn main() {
    lets!(root = node!(1, node!(2)); extra = 5);
    take!(root, id);
    println!("{} {}", id + extra, root.kids.len());
    let made = root.id;
    let other = node!(made);
    println!("{made} {}", other.id);
    count(&other);
}

fn count(node: &Node) -> usize {
    const STEP: usize = 1;
    macro_rules! add {
        ($e:expr) => { $e + STEP };
    }
    add!(node.kids.iter().map(count).sum::<usize>())
}

macro_rules! boxed {
    ($name:ident) => { let $name = Box::new($name); };
}

pub fn wrap() -> u32 {
    let part = leaf(4);
    boxed!(part);
    part.id
}
