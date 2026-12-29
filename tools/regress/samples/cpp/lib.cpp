#include <algorithm>
#include <memory>
#include <string>
using namespace std::string_literals;
int Two(int a, int b) { return std::max(a, b); }
int Lit() { return std::max(1, 2); }
int Pred() { return std::min(1, 2, [](int x, int y) { return x > y; }); }
int List() { return std::max({1, 2, 3}); }
int Mixed(int a, long b) { return std::max(a, b); }
int Open() { return std::max(1); }
