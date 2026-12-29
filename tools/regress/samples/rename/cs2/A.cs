class P { public int Id; }
class Q {
  void F(P p) {
    var x = new { p.Id };
    var y = x.Id;
    var z = new { Id = p.Id };
    int a = z.Id;
    if (p is { Id: 3 }) a = 1;
    var q = new P { Id = 2 };
  }
}
