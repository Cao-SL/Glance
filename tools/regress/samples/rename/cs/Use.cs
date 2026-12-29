using Shop;
using Ord = Shop.Order;
class Use {
  static void Go() {
    Order o = new Order(1) { Note = "Order" };
    Ord p = new Ord(2);
    o.Save(id: 5);
    IStore s = o;
    s.Save(1);
    o.Run(count: 3);
    System.Console.WriteLine($"{o.Id} {nameof(Order)} {nameof(o.Id)}");
    var r = new Rec(X: 1);
    int q = r.X;
  }
}
record Rec(int X);
