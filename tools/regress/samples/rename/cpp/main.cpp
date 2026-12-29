#include "inc/widget.h"
using ui::Widget;
int main() {
  Widget w;
  ui::Shape& s = w;
  s.draw(1);
  w.draw(2);
  auto* p = MAKE_WIDGET();
  p->~Widget();
  Widget* q = Widget::make();
  return total(w) + q->count();
}
