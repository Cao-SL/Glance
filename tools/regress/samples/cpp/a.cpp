#include <string>
#include <vector>
#include "a.h"

namespace app {
struct Item {
  int id = 0;
  std::string name;
  int Total() const { return id * 2; }
  static Item Make(int id);
};

Item Item::Make(int id) {
  Item it;
  it.id = id;
  return it;
}

class Repo {
 public:
  void Add(const Item& it) { items_.push_back(it); }
  const Item* Find(int id) const {
    for (auto& it : items_)
      if (it.id == id) return &it;
    return nullptr;
  }

 private:
  std::vector<Item> items_;
};
}  // namespace app

int main() {
  app::Repo repo;
  repo.Add(app::Item::Make(3));
  const app::Item* found = repo.Find(3);
  int n = found ? found->Total() : 0;
  return n + MAX_ITEMS;
}

struct Shape {
  virtual ~Shape() = default;
  virtual double Area() const = 0;
};
struct Circle : Shape {
  double r = 1;
  double Area() const override { return 3.14 * r * r; }
};
template <class T>
T Twice(T v) { return v + v; }
double Use(const Shape& s) {
  auto d = Twice(s.Area());
  std::string text = "x";
  return d + text.size();
}
