import { pick, Item } from "./m";
const all: Item[] = [{ id: 1, label: "a" }];
const one = pick(all, 1);
const up = one!.label.toUpperCase();
document.addEventListener("click", () => console.log(up));
const names = all.map(i => i.label);

