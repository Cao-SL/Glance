using System;
namespace Shop {
  public interface IStore { void Save(int id); string Title { get; } }
  public abstract class Base { public virtual void Run(int count) { } }
  public partial class Order : Base, IStore {
    public Order(int id) { Id = id; }
    ~Order() { }
    public int Id { get; set; }
    public string Title => nameof(Order) + nameof(Id);
    public void Save(int id) { Save(id, false); }
    public void Save(int id, bool now) { }
    public override void Run(int count) { }
    public override string ToString() => Title;
  }
  public class ColumnAttribute : Attribute { public ColumnAttribute(string n) { } }
}
