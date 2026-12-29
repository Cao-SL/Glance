global using System.Linq;
using System;
using static System.Math;
using Dict = System.Collections.Generic.Dictionary<string, int>;

namespace Shop.Core;

/// <summary>An order.</summary>
[Serializable]
public partial record Order(int Id, string Customer, decimal Total = 0m) : IEntity, IComparable<Order>
{
    public required List<Line> Lines { get; init; } = new();
    public int CompareTo(Order? other) => Total.CompareTo(other?.Total ?? 0);
}

public interface IRepo<T> where T : class, IEntity, new()
{
    T? Find(int id);
    event EventHandler<T> Changed;
    T this[int index] { get; }
}

public sealed class Repo<T>(IDb db, ILogger<Repo<T>> log) : IRepo<T>, IDisposable where T : class, IEntity, new()
{
    private readonly Dictionary<int, T> _items = [];
    public static int Count { get; private set; }
    public event EventHandler<T>? Changed;
    public T this[int index] => _items[index];
    T? IRepo<T>.Find(int id) => _items.TryGetValue(id, out var found) ? found : null;

    public async Task<IReadOnlyList<(string Name, int Qty)>> TopAsync(int n, CancellationToken ct = default)
    {
        await using var conn = await db.OpenAsync(ct);
        var q = from o in conn.Orders
                where o.Total > 10
                join c in conn.Customers on o.Customer equals c.Name into g
                orderby o.Total descending
                select new { o.Id, Name = o.Customer, Count = g.Count() };
        var list = new List<(string, int)>();
        foreach (var (name, qty) in q.Select(x => (x.Name, x.Count)).Take(n))
            list.Add((name, qty));
        if (list is [var first, .., { Item2: > 3 } last] && first.Item1 is string s and not "")
            log.Info($"top {s,-10} {last.Item2:N0} {{literal}} {(n > 1 ? "many" : "one")}");
        Func<int, int, int> add = static (a, b) => a + b;
        int Local(int v) => add(v, 1) < Max(v, 2) ? v : nameof(Local).Length;
        var kind = n switch { 0 => "none", > 0 and < 5 => "few", _ when Local(n) > 3 => "some", _ => "lots" };
        var raw = """
            raw "text" { not code }
            """;
        var copy = this with { };
        Changed?.Invoke(this, new T { Id = 1 });
        return list;
    }

    public static Repo<T> operator +(Repo<T> a, T item) { a._items[item.Id] = item; return a; }
    public static explicit operator int(Repo<T> r) => r._items.Count;
    ~Repo() { Dispose(); }
    public void Dispose() { GC.SuppressFinalize(this); }
#if DEBUG
    internal void Dump() => Console.WriteLine(_items.Count < Count ? "a" : "b");
#else
    internal void Dump() { }
#endif
}

public enum Status : byte { None, Open = 1 << 0, Closed = Open << 1 }
public delegate TOut Mapper<in TIn, out TOut>(TIn value);
public static class Ext
{
    public static IEnumerable<T> WhereNot<T>(this IEnumerable<T> src, Func<T, bool> pred) => src.Where(x => !pred(x));
    public static unsafe int Sum(int* p, int n) { int s = 0; for (int i = 0; i < n; i++) s += p[i]; return s; }
}
