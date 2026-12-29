import { load, Item, Circle, Drawable } from './m';
import Widget from './m';
const one = load(1);
const { name } = one;
const { size: big } = one;
console.log(name, one.name, big);
function f({ name, size }: Item) { return name + size; }
f({ name, size: 3 });
const w = new Widget("a");
w.show();
const d: Drawable = new Circle();
d.draw();
new Circle().draw();
let any: any = one;
any.name;
// load is in a comment, name too
const text = "load";
