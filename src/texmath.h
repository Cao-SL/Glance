// Native TeX math for the Markdown preview ($...$, $$...$$, \(...\), \[...\], ```math): a small TeX parser for the
// subset AI answers use and a TeX-style box layout (TeXbook appendix G, with the OpenType MATH constants, glyph
// variants and assemblies of Cambria Math), drawn with Direct2D glyph runs. No script engine, no web view.
// Unknown commands are drawn in an error colour (as KaTeX does); a formula never fails as a whole.
#pragma once
#include "gfx.h"


namespace texmath {
struct Formula;  // built and laid out; immutable (UI thread: it holds DirectWrite layouts for \text)

// The formula for TeX source at a math font size (DIPs), cached (LRU) by source, size and style. display: display
// style (limits above / below, larger operators); else text style. Never null.
std::shared_ptr<const Formula> Get(const std::wstring& tex, float fontSize, bool display);

struct Metrics {
  float w = 0, ascent = 0, descent = 0;  // DIPs; ascent / descent: above / below the baseline
  float tagW = 0;                        // \tag{...}: the width of the "(n)" drawn at the right of a display formula
};
Metrics Measure(const Formula& f);
int Errors(const Formula& f);                  // unknown commands and other problems (drawn in the error colour)
std::wstring FirstError(const Formula& f);     // "" when none
// Draws with the left end of the baseline at (x, y), scaled by scale (a formula wider than its column is shrunk).
// tagRight > 0: the \tag is drawn right-aligned at that x (display formulas). Rules (fraction bars, radicals) are
// snapped to device pixels.
void Draw(const Formula& f, Canvas& c, float x, float y, float scale, D2D1_COLOR_F fg, D2D1_COLOR_F err, float tagRight = 0);

// The math font size for text of size textSize whose font has the x-height textXHeight (fraction of the size): the
// math font's x-height matches the text's (as KaTeX scales its fonts by 1.21 against typical sans-serif text).
float MathSize(float textSize, float textXHeight);
// A rough size without building (height estimates of documents not laid out yet): width and height (DIPs).
void Estimate(const std::wstring& tex, bool display, float fontSize, float& w, float& h);

// Test hook (remote `view markdown math <op>`): fuzz [iterations] [seed] | build <tex> | bench [n] | font | cache.
std::wstring Remote(const std::wstring& arg);
}  // namespace texmath
