#pragma once
#include <string>
namespace ui {
class Shape {
 public:
  virtual ~Shape();
  virtual void draw(int x) const = 0;
};
class Widget : public Shape {
 public:
  Widget();
  explicit Widget(int n);
  ~Widget() override;
  void draw(int x) const override;
  int count() const { return count_; }
  static Widget* make();
 private:
  int count_ = 0;
};
#define MAKE_WIDGET() (new ui::Widget())
int total(const Widget& w);
}
