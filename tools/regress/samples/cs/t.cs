using System;
using System.Collections.Generic;

namespace Demo;

public record Rec(int A, string B);
public record struct Mut(int A);
public readonly record struct Fix(int A);

public class Props {
  public int Once { get; init; }
  public int Often { get; set; }
  public int Body { get => 1; init { } }
}

public static class Tuples {
  static (int, string) Pair() => (1, "a");

  public static int Use(Rec r, Mut m, Fix f, Props p, List<(string, int)> list, ValueTuple<int, string> v) {
    int n = r.A + m.A + f.A + p.Once + p.Often + p.Body;
    n += Pair().Item1;
    var made = (n, 2, name: "x");
    n += made.Item2 + made.Item3.Length;
    foreach (var e in list) n += e.Item2;
    if (list is [{ Item2: > 3 }]) n++;
    var deep = (1, (2, 3));
    return n + deep.Item2.Item1 + v.Item1;
  }
}
