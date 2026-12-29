namespace Shop {
  public partial class Order {
    [Column("note")] public string Note { get; set; }
    [ColumnAttribute("n2")] public string Note2 { get; set; }
    public static Order Make() => new Order(3);
  }
}
