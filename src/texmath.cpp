// TeX math: parser (the subset AI answers use) and a TeX-style box layout with the OpenType MATH data of Cambria Math.
// Units: DIPs; y grows downwards; a box's origin is the left end of its baseline (h above it, d below it).
#include "texmath.h"

#include <cmath>
#include <list>

namespace texmath {
namespace {

enum Cls : uint8_t { Ord, Op, Bin, Rel, Open, Close, Punct, Inner };
enum Fnt : uint8_t { F_DEF, F_RM, F_IT, F_BF, F_BI, F_BB, F_CAL, F_FRAK, F_SF, F_TT };
enum Sty : uint8_t { D, T, S, SS };
enum TextKind : uint8_t { TX_RM, TX_BF, TX_IT, TX_TT, TX_SF, TX_MATH };

constexpr int kMaxDepth = 64;         // nesting of groups / arguments: deeper is an error
constexpr size_t kMaxSource = 20000;  // characters of one formula
constexpr size_t kMaxNodes = 40000;
constexpr size_t kMaxItems = 40000;   // glyphs + rules + texts of one formula
constexpr size_t kMaxCells = 4000;

// ---------------------------------------------------------------- the math font
enum Const {
  kScriptPercent, kScriptScriptPercent, kDelimitedSubFormulaMinHeight, kDisplayOperatorMinHeight, kMathLeading,
  kAxisHeight, kAccentBaseHeight, kFlattenedAccentBaseHeight, kSubscriptShiftDown, kSubscriptTopMax,
  kSubscriptBaselineDropMin, kSuperscriptShiftUp, kSuperscriptShiftUpCramped, kSuperscriptBottomMin,
  kSuperscriptBaselineDropMax, kSubSuperscriptGapMin, kSuperscriptBottomMaxWithSubscript, kSpaceAfterScript,
  kUpperLimitGapMin, kUpperLimitBaselineRiseMin, kLowerLimitGapMin, kLowerLimitBaselineDropMin, kStackTopShiftUp,
  kStackTopDisplayStyleShiftUp, kStackBottomShiftDown, kStackBottomDisplayStyleShiftDown, kStackGapMin,
  kStackDisplayStyleGapMin, kStretchStackTopShiftUp, kStretchStackBottomShiftDown, kStretchStackGapAboveMin,
  kStretchStackGapBelowMin, kFractionNumeratorShiftUp, kFractionNumeratorDisplayStyleShiftUp,
  kFractionDenominatorShiftDown, kFractionDenominatorDisplayStyleShiftDown, kFractionNumeratorGapMin,
  kFractionNumDisplayStyleGapMin, kFractionRuleThickness, kFractionDenominatorGapMin, kFractionDenomDisplayStyleGapMin,
  kSkewedFractionHorizontalGap, kSkewedFractionVerticalGap, kOverbarVerticalGap, kOverbarRuleThickness,
  kOverbarExtraAscender, kUnderbarVerticalGap, kUnderbarRuleThickness, kUnderbarExtraDescender, kRadicalVerticalGap,
  kRadicalDisplayStyleVerticalGap, kRadicalRuleThickness, kRadicalExtraAscender, kRadicalKernBeforeDegree,
  kRadicalKernAfterDegree, kRadicalDegreeBottomRaisePercent, kConstCount
};

// (em) for a font without a MATH table: values close to Latin Modern's
const float kDefaults[kConstCount] = {
    70, 50, 1.3f, 1.3f, 0.15f, 0.25f, 0.45f, 0.65f, 0.15f, 0.344f, 0.2f, 0.363f, 0.289f, 0.108f, 0.25f, 0.16f,
    0.344f, 0.056f, 0.2f, 0.111f, 0.167f, 0.6f, 0.444f, 0.677f, 0.345f, 0.686f, 0.12f, 0.28f, 0.111f, 0.2f, 0.2f,
    0.2f, 0.394f, 0.677f, 0.345f, 0.686f, 0.04f, 0.12f, 0.04f, 0.04f, 0.12f, 0.35f, 0.1f, 0.12f, 0.04f, 0.04f,
    0.12f, 0.04f, 0.04f, 0.05f, 0.148f, 0.04f, 0.04f, 0.278f, -0.556f, 60};

struct GlyphM {
  float adv = 0, l = 0, r = 0, top = 0, bot = 0;  // em: advance, ink left / right, ink top above / bottom below the baseline
};
struct Variant {
  uint16_t g;
  float len;  // em
};
struct PartRec {
  uint16_t g;
  float start, end, full;  // em
  bool ext;
};

struct MathFont {
  bool ok = false, hasMath = false;
  wstring family;
  ComPtr<IDWriteFontFace> face;
  float upem = 1000, xh = 0.45f;
  float c[kConstCount];  // em (the two script percentages and the degree raise: percent)
  std::vector<uint8_t> t;
  size_t italOff = 0, accOff = 0, varOff = 0, vertCov = 0, horizCov = 0, vertArr = 0, horizArr = 0;
  uint16_t vertCount = 0, horizCount = 0;
  float minOverlap = 0;
  std::unordered_map<uint32_t, uint16_t> cmap;
  std::unordered_map<uint16_t, GlyphM> gm;

  uint16_t U16(size_t o) const { return o + 2 <= t.size() ? (uint16_t)(t[o] << 8 | t[o + 1]) : 0; }
  int16_t S16(size_t o) const { return (int16_t)U16(o); }
  float Em(int v) const { return v / upem; }

  uint16_t Glyph(uint32_t cp) {
    auto it = cmap.find(cp);
    if (it != cmap.end()) return it->second;
    UINT16 g = 0;
    if (face) face->GetGlyphIndices(&cp, 1, &g);
    cmap[cp] = g;
    return g;
  }
  const GlyphM& M(uint16_t g) {
    auto it = gm.find(g);
    if (it != gm.end()) return it->second;
    GlyphM r;
    DWRITE_GLYPH_METRICS m{};
    if (face && SUCCEEDED(face->GetDesignGlyphMetrics(&g, 1, &m, FALSE))) {
      r.adv = Em((int)m.advanceWidth);
      r.l = Em(m.leftSideBearing);
      r.r = Em((int)m.advanceWidth - m.rightSideBearing);
      r.top = Em(m.verticalOriginY - m.topSideBearing);
      r.bot = Em((int)m.advanceHeight - m.bottomSideBearing - m.verticalOriginY);
      if (r.r < r.l) r.r = r.l;
      if (-r.bot > r.top) r.bot = -r.top;  // (no ink: an empty box at the baseline)
    }
    return gm[g] = r;
  }
  // index of g in a Coverage table, -1
  int Coverage(size_t off, uint16_t g) const {
    uint16_t fmt = U16(off);
    if (fmt == 1) {
      int lo = 0, hi = (int)U16(off + 2) - 1;
      while (lo <= hi) {
        int mid = (lo + hi) / 2;
        uint16_t v = U16(off + 4 + mid * 2);
        if (v == g) return mid;
        if (v < g) lo = mid + 1;
        else hi = mid - 1;
      }
    } else if (fmt == 2) {
      int lo = 0, hi = (int)U16(off + 2) - 1;
      while (lo <= hi) {
        int mid = (lo + hi) / 2;
        size_t r = off + 4 + mid * 6;
        uint16_t a = U16(r), b = U16(r + 2);
        if (g < a) hi = mid - 1;
        else if (g > b) lo = mid + 1;
        else return U16(r + 4) + (g - a);
      }
    }
    return -1;
  }
  float ValueAt(size_t table, uint16_t g, bool& has) const {  // MathItalicsCorrectionInfo / MathTopAccentAttachment
    has = false;
    if (!table) return 0;
    int i = Coverage(table + U16(table), g);
    if (i < 0 || i >= U16(table + 2)) return 0;
    has = true;
    return Em(S16(table + 4 + i * 4));
  }
  float Italic(uint16_t g) const {
    bool has;
    return ValueAt(italOff, g, has);
  }
  float Accent(uint16_t g, bool& has) const { return ValueAt(accOff, g, has); }
  // variants (growing) and assembly parts (bottom to top / left to right) of g
  bool Construction(uint16_t g, bool vert, std::vector<Variant>& vars, std::vector<PartRec>& parts, float& assemblyItal) const {
    vars.clear(), parts.clear();
    assemblyItal = 0;
    if (!varOff) return false;
    int i = Coverage(vert ? vertCov : horizCov, g);
    if (i < 0 || i >= (vert ? vertCount : horizCount)) return false;
    size_t off = varOff + U16((vert ? vertArr : horizArr) + i * 2);
    uint16_t asmOff = U16(off), n = U16(off + 2);
    for (uint16_t k = 0; k < n && k < 64; k++) vars.push_back({U16(off + 4 + k * 4), Em(U16(off + 6 + k * 4))});
    if (asmOff) {
      size_t a = off + asmOff;
      assemblyItal = Em(S16(a));
      uint16_t pc = U16(a + 4);
      for (uint16_t k = 0; k < pc && k < 32; k++) {
        size_t p = a + 6 + k * 10;
        parts.push_back({U16(p), Em(U16(p + 2)), Em(U16(p + 4)), Em(U16(p + 6)), (U16(p + 8) & 1) != 0});
      }
    }
    return !vars.empty() || !parts.empty();
  }
};

MathFont& Font() {
  static MathFont f;
  static bool tried = false;
  if (tried) return f;
  tried = true;
  for (int i = 0; i < kConstCount; i++) f.c[i] = kDefaults[i];
  ComPtr<IDWriteFontCollection> coll;
  if (!gfx::DW() || FAILED(gfx::DW()->GetSystemFontCollection(&coll))) return f;
  for (const wchar_t* fam : {L"Cambria Math", L"Segoe UI Symbol", L"Segoe UI"}) {
    UINT32 idx = 0;
    BOOL exists = FALSE;
    ComPtr<IDWriteFontFamily> ff;
    ComPtr<IDWriteFont> font;
    if (FAILED(coll->FindFamilyName(fam, &idx, &exists)) || !exists || FAILED(coll->GetFontFamily(idx, &ff)) ||
        FAILED(ff->GetFirstMatchingFont(DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, &font)) ||
        FAILED(font->CreateFontFace(&f.face)))
      continue;
    f.family = fam;
    break;
  }
  if (!f.face) return f;
  f.ok = true;
  DWRITE_FONT_METRICS fm{};
  f.face->GetMetrics(&fm);
  if (fm.designUnitsPerEm) f.upem = fm.designUnitsPerEm;
  if (fm.xHeight) f.xh = fm.xHeight / f.upem;
  const void* data = nullptr;
  UINT32 size = 0;
  void* ctx = nullptr;
  BOOL exists = FALSE;
  if (SUCCEEDED(f.face->TryGetFontTable(DWRITE_MAKE_OPENTYPE_TAG('M', 'A', 'T', 'H'), &data, &size, &ctx, &exists)) && exists) {
    f.t.assign((const uint8_t*)data, (const uint8_t*)data + size);
    f.face->ReleaseFontTable(ctx);
  }
  if (f.t.size() >= 10) {
    size_t cOff = f.U16(4), giOff = f.U16(6), vOff = f.U16(8);
    if (cOff && cOff + 214 <= f.t.size()) {
      f.hasMath = true;
      f.c[kScriptPercent] = f.S16(cOff);
      f.c[kScriptScriptPercent] = f.S16(cOff + 2);
      f.c[kDelimitedSubFormulaMinHeight] = f.Em(f.U16(cOff + 4));
      f.c[kDisplayOperatorMinHeight] = f.Em(f.U16(cOff + 6));
      for (int i = kMathLeading; i < kRadicalDegreeBottomRaisePercent; i++) f.c[i] = f.Em(f.S16(cOff + 8 + (i - kMathLeading) * 4));
      f.c[kRadicalDegreeBottomRaisePercent] = f.S16(cOff + 212);
      if (f.c[kScriptPercent] < 30 || f.c[kScriptPercent] > 100) f.c[kScriptPercent] = 70;
      if (f.c[kScriptScriptPercent] < 20 || f.c[kScriptScriptPercent] > 100) f.c[kScriptScriptPercent] = 50;
    }
    if (giOff) {
      size_t gi = giOff;
      if (f.U16(gi)) f.italOff = gi + f.U16(gi);
      if (f.U16(gi + 2)) f.accOff = gi + f.U16(gi + 2);
    }
    if (vOff && vOff + 10 <= f.t.size()) {
      f.varOff = vOff;
      f.minOverlap = f.Em(f.U16(vOff));
      f.vertCov = vOff + f.U16(vOff + 2);
      f.horizCov = vOff + f.U16(vOff + 4);
      f.vertCount = f.U16(vOff + 6);
      f.horizCount = f.U16(vOff + 8);
      f.vertArr = vOff + 10;
      f.horizArr = vOff + 10 + f.vertCount * 2;
    }
  }
  return f;
}

// ---------------------------------------------------------------- symbols
struct SymDef {
  const wchar_t* name;
  uint32_t cp;
  uint8_t cls;
};
const SymDef kSyms[] = {
    // Greek (lower case: italic, upper case: upright, as TeX)
    {L"alpha", 0x3B1, Ord}, {L"beta", 0x3B2, Ord}, {L"gamma", 0x3B3, Ord}, {L"delta", 0x3B4, Ord},
    {L"epsilon", 0x3F5, Ord}, {L"varepsilon", 0x3B5, Ord}, {L"zeta", 0x3B6, Ord}, {L"eta", 0x3B7, Ord},
    {L"theta", 0x3B8, Ord}, {L"vartheta", 0x3D1, Ord}, {L"iota", 0x3B9, Ord}, {L"kappa", 0x3BA, Ord},
    {L"varkappa", 0x3F0, Ord}, {L"lambda", 0x3BB, Ord}, {L"mu", 0x3BC, Ord}, {L"nu", 0x3BD, Ord}, {L"xi", 0x3BE, Ord},
    {L"omicron", 0x3BF, Ord}, {L"pi", 0x3C0, Ord}, {L"varpi", 0x3D6, Ord}, {L"rho", 0x3C1, Ord}, {L"varrho", 0x3F1, Ord},
    {L"sigma", 0x3C3, Ord}, {L"varsigma", 0x3C2, Ord}, {L"tau", 0x3C4, Ord}, {L"upsilon", 0x3C5, Ord},
    {L"phi", 0x3D5, Ord}, {L"varphi", 0x3C6, Ord}, {L"chi", 0x3C7, Ord}, {L"psi", 0x3C8, Ord}, {L"omega", 0x3C9, Ord},
    {L"digamma", 0x3DD, Ord}, {L"Alpha", 0x391, Ord}, {L"Beta", 0x392, Ord}, {L"Gamma", 0x393, Ord},
    {L"Delta", 0x394, Ord}, {L"Epsilon", 0x395, Ord}, {L"Zeta", 0x396, Ord}, {L"Eta", 0x397, Ord},
    {L"Theta", 0x398, Ord}, {L"Iota", 0x399, Ord}, {L"Kappa", 0x39A, Ord}, {L"Lambda", 0x39B, Ord}, {L"Mu", 0x39C, Ord},
    {L"Nu", 0x39D, Ord}, {L"Xi", 0x39E, Ord}, {L"Omicron", 0x39F, Ord}, {L"Pi", 0x3A0, Ord}, {L"Rho", 0x3A1, Ord},
    {L"Sigma", 0x3A3, Ord}, {L"Tau", 0x3A4, Ord}, {L"Upsilon", 0x3A5, Ord}, {L"Phi", 0x3A6, Ord}, {L"Chi", 0x3A7, Ord},
    {L"Psi", 0x3A8, Ord}, {L"Omega", 0x3A9, Ord},
    // letter-like and other ordinary symbols
    {L"infty", 0x221E, Ord}, {L"partial", 0x2202, Ord}, {L"nabla", 0x2207, Ord}, {L"hbar", 0x210F, Ord},
    {L"hslash", 0x210F, Ord}, {L"ell", 0x2113, Ord}, {L"wp", 0x2118, Ord}, {L"Re", 0x211C, Ord}, {L"Im", 0x2111, Ord},
    {L"aleph", 0x2135, Ord}, {L"beth", 0x2136, Ord}, {L"gimel", 0x2137, Ord}, {L"emptyset", 0x2205, Ord},
    {L"varnothing", 0x2205, Ord}, {L"forall", 0x2200, Ord}, {L"exists", 0x2203, Ord}, {L"nexists", 0x2204, Ord},
    {L"neg", 0xAC, Ord}, {L"lnot", 0xAC, Ord}, {L"angle", 0x2220, Ord}, {L"measuredangle", 0x2221, Ord},
    {L"triangle", 0x25B3, Ord}, {L"square", 0x25A1, Ord}, {L"Box", 0x25A1, Ord}, {L"blacksquare", 0x25A0, Ord},
    {L"Diamond", 0x25C7, Ord}, {L"bigstar", 0x2605, Ord}, {L"prime", 0x2032, Ord}, {L"backprime", 0x2035, Ord},
    {L"top", 0x22A4, Ord}, {L"bot", 0x22A5, Ord}, {L"S", 0xA7, Ord}, {L"P", 0xB6, Ord}, {L"clubsuit", 0x2663, Ord},
    {L"diamondsuit", 0x2662, Ord}, {L"heartsuit", 0x2661, Ord}, {L"spadesuit", 0x2660, Ord}, {L"flat", 0x266D, Ord},
    {L"natural", 0x266E, Ord}, {L"sharp", 0x266F, Ord}, {L"surd", 0x221A, Ord}, {L"checkmark", 0x2713, Ord},
    {L"degree", 0xB0, Ord}, {L"imath", 0x131, Ord}, {L"jmath", 0x237, Ord}, {L"mho", 0x2127, Ord}, {L"eth", 0xF0, Ord},
    {L"complement", 0x2201, Ord}, {L"vdots", 0x22EE, Ord}, {L"backslash", 0x5C, Ord}, {L"vert", 0x7C, Ord},
    {L"Vert", 0x2016, Ord}, {L"|", 0x2016, Ord}, {L"$", 0x24, Ord}, {L"%", 0x25, Ord}, {L"&", 0x26, Ord},
    {L"#", 0x23, Ord}, {L"_", 0x5F, Ord}, {L"dag", 0x2020, Ord}, {L"ddag", 0x2021, Ord}, {L"copyright", 0xA9, Ord},
    {L"pounds", 0xA3, Ord}, {L"yen", 0xA5, Ord}, {L"euro", 0x20AC, Ord}, {L"maltese", 0x2720, Ord},
    {L"textdegree", 0xB0, Ord}, {L"circledR", 0xAE, Ord}, {L"Game", 0x2141, Ord}, {L"Finv", 0x2132, Ord},
    {L"varDelta", 0x394, Ord}, {L"blacktriangle", 0x25B4, Ord}, {L"triangledown", 0x25BD, Ord},
    {L"lozenge", 0x25CA, Ord}, {L"blacklozenge", 0x29EB, Ord}, {L"circledS", 0x24C8, Ord}, {L"diagup", 0x2571, Ord},
    {L"diagdown", 0x2572, Ord}, {L"sphericalangle", 0x2222, Ord}, {L"Bbbk", 0x1D55C, Ord},
    // dots
    {L"ldots", 0x2026, Inner}, {L"dots", 0x2026, Inner}, {L"dotsc", 0x2026, Inner}, {L"dotso", 0x2026, Inner},
    {L"dotsb", 0x22EF, Inner}, {L"dotsm", 0x22EF, Inner}, {L"dotsi", 0x22EF, Inner}, {L"cdots", 0x22EF, Inner},
    {L"ddots", 0x22F1, Inner}, {L"mathellipsis", 0x2026, Inner}, {L"iddots", 0x22F0, Inner},
    // binary operators
    {L"pm", 0xB1, Bin}, {L"mp", 0x2213, Bin}, {L"times", 0xD7, Bin}, {L"div", 0xF7, Bin}, {L"ast", 0x2217, Bin},
    {L"star", 0x22C6, Bin}, {L"circ", 0x2218, Bin}, {L"bullet", 0x2219, Bin}, {L"cdot", 0x22C5, Bin},
    {L"centerdot", 0x22C5, Bin}, {L"cap", 0x2229, Bin}, {L"cup", 0x222A, Bin}, {L"uplus", 0x228E, Bin},
    {L"sqcap", 0x2293, Bin}, {L"sqcup", 0x2294, Bin}, {L"vee", 0x2228, Bin}, {L"lor", 0x2228, Bin},
    {L"wedge", 0x2227, Bin}, {L"land", 0x2227, Bin}, {L"setminus", 0x2216, Bin}, {L"smallsetminus", 0x2216, Bin},
    {L"wr", 0x2240, Bin}, {L"oplus", 0x2295, Bin}, {L"ominus", 0x2296, Bin}, {L"otimes", 0x2297, Bin},
    {L"oslash", 0x2298, Bin}, {L"odot", 0x2299, Bin}, {L"bigcirc", 0x25EF, Bin}, {L"amalg", 0x2A3F, Bin},
    {L"dagger", 0x2020, Bin}, {L"ddagger", 0x2021, Bin}, {L"diamond", 0x22C4, Bin}, {L"triangleleft", 0x25C1, Bin},
    {L"triangleright", 0x25B7, Bin}, {L"bigtriangleup", 0x25B3, Bin}, {L"bigtriangledown", 0x25BD, Bin},
    {L"lhd", 0x22B2, Bin}, {L"rhd", 0x22B3, Bin}, {L"unlhd", 0x22B4, Bin}, {L"unrhd", 0x22B5, Bin},
    {L"boxplus", 0x229E, Bin}, {L"boxminus", 0x229F, Bin}, {L"boxtimes", 0x22A0, Bin}, {L"boxdot", 0x22A1, Bin},
    {L"circledast", 0x229B, Bin}, {L"circledcirc", 0x229A, Bin}, {L"circleddash", 0x229D, Bin},
    {L"divideontimes", 0x22C7, Bin}, {L"ltimes", 0x22C9, Bin}, {L"rtimes", 0x22CA, Bin}, {L"dotplus", 0x2214, Bin},
    {L"intercal", 0x22BA, Bin}, {L"barwedge", 0x22BC, Bin}, {L"veebar", 0x22BB, Bin}, {L"curlyvee", 0x22CE, Bin},
    {L"curlywedge", 0x22CF, Bin}, {L"Cap", 0x22D2, Bin}, {L"Cup", 0x22D3, Bin},
    // relations
    {L"leq", 0x2264, Rel}, {L"le", 0x2264, Rel}, {L"geq", 0x2265, Rel}, {L"ge", 0x2265, Rel},
    {L"leqslant", 0x2A7D, Rel}, {L"geqslant", 0x2A7E, Rel}, {L"leqq", 0x2266, Rel}, {L"geqq", 0x2267, Rel},
    {L"neq", 0x2260, Rel}, {L"ne", 0x2260, Rel}, {L"equiv", 0x2261, Rel}, {L"approx", 0x2248, Rel},
    {L"approxeq", 0x224A, Rel}, {L"cong", 0x2245, Rel}, {L"sim", 0x223C, Rel}, {L"simeq", 0x2243, Rel},
    {L"backsim", 0x223D, Rel}, {L"eqsim", 0x2242, Rel}, {L"propto", 0x221D, Rel}, {L"varpropto", 0x221D, Rel},
    {L"ll", 0x226A, Rel}, {L"gg", 0x226B, Rel}, {L"lll", 0x22D8, Rel}, {L"ggg", 0x22D9, Rel}, {L"subset", 0x2282, Rel},
    {L"supset", 0x2283, Rel}, {L"subseteq", 0x2286, Rel}, {L"supseteq", 0x2287, Rel}, {L"subsetneq", 0x228A, Rel},
    {L"supsetneq", 0x228B, Rel}, {L"subseteqq", 0x2AC5, Rel}, {L"supseteqq", 0x2AC6, Rel}, {L"Subset", 0x22D0, Rel},
    {L"Supset", 0x22D1, Rel}, {L"sqsubset", 0x228F, Rel}, {L"sqsupset", 0x2290, Rel}, {L"sqsubseteq", 0x2291, Rel},
    {L"sqsupseteq", 0x2292, Rel}, {L"in", 0x2208, Rel}, {L"ni", 0x220B, Rel}, {L"owns", 0x220B, Rel},
    {L"notin", 0x2209, Rel}, {L"vdash", 0x22A2, Rel}, {L"dashv", 0x22A3, Rel}, {L"models", 0x22A8, Rel},
    {L"vDash", 0x22A8, Rel}, {L"Vdash", 0x22A9, Rel}, {L"Vvdash", 0x22AA, Rel}, {L"perp", 0x22A5, Rel},
    {L"mid", 0x2223, Rel}, {L"nmid", 0x2224, Rel}, {L"parallel", 0x2225, Rel}, {L"nparallel", 0x2226, Rel},
    {L"shortmid", 0x2223, Rel}, {L"shortparallel", 0x2225, Rel}, {L"asymp", 0x224D, Rel}, {L"doteq", 0x2250, Rel},
    {L"doteqdot", 0x2251, Rel}, {L"Doteq", 0x2251, Rel}, {L"prec", 0x227A, Rel}, {L"succ", 0x227B, Rel},
    {L"preceq", 0x2AAF, Rel}, {L"succeq", 0x2AB0, Rel}, {L"precsim", 0x227E, Rel}, {L"succsim", 0x227F, Rel},
    {L"bowtie", 0x22C8, Rel}, {L"Join", 0x22C8, Rel}, {L"smile", 0x2323, Rel}, {L"frown", 0x2322, Rel},
    {L"coloneqq", 0x2254, Rel}, {L"coloneq", 0x2254, Rel}, {L"eqqcolon", 0x2255, Rel}, {L"eqcolon", 0x2255, Rel},
    {L"Coloneqq", 0x2A74, Rel}, {L"triangleq", 0x225C, Rel}, {L"lesssim", 0x2272, Rel}, {L"gtrsim", 0x2273, Rel},
    {L"lessapprox", 0x2A85, Rel}, {L"gtrapprox", 0x2A86, Rel}, {L"lessgtr", 0x2276, Rel}, {L"gtrless", 0x2277, Rel},
    {L"nleq", 0x2270, Rel}, {L"ngeq", 0x2271, Rel}, {L"nless", 0x226E, Rel}, {L"ngtr", 0x226F, Rel},
    {L"nsim", 0x2241, Rel}, {L"ncong", 0x2247, Rel}, {L"nsubseteq", 0x2288, Rel}, {L"nsupseteq", 0x2289, Rel},
    {L"nequiv", 0x2262, Rel}, {L"circeq", 0x2257, Rel}, {L"risingdotseq", 0x2253, Rel}, {L"fallingdotseq", 0x2252, Rel},
    {L"trianglelefteq", 0x22B4, Rel}, {L"trianglerighteq", 0x22B5, Rel}, {L"vartriangleleft", 0x22B2, Rel},
    {L"vartriangleright", 0x22B3, Rel}, {L"therefore", 0x2234, Rel}, {L"because", 0x2235, Rel},
    {L"between", 0x226C, Rel}, {L"pitchfork", 0x22D4, Rel}, {L"multimap", 0x22B8, Rel}, {L"bumpeq", 0x224F, Rel},
    {L"Bumpeq", 0x224E, Rel}, {L"eqcirc", 0x2256, Rel}, {L"thicksim", 0x223C, Rel}, {L"thickapprox", 0x2248, Rel},
    {L"lneq", 0x2A87, Rel}, {L"gneq", 0x2A88, Rel}, {L"lneqq", 0x2268, Rel}, {L"gneqq", 0x2269, Rel},
    {L"leftarrow", 0x2190, Rel}, {L"gets", 0x2190, Rel}, {L"rightarrow", 0x2192, Rel}, {L"to", 0x2192, Rel},
    {L"uparrow", 0x2191, Rel}, {L"downarrow", 0x2193, Rel}, {L"leftrightarrow", 0x2194, Rel},
    {L"updownarrow", 0x2195, Rel}, {L"Leftarrow", 0x21D0, Rel}, {L"Rightarrow", 0x21D2, Rel},
    {L"Uparrow", 0x21D1, Rel}, {L"Downarrow", 0x21D3, Rel}, {L"Leftrightarrow", 0x21D4, Rel},
    {L"Updownarrow", 0x21D5, Rel}, {L"longleftarrow", 0x27F5, Rel}, {L"longrightarrow", 0x27F6, Rel},
    {L"longleftrightarrow", 0x27F7, Rel}, {L"Longleftarrow", 0x27F8, Rel}, {L"Longrightarrow", 0x27F9, Rel},
    {L"Longleftrightarrow", 0x27FA, Rel}, {L"mapsto", 0x21A6, Rel}, {L"longmapsto", 0x27FC, Rel},
    {L"hookleftarrow", 0x21A9, Rel}, {L"hookrightarrow", 0x21AA, Rel}, {L"leftharpoonup", 0x21BC, Rel},
    {L"leftharpoondown", 0x21BD, Rel}, {L"rightharpoonup", 0x21C0, Rel}, {L"rightharpoondown", 0x21C1, Rel},
    {L"rightleftharpoons", 0x21CC, Rel}, {L"leftrightharpoons", 0x21CB, Rel}, {L"nearrow", 0x2197, Rel},
    {L"searrow", 0x2198, Rel}, {L"swarrow", 0x2199, Rel}, {L"nwarrow", 0x2196, Rel}, {L"leadsto", 0x219D, Rel},
    {L"rightsquigarrow", 0x21DD, Rel}, {L"twoheadrightarrow", 0x21A0, Rel}, {L"twoheadleftarrow", 0x219E, Rel},
    {L"rightrightarrows", 0x21C9, Rel}, {L"leftleftarrows", 0x21C7, Rel}, {L"rightleftarrows", 0x21C4, Rel},
    {L"leftrightarrows", 0x21C6, Rel}, {L"upuparrows", 0x21C8, Rel}, {L"downdownarrows", 0x21CA, Rel},
    {L"curvearrowright", 0x21B7, Rel}, {L"curvearrowleft", 0x21B6, Rel}, {L"circlearrowright", 0x21BB, Rel},
    {L"circlearrowleft", 0x21BA, Rel}, {L"Rrightarrow", 0x21DB, Rel}, {L"Lleftarrow", 0x21DA, Rel},
    {L"nrightarrow", 0x219B, Rel}, {L"nleftarrow", 0x219A, Rel}, {L"nRightarrow", 0x21CF, Rel},
    {L"nLeftarrow", 0x21CD, Rel}, {L"nLeftrightarrow", 0x21CE, Rel}, {L"nleftrightarrow", 0x21AE, Rel},
    {L"restriction", 0x21BE, Rel}, {L"upharpoonright", 0x21BE, Rel}, {L"looparrowright", 0x21AC, Rel},
    {L"rightarrowtail", 0x21A3, Rel}, {L"leftarrowtail", 0x21A2, Rel},
    // punctuation, delimiters
    {L"colon", 0x3A, Punct}, {L"ldotp", 0x2E, Punct}, {L"cdotp", 0x22C5, Punct}, {L"{", 0x7B, Open}, {L"}", 0x7D, Close},
    {L"lbrace", 0x7B, Open}, {L"rbrace", 0x7D, Close}, {L"langle", 0x27E8, Open}, {L"rangle", 0x27E9, Close},
    {L"lfloor", 0x230A, Open}, {L"rfloor", 0x230B, Close}, {L"lceil", 0x2308, Open}, {L"rceil", 0x2309, Close},
    {L"lvert", 0x7C, Open}, {L"rvert", 0x7C, Close}, {L"lVert", 0x2016, Open}, {L"rVert", 0x2016, Close},
    {L"lbrack", 0x5B, Open}, {L"rbrack", 0x5D, Close}, {L"lgroup", 0x27EE, Open}, {L"rgroup", 0x27EF, Close},
    {L"lmoustache", 0x23B0, Open}, {L"rmoustache", 0x23B1, Close}, {L"llbracket", 0x27E6, Open},
    {L"rrbracket", 0x27E7, Close}, {L"ulcorner", 0x231C, Open}, {L"urcorner", 0x231D, Close},
    {L"llcorner", 0x231E, Open}, {L"lrcorner", 0x231F, Close},
    // large operators
    {L"sum", 0x2211, Op}, {L"prod", 0x220F, Op}, {L"coprod", 0x2210, Op}, {L"int", 0x222B, Op}, {L"intop", 0x222B, Op},
    {L"smallint", 0x222B, Op}, {L"iint", 0x222C, Op}, {L"iiint", 0x222D, Op}, {L"iiiint", 0x2A0C, Op},
    {L"oint", 0x222E, Op}, {L"oiint", 0x222F, Op}, {L"oiiint", 0x2230, Op}, {L"bigcup", 0x22C3, Op},
    {L"bigcap", 0x22C2, Op}, {L"bigvee", 0x22C1, Op}, {L"bigwedge", 0x22C0, Op}, {L"bigodot", 0x2A00, Op},
    {L"bigoplus", 0x2A01, Op}, {L"bigotimes", 0x2A02, Op}, {L"biguplus", 0x2A04, Op}, {L"bigsqcup", 0x2A06, Op},
};

bool IsIntegral(uint32_t cp) { return (cp >= 0x222B && cp <= 0x2233) || cp == 0x2A0C; }

const SymDef* FindSym(const wstring& name) {
  static std::unordered_map<wstring, const SymDef*> m;
  if (m.empty())
    for (auto& s : kSyms) m.emplace(s.name, &s);
  auto it = m.find(name);
  return it == m.end() ? nullptr : it->second;
}

// The class of a character typed directly into math (ASCII or Unicode).
uint8_t CharClass(uint32_t cp) {
  switch (cp) {
    case '+': case '-': case '*': return Bin;
    case '=': case '<': case '>': case ':': return Rel;
    case ',': case ';': return Punct;
    case '(': case '[': return Open;
    case ')': case ']': case '!': case '?': return Close;
    default: break;
  }
  if (cp < 0x80) return Ord;
  static std::unordered_map<uint32_t, uint8_t> m;
  if (m.empty()) {
    for (auto& s : kSyms)
      if (!m.count(s.cp)) m[s.cp] = s.cls;
    m[0x2212] = Bin, m[0xB7] = Bin, m[0x7B] = Open, m[0x7D] = Close;
  }
  auto it = m.find(cp);
  return it == m.end() ? Ord : it->second;
}

struct OpDef {
  const wchar_t* name;
  const wchar_t* text;
  bool limits;
};
const OpDef kOps[] = {
    {L"arccos", L"arccos", 0}, {L"arcsin", L"arcsin", 0}, {L"arctan", L"arctan", 0}, {L"arg", L"arg", 0},
    {L"cos", L"cos", 0}, {L"cosh", L"cosh", 0}, {L"cot", L"cot", 0}, {L"coth", L"coth", 0}, {L"csc", L"csc", 0},
    {L"deg", L"deg", 0}, {L"det", L"det", 1}, {L"dim", L"dim", 0}, {L"exp", L"exp", 0}, {L"gcd", L"gcd", 1},
    {L"hom", L"hom", 0}, {L"inf", L"inf", 1}, {L"ker", L"ker", 0}, {L"lg", L"lg", 0}, {L"lim", L"lim", 1},
    {L"liminf", L"lim\u2009inf", 1}, {L"limsup", L"lim\u2009sup", 1}, {L"ln", L"ln", 0}, {L"log", L"log", 0},
    {L"max", L"max", 1}, {L"min", L"min", 1}, {L"Pr", L"Pr", 1}, {L"sec", L"sec", 0}, {L"sin", L"sin", 0},
    {L"sinh", L"sinh", 0}, {L"sup", L"sup", 1}, {L"tan", L"tan", 0}, {L"tanh", L"tanh", 0}, {L"argmax", L"arg\u2009max", 1},
    {L"argmin", L"arg\u2009min", 1}, {L"sgn", L"sgn", 0}, {L"tr", L"tr", 0}, {L"Tr", L"Tr", 0}, {L"rank", L"rank", 0},
    {L"diag", L"diag", 0}, {L"erf", L"erf", 0}, {L"lcm", L"lcm", 1}, {L"injlim", L"inj\u2009lim", 1},
    {L"projlim", L"proj\u2009lim", 1}, {L"sech", L"sech", 0}, {L"csch", L"csch", 0}, {L"arccot", L"arccot", 0},
    {L"cosec", L"cosec", 0}, {L"cotg", L"cotg", 0}, {L"tg", L"tg", 0}, {L"ctg", L"ctg", 0}, {L"th", L"th", 0},
    {L"sh", L"sh", 0}, {L"ch", L"ch", 0}, {L"Var", L"Var", 0}, {L"Cov", L"Cov", 0}, {L"var", L"var", 0},
    {L"cov", L"cov", 0}, {L"softmax", L"softmax", 0},
};
const OpDef* FindOp(const wstring& name) {
  for (auto& o : kOps)
    if (name == o.name) return &o;
  return nullptr;
}

struct AccDef {
  const wchar_t* name;
  uint32_t cp;
  uint8_t kind;  // 0 accent, 1 wide accent, 2 stretched arrow
};
const AccDef kAccents[] = {
    {L"hat", 0x302, 0}, {L"widehat", 0x302, 1}, {L"check", 0x30C, 0}, {L"widecheck", 0x30C, 1}, {L"tilde", 0x303, 0},
    {L"widetilde", 0x303, 1}, {L"acute", 0x301, 0}, {L"grave", 0x300, 0}, {L"dot", 0x307, 0}, {L"ddot", 0x308, 0},
    {L"dddot", 0x20DB, 0}, {L"breve", 0x306, 0}, {L"bar", 0x304, 0}, {L"vec", 0x20D7, 0}, {L"mathring", 0x30A, 0},
    {L"overrightarrow", 0x2192, 2}, {L"overleftarrow", 0x2190, 2}, {L"overleftrightarrow", 0x2194, 2},
    {L"Overrightarrow", 0x21D2, 2}, {L"vv", 0x2192, 2}, {L"overline2", 0, 0},
};
const AccDef* FindAccent(const wstring& name) {
  for (auto& a : kAccents)
    if (name == a.name && a.cp) return &a;
  return nullptr;
}

// A character in a math alphabet (Unicode Mathematical Alphanumeric Symbols, with the letter-like exceptions).
uint32_t MapFont(uint32_t cp, uint8_t font) {
  bool up = cp >= 'A' && cp <= 'Z', lo = cp >= 'a' && cp <= 'z', dig = cp >= '0' && cp <= '9';
  int greekLo = -1, greekUp = -1;
  if (cp >= 0x3B1 && cp <= 0x3C9) greekLo = cp - 0x3B1;
  else if (cp == 0x3F5) greekLo = 26;
  else if (cp == 0x3D1) greekLo = 27;
  else if (cp == 0x3F0) greekLo = 28;
  else if (cp == 0x3D5) greekLo = 29;
  else if (cp == 0x3F1) greekLo = 30;
  else if (cp == 0x3D6) greekLo = 31;
  else if (cp == 0x2202) greekLo = 25;
  else if (cp >= 0x391 && cp <= 0x3A9 && cp != 0x3A2) greekUp = cp - 0x391;
  else if (cp == 0x2207) greekUp = 25;
  auto latin = [&](uint32_t A, uint32_t a) { return up ? A + (cp - 'A') : a + (cp - 'a'); };
  switch (font) {
    case F_DEF:
      if (cp == 'h') return 0x210E;
      if (up || lo) return latin(0x1D434, 0x1D44E);
      if (greekLo >= 0) return 0x1D6FC + greekLo;
      if (cp == 0x131) return 0x1D6A4;
      if (cp == 0x237) return 0x1D6A5;
      return cp;
    case F_IT:
      if (cp == 'h') return 0x210E;
      if (up || lo) return latin(0x1D434, 0x1D44E);
      if (greekLo >= 0) return 0x1D6FC + greekLo;
      if (greekUp >= 0) return 0x1D6E2 + greekUp;
      return cp;
    case F_BF:
      if (up || lo) return latin(0x1D400, 0x1D41A);
      if (dig) return 0x1D7CE + (cp - '0');
      if (greekLo >= 0) return 0x1D6C2 + greekLo;
      if (greekUp >= 0) return 0x1D6A8 + greekUp;
      return cp;
    case F_BI:
      if (up || lo) return latin(0x1D468, 0x1D482);
      if (dig) return 0x1D7CE + (cp - '0');
      if (greekLo >= 0) return 0x1D736 + greekLo;
      if (greekUp >= 0) return 0x1D71C + greekUp;
      return cp;
    case F_BB: {
      static const std::pair<uint32_t, uint32_t> ex[] = {{'C', 0x2102}, {'H', 0x210D}, {'N', 0x2115}, {'P', 0x2119},
                                                         {'Q', 0x211A}, {'R', 0x211D}, {'Z', 0x2124}};
      for (auto& [a, b] : ex)
        if (cp == a) return b;
      if (up || lo) return latin(0x1D538, 0x1D552);
      if (dig) return 0x1D7D8 + (cp - '0');
      return cp;
    }
    case F_CAL: {
      static const std::pair<uint32_t, uint32_t> ex[] = {{'B', 0x212C}, {'E', 0x2130}, {'F', 0x2131}, {'H', 0x210B},
                                                         {'I', 0x2110}, {'L', 0x2112}, {'M', 0x2133}, {'R', 0x211B},
                                                         {'e', 0x212F}, {'g', 0x210A}, {'o', 0x2134}};
      for (auto& [a, b] : ex)
        if (cp == a) return b;
      if (up || lo) return latin(0x1D49C, 0x1D4B6);
      return cp;
    }
    case F_FRAK: {
      static const std::pair<uint32_t, uint32_t> ex[] = {{'C', 0x212D}, {'H', 0x210C}, {'I', 0x2111}, {'R', 0x211C}, {'Z', 0x2128}};
      for (auto& [a, b] : ex)
        if (cp == a) return b;
      if (up || lo) return latin(0x1D504, 0x1D51E);
      return cp;
    }
    case F_SF:
      if (up || lo) return latin(0x1D5A0, 0x1D5BA);
      if (dig) return 0x1D7E2 + (cp - '0');
      return cp;
    case F_TT:
      if (up || lo) return latin(0x1D670, 0x1D68A);
      if (dig) return 0x1D7F6 + (cp - '0');
      return cp;
    default: return cp;  // F_RM
  }
}

// ---------------------------------------------------------------- parse tree
struct Node {
  enum K : uint8_t {
    Sym, Group, Frac, Sqrt, Accent, OverLine, UnderLine, LeftRight, Delim, Space, Text, Array, Brace, Color, Boxed,
    Err, StyleSw, OpName, Phantom, Not, Stack, XArrow, HLine
  };
  K k = Group;
  uint8_t cls = Ord, font = F_DEF, style = 0, flags = 0, env = 0;
  int8_t limits = -1;  // -1: limits in display style only (sum, lim), 0: never (int, sin), 1: always
  uint32_t cp = 0, cp2 = 0;
  uint32_t color = 0;
  float v = 0;
  wstring s;
  Node *a = nullptr, *b = nullptr, *sup = nullptr, *sub = nullptr;
  std::vector<Node*> list;
  std::vector<std::vector<Node*>> rows;  // Array: cells (groups)
  std::vector<uint8_t> align;            // Array: per column 'l' 'c' 'r'
  std::vector<uint8_t> vlines;           // Array: rules before column i (cols + 1)
  std::vector<uint8_t> hlines;           // Array: rules before row i (rows + 1)
};

enum Env : uint8_t { E_MATRIX, E_ARRAY, E_ALIGNED, E_GATHER, E_CASES, E_RCASES, E_DCASES, E_SMALL, E_SUBSTACK };
enum : uint8_t { DELIM_MIDDLE = 1 };

enum Stop { S_BRACE = 1, S_ROW = 2, S_RIGHT = 4, S_END = 8, S_BRACKET = 16, S_DOLLAR = 32 };

bool IsLetter(wchar_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

uint32_t ParseColor(const wstring& spec, bool& ok) {
  ok = true;
  wstring s = Lower(Trim(spec));
  if (!s.empty() && s[0] == '#') s = s.substr(1);
  if ((s.size() == 6 || s.size() == 3) && s.find_first_not_of(L"0123456789abcdef") == wstring::npos) {
    uint32_t v = wcstoul(s.c_str(), nullptr, 16);
    if (s.size() == 3) v = ((v >> 8) & 15) * 0x110000 + ((v >> 4) & 15) * 0x1100 + (v & 15) * 0x11;
    return v;
  }
  static const std::pair<const wchar_t*, uint32_t> names[] = {
      {L"red", 0xE0312E},     {L"blue", 0x2563EB},   {L"green", 0x16A34A},  {L"orange", 0xEA8A12}, {L"purple", 0x9333EA},
      {L"violet", 0x8B5CF6},  {L"magenta", 0xD946EF}, {L"cyan", 0x0891B2},  {L"teal", 0x0D9488},   {L"brown", 0x92400E},
      {L"gray", 0x808080},    {L"grey", 0x808080},   {L"black", 0x000000},  {L"white", 0xFFFFFF},  {L"yellow", 0xCA8A04},
      {L"pink", 0xEC4899},    {L"olive", 0x808000},  {L"navy", 0x1E3A8A},   {L"maroon", 0x800000}, {L"lime", 0x65A30D},
      {L"darkgray", 0x555555}, {L"lightgray", 0xAAAAAA}, {L"darkblue", 0x1E40AF}, {L"darkred", 0x991B1B},
      {L"darkgreen", 0x166534}, {L"gold", 0xCA8A04}, {L"indigo", 0x4F46E5}};
  for (auto& [n, v] : names)
    if (s == n) return v;
  ok = false;
  return 0;
}

class Parser {
 public:
  explicit Parser(const wstring& src) : s(src), n(src.size()) {}
  Node* Parse();
  Node* tag = nullptr;
  bool tagStar = false;
  int errors = 0, shown = 0;  // (shown: errors marked in place by an error node)
  wstring firstErr;
  size_t Nodes() const { return arena.size(); }

 private:
  const wstring& s;
  size_t n, i = 0;
  std::deque<Node> arena;
  int depth = 0;
  bool fatal = false;
  uint8_t font = F_DEF;

  Node* New(Node::K k) {
    if (arena.size() >= kMaxNodes && !fatal) {
      fatal = true;
      Error(L"公式过大");
    }
    arena.emplace_back();
    arena.back().k = k;
    return &arena.back();
  }
  void Error(const wstring& m) {
    errors++;
    if (firstErr.empty()) firstErr = m;
  }
  Node* ErrNode(const wstring& text, const wstring& why) {
    Error(why);
    shown++;
    Node* x = New(Node::Err);
    x->s = text;
    return x;
  }
  Node* SymNode(uint32_t cp, uint8_t cls, uint8_t f) {
    Node* x = New(Node::Sym);
    x->cp = cp, x->cls = cls, x->font = f;
    return x;
  }
  // one level deeper (depth++); false at the cap: the rest of the source is dropped (fatal), depth unchanged
  bool Deeper() {
    if (depth < kMaxDepth) return depth++, true;
    if (!fatal) fatal = true;
    i = n;
    return false;
  }
  Node* SpaceNode(float em) {
    Node* x = New(Node::Space);
    x->v = em;
    return x;
  }
  void Skip() {
    while (i < n) {
      wchar_t c = s[i];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == 0xA0) i++;
      else if (c == '%') {
        while (i < n && s[i] != '\n') i++;
      } else break;
    }
  }
  wstring PeekCmd(size_t& end) const {  // s[i] == '\\'
    size_t j = i + 1;
    if (j >= n) {
      end = j;
      return L"";
    }
    if (IsLetter(s[j])) {
      while (j < n && IsLetter(s[j])) j++;
      end = j;
      return s.substr(i + 1, j - i - 1);
    }
    size_t len = (s[j] >= 0xD800 && s[j] <= 0xDBFF && j + 1 < n) ? 2 : 1;
    end = j + len;
    return s.substr(j, len);
  }
  wstring ReadCmd() {
    size_t e;
    wstring name = PeekCmd(e);
    i = e;
    if (!name.empty() && IsLetter(name[0]))
      while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
    return name;
  }
  bool AtCmd(const wchar_t* name) {
    if (i >= n || s[i] != '\\') return false;
    size_t e;
    return PeekCmd(e) == name;
  }
  bool AtRowBreak() {
    if (i >= n || s[i] != '\\') return false;
    size_t e;
    wstring c = PeekCmd(e);
    return c == L"\\" || c == L"cr" || c == L"newline";
  }
  void SkipRowOpt() {  // after \\: "*" and an optional [dimen]
    if (i < n && s[i] == '*') i++;
    size_t j = i;
    while (j < n && (s[j] == ' ' || s[j] == '\t')) j++;
    if (j < n && s[j] == '[') {
      size_t e = s.find(']', j);
      if (e != wstring::npos && e - j < 40) i = e + 1;
    }
  }
  wstring ReadName() {  // {name} or a word
    Skip();
    if (i < n && s[i] == '{') {
      size_t e = s.find('}', i);
      if (e == wstring::npos) e = n;
      wstring r = Trim(s.substr(i + 1, e - i - 1));
      i = std::min(n, e + 1);
      return r;
    }
    size_t a = i;
    while (i < n && IsLetter(s[i])) i++;
    return s.substr(a, i - a);
  }
  wstring ReadRaw() {  // a braced argument's text, unparsed
    Skip();
    if (i >= n) return L"";
    if (s[i] != '{') return wstring(1, s[i++]);
    int lvl = 0;
    size_t a = ++i;
    while (i < n) {
      if (s[i] == '\\' && i + 1 < n) {
        i += 2;
        continue;
      }
      if (s[i] == '{') lvl++;
      else if (s[i] == '}') {
        if (lvl == 0) break;
        lvl--;
      }
      i++;
    }
    wstring r = s.substr(a, i - a);
    if (i < n) i++;
    return r;
  }
  float ReadDim(bool mu = false) {  // a TeX dimension, in em
    Skip();
    bool brace = i < n && s[i] == '{';
    if (brace) i++;
    Skip();
    double sign = 1;
    while (i < n && (s[i] == '-' || s[i] == '+')) {
      if (s[i] == '-') sign = -sign;
      i++;
    }
    size_t a = i;
    while (i < n && ((s[i] >= '0' && s[i] <= '9') || s[i] == '.' || s[i] == ',')) i++;
    double v = a < i ? _wtof(s.substr(a, i - a).c_str()) : 0;
    Skip();
    double em = 0;
    auto unit = [&](const wchar_t* u) {
      size_t l = wcslen(u);
      if (s.compare(i, l, u) == 0) {
        i += l;
        return true;
      }
      return false;
    };
    if (unit(L"em")) em = v;
    else if (unit(L"ex")) em = v * 0.431;
    else if (unit(L"mu")) em = v / 18;
    else if (unit(L"pt")) em = v / 10;
    else if (unit(L"px")) em = v / 10;
    else if (unit(L"bp")) em = v * 1.00375 / 10;
    else if (unit(L"pc")) em = v * 1.2;
    else if (unit(L"mm")) em = v * 0.2845;
    else if (unit(L"cm")) em = v * 2.845;
    else if (unit(L"in")) em = v * 7.227;
    else if (unit(L"sp")) em = 0;
    else em = mu ? v / 18 : v / 10;
    if (brace) {
      while (i < n && s[i] != '}') i++;
      if (i < n) i++;
    }
    return (float)std::clamp(sign * em, -50.0, 50.0);
  }
  uint32_t ReadDelim() {
    Skip();
    if (i >= n) return '.';
    if (s[i] == '\\') {
      wstring c = ReadCmd();
      static const std::pair<const wchar_t*, uint32_t> m[] = {
          {L"{", 0x7B},          {L"}", 0x7D},          {L"lbrace", 0x7B},     {L"rbrace", 0x7D},      {L"langle", 0x27E8},
          {L"rangle", 0x27E9},   {L"vert", 0x7C},       {L"lvert", 0x7C},      {L"rvert", 0x7C},       {L"|", 0x2016},
          {L"Vert", 0x2016},     {L"lVert", 0x2016},    {L"rVert", 0x2016},    {L"lfloor", 0x230A},    {L"rfloor", 0x230B},
          {L"lceil", 0x2308},    {L"rceil", 0x2309},    {L"backslash", 0x5C},  {L"uparrow", 0x2191},   {L"downarrow", 0x2193},
          {L"updownarrow", 0x2195}, {L"Uparrow", 0x21D1}, {L"Downarrow", 0x21D3}, {L"Updownarrow", 0x21D5},
          {L"lgroup", 0x27EE},   {L"rgroup", 0x27EF},   {L"lmoustache", 0x23B0}, {L"rmoustache", 0x23B1},
          {L"lbrack", 0x5B},     {L"rbrack", 0x5D},     {L"llbracket", 0x27E6}, {L"rrbracket", 0x27E7}, {L"mid", 0x7C},
          {L"ulcorner", 0x231C}, {L"urcorner", 0x231D}, {L"llcorner", 0x231E}, {L"lrcorner", 0x231F}};
      for (auto& [k, v] : m)
        if (c == k) return v;
      Error(L"不能作为定界符: \\" + c);
      return '.';
    }
    wchar_t c = s[i++];
    switch (c) {
      case '(': case ')': case '[': case ']': case '|': case '/': case '.': return c;
      case '<': return 0x27E8;
      case '>': return 0x27E9;
      default: Error(wstring(L"不能作为定界符: ") + c); return '.';
    }
  }

  Node* Arg();
  Node* Atom(int stop);
  Node* CharNode();
  Node* Command(const wstring& name, int stop);
  Node* Env(int stop);
  Node* TextArg(uint8_t kind);
  Node* Rows(Node* arr, int stop, bool env, const wstring& name);
  void ParseList(std::vector<Node*>& out, int stop);
  void Script(std::vector<Node*>& l, bool up);
  void Primes(std::vector<Node*>& l);
  Node* Negate(Node* x);
};

Node* Parser::Parse() {
  if (n > kMaxSource) return ErrNode(L"公式过长", L"公式过长");
  Node* root = New(Node::Array);
  root->env = E_ALIGNED;
  Rows(root, 0, false, L"");
  if (root->rows.size() == 1 && root->rows[0].size() == 1) root = root->rows[0][0];
  else {
    bool cols = false;
    for (auto& r : root->rows) cols |= r.size() > 1;
    if (!cols) root->env = E_GATHER;
  }
  if (errors > shown && !fatal) {  // (a structural error — a missing brace or argument — shows as a red mark at the end)
    Node* g = New(Node::Group);
    Node* x = New(Node::Err);
    x->s = L" ⚠";
    g->list = {root, x};
    root = g;
  }
  return root;
}

// Cells (by &) and rows (by \\) into arr, to \end{name} (env) or to a stop of the caller / the end.
Node* Parser::Rows(Node* arr, int stop, bool env, const wstring& name) {
  arr->rows.emplace_back();
  arr->hlines.assign(1, 0);
  size_t cells = 0;
  for (;;) {
    Node* cell = New(Node::Group);
    ParseList(cell->list, (stop & ~S_ROW) | S_ROW | (env ? S_END : 0));
    // rules (\hline) at the start of a cell's row
    size_t k = 0;
    while (k < cell->list.size() && cell->list[k]->k == Node::HLine) k++;
    if (k && arr->rows.back().empty()) arr->hlines.back() += (uint8_t)std::min<size_t>(k, 2);
    if (k) cell->list.erase(cell->list.begin(), cell->list.begin() + k);
    arr->rows.back().push_back(cell);
    if (fatal || ++cells > kMaxCells) {
      if (!fatal) Error(L"表格过大");
      break;
    }
    Skip();
    if (i < n && s[i] == '&') {
      i++;
      continue;
    }
    if (AtRowBreak()) {
      ReadCmd();
      SkipRowOpt();
      arr->rows.emplace_back();
      arr->hlines.push_back(0);
      continue;
    }
    if (env && AtCmd(L"end")) {
      ReadCmd();
      wstring e = ReadName();
      if (e != name) Error(L"\\begin{" + name + L"} 以 \\end{" + e + L"} 结束");
      break;
    }
    if (env && i >= n) Error(L"缺少 \\end{" + name + L"}");
    break;
  }
  // a trailing \\ makes no row
  auto& last = arr->rows.back();
  if (arr->rows.size() > 1 && last.size() == 1 && last[0]->list.empty() && !last[0]->sup && !last[0]->sub) {
    arr->rows.pop_back();
    uint8_t h = arr->hlines.back();
    arr->hlines.pop_back();
    arr->hlines.back() = std::max(arr->hlines.back(), h);  // (a rule after the last row stays: below it)
    arr->hlines.push_back(h);
  } else arr->hlines.push_back(0);
  return arr;
}

void Parser::ParseList(std::vector<Node*>& out, int stop) {
  if (depth >= kMaxDepth) {
    if (!fatal) {
      out.push_back(ErrNode(L"嵌套过深", L"嵌套超过 64 层"));
      fatal = true;
    }
    i = n;
    return;
  }
  depth++;
  uint8_t savedFont = font;
  Node* infix = nullptr;
  while (!fatal) {
    Skip();
    if (i >= n) break;
    wchar_t c = s[i];
    if (c == '}') {
      if (stop & S_BRACE) break;
      i++;
      Error(L"多余的 }");
      continue;
    }
    if (c == ']' && (stop & S_BRACKET)) break;
    if (c == '$' && (stop & S_DOLLAR)) break;
    if (c == '&') {
      if (stop & S_ROW) break;
      i++;
      out.push_back(ErrNode(L"&", L"& 只能用在矩阵和对齐环境里"));
      continue;
    }
    if (c == '^' || c == '_') {
      i++;
      Script(out, c == '^');
      continue;
    }
    if (c == '\'') {
      Primes(out);
      continue;
    }
    if (c == '\\') {
      size_t e;
      wstring name = PeekCmd(e);
      if (name == L"\\" || name == L"cr" || name == L"newline") {
        if (stop & S_ROW) break;
        i = e;
        SkipRowOpt();
        continue;
      }
      if (name == L"right" || name == L"middle") {
        if (stop & S_RIGHT) break;
        ReadCmd();
        uint32_t d = ReadDelim();
        Error(L"\\" + name + L" 没有对应的 \\left");
        if (d != '.') out.push_back(SymNode(d, Ord, F_RM));
        continue;
      }
      if (name == L"end") {
        if (stop & S_END) break;
        ReadCmd();
        wstring en = ReadName();
        out.push_back(ErrNode(L"\\end{" + en + L"}", L"多余的 \\end{" + en + L"}"));
        continue;
      }
      if (name == L"over" || name == L"choose" || name == L"atop" || name == L"brace" || name == L"brack" || name == L"above") {
        ReadCmd();
        if (name == L"above") ReadDim();
        if (infix) {
          Error(L"重复的 \\" + name);
          continue;
        }
        infix = New(Node::Frac);
        infix->v = name == L"over" || name == L"above" ? -1.f : 0.f;
        if (name == L"choose") infix->cp = '(', infix->cp2 = ')';
        if (name == L"brace") infix->cp = '{', infix->cp2 = '}';
        if (name == L"brack") infix->cp = '[', infix->cp2 = ']';
        infix->a = New(Node::Group);
        infix->a->list = std::move(out);
        out.clear();
        continue;
      }
      if (name == L"limits" || name == L"nolimits" || name == L"displaylimits") {
        ReadCmd();
        if (!out.empty()) out.back()->limits = name == L"limits" ? 1 : name == L"nolimits" ? 0 : -1;
        continue;
      }
    }
    Node* x = Atom(stop);
    if (x) out.push_back(x);
  }
  if (infix) {
    infix->b = New(Node::Group);
    infix->b->list = std::move(out);
    out.clear();
    out.push_back(infix);
  }
  font = savedFont;
  depth--;
}

void Parser::Script(std::vector<Node*>& l, bool up) {
  Node* base = l.empty() ? nullptr : l.back();
  if (!base || base->k == Node::Space || base->k == Node::StyleSw || base->k == Node::Color || base->k == Node::HLine ||
      (up ? base->sup : base->sub)) {
    base = New(Node::Group);
    l.push_back(base);
  }
  Node* a = Arg();
  if (up) base->sup = a;
  else base->sub = a;
}

void Parser::Primes(std::vector<Node*>& l) {
  int k = 0;
  while (i < n && s[i] == '\'') i++, k++;
  Node* base = l.empty() ? nullptr : l.back();
  if (!base || base->k == Node::Space || base->k == Node::StyleSw || base->k == Node::Color || base->sup) {
    base = New(Node::Group);
    l.push_back(base);
  }
  Node* g = New(Node::Group);
  for (int j = 0; j < std::min(k, 4); j++) g->list.push_back(SymNode(0x2032, Ord, F_RM));
  Skip();
  if (i < n && s[i] == '^') {
    i++;
    g->list.push_back(Arg());
  }
  base->sup = g;
}

Node* Parser::Arg() {
  Skip();
  if (fatal || i >= n || s[i] == '}' || s[i] == '&' || s[i] == '^' || s[i] == '_' || s[i] == ']') {
    if (i >= n || s[i] == '}') Error(L"缺少参数");
    return New(Node::Group);
  }
  if (s[i] == '{') {
    i++;
    Node* g = New(Node::Group);
    ParseList(g->list, S_BRACE);
    if (i < n && s[i] == '}') i++;
    else Error(L"缺少 }");
    return g;
  }
  if (s[i] == '\\') {
    if (AtRowBreak()) return New(Node::Group);
    if (!Deeper()) return ErrNode(L"嵌套过深", L"嵌套超过 64 层");
    Node* x = Atom(-1);  // (a command's argument that is a command: \frac\frac…, \hat\hat…)
    depth--;
    return x ? x : New(Node::Group);
  }
  return CharNode();
}

Node* Parser::Atom(int stop) {
  Skip();
  if (i >= n) return nullptr;
  wchar_t c = s[i];
  if (c == '{') {
    i++;
    Node* g = New(Node::Group);
    ParseList(g->list, S_BRACE);
    if (i < n && s[i] == '}') i++;
    else Error(L"缺少 }");
    return g;
  }
  if (c == '\\') {
    wstring name = ReadCmd();
    if (name.empty()) return ErrNode(L"\\", L"孤立的 \\");
    return Command(name, stop);
  }
  return CharNode();
}

Node* Parser::CharNode() {
  uint32_t cp = s[i++];
  if (cp >= 0xD800 && cp <= 0xDBFF && i < n && s[i] >= 0xDC00 && s[i] <= 0xDFFF)
    cp = 0x10000 + ((cp - 0xD800) << 10) + (s[i++] - 0xDC00);
  switch (cp) {
    case '-': return SymNode(0x2212, Bin, F_RM);
    case '*': return SymNode(0x2217, Bin, F_RM);
    case '~': return SpaceNode(0.333f);
    case 0x2212: return SymNode(cp, Bin, F_RM);
    case 0xB7: return SymNode(0x22C5, Bin, F_RM);
    case 0x2032: return SymNode(cp, Ord, F_RM);
    default: break;
  }
  return SymNode(cp, CharClass(cp), font);
}

Node* Parser::Negate(Node* x) {
  static const std::pair<uint32_t, uint32_t> neg[] = {
      {'=', 0x2260},    {0x2208, 0x2209}, {0x2261, 0x2262}, {0x2282, 0x2284}, {0x2283, 0x2285}, {0x2286, 0x2288},
      {0x2287, 0x2289}, {'<', 0x226E},    {'>', 0x226F},    {0x2264, 0x2270}, {0x2265, 0x2271}, {0x223C, 0x2241},
      {0x2248, 0x2249}, {0x2245, 0x2247}, {0x2223, 0x2224}, {0x2225, 0x2226}, {0x2203, 0x2204}, {0x220B, 0x220C},
      {0x2243, 0x2244}, {0x227A, 0x2280}, {0x227B, 0x2281}, {0x2192, 0x219B}, {0x2190, 0x219A}, {0x21D2, 0x21CF},
      {0x21D4, 0x21CE}, {0x2194, 0x21AE}, {0x22A2, 0x22AC}, {0x22A8, 0x22AD}};
  if (x && x->k == Node::Sym && !x->sup && !x->sub)
    for (auto& [a, b] : neg)
      if (x->cp == a) {
        x->cp = b;
        x->font = F_RM;
        return x;
      }
  Node* r = New(Node::Not);
  r->a = x ? x : New(Node::Group);
  return r;
}

// \text{...}: runs of text (nested text commands, $math$ inside)
Node* Parser::TextArg(uint8_t kind) {
  Skip();
  Node* g = New(Node::Group);
  if (i >= n) return g;
  wstring cur;
  auto flush = [&] {
    if (cur.empty()) return;
    Node* t = New(Node::Text);
    t->s = cur;
    t->flags = kind;
    g->list.push_back(t);
    cur.clear();
  };
  if (s[i] != '{') {
    if (s[i] == '\\') {
      wstring c = ReadCmd();
      cur = c.size() == 1 && !IsLetter(c[0]) ? c : L"\\" + c;
    } else cur = s.substr(i++, 1);
    flush();
    return g;
  }
  if (++depth > kMaxDepth) {
    depth--;
    fatal = true;
    i = n;
    return ErrNode(L"嵌套过深", L"嵌套超过 64 层");
  }
  i++;
  int lvl = 0;
  while (i < n && !fatal) {
    wchar_t c = s[i];
    if (c == '}') {
      i++;
      if (lvl == 0) break;
      lvl--;
      continue;
    }
    if (c == '{') {
      lvl++;
      i++;
      continue;
    }
    if (c == '$') {
      flush();
      i++;
      Node* m = New(Node::Group);
      ParseList(m->list, S_DOLLAR | S_BRACE);
      if (i < n && s[i] == '$') i++;
      g->list.push_back(m);
      continue;
    }
    if (c == '\\') {
      wstring name = ReadCmd();
      static const std::pair<const wchar_t*, const wchar_t*> lit[] = {
          {L"$", L"$"},          {L"%", L"%"},           {L"&", L"&"},          {L"#", L"#"},         {L"_", L"_"},
          {L"{", L"{"},          {L"}", L"}"},           {L" ", L" "},          {L"\\", L" "},        {L",", L"\u2009"},
          {L";", L"\u2005"},     {L"quad", L"\u2003"},   {L"qquad", L"\u2003\u2003"}, {L"textbackslash", L"\\"},
          {L"ldots", L"\u2026"}, {L"dots", L"\u2026"},   {L"textendash", L"\u2013"}, {L"textemdash", L"\u2014"},
          {L"textasciitilde", L"~"}, {L"textasciicircum", L"^"}, {L"textbar", L"|"}, {L"textless", L"<"},
          {L"textgreater", L">"}, {L"textunderscore", L"_"}, {L"S", L"\u00A7"}, {L"P", L"\u00B6"}, {L"-", L""},
          {L"/", L""},           {L"!", L""},            {L"textregistered", L"\u00AE"}, {L"copyright", L"\u00A9"}};
      bool done = false;
      for (auto& [k, v] : lit)
        if (name == k) {
          cur += v;
          done = true;
          break;
        }
      if (done) continue;
      uint8_t k2 = 255;
      if (name == L"textbf" || name == L"bf" || name == L"bfseries") k2 = TX_BF;
      else if (name == L"textit" || name == L"emph" || name == L"it" || name == L"textsl" || name == L"itshape") k2 = TX_IT;
      else if (name == L"texttt" || name == L"tt" || name == L"ttfamily") k2 = TX_TT;
      else if (name == L"textsf" || name == L"sf" || name == L"sffamily") k2 = TX_SF;
      else if (name == L"text" || name == L"textrm" || name == L"textnormal" || name == L"textup" || name == L"mbox" ||
               name == L"textmd" || name == L"rm")
        k2 = TX_RM;
      if (k2 != 255) {
        if (name.size() <= 2 || name.find(L"series") != wstring::npos || name.find(L"shape") != wstring::npos ||
            name.find(L"family") != wstring::npos) {
          flush();
          kind = k2;  // a switch: the rest of the text
        } else {
          flush();
          g->list.push_back(TextArg(k2));
        }
        continue;
      }
      if (const SymDef* sd = FindSym(name)) {
        uint32_t cp = sd->cp;
        if (cp > 0xFFFF) cp = '?';
        cur += (wchar_t)cp;
        continue;
      }
      flush();
      g->list.push_back(ErrNode(L"\\" + name, L"未知命令 \\" + name));
      continue;
    }
    if (c == '~') {
      cur += (wchar_t)0xA0;
      i++;
      continue;
    }
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      if (cur.empty() || cur.back() != ' ') cur += ' ';
      while (i < n && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r')) i++;
      continue;
    }
    cur += c;
    i++;
  }
  depth--;
  flush();
  return g;
}

Node* Parser::Env(int stop) {
  wstring name = ReadName();
  wstring base = name;
  bool star = !base.empty() && base.back() == '*';
  if (star) base.pop_back();
  Node* x = New(Node::Array);
  x->env = E_MATRIX;
  auto optional = [&] {
    Skip();
    if (i < n && s[i] == '[') {
      size_t e = s.find(']', i);
      wstring r = e == wstring::npos ? L"" : s.substr(i + 1, e - i - 1);
      i = e == wstring::npos ? n : e + 1;
      return r;
    }
    return wstring();
  };
  if (base == L"matrix" || base == L"pmatrix" || base == L"bmatrix" || base == L"Bmatrix" || base == L"vmatrix" ||
      base == L"Vmatrix") {
    wchar_t k = base[0];
    if (k == 'p') x->cp = '(', x->cp2 = ')';
    else if (k == 'b') x->cp = '[', x->cp2 = ']';
    else if (k == 'B') x->cp = '{', x->cp2 = '}';
    else if (k == 'v') x->cp = x->cp2 = '|';
    else if (k == 'V') x->cp = x->cp2 = 0x2016;
    wstring o = star ? optional() : L"";
    if (!o.empty() && (o[0] == 'l' || o[0] == 'r')) x->align.assign(1, (uint8_t)o[0]);
  } else if (base == L"smallmatrix") {
    x->env = E_SMALL;
  } else if (base == L"array" || base == L"subarray" || base == L"darray") {
    x->env = base == L"subarray" ? E_SUBSTACK : E_ARRAY;
    optional();
    wstring spec = ReadRaw();
    // *{n}{cols} expanded (bounded)
    for (int guard = 0; guard < 8; guard++) {
      size_t p = spec.find(L"*{");
      if (p == wstring::npos) break;
      size_t e1 = spec.find('}', p);
      if (e1 == wstring::npos || e1 + 1 >= spec.size() || spec[e1 + 1] != '{') break;
      size_t e2 = spec.find('}', e1 + 1);
      if (e2 == wstring::npos) break;
      int cnt = std::clamp(_wtoi(spec.substr(p + 2, e1 - p - 2).c_str()), 0, 20);
      wstring rep;
      for (int k = 0; k < cnt; k++) rep += spec.substr(e1 + 2, e2 - e1 - 2);
      spec = spec.substr(0, p) + rep + spec.substr(e2 + 1);
      if (spec.size() > 400) break;
    }
    x->vlines.push_back(0);
    for (size_t k = 0; k < spec.size() && x->align.size() < 100; k++) {
      wchar_t ch = spec[k];
      if (ch == 'l' || ch == 'c' || ch == 'r') {
        x->align.push_back((uint8_t)ch);
        x->vlines.push_back(0);
      } else if (ch == 'p' || ch == 'm' || ch == 'b' || ch == 'X') {
        x->align.push_back('l');
        x->vlines.push_back(0);
        if (k + 1 < spec.size() && spec[k + 1] == '{') k = std::min(spec.size(), spec.find('}', k)) ;
      } else if (ch == '|' || ch == ':') x->vlines.back()++;
      else if ((ch == '@' || ch == '!' || ch == '>' || ch == '<') && k + 1 < spec.size() && spec[k + 1] == '{') {
        size_t e = spec.find('}', k);
        k = e == wstring::npos ? spec.size() : e;
      }
    }
  } else if (base == L"cases") {
    x->env = E_CASES, x->cp = '{', x->cp2 = '.';
  } else if (base == L"dcases") {
    x->env = E_DCASES, x->cp = '{', x->cp2 = '.';
  } else if (base == L"rcases") {
    x->env = E_RCASES, x->cp = '.', x->cp2 = '}';
  } else if (base == L"aligned" || base == L"align" || base == L"alignat" || base == L"alignedat" || base == L"split" ||
             base == L"flalign" || base == L"eqnarray" || base == L"IEEEeqnarray") {
    x->env = E_ALIGNED;
    if (base == L"alignat" || base == L"alignedat") ReadRaw();
    if (base == L"IEEEeqnarray") ReadRaw();
  } else if (base == L"gather" || base == L"gathered" || base == L"multline" || base == L"equation" || base == L"displaymath" ||
             base == L"math" || base == L"center") {
    x->env = E_GATHER;
  } else {
    Error(L"不支持的环境 " + name);
    x->env = E_GATHER;
    Node* g = New(Node::Group);
    g->list.push_back(ErrNode(L"\\begin{" + name + L"}", L"不支持的环境 " + name));
    Rows(x, stop & ~(S_ROW | S_RIGHT), true, name);
    g->list.push_back(x);
    return g;
  }
  Rows(x, stop & ~(S_ROW | S_RIGHT), true, name);
  if (x->env == E_GATHER && x->rows.size() == 1 && x->rows[0].size() == 1) return x->rows[0][0];
  return x;
}

Node* Parser::Command(const wstring& name, int stop) {
  // symbols
  if (const SymDef* sd = FindSym(name)) {
    Node* x = SymNode(sd->cp, sd->cls, sd->cls == Ord ? font : F_RM);
    if (sd->cls == Op) {
      x->limits = IsIntegral(sd->cp) ? 0 : -1;
      x->flags = 1;  // a large operator
    }
    if (name == L"smallint") x->flags = 0, x->cls = Op;
    return x;
  }
  if (const OpDef* od = FindOp(name)) {
    Node* x = New(Node::OpName);
    x->cls = Op;
    x->limits = od->limits ? -1 : 0;
    x->a = New(Node::Group);
    for (const wchar_t* p = od->text; *p; p++) {
      if (*p == 0x2009) x->a->list.push_back(SpaceNode(3.f / 18));
      else x->a->list.push_back(SymNode(*p, Ord, F_RM));
    }
    return x;
  }
  if (name == L"operatorname" || name == L"operatornamewithlimits" || name == L"mathop") {
    bool lim = name == L"operatornamewithlimits";
    if (i < n && s[i] == '*') i++, lim = true;
    Node* x = New(Node::OpName);
    x->cls = Op;
    uint8_t sf = font;
    if (name != L"mathop") font = F_RM;
    x->a = Arg();
    font = sf;
    x->limits = name == L"mathop" || lim ? -1 : 0;
    if (name == L"mathop" && x->a->k == Node::Sym && x->a->cls == Op) return x->a;
    return x;
  }
  static const std::pair<const wchar_t*, uint8_t> classes[] = {{L"mathord", Ord}, {L"mathbin", Bin}, {L"mathrel", Rel},
                                                                {L"mathopen", Open}, {L"mathclose", Close},
                                                                {L"mathpunct", Punct}, {L"mathinner", Inner}};
  for (auto& [k, v] : classes)
    if (name == k) {
      Node* g = Arg();
      if (g->k != Node::Group) {
        Node* w = New(Node::Group);
        w->list.push_back(g);
        g = w;
      }
      g->cls = v;
      return g;
    }
  // fonts
  static const std::pair<const wchar_t*, uint8_t> fonts[] = {
      {L"mathrm", F_RM},  {L"mathit", F_IT},     {L"mathbf", F_BF},   {L"mathbb", F_BB},   {L"Bbb", F_BB},
      {L"mathcal", F_CAL}, {L"mathscr", F_CAL},  {L"mathfrak", F_FRAK}, {L"frak", F_FRAK}, {L"mathsf", F_SF},
      {L"mathtt", F_TT},  {L"boldsymbol", F_BI}, {L"bm", F_BI},       {L"pmb", F_BI},      {L"mathnormal", F_DEF},
      {L"bold", F_BF},    {L"mathbfit", F_BI},   {L"mathup", F_RM},   {L"symbf", F_BF},    {L"symrm", F_RM},
      {L"symit", F_IT},   {L"mathsfit", F_SF},   {L"Bbbm", F_BB}};
  for (auto& [k, v] : fonts)
    if (name == k) {
      uint8_t sf = font;
      font = v == F_BI && sf == F_RM ? F_BF : v;
      Node* g = Arg();
      font = sf;
      return g;
    }
  static const std::pair<const wchar_t*, uint8_t> switches[] = {
      {L"rm", F_RM}, {L"it", F_IT}, {L"bf", F_BF}, {L"cal", F_CAL}, {L"sf", F_SF}, {L"tt", F_TT}, {L"mit", F_DEF},
      {L"boldmath", F_BI}, {L"unboldmath", F_DEF}};
  for (auto& [k, v] : switches)
    if (name == k) {
      font = v;
      return nullptr;
    }
  // text
  static const std::pair<const wchar_t*, uint8_t> texts[] = {
      {L"text", TX_RM},   {L"textrm", TX_RM}, {L"textnormal", TX_RM}, {L"mbox", TX_RM}, {L"hbox", TX_RM},
      {L"textup", TX_RM}, {L"textmd", TX_RM}, {L"textbf", TX_BF},     {L"textit", TX_IT}, {L"emph", TX_IT},
      {L"textsl", TX_IT}, {L"texttt", TX_TT}, {L"textsf", TX_SF},     {L"fbox", TX_RM}};
  for (auto& [k, v] : texts)
    if (name == k) {
      Node* t = TextArg(v);
      if (name == L"fbox") {
        Node* b = New(Node::Boxed);
        b->a = t;
        return b;
      }
      return t;
    }
  // fractions
  if (name == L"frac" || name == L"dfrac" || name == L"tfrac" || name == L"cfrac" || name == L"binom" ||
      name == L"dbinom" || name == L"tbinom" || name == L"genfrac") {
    Node* x = New(Node::Frac);
    if (name == L"genfrac") {
      wstring l = ReadRaw(), r = ReadRaw();
      wstring th = ReadRaw();
      wstring st = ReadRaw();
      x->cp = l.empty() ? 0 : l[0] == '\\' ? 0 : l[0];
      x->cp2 = r.empty() ? 0 : r[0] == '\\' ? 0 : r[0];
      x->v = Trim(th).empty() ? -1.f : 0.f;
      int sv = _wtoi(st.c_str());
      x->style = Trim(st).empty() ? 0 : sv == 0 ? 1 : 2;
    } else {
      wchar_t k = name[0];
      x->style = k == 'd' || k == 'c' ? 1 : k == 't' ? 2 : 0;
      bool binom = name.find(L"binom") != wstring::npos;
      x->v = binom ? 0.f : -1.f;
      if (binom) x->cp = '(', x->cp2 = ')';
    }
    x->a = Arg();
    x->b = Arg();
    return x;
  }
  if (name == L"sqrt") {
    Node* x = New(Node::Sqrt);
    Skip();
    if (i < n && s[i] == '[') {
      i++;
      x->b = New(Node::Group);
      ParseList(x->b->list, S_BRACKET);
      if (i < n && s[i] == ']') i++;
    }
    x->a = Arg();
    return x;
  }
  if (const AccDef* ad = FindAccent(name)) {
    Node* x = New(Node::Accent);
    x->cp = ad->cp;
    x->flags = ad->kind;
    x->a = Arg();
    return x;
  }
  if (name == L"overline" || name == L"underline") {
    Node* x = New(name[0] == 'o' ? Node::OverLine : Node::UnderLine);
    x->a = Arg();
    return x;
  }
  if (name == L"overbrace" || name == L"underbrace" || name == L"overbracket" || name == L"underbracket" ||
      name == L"overparen" || name == L"underparen") {
    Node* x = New(Node::Brace);
    bool over = name[0] == 'o';
    x->style = over ? 0 : 1;
    x->cp = name.find(L"bracket") != wstring::npos ? (over ? 0x23B4 : 0x23B5)
            : name.find(L"paren") != wstring::npos ? (over ? 0x23DC : 0x23DD)
                                                    : (over ? 0x23DE : 0x23DF);
    x->a = Arg();
    return x;
  }
  if (name == L"overset" || name == L"underset" || name == L"stackrel" || name == L"overunderset") {
    Node* x = New(Node::Stack);
    x->style = name == L"underset" ? 1 : 0;
    x->a = Arg();
    if (name == L"overunderset") {
      x->sub = Arg();  // (below)
      x->style = 2;
    }
    x->b = Arg();
    return x;
  }
  if (name == L"xrightarrow" || name == L"xleftarrow" || name == L"xRightarrow" || name == L"xLeftarrow" ||
      name == L"xleftrightarrow" || name == L"xLeftrightarrow" || name == L"xmapsto" || name == L"xlongequal" ||
      name == L"xhookrightarrow" || name == L"xtwoheadrightarrow" || name == L"xrightleftharpoons") {
    static const std::pair<const wchar_t*, uint32_t> arrows[] = {
        {L"xrightarrow", 0x2192},   {L"xleftarrow", 0x2190},   {L"xRightarrow", 0x21D2}, {L"xLeftarrow", 0x21D0},
        {L"xleftrightarrow", 0x2194}, {L"xLeftrightarrow", 0x21D4}, {L"xmapsto", 0x21A6}, {L"xlongequal", '='},
        {L"xhookrightarrow", 0x21AA}, {L"xtwoheadrightarrow", 0x21A0}, {L"xrightleftharpoons", 0x21CC}};
    Node* x = New(Node::XArrow);
    for (auto& [k, v] : arrows)
      if (name == k) x->cp = v;
    Skip();
    if (i < n && s[i] == '[') {
      i++;
      x->b = New(Node::Group);
      ParseList(x->b->list, S_BRACKET);
      if (i < n && s[i] == ']') i++;
    }
    x->a = Arg();
    return x;
  }
  if (name == L"left") {
    Node* x = New(Node::LeftRight);
    x->cp = ReadDelim();
    int outer = stop > 0 ? (stop & (S_BRACE | S_END | S_DOLLAR | S_BRACKET | S_ROW)) : 0;
    for (int guard = 0; !fatal && guard < 10000; guard++) {
      ParseList(x->list, S_RIGHT | outer);
      Skip();
      if (AtCmd(L"middle")) {
        ReadCmd();
        Node* m = New(Node::Delim);
        m->cp = ReadDelim();
        m->flags = DELIM_MIDDLE;
        x->list.push_back(m);
        continue;
      }
      if (AtCmd(L"right")) {
        ReadCmd();
        x->cp2 = ReadDelim();
      } else {
        Error(L"\\left 缺少对应的 \\right");
        x->cp2 = '.';
      }
      break;
    }
    return x;
  }
  static const std::pair<const wchar_t*, int> bigs[] = {
      {L"big", 1},  {L"Big", 2},  {L"bigg", 3},  {L"Bigg", 4},  {L"bigl", 1}, {L"Bigl", 2}, {L"biggl", 3}, {L"Biggl", 4},
      {L"bigr", 1}, {L"Bigr", 2}, {L"biggr", 3}, {L"Biggr", 4}, {L"bigm", 1}, {L"Bigm", 2}, {L"biggm", 3}, {L"Biggm", 4}};
  for (auto& [k, v] : bigs)
    if (name == k) {
      Node* x = New(Node::Delim);
      x->style = (uint8_t)v;
      wchar_t last = name.back();
      x->cls = last == 'l' ? Open : last == 'r' ? Close : last == 'm' ? Rel : Ord;
      x->cp = ReadDelim();
      return x;
    }
  // spacing
  static const std::pair<const wchar_t*, float> spaces[] = {
      {L",", 3.f / 18},          {L":", 4.f / 18},          {L">", 4.f / 18},          {L";", 5.f / 18},
      {L"!", -3.f / 18},         {L" ", 0.333f},            {L"quad", 1.f},            {L"qquad", 2.f},
      {L"enspace", 0.5f},        {L"thinspace", 3.f / 18},  {L"medspace", 4.f / 18},   {L"thickspace", 5.f / 18},
      {L"negthinspace", -3.f / 18}, {L"negmedspace", -4.f / 18}, {L"negthickspace", -5.f / 18}, {L"space", 0.333f},
      {L"nobreakspace", 0.333f}, {L"enskip", 0.5f},         {L"/", 0.f},               {L"hfill", 1.f},
      {L"hfil", 0.f},            {L"qad", 1.f},             {L"nobreak", 0.f},         {L"allowbreak", 0.f}};
  for (auto& [k, v] : spaces)
    if (name == k) return SpaceNode(v);
  if (name == L"hspace" || name == L"kern" || name == L"mkern" || name == L"mskip" || name == L"hskip" || name == L"mspace") {
    if (i < n && s[i] == '*') i++;
    return SpaceNode(ReadDim(name[0] == 'm'));
  }
  if (name == L"begin") return Env(stop);
  if (name == L"color" || name == L"textcolor" || name == L"colorbox") {
    Skip();
    if (i < n && s[i] == '[') {  // [model]: only names and HTML colours are understood
      size_t e = s.find(']', i);
      i = e == wstring::npos ? n : e + 1;
    }
    wstring spec = ReadRaw();
    bool ok;
    uint32_t rgb = ParseColor(spec, ok);
    if (!ok) Error(L"未知颜色 " + spec);
    Node* x = New(Node::Color);
    x->color = ok ? rgb : 0xFF000000;  // (unknown: the text colour)
    if (name == L"color" && stop >= 0) ParseList(x->list, stop);  // the rest of the group
    else x->list.push_back(name == L"colorbox" ? TextArg(TX_RM) : Arg());
    return x;
  }
  if (name == L"boxed") {
    Node* x = New(Node::Boxed);
    x->a = Arg();
    return x;
  }
  if (name == L"phantom" || name == L"hphantom" || name == L"vphantom" || name == L"smash" || name == L"rlap" ||
      name == L"llap" || name == L"clap" || name == L"mathrlap" || name == L"mathllap" || name == L"mathclap") {
    Node* x = New(Node::Phantom);
    wstring k = name.substr(0, 4) == L"math" ? name.substr(4) : name;
    x->style = k == L"phantom" ? 0 : k == L"hphantom" ? 1 : k == L"vphantom" ? 2 : k == L"smash" ? 3 : k == L"rlap" ? 4 : k == L"llap" ? 5 : 6;
    if (k == L"smash") {
      Skip();
      if (i < n && s[i] == '[') {
        size_t e = s.find(']', i);
        i = e == wstring::npos ? n : e + 1;
      }
    }
    x->a = Arg();
    return x;
  }
  if (name == L"mathstrut" || name == L"strut") {
    Node* x = New(Node::Phantom);
    x->style = 2;
    x->a = SymNode('(', Open, F_RM);
    return x;
  }
  if (name == L"not") {
    Skip();
    if (!Deeper()) return ErrNode(L"嵌套过深", L"嵌套超过 64 层");
    Node* t = i < n ? Atom(-1) : nullptr;  // (\not\not…: counted as nesting)
    depth--;
    return Negate(t);
  }
  if (name == L"cancel" || name == L"bcancel" || name == L"xcancel" || name == L"sout") return Arg();
  if (name == L"tag") {
    tagStar = i < n && s[i] == '*';
    if (tagStar) i++;
    tag = TextArg(TX_RM);
    return nullptr;
  }
  if (name == L"label") {
    ReadRaw();
    return nullptr;
  }
  if (name == L"nonumber" || name == L"notag" || name == L"displaybreak" || name == L"centering" ||
      name == L"limits" || name == L"nolimits" || name == L"relax" || name == L"normalsize" || name == L"small" ||
      name == L"large" || name == L"Large" || name == L"LARGE" || name == L"huge" || name == L"Huge" ||
      name == L"tiny" || name == L"scriptsize" || name == L"footnotesize")
    return nullptr;
  if (name == L"displaystyle" || name == L"textstyle" || name == L"scriptstyle" || name == L"scriptscriptstyle") {
    Node* x = New(Node::StyleSw);
    x->style = name[0] == 'd' ? D : name[0] == 't' ? T : name == L"scriptstyle" ? S : SS;
    if (stop >= 0) ParseList(x->list, stop);
    return x;
  }
  if (name == L"hline" || name == L"hdashline" || name == L"toprule" || name == L"midrule" || name == L"bottomrule" ||
      name == L"cline") {
    if (name == L"cline") ReadRaw();
    return New(Node::HLine);
  }
  if (name == L"substack") {
    Node* x = New(Node::Array);
    x->env = E_SUBSTACK;
    Skip();
    if (i < n && s[i] == '{') {
      i++;
      if (++depth > kMaxDepth) {
        fatal = true;
        i = n;
        return x;
      }
      Rows(x, S_BRACE, false, L"");
      depth--;
      if (i < n && s[i] == '}') i++;
    } else Rows(x, S_BRACE, false, L"");
    return x;
  }
  if (name == L"implies" || name == L"impliedby" || name == L"iff") {
    Node* g = New(Node::Group);
    g->cls = Rel;
    g->list.push_back(SpaceNode(5.f / 18));
    g->list.push_back(SymNode(name == L"implies" ? 0x27F9 : name == L"iff" ? 0x27FA : 0x27F8, Rel, F_RM));
    g->list.push_back(SpaceNode(5.f / 18));
    return g;
  }
  if (name == L"pmod" || name == L"pod" || name == L"mod" || name == L"bmod") {
    Node* g = New(Node::Group);
    auto word = [&] {
      Node* op = New(Node::Group);
      for (const wchar_t* p = L"mod"; *p; p++) op->list.push_back(SymNode(*p, Ord, F_RM));
      return op;
    };
    if (name == L"bmod") {
      Node* w = word();
      w->cls = Bin;
      return w;
    }
    g->list.push_back(SpaceNode(name == L"mod" ? 1.f : 0.667f));
    if (name != L"mod") g->list.push_back(SymNode('(', Open, F_RM));
    if (name != L"pod") {
      g->list.push_back(word());
      g->list.push_back(SpaceNode(1.f / 3));
    }
    g->list.push_back(Arg());
    if (name != L"mod") g->list.push_back(SymNode(')', Close, F_RM));
    return g;
  }
  if (name == L"char") {
    Skip();
    size_t a = i;
    while (i < n && s[i] >= '0' && s[i] <= '9') i++;
    uint32_t cp = (uint32_t)_wtoi(s.substr(a, i - a).c_str());
    return SymNode(cp && cp < 0x110000 ? cp : '?', Ord, F_RM);
  }
  if (name == L"ce" || name == L"pu") return ErrNode(L"\\" + name, L"不支持化学式 \\" + name);
  // a character after a backslash that TeX would print (\{ handled as symbols above)
  if (name.size() == 1 && !IsLetter(name[0])) return ErrNode(L"\\" + name, L"未知命令 \\" + name);
  return ErrNode(L"\\" + name, L"未知命令 \\" + name);
}

// ---------------------------------------------------------------- layout
struct GI {  // a glyph (its baseline origin)
  float x, y, size, sx, sy;
  uint16_t id;
  uint8_t col;
  int16_t snap;  // a rule whose snapping (to device pixels) moves this glyph with it (radical signs), -1
};
struct RI {  // a rule (top-left, size)
  float x, y, w, h;
  uint8_t col;
};
struct TI {  // a text layout (its baseline origin; base: the layout's first baseline)
  float x, y, base;
  uint8_t col;
  ComPtr<IDWriteTextLayout> l;
};

struct Box {
  float w = 0, h = 0, d = 0, ital = 0, accX = -1;
  bool single = false;  // one character: scripts attach without the drops of TeX's rule 18a
  std::vector<GI> g;
  std::vector<RI> r;
  std::vector<TI> t;
  size_t Items() const { return g.size() + r.size() + t.size(); }
  void Add(const Box& o, float dx, float dy) {
    int16_t base = (int16_t)std::min<size_t>(r.size(), 30000);
    for (GI gi : o.g) {
      gi.x += dx, gi.y += dy;
      if (gi.snap >= 0) gi.snap = (int16_t)std::min(30000, gi.snap + base);
      g.push_back(gi);
    }
    for (RI ri : o.r) {
      ri.x += dx, ri.y += dy;
      r.push_back(ri);
    }
    for (auto& ti : o.t) {
      TI x = ti;
      x.x += dx, x.y += dy;
      t.push_back(std::move(x));
    }
  }
  void Move(float dx, float dy) {
    for (auto& gi : g) gi.x += dx, gi.y += dy;
    for (auto& ri : r) ri.x += dx, ri.y += dy;
    for (auto& ti : t) ti.x += dx, ti.y += dy;
  }
};

struct Ctx {
  uint8_t st;
  bool cr;  // cramped
  uint8_t col;
  float sz;
};

// spacing between atoms (TeXbook ch. 18): 1 thin, 2 medium, 3 thick; negative: not in script styles
const int8_t kSpacing[8][8] = {
    //  Ord Op Bin Rel Open Close Punct Inner
    {0, 1, -2, -3, 0, 0, 0, -1},     // Ord
    {1, 1, 0, -3, 0, 0, 0, -1},      // Op
    {-2, -2, 0, 0, -2, 0, 0, -2},    // Bin
    {-3, -3, 0, 0, -3, 0, 0, -3},    // Rel
    {0, 0, 0, 0, 0, 0, 0, 0},        // Open
    {0, 1, -2, -3, 0, 0, 0, -1},     // Close
    {-1, -1, 0, -1, -1, -1, -1, -1}, // Punct
    {-1, 1, -2, -3, -1, 0, -1, -1},  // Inner
};

IDWriteTextFormat* TextFormat(uint8_t kind, float size) {
  static std::unordered_map<uint64_t, ComPtr<IDWriteTextFormat>> cache;
  uint64_t key = (uint64_t)kind << 32 | (uint32_t)std::lround(size * 64);
  auto it = cache.find(key);
  if (it != cache.end()) return it->second.Get();
  if (cache.size() > 200) cache.clear();
  wstring fam = kind == TX_TT ? gfx::MonoFont() : kind == TX_SF ? gfx::UiFont() : kind == TX_MATH ? L"Cambria Math" : L"Cambria";
  ComPtr<IDWriteTextFormat> f;
  gfx::DW()->CreateTextFormat(fam.c_str(), nullptr, kind == TX_BF ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                              kind == TX_IT ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                              std::max(1.f, size), L"zh-cn", &f);
  if (f) {
    f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    f->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
    f->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  }
  cache[key] = f;
  return f.Get();
}

class Engine {
 public:
  Engine(MathFont& font, float size, std::vector<D2D1_COLOR_F>& colors) : f(font), colors_(colors) {
    sizes[D] = sizes[T] = size;
    sizes[S] = size * f.c[kScriptPercent] / 100;
    sizes[SS] = size * f.c[kScriptScriptPercent] / 100;
  }
  Ctx Make(uint8_t st, bool cr, uint8_t col) const { return {st, cr, col, sizes[st]}; }
  Box Arg(Node* x, Ctx c) {
    if (!x) return {};
    if (x->k == Node::Group && !x->sup && !x->sub && x->cls == Ord) return List(x->list, c);
    std::vector<Node*> v{x};
    return List(v, c);
  }
  size_t items = 0;
  int errors = 0;
  wstring firstErr;

 private:
  MathFont& f;
  std::vector<D2D1_COLOR_F>& colors_;
  float sizes[4];
  int depth = 0;

  float C(int k, const Ctx& c) const { return f.c[k] * c.sz; }
  float Axis(const Ctx& c) const { return f.c[kAxisHeight] * c.sz; }
  Ctx Sup(Ctx c) const { return Make(c.st <= T ? S : SS, c.cr, c.col); }
  Ctx Sub(Ctx c) const { return Make(c.st <= T ? S : SS, true, c.col); }
  Ctx Num(Ctx c) const { return Make(c.st == D ? T : c.st == T ? S : SS, c.cr, c.col); }
  Ctx Den(Ctx c) const { return Make(c.st == D ? T : c.st == T ? S : SS, true, c.col); }
  Ctx Cramp(Ctx c) const {
    c.cr = true;
    return c;
  }
  bool Budget() {
    if (items < kMaxItems) return true;
    if (!errors++) firstErr = L"公式过大";
    return false;
  }
  void Error(const wstring& m) {
    if (!errors++) firstErr = m;
  }

  Box GlyphBox(uint16_t g, const Ctx& c) {
    const GlyphM& m = f.M(g);
    float k = c.sz;
    Box b;
    b.w = m.adv * k, b.h = std::max(0.f, m.top * k), b.d = std::max(0.f, m.bot * k);
    b.ital = f.Italic(g) * k;
    bool has;
    float ax = f.Accent(g, has);
    b.accX = (has ? ax : (m.l + m.r) / 2) * k;
    b.single = true;
    b.g.push_back({0, 0, k, 1, 1, g, c.col, -1});
    items++;
    return b;
  }
  Box TextBox(const wstring& s, uint8_t kind, const Ctx& c, uint8_t col) {
    Box b;
    if (s.empty() || !Budget()) return b;
    IDWriteTextFormat* fmt = TextFormat(kind, c.sz);
    ComPtr<IDWriteTextLayout> l;
    if (!fmt || FAILED(gfx::DW()->CreateTextLayout(s.c_str(), (UINT32)std::min<size_t>(s.size(), 2000), fmt, 100000.f, 100000.f, &l)))
      return b;
    DWRITE_TEXT_METRICS tm{};
    l->GetMetrics(&tm);
    DWRITE_LINE_METRICS lm{};
    UINT32 cnt = 0;
    l->GetLineMetrics(&lm, 1, &cnt);
    DWRITE_OVERHANG_METRICS ov{};
    l->GetOverhangMetrics(&ov);
    float base = lm.baseline;
    float inkTop = -ov.top, inkBot = 100000.f + ov.bottom;
    b.w = tm.widthIncludingTrailingWhitespace;
    if (inkBot > inkTop) {
      b.h = std::max(0.f, base - inkTop);
      b.d = std::max(0.f, inkBot - base);
    } else b.h = f.xh * c.sz;
    b.t.push_back({0, 0, base, col, l});
    items++;
    return b;
  }
  // a character (in a math alphabet); characters the math font lacks are drawn by DirectWrite (font fallback)
  Box CharBox(uint32_t cp, uint8_t font, const Ctx& c) {
    if (!Budget()) return {};
    uint32_t m = MapFont(cp, font);
    uint16_t g = f.Glyph(m);
    if (!g && m != cp) g = f.Glyph(cp);
    if (g) return GlyphBox(g, c);
    wstring s;
    if (cp > 0xFFFF) {
      s += (wchar_t)(0xD800 + ((cp - 0x10000) >> 10));
      s += (wchar_t)(0xDC00 + ((cp - 0x10000) & 0x3FF));
    } else s += (wchar_t)cp;
    bool cjk = cp >= 0x2E80;
    return TextBox(s, cjk ? TX_RM : TX_MATH, c, c.col);
  }

  // A glyph stretched along y (vert) or x to cover at least len: the smallest variant that does, else an assembly of
  // its parts, else the largest variant scaled. Vertical: the ink spans [-h, d] around the baseline.
  Box Stretch(uint32_t cp, float len, const Ctx& c, bool vert) {
    uint16_t g0 = f.Glyph(cp);
    if (!g0) return CharBox(cp, F_RM, c);
    std::vector<Variant> vars;
    std::vector<PartRec> parts;
    float aital = 0;
    float k = c.sz;
    auto ext = [&](const Box& b) {
      if (vert) return b.h + b.d;
      const GlyphM& m = f.M(b.g.empty() ? g0 : b.g[0].id);
      return (m.r - m.l) * k;
    };
    if (!f.Construction(g0, vert, vars, parts, aital)) {
      Box b = GlyphBox(g0, c);
      float e = ext(b);
      if (e > 0 && e < len * 0.98f) Scale(b, vert, std::min(len / e, 20.f));
      return b;
    }
    for (auto& v : vars)
      if (v.len * k >= len) return GlyphBox(v.g, c);
    if (parts.empty() || !Budget()) {
      Box b = GlyphBox(vars.empty() ? g0 : vars.back().g, c);
      float e = ext(b);
      if (e > 0 && e < len * 0.98f) Scale(b, vert, std::min(len / e, 20.f));
      return b;
    }
    // assembly: every extender repeated r times, the smallest r that reaches len; overlaps spread evenly
    float minOv = f.minOverlap * k;
    std::vector<PartRec> seq;
    for (int r = 0; r <= 200; r++) {
      seq.clear();
      for (auto& p : parts)
        for (int j = 0; j < (p.ext ? r : 1); j++) seq.push_back(p);
      if (seq.size() > 400) break;
      float sum = 0;
      for (auto& p : seq) sum += p.full * k;
      float maxLen = sum - (seq.size() > 1 ? (seq.size() - 1) * minOv : 0);
      if (maxLen >= len || r == 200) break;
    }
    if (seq.empty()) return GlyphBox(g0, c);
    float sum = 0;
    for (auto& p : seq) sum += p.full * k;
    size_t joins = seq.size() - 1;
    float ov = joins ? std::max(minOv, (sum - len) / joins) : 0;
    Box b;
    float pos = 0;
    for (size_t j = 0; j < seq.size(); j++) {
      const PartRec& p = seq[j];
      float o = 0;
      if (j + 1 < seq.size()) o = std::clamp(ov, minOv, std::max(minOv, std::min(p.end, seq[j + 1].start) * k));
      const GlyphM& m = f.M(p.g);
      if (vert) {
        float y = -pos - m.bot * k;  // the part's ink bottom at pos above the baseline
        b.g.push_back({0, y, k, 1, 1, p.g, c.col, -1});
        b.w = std::max(b.w, m.adv * k);
      } else {
        b.g.push_back({pos, 0, k, 1, 1, p.g, c.col, -1});
        b.h = std::max(b.h, m.top * k), b.d = std::max(b.d, m.bot * k);
      }
      items++;
      pos += p.full * k - o;
    }
    if (vert) b.h = pos, b.d = 0;
    else b.w = pos;
    b.ital = aital * k;
    return b;
  }
  void Scale(Box& b, bool vert, float s) {  // a single glyph stretched by a transform (no variants to use)
    if (b.g.size() != 1) return;
    GI& gi = b.g[0];
    if (vert) {  // about the ink's middle (the draw scales about the glyph's origin)
      float h = b.h, d = b.d, mid = (d - h) / 2;
      gi.sy = s;
      gi.y = mid - mid * s;
      b.h = h * s - gi.y;
      b.d = gi.y + d * s;
    } else {
      gi.sx = s;
      b.w *= s;
    }
  }
  // a delimiter covering total (h + d) at least len, centred on the axis
  Box DelimBox(uint32_t cp, float len, const Ctx& c) {
    if (!cp || cp == '.') {
      Box b;
      b.w = 0.12f * c.sz;
      return b;
    }
    Box b = Stretch(cp, len, c, true);
    float shift = (b.h - b.d) / 2 - Axis(c);
    b.Move(0, shift);
    b.h -= shift, b.d += shift;
    b.single = false;
    return b;
  }
  Box Pad(Box b, float l, float r) {
    Box o;
    o.Add(b, l, 0);
    o.w = b.w + l + r, o.h = b.h, o.d = b.d;
    return o;
  }

  uint8_t ClassOf(Node* x) {
    switch (x->k) {
      case Node::Sym:
      case Node::Group:
      case Node::Delim: return x->k == Node::Delim && (x->flags & DELIM_MIDDLE) ? Ord : x->cls;
      case Node::OpName: return Op;
      case Node::LeftRight: return Inner;
      case Node::Array: return x->cp || x->cp2 ? Inner : Ord;
      case Node::Frac: return x->cp || x->cp2 ? Inner : Ord;
      case Node::Stack: return x->b ? ClassOf(x->b) : Ord;
      case Node::XArrow: return Rel;
      case Node::Not: return x->a ? ClassOf(x->a) : Rel;
      case Node::Phantom: return x->a && x->style == 0 ? ClassOf(x->a) : Ord;
      default: return Ord;
    }
  }

  void Flatten(const std::vector<Node*>& v, Ctx c, std::vector<std::pair<Node*, Ctx>>& out, int lvl = 0) {
    for (Node* x : v) {
      if (lvl < kMaxDepth + 4 && x->k == Node::Color && !x->sup && !x->sub) {
        Ctx cc = c;
        cc.col = ColorIndex(x->color, c.col);
        Flatten(x->list, cc, out, lvl + 1);
      } else if (lvl < kMaxDepth + 4 && x->k == Node::StyleSw && !x->sup && !x->sub) {
        Flatten(x->list, Make(x->style, c.cr, c.col), out, lvl + 1);
      } else out.push_back({x, c});
    }
  }
  uint8_t ColorIndex(uint32_t rgb, uint8_t cur) {
    if (rgb & 0xFF000000) return cur;
    D2D1_COLOR_F col = Hex(rgb);
    for (size_t k = 0; k < colors_.size(); k++)
      if (colors_[k].r == col.r && colors_[k].g == col.g && colors_[k].b == col.b) return (uint8_t)(k + 2);
    if (colors_.size() >= 250) return cur;
    colors_.push_back(col);
    return (uint8_t)(colors_.size() + 1);
  }

 public:
  Box List(const std::vector<Node*>& v, Ctx c) {
    if (++depth > kMaxDepth * 3) {
      depth--;
      Error(L"嵌套过深");
      return {};
    }
    std::vector<std::pair<Node*, Ctx>> flat;
    Flatten(v, c, flat);
    struct It {
      Box b;
      uint8_t cls, st;
      bool space;
    };
    std::vector<It> items_;
    items_.reserve(flat.size());
    for (auto& [x, cx] : flat) {
      if (!Budget()) break;
      if (x->k == Node::HLine) continue;
      if (x->k == Node::Space) {
        It it;
        it.space = true;
        it.cls = Ord, it.st = cx.st;
        it.b.w = x->v * cx.sz;
        items_.push_back(std::move(it));
        continue;
      }
      It it;
      it.space = false;
      it.cls = ClassOf(x);
      it.st = cx.st;
      it.b = AtomBox(x, cx);
      items_.push_back(std::move(it));
    }
    // binary operators where an operand is missing are ordinary (rules 5, 6)
    int prev = -1;
    for (int k = 0; k < (int)items_.size(); k++) {
      if (items_[k].space) continue;
      uint8_t& cl = items_[k].cls;
      if (cl == Bin && (prev < 0 || items_[prev].cls == Bin || items_[prev].cls == Op || items_[prev].cls == Rel ||
                        items_[prev].cls == Open || items_[prev].cls == Punct))
        cl = Ord;
      if ((cl == Rel || cl == Close || cl == Punct) && prev >= 0 && items_[prev].cls == Bin) items_[prev].cls = Ord;
      prev = k;
    }
    if (prev >= 0 && items_[prev].cls == Bin) items_[prev].cls = Ord;
    Box out;
    float x = 0;
    prev = -1;
    int count = 0, last = -1;
    for (int k = 0; k < (int)items_.size(); k++) {
      It& it = items_[k];
      if (it.space) {
        x += it.b.w;
        count += 2;
        continue;
      }
      if (prev >= 0) {
        int sp = kSpacing[items_[prev].cls][it.cls];
        if (sp < 0) sp = it.st <= T ? -sp : 0;
        float mu = sizes[it.st] / 18;
        x += (sp == 1 ? 3 : sp == 2 ? 4 : sp == 3 ? 5 : 0) * mu;
      }
      out.Add(it.b, x, 0);
      out.h = std::max(out.h, it.b.h), out.d = std::max(out.d, it.b.d);
      x += it.b.w;
      prev = last = k;
      count++;
    }
    out.w = x;
    if (count == 1 && last >= 0) {  // one atom: its character properties carry over ({x}, \mathbf{x})
      out.single = items_[last].b.single;
      out.ital = items_[last].b.ital;
      out.accX = items_[last].b.accX;
    } else if (last >= 0 && last == (int)items_.size() - 1) out.ital = items_[last].b.ital;
    depth--;
    return out;
  }

 private:
  Box AtomBox(Node* x, Ctx c) {
    if (x->k == Node::Brace) return BraceBox(x, c);
    bool op = ClassOf(x) == Op;
    bool limits = op && (x->limits == 1 || (x->limits == -1 && c.st == D));
    Box nuc = Nucleus(x, c);
    if (!x->sup && !x->sub) return nuc;
    if (limits) return Limits(nuc, x, c);
    return Scripts(nuc, x, c);
  }

  Box Scripts(Box nuc, Node* x, Ctx c) {
    bool bigop = x->k == Node::Sym && x->cls == Op && x->flags;
    Ctx sc = Sup(c), bc = Sub(c);
    Box sup, sub;
    bool hs = x->sup != nullptr, hb = x->sub != nullptr;
    if (hs) sup = Arg(x->sup, sc);
    if (hb) sub = Arg(x->sub, bc);
    float u = 0, v = 0;
    if (!nuc.single) {
      u = nuc.h - f.c[kSuperscriptBaselineDropMax] * sc.sz;
      v = nuc.d + f.c[kSubscriptBaselineDropMin] * bc.sz;
    }
    if (hs) u = std::max({u, c.cr ? C(kSuperscriptShiftUpCramped, c) : C(kSuperscriptShiftUp, c), sup.d + C(kSuperscriptBottomMin, c)});
    if (hb && !hs) v = std::max({v, C(kSubscriptShiftDown, c), sub.h - C(kSubscriptTopMax, c)});
    if (hb && hs) {
      v = std::max(v, C(kSubscriptShiftDown, c));
      float gap = (u - sup.d) - (sub.h - v), gmin = C(kSubSuperscriptGapMin, c);
      if (gap < gmin) {
        v += gmin - gap;
        float psi = C(kSuperscriptBottomMaxWithSubscript, c) - (u - sup.d);
        if (psi > 0) u += psi, v -= psi;
      }
    }
    Box out = std::move(nuc);
    float base = out.w;
    float w = base;
    if (hs) {
      float sx = base + (bigop ? 0 : out.ital);  // (a large operator: its italic correction moves the subscript left)
      out.Add(sup, sx, -u);
      out.h = std::max(out.h, u + sup.h);
      out.d = std::max(out.d, sup.d - u);
      w = std::max(w, sx + sup.w);
    }
    if (hb) {
      out.Add(sub, base - (bigop ? out.ital : 0), v);
      out.d = std::max(out.d, v + sub.d);
      out.h = std::max(out.h, sub.h - v);
      w = std::max(w, base + sub.w);
    }
    out.w = w + C(kSpaceAfterScript, c);
    out.single = false;
    out.ital = 0;
    out.accX = -1;
    return out;
  }

  Box Limits(Box nuc, Node* x, Ctx c) {
    Ctx sc = Sup(c), bc = Sub(c);
    Box sup, sub;
    if (x->sup) sup = Arg(x->sup, sc);
    if (x->sub) sub = Arg(x->sub, bc);
    float w = std::max({nuc.w, x->sup ? sup.w : 0.f, x->sub ? sub.w : 0.f});
    float delta = nuc.ital;
    Box out;
    out.Add(nuc, (w - nuc.w) / 2, 0);
    out.h = nuc.h, out.d = nuc.d;
    float extra = 0.1f * c.sz * 0.5f;
    if (x->sup) {
      float gap = std::max(C(kUpperLimitGapMin, c), C(kUpperLimitBaselineRiseMin, c) - sup.d);
      float y = -(nuc.h + gap + sup.d);
      out.Add(sup, (w - sup.w) / 2 + delta / 2, y);
      out.h = nuc.h + gap + sup.d + sup.h + extra;
    }
    if (x->sub) {
      float gap = std::max(C(kLowerLimitGapMin, c), C(kLowerLimitBaselineDropMin, c) - sub.h);
      float y = nuc.d + gap + sub.h;
      out.Add(sub, (w - sub.w) / 2 - delta / 2, y);
      out.d = nuc.d + gap + sub.h + sub.d + extra;
    }
    out.w = w;
    return out;
  }

  Box Nucleus(Node* x, Ctx c) {
    if (++depth > kMaxDepth * 3) {
      depth--;
      Error(L"嵌套过深");
      return {};
    }
    Box b;
    switch (x->k) {
      case Node::Sym: b = x->cls == Op && x->flags ? BigOp(x, c) : CharBox(x->cp, x->font, c); break;
      case Node::Group: b = List(x->list, c); break;
      case Node::OpName:
        b = Arg(x->a, c);
        b.single = false, b.ital = 0;
        break;
      case Node::Frac: b = FracBox(x, c); break;
      case Node::Sqrt: b = SqrtBox(x, c); break;
      case Node::Accent: b = AccentBox(x, c); break;
      case Node::OverLine:
      case Node::UnderLine: b = LineBox(x, c); break;
      case Node::LeftRight: b = LeftRightBox(x, c); break;
      case Node::Delim: {
        static const float sizes_[5] = {1.f, 1.2f, 1.8f, 2.4f, 3.0f};
        b = DelimBox(x->cp, sizes_[std::min<int>(x->style, 4)] * c.sz, c);
        break;
      }
      case Node::Text: b = TextBox(x->s, x->flags, c, c.col); break;
      case Node::Err: b = TextBox(x->s, TX_RM, c, 1); break;
      case Node::Array: b = ArrayBox(x, c); break;
      case Node::Boxed: b = BoxedBox(x, c); break;
      case Node::Phantom: b = PhantomBox(x, c); break;
      case Node::Not: b = NotBox(x, c); break;
      case Node::Stack: b = StackBox(x, c); break;
      case Node::XArrow: b = XArrowBox(x, c); break;
      case Node::Color: {
        Ctx cc = c;
        cc.col = ColorIndex(x->color, c.col);
        b = List(x->list, cc);
        break;
      }
      case Node::StyleSw: b = List(x->list, Make(x->style, c.cr, c.col)); break;
      default: break;
    }
    depth--;
    return b;
  }

  Box BigOp(Node* x, Ctx c) {
    uint16_t g = f.Glyph(x->cp);
    if (!g) return CharBox(x->cp, F_RM, c);
    if (c.st == D) {  // the display size: the first variant at least DisplayOperatorMinHeight tall
      std::vector<Variant> vars;
      std::vector<PartRec> parts;
      float ai;
      if (f.Construction(g, true, vars, parts, ai)) {
        float minH = f.c[kDisplayOperatorMinHeight];
        if (IsIntegral(x->cp)) minH = std::max(minH, 2.f);  // (Cambria's 1.35 em integral looks small next to TeX's)
        uint16_t pick = 0;
        for (auto& v : vars)
          if (v.len >= minH) {
            pick = v.g;
            break;
          }
        if (!pick && !vars.empty()) pick = vars.back().g;
        if (pick) g = pick;
      }
    }
    Box b = GlyphBox(g, c);
    float shift = (b.h - b.d) / 2 - Axis(c);
    b.Move(0, shift);
    b.h -= shift, b.d += shift;
    b.single = false;
    return b;
  }

  Box FracBox(Node* x, Ctx c) {
    if (x->style == 1) c.st = D, c.sz = sizes[D];
    else if (x->style == 2) c.st = T, c.sz = sizes[T];
    Ctx nc = Num(c), dc = Den(c);
    Box num = Arg(x->a, nc), den = Arg(x->b, dc);
    bool disp = c.st == D;
    float axis = Axis(c);
    float t = x->v < 0 ? C(kFractionRuleThickness, c) : 0;
    float u, v;
    if (t > 0) {
      u = disp ? C(kFractionNumeratorDisplayStyleShiftUp, c) : C(kFractionNumeratorShiftUp, c);
      v = disp ? C(kFractionDenominatorDisplayStyleShiftDown, c) : C(kFractionDenominatorShiftDown, c);
      float gn = disp ? C(kFractionNumDisplayStyleGapMin, c) : C(kFractionNumeratorGapMin, c);
      float gd = disp ? C(kFractionDenomDisplayStyleGapMin, c) : C(kFractionDenominatorGapMin, c);
      if ((u - num.d) - (axis + t / 2) < gn) u = gn + axis + t / 2 + num.d;
      if ((axis - t / 2) - (den.h - v) < gd) v = gd + den.h - axis + t / 2;
    } else {
      u = disp ? C(kStackTopDisplayStyleShiftUp, c) : C(kStackTopShiftUp, c);
      v = disp ? C(kStackBottomDisplayStyleShiftDown, c) : C(kStackBottomShiftDown, c);
      float gap = disp ? C(kStackDisplayStyleGapMin, c) : C(kStackGapMin, c);
      float clr = (u - num.d) - (den.h - v);
      if (clr < gap) u += (gap - clr) / 2, v += (gap - clr) / 2;
    }
    float w = std::max(num.w, den.w);
    float pad = 0.12f * c.sz;
    Box out;
    out.Add(num, pad + (w - num.w) / 2, -u);
    out.Add(den, pad + (w - den.w) / 2, v);
    if (t > 0) {
      out.r.push_back({pad, -(axis + t / 2), w, t, c.col});
      items++;
    }
    out.w = w + 2 * pad;
    out.h = u + num.h;
    out.d = v + den.d;
    if (x->cp || x->cp2) {  // \binom: delimiters as \left( \right)
      float axis2 = Axis(c);
      float dist = std::max(out.h - axis2, out.d + axis2);
      float len = std::max(dist * 2 * 0.901f, dist * 2 - 0.5f * c.sz);
      Box l = DelimBox(x->cp, len, c), r = DelimBox(x->cp2, len, c);
      Box o;
      o.Add(l, 0, 0);
      o.Add(out, l.w, 0);
      o.Add(r, l.w + out.w, 0);
      o.w = l.w + out.w + r.w;
      o.h = std::max({l.h, out.h, r.h}), o.d = std::max({l.d, out.d, r.d});
      return o;
    }
    return out;
  }

  Box SqrtBox(Node* x, Ctx c) {
    Box body = Arg(x->a, Cramp(c));
    bool disp = c.st == D;
    float t = C(kRadicalRuleThickness, c);
    float gap = disp ? C(kRadicalDisplayStyleVerticalGap, c) : C(kRadicalVerticalGap, c);
    float need = body.h + body.d + gap + t;
    Box rad = Stretch(0x221A, need, c, true);
    float total = rad.h + rad.d;
    if (total > need) gap += (total - need) / 2;
    float top = -(body.h + gap + t);  // the rule's top = the radical sign's ink top
    float ry = top + rad.h;           // its baseline there
    Box out;
    int16_t rule = 0;
    float kernBefore = 0, idxW = 0;
    Box idx;
    if (x->b) {
      idx = Arg(x->b, Make(SS, false, c.col));
      kernBefore = C(kRadicalKernBeforeDegree, c);
      float kernAfter = C(kRadicalKernAfterDegree, c);
      float raise = f.c[kRadicalDegreeBottomRaisePercent] / 100.f * total;
      float bottom = ry + rad.d;
      float iy = bottom - raise;
      out.Add(idx, kernBefore, iy);
      idxW = std::max(0.f, kernBefore + idx.w + kernAfter);
      out.h = std::max(out.h, idx.h - iy);
    }
    out.r.push_back({idxW + rad.w, top, body.w, t, c.col});
    items++;
    rule = (int16_t)(out.r.size() - 1);
    size_t g0 = out.g.size();
    out.Add(rad, idxW, ry);
    for (size_t k = g0; k < out.g.size(); k++) out.g[k].snap = rule;
    out.Add(body, idxW + rad.w, 0);
    out.w = idxW + rad.w + body.w;
    out.h = std::max(out.h, -top + C(kRadicalExtraAscender, c));
    out.d = std::max({body.d, ry + rad.d, 0.f});
    return out;
  }

  Box AccentBox(Node* x, Ctx c) {
    Box base = Arg(x->a, Cramp(c));
    Box out = base;
    out.single = false, out.ital = base.ital, out.accX = -1;
    if (x->flags == 2) {  // a stretched arrow over the base
      Box arr = Stretch(x->cp, std::max(base.w, 0.5f * c.sz), c, false);
      float gap = 0.08f * c.sz;
      float y = -(base.h + gap + arr.d);
      out.Add(arr, (base.w - arr.w) / 2, y);
      out.h = base.h + gap + arr.d + arr.h;
      out.w = std::max(base.w, arr.w);
      if (arr.w > base.w) {  // (centred: the base moves right)
        Box o;
        o.Add(out, 0, 0);
        o.Move((arr.w - base.w) / 2, 0);
        o.w = out.w, o.h = out.h, o.d = out.d;
        for (auto& gi : o.g) (void)gi;
        return o;
      }
      return out;
    }
    uint16_t ag = f.Glyph(x->cp);
    if (!ag) {
      Box a = CharBox(x->cp, F_RM, c);
      out.Add(a, (base.w - a.w) / 2, -(base.h + 0.1f * c.sz));
      out.h = base.h + 0.1f * c.sz + a.h;
      return out;
    }
    if (x->flags == 1) {  // wide: the smallest horizontal variant as wide as the base
      std::vector<Variant> vars;
      std::vector<PartRec> parts;
      float ai;
      if (f.Construction(ag, false, vars, parts, ai)) {
        for (auto& v : vars) {
          ag = v.g;
          if (v.len * c.sz >= base.w * 0.95f) break;
        }
      }
    }
    Box acc = GlyphBox(ag, c);
    float baseAttach = base.accX >= 0 ? base.accX : base.w / 2;
    float shift = std::max(0.f, base.h - C(kAccentBaseHeight, c));
    out.Add(acc, baseAttach - acc.accX, -shift);
    out.h = std::max(base.h, shift + acc.h);
    return out;
  }

  Box LineBox(Node* x, Ctx c) {
    bool over = x->k == Node::OverLine;
    Box b = Arg(x->a, over ? Cramp(c) : c);
    Box out = b;
    out.single = false, out.ital = 0, out.accX = -1;
    if (over) {
      float gap = C(kOverbarVerticalGap, c), t = C(kOverbarRuleThickness, c), ex = C(kOverbarExtraAscender, c);
      out.r.push_back({0, -(b.h + gap + t), b.w, t, c.col});
      out.h = b.h + gap + t + ex;
    } else {
      float gap = C(kUnderbarVerticalGap, c), t = C(kUnderbarRuleThickness, c), ex = C(kUnderbarExtraDescender, c);
      out.r.push_back({0, b.d + gap, b.w, t, c.col});
      out.d = b.d + gap + t + ex;
    }
    items++;
    return out;
  }

  Box LeftRightBox(Node* x, Ctx c) {
    // segments between \middle delimiters
    std::vector<Box> segs;
    std::vector<uint32_t> mids;
    std::vector<Node*> cur;
    for (Node* k : x->list) {
      if (k->k == Node::Delim && (k->flags & DELIM_MIDDLE)) {
        segs.push_back(List(cur, c));
        mids.push_back(k->cp);
        cur.clear();
      } else cur.push_back(k);
    }
    segs.push_back(List(cur, c));
    float axis = Axis(c);
    float dist = 0;
    for (auto& s : segs) dist = std::max({dist, s.h - axis, s.d + axis});
    float len = std::max(dist * 2 * 0.901f, dist * 2 - 0.5f * c.sz);
    Box out;
    float px = 0;
    auto put = [&](const Box& b) {
      out.Add(b, px, 0);
      px += b.w;
      out.h = std::max(out.h, b.h), out.d = std::max(out.d, b.d);
    };
    put(DelimBox(x->cp, len, c));
    for (size_t k = 0; k < segs.size(); k++) {
      put(segs[k]);
      if (k < mids.size()) {
        float th = 3.f / 18 * c.sz * (c.st <= T ? 1 : 0);
        px += th * 0;
        put(DelimBox(mids[k], len, c));
      }
    }
    put(DelimBox(x->cp2, len, c));
    out.w = px;
    return out;
  }

  Box ArrayBox(Node* x, Ctx c) {
    uint8_t env = x->env;
    Ctx cc = c;
    float stretch = 1, jot = 0, colsep = 1.f, outer = 0;
    switch (env) {
      case E_ALIGNED:
      case E_GATHER:
        cc = Make(D, c.cr, c.col);
        jot = 0.3f;
        break;
      case E_CASES:
      case E_RCASES:
        cc = Make(c.st == D ? T : c.st, c.cr, c.col);
        stretch = 1.2f;
        break;
      case E_DCASES:
        cc = Make(D, c.cr, c.col);
        stretch = 1.2f;
        break;
      case E_SMALL:
        cc = Make(c.st <= T ? S : SS, c.cr, c.col);
        stretch = 0.5f;
        colsep = 0.3f;
        break;
      case E_SUBSTACK:
        cc = c;
        stretch = 0.5f;
        break;
      case E_ARRAY:
        cc = Make(c.st == D ? T : c.st, c.cr, c.col);
        outer = 0.5f;
        break;
      default: cc = Make(c.st == D ? T : c.st, c.cr, c.col); break;  // matrices
    }
    if (c.st > T && (env == E_ALIGNED || env == E_GATHER || env == E_DCASES)) cc = c;
    float em = cc.sz;
    size_t rows = x->rows.size(), cols = 0;
    for (auto& r : x->rows) cols = std::max(cols, r.size());
    if (!rows || !cols) return {};
    std::vector<std::vector<Box>> cell(rows);
    std::vector<float> colW(cols, 0), rowH(rows, 0), rowD(rows, 0);
    float strutH = 0.7f * 1.2f * stretch * em, strutD = 0.3f * 1.2f * stretch * em;
    if (env == E_SUBSTACK || env == E_SMALL) strutH = 0.7f * em * (env == E_SMALL ? 1.2f * 0.6f : 0.7f), strutD = 0.25f * em;
    Node emptyOrd;  // "{}" before the right side of an aligned pair
    for (size_t r = 0; r < rows; r++) {
      cell[r].resize(cols);
      for (size_t k = 0; k < x->rows[r].size(); k++) {
        if (!Budget()) break;
        Node* cn = x->rows[r][k];
        if (env == E_ALIGNED && k % 2 == 1) {  // the right side of a pair: as after "{}" (a relation keeps its space)
          std::vector<Node*> v;
          v.push_back(&emptyOrd);
          v.insert(v.end(), cn->list.begin(), cn->list.end());
          Box b = List(v, cc);
          cell[r][k] = std::move(b);
        } else cell[r][k] = Arg(cn, cc);
        colW[k] = std::max(colW[k], cell[r][k].w);
        rowH[r] = std::max(rowH[r], cell[r][k].h);
        rowD[r] = std::max(rowD[r], cell[r][k].d);
      }
      rowH[r] = std::max(rowH[r], strutH);
      rowD[r] = std::max(rowD[r], strutD);
    }
    // column positions
    std::vector<float> colX(cols, 0);
    std::vector<uint8_t> vl = x->vlines;
    vl.resize(cols + 1, 0);
    float ruleW = 0.04f * em;
    float px = outer * em;
    for (size_t k = 0; k < cols; k++) {
      if (k > 0) {
        float gap = colsep * em;
        if (env == E_ALIGNED) gap = k % 2 == 1 ? 0 : 1.f * em;
        else if (env == E_CASES || env == E_DCASES || env == E_RCASES) gap = 1.f * em;
        else if (env == E_ARRAY) gap = 1.f * em;
        px += gap;
      }
      px += vl[k] * (ruleW + 0.1f * em);
      colX[k] = px;
      px += colW[k];
    }
    px += outer * em + vl[cols] * (ruleW + 0.1f * em);
    float W = px;
    float rowGap = jot * em;
    float H = 0;
    std::vector<float> rowY(rows);
    std::vector<uint8_t> hl = x->hlines;
    hl.resize(rows + 1, 0);
    float hlGap = 0.15f * em;
    for (size_t r = 0; r < rows; r++) {
      if (r > 0) H += rowGap;
      H += hl[r] ? hlGap : 0;
      H += rowH[r];
      rowY[r] = H;
      H += rowD[r];
    }
    H += hl[rows] ? hlGap : 0;
    float top = H / 2 + Axis(c);
    Box out;
    for (size_t r = 0; r < rows; r++) {
      float y = -top + rowY[r];
      for (size_t k = 0; k < cols; k++) {
        Box& b = cell[r][k];
        if (b.Items() == 0) continue;
        uint8_t al = 'c';
        if (env == E_ALIGNED) al = k % 2 == 0 ? 'r' : 'l';
        else if (env == E_CASES || env == E_DCASES || env == E_RCASES) al = 'l';
        else if (k < x->align.size()) al = x->align[k];
        else if (env == E_MATRIX && x->align.size() == 1) al = x->align[0];
        float cx = colX[k] + (al == 'l' ? 0 : al == 'r' ? colW[k] - b.w : (colW[k] - b.w) / 2);
        out.Add(b, cx, y);
      }
    }
    // rules
    float acc = 0;
    for (size_t r = 0; r <= rows; r++) {
      if (r > 0) acc += (r > 1 ? rowGap : 0) + rowH[r - 1] + rowD[r - 1];
      if (hl[r]) {
        float y = -top + acc + (r > 0 && r < rows ? rowGap / 2 : 0) + (r == rows ? hlGap * 0.5f : 0);
        for (int k = 0; k < hl[r]; k++) {
          out.r.push_back({0, y + k * 0.12f * em, W, ruleW, c.col});
          items++;
        }
        acc += hlGap;
      }
    }
    for (size_t k = 0; k <= cols; k++) {
      if (!vl[k]) continue;
      float xx = k == 0 ? outer * em * 0 : k == cols ? W - ruleW : colX[k] - 0.5f * (colsep * em) - ruleW / 2;
      if (k == 0) xx = 0;
      for (int j = 0; j < vl[k] && j < 2; j++) {
        out.r.push_back({xx + (k == cols ? -j : j) * 0.12f * em, -top, ruleW, H, c.col});
        items++;
      }
    }
    out.w = W;
    out.h = top;
    out.d = H - top;
    if (x->cp || x->cp2) {
      float axis = Axis(c);
      float dist = std::max(out.h - axis, out.d + axis);
      float len = std::max(dist * 2 * 0.901f, dist * 2 - 0.5f * c.sz);
      Box l = DelimBox(x->cp, len, c), r = DelimBox(x->cp2, len, c);
      float lpad = env == E_CASES || env == E_DCASES ? 0.17f * c.sz : 0;
      float rpad = env == E_RCASES ? 0.17f * c.sz : 0;
      Box o;
      o.Add(l, 0, 0);
      o.Add(out, l.w + lpad, 0);
      o.Add(r, l.w + lpad + out.w + rpad, 0);
      o.w = l.w + lpad + out.w + rpad + r.w;
      o.h = std::max({l.h, out.h, r.h}), o.d = std::max({l.d, out.d, r.d});
      return o;
    }
    return out;
  }

  Box BoxedBox(Node* x, Ctx c) {
    Box b = Arg(x->a, c);
    float pad = 0.3f * c.sz, t = std::max(0.04f * c.sz, 0.5f);
    Box out;
    out.Add(b, pad + t, 0);
    out.w = b.w + 2 * (pad + t);
    out.h = b.h + pad + t;
    out.d = b.d + pad + t;
    out.r.push_back({0, -out.h, out.w, t, c.col});
    out.r.push_back({0, out.d - t, out.w, t, c.col});
    out.r.push_back({0, -out.h, t, out.h + out.d, c.col});
    out.r.push_back({out.w - t, -out.h, t, out.h + out.d, c.col});
    items += 4;
    return out;
  }

  Box PhantomBox(Node* x, Ctx c) {
    Box b = Arg(x->a, c);
    Box out;
    switch (x->style) {
      case 0: out.w = b.w, out.h = b.h, out.d = b.d; break;
      case 1: out.w = b.w; break;
      case 2: out.h = b.h, out.d = b.d; break;
      case 3: out = b, out.h = out.d = 0; break;
      case 4: out = b, out.w = 0; break;
      case 5: out.Add(b, -b.w, 0), out.h = b.h, out.d = b.d; break;
      default: out.Add(b, -b.w / 2, 0), out.h = b.h, out.d = b.d; break;
    }
    out.single = false;
    return out;
  }

  Box NotBox(Node* x, Ctx c) {
    Box b = Arg(x->a, c);
    uint16_t g = f.Glyph('/');
    Box out = b;
    out.single = false;
    if (!g) return out;
    Box sl = GlyphBox(g, c);
    const GlyphM& m = f.M(g);
    float k = c.sz;
    float cx = std::max(b.w, sl.w) / 2;
    float y = -Axis(c) - (m.bot - m.top) / 2 * k;
    out.Add(sl, cx - (m.l + m.r) / 2 * k, y);
    out.h = std::max(out.h, -y + m.top * k);
    out.d = std::max(out.d, y + m.bot * k);
    out.w = std::max(b.w, sl.w);
    return out;
  }

  Box StackBox(Node* x, Ctx c) {
    Box base = Arg(x->b, c);
    Box top = Arg(x->a, Sup(c));
    Box out;
    float w = std::max(base.w, top.w);
    out.Add(base, (w - base.w) / 2, 0);
    out.h = base.h, out.d = base.d;
    float gap = C(kUpperLimitGapMin, c) * 0.8f;
    if (x->style == 1) {  // under
      float y = base.d + gap + top.h;
      out.Add(top, (w - top.w) / 2, y);
      out.d = y + top.d;
    } else {
      float y = -(base.h + gap + top.d);
      out.Add(top, (w - top.w) / 2, y);
      out.h = -y + top.h;
      if (x->style == 2 && x->sub) {
        Box bot = Arg(x->sub, Sub(c));
        float y2 = base.d + gap + bot.h;
        out.Add(bot, (w - bot.w) / 2, y2);
        out.d = y2 + bot.d;
        w = std::max(w, bot.w);
      }
    }
    out.w = w;
    return out;
  }

  Box XArrowBox(Node* x, Ctx c) {
    Box up, dn;
    if (x->a) up = Arg(x->a, Sup(c));
    if (x->b) dn = Arg(x->b, Sub(c));
    float pad = 0.5f * c.sz;
    float w = std::max({up.w + 2 * pad, dn.w + 2 * pad, 1.5f * c.sz});
    Box arr = Stretch(x->cp, w, c, false);
    float shift = (arr.h - arr.d) / 2 - Axis(c);
    arr.Move(0, shift);
    arr.h -= shift, arr.d += shift;
    float W = std::max(w, arr.w);
    Box out;
    out.Add(arr, (W - arr.w) / 2, 0);
    out.h = arr.h, out.d = arr.d;
    float gap = 0.12f * c.sz;
    if (up.Items()) {
      float y = -(arr.h + gap + up.d);
      out.Add(up, (W - up.w) / 2, y);
      out.h = -y + up.h;
    }
    if (dn.Items()) {
      float y = arr.d + gap + dn.h;
      out.Add(dn, (W - dn.w) / 2, y);
      out.d = y + dn.d;
    }
    out.w = W;
    return out;
  }

  Box BraceBox(Node* x, Ctx c) {
    Box base = Arg(x->a, c);
    bool over = x->style == 0;
    Box br = Stretch(x->cp, std::max(base.w, 0.5f * c.sz), c, false);
    Node* lab = over ? x->sup : x->sub;
    Box label;
    if (lab) label = Arg(lab, over ? Sup(c) : Sub(c));
    float w = std::max({base.w, br.w, lab ? label.w : 0.f});
    Box out;
    out.Add(base, (w - base.w) / 2, 0);
    out.h = base.h, out.d = base.d;
    float gb = C(kStretchStackGapBelowMin, c), ga = C(kStretchStackGapAboveMin, c);
    if (over) {
      float y = -(base.h + gb) - br.d;
      out.Add(br, (w - br.w) / 2, y);
      float topInk = y - br.h;
      out.h = -topInk;
      if (lab) {
        float ly = topInk - ga - label.d;
        out.Add(label, (w - label.w) / 2, ly);
        out.h = -ly + label.h;
      }
    } else {
      float y = base.d + ga + br.h;
      out.Add(br, (w - br.w) / 2, y);
      float bot = y + br.d;
      out.d = bot;
      if (lab) {
        float ly = bot + gb + label.h;
        out.Add(label, (w - label.w) / 2, ly);
        out.d = ly + label.d;
      }
    }
    out.w = w;
    // a script on the other side: an ordinary script
    Node* other = over ? x->sub : x->sup;
    if (other) {
      Node tmp;
      tmp.k = Node::Group;
      (over ? tmp.sub : tmp.sup) = other;
      out.single = false;
      return Scripts(std::move(out), &tmp, c);
    }
    return out;
  }
};

// ---------------------------------------------------------------- formulas
}  // namespace

struct Formula {
  float w = 0, h = 0, d = 0;
  std::vector<GI> g;
  std::vector<RI> r;
  std::vector<TI> t;
  std::vector<D2D1_COLOR_F> colors;
  std::unique_ptr<Formula> tag;
  int errors = 0;
  wstring err;
  float ms = 0;
  size_t nodes = 0;
};

namespace {
bool Finite(float v) { return std::isfinite(v) && std::abs(v) < 1e6f; }

void Sanitize(Formula& f) {
  auto fix = [](float& v) {
    if (!Finite(v)) v = 0;
  };
  fix(f.w), fix(f.h), fix(f.d);
  f.w = std::max(0.f, f.w), f.h = std::max(0.f, f.h), f.d = std::max(0.f, f.d);
  for (auto& x : f.g) fix(x.x), fix(x.y), fix(x.size), fix(x.sx), fix(x.sy);
  for (auto& x : f.r) fix(x.x), fix(x.y), fix(x.w), fix(x.h);
  for (auto& x : f.t) fix(x.x), fix(x.y), fix(x.base);
  for (auto& x : f.r) x.w = std::max(0.f, x.w), x.h = std::max(0.f, x.h);
}

void Take(Formula& f, Box& b) {
  f.w = b.w, f.h = b.h, f.d = b.d;
  f.g = std::move(b.g);
  f.r = std::move(b.r);
  f.t = std::move(b.t);
  for (auto& gi : f.g)
    if (gi.snap >= (int16_t)f.r.size()) gi.snap = -1;
}

std::shared_ptr<Formula> Build(const wstring& tex, float size, bool display) {
  LARGE_INTEGER q0, q1, fq;
  QueryPerformanceCounter(&q0);
  auto f = std::make_shared<Formula>();
  size = std::clamp(Finite(size) ? size : 16.f, 1.f, 400.f);
  Parser p(tex);
  Node* root = p.Parse();
  Engine e(Font(), size, f->colors);
  Box b = e.Arg(root, e.Make(display ? D : T, false, 0));
  Take(*f, b);
  if (p.tag) {
    Engine e2(Font(), size, f->colors);
    Node open, close, grp;
    open.k = close.k = Node::Sym;
    open.cp = '(', open.cls = Open, open.font = F_RM;
    close.cp = ')', close.cls = Close, close.font = F_RM;
    grp.k = Node::Group;
    if (!p.tagStar) grp.list.push_back(&open);
    grp.list.push_back(p.tag);
    if (!p.tagStar) grp.list.push_back(&close);
    Box tb = e2.Arg(&grp, e2.Make(T, false, 0));
    f->tag = std::make_unique<Formula>();
    Take(*f->tag, tb);
    Sanitize(*f->tag);
  }
  f->errors = p.errors + e.errors;
  f->err = !p.firstErr.empty() ? p.firstErr : e.firstErr;
  f->nodes = p.Nodes();
  Sanitize(*f);
  QueryPerformanceCounter(&q1);
  QueryPerformanceFrequency(&fq);
  f->ms = (float)((q1.QuadPart - q0.QuadPart) * 1000.0 / fq.QuadPart);
  return f;
}

// LRU of built formulas (UI thread)
struct Cache {
  std::list<std::pair<wstring, std::shared_ptr<const Formula>>> lru;
  std::unordered_map<wstring, decltype(lru)::iterator> map;
  uint64_t hits = 0, misses = 0;
  static constexpr size_t kMax = 3000;
};
Cache& TheCache() {
  static Cache c;
  return c;
}
}  // namespace

std::shared_ptr<const Formula> Get(const wstring& tex, float fontSize, bool display) {
  Cache& c = TheCache();
  wstring key = tex;
  key += L'\x1';
  key += std::to_wstring(std::lround(fontSize * 64));
  key += display ? L'D' : L'T';
  auto it = c.map.find(key);
  if (it != c.map.end()) {
    c.hits++;
    c.lru.splice(c.lru.begin(), c.lru, it->second);
    return it->second->second;
  }
  c.misses++;
  std::shared_ptr<const Formula> f = Build(tex, fontSize, display);
  c.lru.emplace_front(key, f);
  c.map[key] = c.lru.begin();
  while (c.lru.size() > Cache::kMax) {
    c.map.erase(c.lru.back().first);
    c.lru.pop_back();
  }
  return f;
}

Metrics Measure(const Formula& f) {
  Metrics m;
  m.w = f.w, m.ascent = f.h, m.descent = f.d;
  m.tagW = f.tag ? f.tag->w : 0;
  return m;
}
int Errors(const Formula& f) { return f.errors; }
wstring FirstError(const Formula& f) { return f.err; }

namespace {
void DrawItems(const Formula& f, Canvas& c, float x, float y, float scale, D2D1_COLOR_F fg, D2D1_COLOR_F err) {
  ID2D1RenderTarget* rt = c.rt;
  MathFont& font = Font();
  D2D1_MATRIX_3X2_F old;
  rt->GetTransform(&old);
  float dpiX = 96, dpiY = 96;
  rt->GetDpi(&dpiX, &dpiY);
  float k = dpiY / 96.f;
  float sy = std::abs(old._22) > 0 ? old._22 : 1.f;
  // the baseline on a device pixel boundary (rules are snapped relative to it)
  float yDev = (y * sy + old._32) * k;
  float ySnap = (std::round(yDev) / k - old._32) / sy;
  float px = k * sy * scale;  // device pixels per formula unit
  D2D1::Matrix3x2F base = D2D1::Matrix3x2F::Scale(scale, scale) * D2D1::Matrix3x2F::Translation(x, ySnap) *
                          D2D1::Matrix3x2F(old._11, old._12, old._21, old._22, old._31, old._32);
  rt->SetTransform(base);
  auto color = [&](uint8_t i) { return i == 0 ? fg : i == 1 ? err : (size_t)(i - 2) < f.colors.size() ? f.colors[i - 2] : fg; };
  std::vector<float> dy(f.r.size(), 0);
  for (size_t i = 0; i < f.r.size(); i++) {
    const RI& r = f.r[i];
    D2D1_RECT_F rc;
    if (r.w >= r.h) {
      float top = std::round(r.y * px) / px, hh = std::max(1.f, std::round(r.h * px)) / px;
      dy[i] = top - r.y;
      rc = {r.x, top, r.x + r.w, top + hh};
    } else {
      float left = std::round(r.x * px) / px, ww = std::max(1.f, std::round(r.w * px)) / px;
      rc = {left, r.y, left + ww, r.y + r.h};
    }
    rt->FillRectangle(rc, c.B(color(r.col)));
  }
  if (font.face) {
    std::vector<UINT16> ids;
    std::vector<FLOAT> adv;
    size_t i = 0;
    while (i < f.g.size()) {
      const GI& a = f.g[i];
      float gy = a.y + (a.snap >= 0 && (size_t)a.snap < dy.size() ? dy[a.snap] : 0);
      if (a.sx != 1 || a.sy != 1) {
        UINT16 id = a.id;
        FLOAT ad = 0;
        DWRITE_GLYPH_RUN run{font.face.Get(), a.size, 1, &id, &ad, nullptr, FALSE, 0};
        rt->SetTransform(D2D1::Matrix3x2F::Scale(a.sx, a.sy, D2D1::Point2F(a.x, gy)) * base);
        rt->DrawGlyphRun({a.x, gy}, &run, c.B(color(a.col)), DWRITE_MEASURING_MODE_NATURAL);
        rt->SetTransform(base);
        i++;
        continue;
      }
      size_t e = i + 1;
      while (e < f.g.size() && e - i < 256) {
        const GI& b = f.g[e];
        if (b.size != a.size || b.col != a.col || b.y != a.y || b.snap != a.snap || b.sx != 1 || b.sy != 1 || b.x < f.g[e - 1].x) break;
        e++;
      }
      ids.clear(), adv.clear();
      for (size_t j = i; j < e; j++) {
        ids.push_back(f.g[j].id);
        adv.push_back(j + 1 < e ? f.g[j + 1].x - f.g[j].x : 0);
      }
      DWRITE_GLYPH_RUN run{font.face.Get(), a.size, (UINT32)ids.size(), ids.data(), adv.data(), nullptr, FALSE, 0};
      rt->DrawGlyphRun({a.x, gy}, &run, c.B(color(a.col)), DWRITE_MEASURING_MODE_NATURAL);
      i = e;
    }
  }
  for (auto& t : f.t)
    if (t.l) rt->DrawTextLayout({t.x, t.y - t.base}, t.l.Get(), c.B(color(t.col)), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
  rt->SetTransform(old);
}
}  // namespace

void Draw(const Formula& f, Canvas& c, float x, float y, float scale, D2D1_COLOR_F fg, D2D1_COLOR_F err, float tagRight) {
  if (!Finite(x) || !Finite(y) || !Finite(scale) || scale <= 0) return;
  DrawItems(f, c, x, y, scale, fg, err);
  if (f.tag && tagRight > 0) DrawItems(*f.tag, c, tagRight - f.tag->w * scale, y, scale, fg, err);
}

float MathSize(float textSize, float textXHeight) {
  MathFont& f = Font();
  float r = f.xh > 0.2f ? textXHeight / f.xh : 1.1f;
  return textSize * std::clamp(r, 1.0f, 1.3f);
}

void Estimate(const wstring& tex, bool display, float fs, float& w, float& h) {
  // visible characters (commands count as one), the deepest fraction nesting, rows, large operators with limits
  float units = 0;
  int rows = 1, fracs = 0, bigops = 0, depth = 0, scriptDepth = 0;
  bool matrix = false;
  size_t n = std::min<size_t>(tex.size(), 4000);
  for (size_t i = 0; i < n; i++) {
    wchar_t c = tex[i];
    if (c == '\\') {
      size_t j = i + 1;
      while (j < n && IsLetter(tex[j])) j++;
      wstring name = tex.substr(i + 1, j - i - 1);
      if (j == i + 1) {
        if (j < n && tex[j] == '\\') rows++;
        else if (j < n && tex[j] != ',' && tex[j] != ';' && tex[j] != '!' && tex[j] != ':') units += 1;
        i = j;
        continue;
      }
      i = j - 1;
      if (name == L"frac" || name == L"dfrac" || name == L"tfrac" || name == L"binom" || name == L"cfrac") fracs++;
      else if (name == L"sum" || name == L"prod" || name == L"lim" || name == L"int" || name == L"bigcup" ||
               name == L"max" || name == L"min" || name == L"oint" || name == L"iint")
        bigops++, units += 1.5f;
      else if (name == L"begin") {
        auto at = [&](size_t p, const wchar_t* w) { return p <= tex.size() && tex.compare(p, wcslen(w), w) == 0; };  // (no throw)
        if (at(j, L"{matrix}") || at(j + 2, L"matrix") || at(j, L"{cases}") || at(j, L"{array}"))
          matrix = true;
        size_t e = tex.find('}', j);
        if (e != wstring::npos) i = e;
      } else if (name == L"end") {
        size_t e = tex.find('}', j);
        if (e != wstring::npos) i = e;
      } else if (name == L"left" || name == L"right" || name == L"mathrm" || name == L"mathbf" || name == L"text" ||
                 name == L"mathbb" || name == L"mathcal" || name == L"operatorname" || name == L"boldsymbol" ||
                 name == L"displaystyle" || name == L"label" || name == L"quad" || name == L"qquad")
        units += name[0] == 'q' ? 1.5f : 0;
      else units += 1;
      continue;
    }
    if (c == '{') {
      depth++;
      continue;
    }
    if (c == '}') {
      depth = std::max(0, depth - 1);
      continue;
    }
    if (c == '^' || c == '_') {
      scriptDepth = 1;
      continue;
    }
    if (c == ' ' || c == '\n' || c == '\t' || c == '&') continue;
    units += scriptDepth && depth ? 0.7f : 1.f;
  }
  w = std::max(1.f, units) * 0.55f * fs;
  float lineEm = 1.25f;
  if (fracs) lineEm = display ? 2.5f : 1.8f;
  if (bigops && display) lineEm = std::max(lineEm, 2.7f);
  if (rows > 1 || matrix) {
    float per = display ? (fracs ? 2.3f : 1.55f) : 1.3f;
    lineEm = std::max(lineEm, rows * per);
    w = w / std::max(1, rows) * 1.3f;
  }
  h = lineEm * fs;
}

// ---------------------------------------------------------------- tests
namespace {
const wchar_t* kCorpus[] = {
    L"x = \\frac{-b \\pm \\sqrt{b^2-4ac}}{2a}",
    L"e^{i\\pi} + 1 = 0",
    L"\\int_{-\\infty}^{\\infty} e^{-x^2}\\,dx = \\sqrt{\\pi}",
    L"\\mathrm{softmax}(z)_i = \\frac{e^{z_i}}{\\sum_{j=1}^{K} e^{z_j}}",
    L"\\mathrm{Attention}(Q,K,V)=\\mathrm{softmax}\\left(\\frac{QK^T}{\\sqrt{d_k}}\\right)V",
    L"P(A\\mid B) = \\frac{P(B\\mid A)\\,P(A)}{P(B)}",
    L"\\begin{bmatrix} a & b \\\\ c & d \\end{bmatrix}\\begin{bmatrix} x \\\\ y \\end{bmatrix} = \\begin{bmatrix} ax+by \\\\ cx+dy \\end{bmatrix}",
    L"f(x) = \\begin{cases} x^2 & \\text{if } x \\ge 0 \\\\ -x & \\text{otherwise} \\end{cases}",
    L"\\begin{aligned} (a+b)^2 &= a^2 + 2ab + b^2 \\\\ &\\le 2(a^2+b^2) \\end{aligned}",
    L"\\sum_{n=1}^{\\infty} \\frac{1}{n^2} = \\frac{\\pi^2}{6}",
    L"f(x) = \\sum_{n=0}^{\\infty} \\frac{f^{(n)}(a)}{n!}(x-a)^n",
    L"\\nabla \\cdot \\mathbf{E} = \\frac{\\rho}{\\varepsilon_0},\\quad \\nabla \\times \\mathbf{B} = \\mu_0\\mathbf{J} + \\mu_0\\varepsilon_0\\frac{\\partial \\mathbf{E}}{\\partial t}",
    L"\\mathcal{L}(\\theta) = -\\mathbb{E}_{x\\sim p_{\\text{data}}}\\left[\\log p_\\theta(x)\\right]",
    L"\\text{速度 } v = \\frac{\\Delta s}{\\Delta t}",
    L"\\left\\{ x \\in \\mathbb{R} \\middle| x^2 < 2 \\right\\}",
    L"\\sqrt[3]{x^3+y^3} \\overline{AB} \\hat{x} \\vec{v} \\tilde{n} \\dot{x} \\ddot{y} \\widehat{xyz}",
    L"\\lim_{x \\to 0} \\frac{\\sin x}{x} = 1",
    L"\\underbrace{a+b+\\cdots+z}_{26} \\overbrace{1+2}^{3}",
    L"\\begin{pmatrix} 1 & 0 & \\cdots \\\\ 0 & 1 & \\cdots \\\\ \\vdots & \\vdots & \\ddots \\end{pmatrix}",
    L"\\binom{n}{k} = \\frac{n!}{k!(n-k)!}",
    L"\\big( \\Big[ \\bigg\\{ \\Bigg\\langle x \\Bigg\\rangle \\bigg\\} \\Big] \\big)",
    L"\\begin{array}{c|cc} & a & b \\\\ \\hline x & 1 & 2 \\end{array}",
    L"\\color{red}{x} + \\textcolor{blue}{y} = \\boxed{z}",
    L"a \\xrightarrow{f} b \\xleftarrow[g]{h} c",
    L"\\frac{\\partial^2 u}{\\partial t^2} = c^2 \\nabla^2 u \\tag{1}",
    L"\\theta_{t+1} = \\theta_t - \\eta \\nabla_\\theta J(\\theta_t)",
    L"\\|x\\|_2 = \\sqrt{\\sum_i x_i^2}",
    L"\\operatorname*{arg\\,max}_{x} f(x)",
    L"x' + y'' = z^{\\prime}",
    L"\\iint_D \\oint_C \\prod_{i=1}^n a_i",
};

struct Rng {
  uint64_t s;
  uint32_t Next() {
    s ^= s << 13, s ^= s >> 7, s ^= s << 17;
    return (uint32_t)s;
  }
  uint32_t Below(uint32_t n) { return n ? Next() % n : 0; }
};

bool Check(const Formula& f, wstring& why) {
  auto bad = [](float v) { return !std::isfinite(v); };
  if (bad(f.w) || bad(f.h) || bad(f.d) || f.w < 0 || f.h < 0 || f.d < 0) return why = L"bad size", false;
  for (auto& g : f.g)
    if (bad(g.x) || bad(g.y) || bad(g.size) || g.size <= 0) return why = L"bad glyph", false;
  for (auto& r : f.r)
    if (bad(r.x) || bad(r.y) || bad(r.w) || bad(r.h)) return why = L"bad rule", false;
  for (auto& t : f.t)
    if (bad(t.x) || bad(t.y) || !t.l) return why = L"bad text", false;
  if (f.g.size() + f.r.size() + f.t.size() > kMaxItems + 64) return why = L"too many items", false;
  return true;
}
}  // namespace

wstring Remote(const wstring& arg) {
  auto parts = Split(arg, L' ');
  wstring op = parts.empty() ? L"" : parts[0];
  wstring rest = arg.size() > op.size() ? arg.substr(op.size() + 1) : L"";
  MathFont& f = Font();
  if (op == L"font") {
    wstring s = Format(L"family=%s ok=%d math=%d upem=%.0f xh=%.3f script=%.0f%% scriptscript=%.0f%% axis=%.3f rule=%.3f "
                       L"displayOpMin=%.3f radicalGap=%.3f/%.3f minOverlap=%.3f\n",
                       f.family.c_str(), (int)f.ok, (int)f.hasMath, f.upem, f.xh, f.c[kScriptPercent], f.c[kScriptScriptPercent],
                       f.c[kAxisHeight], f.c[kFractionRuleThickness], f.c[kDisplayOperatorMinHeight], f.c[kRadicalVerticalGap],
                       f.c[kRadicalDisplayStyleVerticalGap], f.minOverlap);
    for (uint32_t cp : {0x28u, 0x7Bu, 0x7Cu, 0x221Au, 0x2211u, 0x222Bu, 0x2192u, 0x21D2u, 0x23DEu, 0x302u, 0x303u, 0x2016u, 0x27E8u}) {
      uint16_t g = f.Glyph(cp);
      std::vector<Variant> vv, vh;
      std::vector<PartRec> pv, ph;
      float ai;
      f.Construction(g, true, vv, pv, ai);
      f.Construction(g, false, vh, ph, ai);
      s += Format(L"U+%04X g=%u vert=%d/%d horiz=%d/%d\n", cp, g, (int)vv.size(), (int)pv.size(), (int)vh.size(), (int)ph.size());
      s += L"  vert:";
      for (auto& v : vv) s += Format(L" %.2f(h%.2f+d%.2f)", v.len, f.M(v.g).top, f.M(v.g).bot);
      s += L"\n";
    }
    return s;
  }
  if (op == L"build") {
    wstring s;
    for (bool disp : {true, false}) {
      auto fm = Build(rest, 16, disp);
      s += Format(L"%s w=%.1f h=%.1f d=%.1f glyphs=%d rules=%d texts=%d errors=%d nodes=%d ms=%.3f %s\n", disp ? L"display" : L"inline",
                  fm->w, fm->h, fm->d, (int)fm->g.size(), (int)fm->r.size(), (int)fm->t.size(), fm->errors, (int)fm->nodes, fm->ms,
                  fm->err.c_str());
    }
    return s;
  }
  if (op == L"bench") {
    int iters = parts.size() > 1 ? std::clamp(_wtoi(parts[1].c_str()), 1, 1000) : 20;
    double total = 0, worst = 0;
    int count = 0;
    for (int it = 0; it < iters; it++)
      for (auto* t : kCorpus)
        for (bool disp : {true, false}) {
          auto fm = Build(t, 16 + (it % 3), disp);
          total += fm->ms, worst = std::max(worst, (double)fm->ms), count++;
        }
    return Format(L"builds=%d avg=%.3fms max=%.3fms", count, total / count, worst);
  }
  if (op == L"cache") {
    Cache& c = TheCache();
    return Format(L"entries=%d hits=%llu misses=%llu", (int)c.lru.size(), (unsigned long long)c.hits, (unsigned long long)c.misses);
  }
  if (op == L"fuzz") {
    int iters = parts.size() > 1 ? std::clamp(_wtoi(parts[1].c_str()), 1, 200000) : 2000;
    Rng rng{parts.size() > 2 ? (uint64_t)_wtoi64(parts[2].c_str()) * 2654435761ull + 1 : 0x9E3779B97F4A7C15ull};
    static const wchar_t* toks[] = {L"{", L"}", L"^", L"_", L"\\", L"&", L"\\\\", L"\\frac", L"\\sqrt", L"\\sqrt[",
                                    L"]", L"\\left(", L"\\right)", L"\\middle|", L"\\left.", L"\\right.", L"\\begin{matrix}",
                                    L"\\end{matrix}", L"\\begin{aligned}", L"\\end{aligned}", L"\\begin{cases}",
                                    L"\\end{cases}", L"\\begin{array}{cc}", L"\\end{array}", L"\\text{", L"$", L"\\over",
                                    L"\\hat", L"\\overbrace", L"\\underbrace", L"\\color{red}", L"\\displaystyle", L"'",
                                    L"\\not", L"\\big", L"\\xrightarrow", L"\\operatorname", L"\\mathbb", L"\\hline",
                                    L"\\tag{", L"\\unknown", L"%", L"\\hspace{", L"99999em}", L"\\sum", L"\\int", L"x",
                                    L"\\,", L"\\binom", L"\\boxed", L"\\phantom", L"\\substack{", L"中", L"\xD83D",
                                    L"\\genfrac", L"\\begin{array}{*{30}{c}}", L"\\overset", L"\\char", L"\\kern-9999em"};
    int fails = 0, slow = 0, errs = 0;
    double total = 0, worst = 0;
    wstring firstFail, worstSrc;
    for (int it = 0; it < iters; it++) {
      wstring t = kCorpus[rng.Below(_countof(kCorpus))];
      int muts = 1 + rng.Below(6);
      for (int m = 0; m < muts; m++) {
        uint32_t kind = rng.Below(8);
        size_t pos = t.empty() ? 0 : rng.Below((uint32_t)t.size() + 1);
        if (kind <= 2) t.insert(pos, toks[rng.Below(_countof(toks))]);
        else if (kind == 3 && !t.empty()) t.erase(pos, 1 + rng.Below(8));
        else if (kind == 4) t = t.substr(0, pos);
        else if (kind == 5) {  // deep nesting
          const wchar_t* open[] = {L"{", L"\\sqrt{", L"x^{", L"\\frac{", L"\\left(", L"\\text{", L"\\begin{matrix}"};
          int which = rng.Below(_countof(open)), k = 10 + rng.Below(120);
          wstring o;
          for (int j = 0; j < k && o.size() < 8000; j++) o += open[which];
          t.insert(pos, o);
        } else if (kind == 6) {  // splice another formula
          wstring o = kCorpus[rng.Below(_countof(kCorpus))];
          size_t a = rng.Below((uint32_t)o.size()), b = rng.Below((uint32_t)o.size());
          if (a > b) std::swap(a, b);
          t.insert(pos, o.substr(a, b - a));
        } else if (!t.empty() && pos < t.size()) t[pos] = (wchar_t)(32 + rng.Below(95));
        if (t.size() > 30000) t.resize(30000);
      }
      for (bool disp : {true, false}) {
        auto fm = Build(t, 8 + (float)rng.Below(40), disp);
        wstring why;
        if (!Check(*fm, why) || (fm->tag && !Check(*fm->tag, why))) {
          if (!fails++) firstFail = why + L": " + t.substr(0, 200);
        }
        if (fm->errors) errs++;
        total += fm->ms;
        if (fm->ms > worst) worst = fm->ms, worstSrc = t.substr(0, 120);
        if (fm->ms > 50) slow++;
      }
    }
    wstring s = Format(L"iterations=%d builds=%d fails=%d withErrors=%d slow(>50ms)=%d avg=%.3fms max=%.2fms", iters, iters * 2,
                       fails, errs, slow, total / (iters * 2), worst);
    if (fails) s += L"\nfirst failure: " + firstFail;
    s += L"\nslowest: " + worstSrc;
    return s;
  }
  return L"error: math font|build <tex>|bench [n]|cache|fuzz [iterations] [seed]";
}
}  // namespace texmath
