// What Direct2D's SVG renderer leaves out, rewritten into what it draws (before CreateSvgDocument):
//  - <text> / <tspan>: replaced by the outlines of their glyphs (DirectWrite, with font fallback)
//  - <style> sheets with simple selectors (tag, .class, #id and their combinations): set as attributes
//  - <switch>: the text shown in place of a <foreignObject> (draw.io)
// Returns the text unchanged when it has none of these. Any thread.
#pragma once
#include "base.h"

string SvgPrepare(const string& svg);
