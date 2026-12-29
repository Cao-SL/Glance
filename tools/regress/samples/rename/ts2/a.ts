interface T { a: number; b?: string }
declare const t: T;
let a = 0, b: string | undefined;
({ a, b = "x" } = t);
console.log(a, b, { a });
const { b: bb = "q", ...rest } = t;
const f = ({ a = 1 }: T) => a;
type K = T["a"];
const k: keyof T = "a";
export {};
