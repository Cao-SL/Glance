#include "inc/widget.h"
namespace ui {
Shape::~Shape() {}
Widget::Widget() : count_(1) {}
Widget::Widget(int n) : count_(n) {}
Widget::~Widget() { count_ = 0; }
void Widget::draw(int x) const { (void)x; }
Widget* Widget::make() { return new Widget(2); }
int total(const Widget& w) { return w.count(); }
}
#if defined(NEVER)
ui::Widget* old();
#endif
