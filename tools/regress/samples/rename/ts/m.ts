export interface Item { name: string; size: number }
export function load(id: number): Item {
  const name = "n" + id;
  return { name, size: id };
}
export const rate = 2;
export default class Widget {
  constructor(private title: string, public size = 1) {}
  show() { return this.title + this.size; }
}
export class Sub extends Widget {
  show() { return super.show() + "!"; }
}
export interface Drawable { draw(): void }
export class Circle implements Drawable { draw() {} }
export class Square implements Drawable { draw() {} }
