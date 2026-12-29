export interface Item { id: number; label: string }
export function pick(items: Item[], id: number): Item | undefined {
  return items.find(i => i.id === id);
}
