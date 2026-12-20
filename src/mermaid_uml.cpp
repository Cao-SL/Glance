// Mermaid class, state and ER diagrams: their parsers, and the boxes they draw on the shared layered layout.
#include <array>

#include "mermaid_impl.h"

namespace mermaid {

std::vector<SrcLine> StripAcc(const std::vector<SrcLine>& lines) {
  std::vector<SrcLine> out;
  bool block = false;
  for (auto& l : lines) {
    wstring t = TrimW(l.text);
    if (block) {
      if (t.find('}') != wstring::npos) block = false;
      continue;
    }
    if (Kw(t, L"accTitle", L":") || (Kw(t, L"accDescr", L":") && t.find('{') == wstring::npos)) continue;
    if (Kw(t, L"accDescr", L"{")) {
      block = t.find('}') == wstring::npos;
      continue;
    }
    out.push_back(l);
  }
  return out;
}

namespace {
constexpr int kMaxMembers = 8000;  // class members / entity attributes, all together

// ---------------------------------------------------------------- shared
// A label laid out left-aligned (for rows of members / attributes).
int MakeLeft(Measurer& M, const wstring& t, float maxW, float scale = 1, bool bold = false) {
  int i = M.Make(t, maxW, scale, bold);
  if (i >= 0) M.d->labels[i].lay->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  return i;
}
float LW(Measurer& M, int i) { return i >= 0 ? M.d->labels[i].w : 0; }
float LH(Measurer& M, int i) { return i >= 0 ? M.d->labels[i].h : 0; }
void TextColor(Diagram& d, uint8_t role, const StyleSpec& st) {
  Item& t = d.items.back();
  t.fillRole = role;
  t.fill = st.color ? st.color : st.fill ? TextOn(st.fill) : 0;
}
// "A text" / 'A text' without the quotes
wstring Unquote(wstring s) {
  s = TrimW(s);
  if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'') && s.back() == s.front()) s = s.substr(1, s.size() - 2);
  return s;
}
bool NameChar(wchar_t c) { return AsciiAlnum(c) || c == '_' || (c >= 0x80 && !Sp(c)); }
// An identifier at s[p]: letters, digits, '_', other scripts, and '-' / '.' between them; or a `quoted name`.
wstring ReadName(const wstring& s, size_t& p, bool dots = false) {
  if (p < s.size() && s[p] == '`') {
    size_t q = s.find('`', p + 1);
    if (q == wstring::npos) return {};
    wstring n = s.substr(p + 1, q - p - 1);
    p = q + 1;
    return n;
  }
  size_t a = p;
  while (p < s.size()) {
    wchar_t c = s[p];
    if (NameChar(c)) p++;
    else if ((c == '-' || (dots && c == '.')) && p > a && p + 1 < s.size() && NameChar(s[p + 1])) p++;
    else break;
  }
  return s.substr(a, p - a);
}
void SkipWs(const wstring& s, size_t& p) {
  while (p < s.size() && Sp(s[p])) p++;
}
int ParseDirection(const wstring& t) {  // "direction LR"
  wstring u = TrimW(t.substr(9));
  for (auto& c : u) c = towupper(c);
  return u == L"BT" ? 1 : u == L"LR" ? 2 : u == L"RL" ? 3 : 0;
}
// Mermaid generics: List~int~ -> List<int>
wstring Generics(const wstring& s) {
  wstring o = s;
  for (size_t i = 0; i < o.size(); i++)
    if (o[i] == '~') {
      bool open = i > 0 && NameChar(o[i - 1]) && i + 1 < o.size() && NameChar(o[i + 1]);
      o[i] = open ? '<' : '>';
    }
  return o;
}
// Clusters reordered so parents come before their children (the layout relies on it); depths recomputed.
void SortClusters(Flow& f) {
  int NC = (int)f.clusters.size();
  std::vector<std::vector<int>> kids(NC + 1);
  for (int c = 0; c < NC; c++) kids[f.clusters[c].parent + 1].push_back(c);
  std::vector<int> order, remap(NC, -1);
  std::vector<int> st(kids[0].rbegin(), kids[0].rend());
  while (!st.empty()) {
    int c = st.back();
    st.pop_back();
    if (remap[c] >= 0) continue;
    remap[c] = (int)order.size();
    order.push_back(c);
    for (size_t i = kids[c + 1].size(); i-- > 0;) st.push_back(kids[c + 1][i]);
  }
  if ((int)order.size() != NC) throw Fail{L"Mermaid: 内部错误（分组）"};
  std::vector<FCluster> cs;
  for (int c : order) cs.push_back(std::move(f.clusters[c]));
  for (auto& c : cs) c.parent = c.parent >= 0 ? remap[c.parent] : -1;
  for (auto& c : cs) c.depth = c.parent >= 0 ? cs[c.parent].depth + 1 : 0;
  f.clusters = std::move(cs);
  for (auto& n : f.nodes)
    if (n.cluster >= 0) n.cluster = remap[n.cluster];
  for (auto& e : f.edges) {
    if (e.ca >= 0) e.ca = remap[e.ca];
    if (e.cb >= 0) e.cb = remap[e.cb];
  }
}
void ApplyClassDefs(Flow& f) {
  for (auto& [id, cls] : f.classAssign)
    if (auto it = f.byId.find(id); it != f.byId.end())
      for (auto& c : cls) f.nodes[it->second].classes.push_back(c);
  for (auto& n : f.nodes) {
    StyleSpec st;
    if (auto it = f.classDefs.find(L"default"); it != f.classDefs.end()) st.Merge(it->second);
    for (auto& c : n.classes)
      if (auto it = f.classDefs.find(c); it != f.classDefs.end()) st.Merge(it->second);
    if (auto it = f.styles.find(n.id); it != f.styles.end()) st.Merge(it->second);
    n.style = st;
  }
}
// classDef a,b fill:... / class a,b name / style id fill:...  (true: handled)
bool StyleStatement(Flow& f, const wstring& t) {
  if (Kw(t, L"classDef")) {
    wstring rest = TrimW(t.substr(8));
    size_t q = 0;
    while (q < rest.size() && !Sp(rest[q])) q++;
    StyleSpec stl = ParseStyle(rest.substr(q));
    for (auto& name : Split(rest.substr(0, q), L',')) f.classDefs[TrimW(name)].Merge(stl);
    return true;
  }
  if (Kw(t, L"style")) {
    wstring rest = TrimW(t.substr(5));
    size_t q = 0;
    while (q < rest.size() && !Sp(rest[q])) q++;
    f.styles[rest.substr(0, q)].Merge(ParseStyle(rest.substr(q)));
    return true;
  }
  return false;
}
// a note box: NoteFill, text centred
void DrawNote(Diagram& d, int label, const D2D1_RECT_F& r, float k) {
  AddShape(d, S_Tab, r, NoteFill, NoteStroke, 1 * k);
  AddText(d, label, (r.left + r.right) / 2, (r.top + r.bottom) / 2);
  d.items.back().fillRole = NoteText;
}

// ================================================================ class diagrams
struct CMember {
  wstring text;
  uint8_t deco = 0;  // 1 static (underlined), 2 abstract (italic)
};
struct CClass {
  wstring id, label, generic;
  std::vector<wstring> annots;
  std::vector<CMember> attrs, methods;
  bool note = false;
  // laid out
  int name = -1;
  std::vector<int> annotL, attrL, methodL;
  float hHead = 0, hAttr = 0, hMeth = 0;
};

struct ClassParser {
  Flow& f;
  std::vector<CClass>& cs;
  std::vector<int> ns;  // open namespaces (clusters)
  int body = -1;        // the class whose { } body is open
  bool nsPending = false;
  int line = 0, members = 0;
  int noteCount = 0;
  ClassParser(Flow& fl, std::vector<CClass>& c) : f(fl), cs(c) {}
  [[noreturn]] void Err(const wstring& m) { Throw(line, m); }

  int Get(const wstring& id) {
    auto it = f.byId.find(id);
    if (it != f.byId.end()) return it->second;
    if ((int)f.nodes.size() >= kMaxNodes) throw Fail{Format(L"图太大: 类超过 %d 个", kMaxNodes)};
    FNode n;
    n.id = id;
    n.cluster = ns.empty() ? -1 : ns.back();
    f.nodes.push_back(std::move(n));
    CClass c;
    c.id = id;
    cs.push_back(std::move(c));
    f.byId[id] = (int)f.nodes.size() - 1;
    return (int)f.nodes.size() - 1;
  }
  // a class reference: Name or Name~T~ (generic only when written without spaces)
  int Ref(const wstring& s, size_t& p, bool decl) {
    wstring id = ReadName(s, p);
    if (id.empty()) return -1;
    wstring gen;
    if (p < s.size() && s[p] == '~') {
      size_t q = p;
      size_t last = wstring::npos;
      while (q < s.size() && (NameChar(s[q]) || s[q] == '~' || s[q] == ',' || (decl && s[q] == ' '))) {
        if (s[q] == '~') last = q;
        q++;
      }
      if (last != wstring::npos && last > p) {
        gen = s.substr(p + 1, last - p - 1);
        p = last + 1;
      }
    }
    int c = Get(id);
    if (!gen.empty() && cs[c].generic.empty()) cs[c].generic = gen;
    return c;
  }
  void CssClass(const wstring& s, size_t& p, int c) {
    if (s.compare(p, 3, L":::") == 0) {
      p += 3;
      wstring cls = ReadName(s, p);
      if (cls.empty()) Err(L"\":::\" 后缺少样式类名");
      f.nodes[c].classes.push_back(cls);
    }
  }
  void Member(int c, wstring m) {
    m = TrimW(m);
    if (m.empty()) return;
    if (m.size() >= 4 && m.compare(0, 2, L"<<") == 0) {
      size_t e = m.find(L">>");
      cs[c].annots.push_back(TrimW(m.substr(2, e == wstring::npos ? wstring::npos : e - 2)));
      return;
    }
    if (++members > kMaxMembers) throw Fail{Format(L"图太大: 成员超过 %d 个", kMaxMembers)};
    CMember mb;
    if (m.back() == '$') mb.deco = 1, m.pop_back();
    else if (m.back() == '*') mb.deco = 2, m.pop_back();
    m = TrimW(m);
    size_t close = m.rfind(')');
    bool method = m.find('(') != wstring::npos && close != wstring::npos;
    if (method && close + 1 < m.size() && (m[close + 1] == '$' || m[close + 1] == '*')) {  // method()$ ReturnType
      mb.deco = m[close + 1] == '$' ? 1 : 2;
      m.erase(close + 1, 1);
    }
    mb.text = Generics(m);
    if (mb.text.size() > kMaxLabel) mb.text = mb.text.substr(0, kMaxLabel) + L"…";
    (method ? cs[c].methods : cs[c].attrs).push_back(std::move(mb));
  }
  void OpenBody(int c, const wstring& s, size_t p) {  // after "{"
    wstring inner = s.substr(p);
    size_t close = inner.rfind('}');
    if (close != wstring::npos) {  // class A { +x } on one line
      Member(c, inner.substr(0, close));
      if (TrimW(inner.substr(close + 1)).size()) Err(L"\"}\" 后有多余内容");
      return;
    }
    Member(c, inner);
    body = c;
  }
  // A "<|--" B ... ; false when the line is not a relation
  bool Relation(const wstring& s) {
    size_t p = 0;
    SkipWs(s, p);
    size_t save = p;
    wstring idA = ReadName(s, p);
    if (idA.empty()) return false;
    if (p < s.size() && s[p] == '~')  // (a generic: skip it for now)
      while (p < s.size() && (NameChar(s[p]) || s[p] == '~' || s[p] == ',')) p++;
    SkipWs(s, p);
    auto quoted = [&](wstring& out) {
      if (p < s.size() && s[p] == '"') {
        size_t q = s.find('"', p + 1);
        if (q == wstring::npos) Err(L"引号未闭合");
        out = s.substr(p + 1, q - p - 1);
        p = q + 1;
        SkipWs(s, p);
      }
    };
    wstring cardA, cardB;
    quoted(cardA);
    auto at = [&](const wchar_t* t) { return s.compare(p, wcslen(t), t) == 0; };
    uint8_t tail = H_None, head = H_None;
    if (at(L"<|")) tail = H_Triangle, p += 2;
    else if (at(L"()")) tail = H_Lollipop, p += 2;
    else if (at(L"*")) tail = H_Diamond, p += 1;
    else if (at(L"o") && (s.compare(p + 1, 2, L"--") == 0 || s.compare(p + 1, 2, L"..") == 0)) tail = H_DiamondO, p += 1;
    else if (at(L"<")) tail = H_Arrow, p += 1;
    uint8_t line;
    if (at(L"--")) line = 0;
    else if (at(L"..")) line = 1;
    else return false;
    p += 2;
    auto endsHere = [&](size_t q) { return q >= s.size() || Sp(s[q]) || s[q] == '"'; };
    if (at(L"|>")) head = H_Triangle, p += 2;
    else if (at(L"()")) head = H_Lollipop, p += 2;
    else if (at(L"*") && endsHere(p + 1)) head = H_Diamond, p += 1;
    else if (at(L"o") && endsHere(p + 1)) head = H_DiamondO, p += 1;
    else if (at(L">")) head = H_Arrow, p += 1;
    SkipWs(s, p);
    quoted(cardB);
    size_t pb = p;
    if (ReadName(s, pb).empty()) Err(L"关系后缺少类名");
    // both ends known: make the classes (the first one again, with its generic)
    size_t pa = save;
    int a = Ref(s, pa, false);
    int b = Ref(s, p, false);
    SkipWs(s, p);
    wstring label;
    if (p < s.size()) {
      if (s[p] != ':') Err(Format(L"无法识别的内容 \"%s\"", s.substr(p, 24).c_str()));
      label = Unquote(s.substr(p + 1));
    }
    if ((int)f.edges.size() >= kMaxEdges) throw Fail{Format(L"图太大: 关系超过 %d 条", kMaxEdges)};
    FEdge e;
    e.a = a;
    e.b = b;
    e.head = head;
    e.tail = tail;
    e.line = line;
    e.text = Generics(label);
    e.startText = cardA;
    e.endText = cardB;
    f.edges.push_back(std::move(e));
    return true;
  }
  wstring NoteText(const wstring& s) {  // "text" (the rest of the line)
    wstring t = TrimW(s);
    if (t.size() >= 2 && t.front() == '"') {
      size_t q = t.rfind('"');
      t = q > 0 ? t.substr(1, q - 1) : t.substr(1);
    }
    return t;
  }
  int Note(const wstring& text, int target) {
    int n = Get(Format(L"note#%d", noteCount++));
    cs[n].note = true;
    cs[n].label = text;
    if (target >= 0) {
      if ((int)f.edges.size() >= kMaxEdges) throw Fail{Format(L"图太大: 关系超过 %d 条", kMaxEdges)};
      FEdge e;
      e.a = target;
      e.b = n;
      e.head = H_None;
      e.line = 1;
      f.edges.push_back(std::move(e));
      f.nodes[n].cluster = f.nodes[target].cluster;
    }
    return n;
  }

  void Line(const wstring& raw) {
    wstring t = TrimW(raw);
    if (t.empty()) return;
    if (body >= 0) {
      if (t == L"}") {
        body = -1;
        return;
      }
      if (t.back() == '}') {
        Member(body, t.substr(0, t.size() - 1));
        body = -1;
        return;
      }
      Member(body, t);
      return;
    }
    if (nsPending) {
      nsPending = false;
      if (t == L"{") return;
      Err(L"namespace 后缺少 \"{\"");
    }
    if (t == L"}") {
      if (ns.empty()) Err(L"多余的 \"}\"");
      ns.pop_back();
      return;
    }
    if (Kw(t, L"direction")) {
      f.dir = ParseDirection(t);
      return;
    }
    if (Kw(t, L"namespace")) {
      if (ns.size() >= (size_t)kMaxDepth) Err(L"namespace 嵌套过深");
      if ((int)f.clusters.size() >= kMaxClusters) throw Fail{L"图太大: namespace 过多"};
      wstring rest = TrimW(t.substr(9));
      bool open = !rest.empty() && rest.back() == '{';
      if (open) rest = TrimW(rest.substr(0, rest.size() - 1));
      if (rest.empty()) Err(L"namespace 缺少名称");
      FCluster c;
      c.id = L"namespace:" + rest;
      c.title = rest;
      c.parent = ns.empty() ? -1 : ns.back();
      c.depth = (int)ns.size();
      f.clusters.push_back(std::move(c));
      ns.push_back((int)f.clusters.size() - 1);
      nsPending = !open;
      return;
    }
    if (Kw(t, L"class")) {
      size_t p = 5;
      SkipWs(t, p);
      int c = Ref(t, p, true);
      if (c < 0) Err(L"class 后缺少类名");
      SkipWs(t, p);
      if (p < t.size() && t[p] == '[') {  // class A["label"]
        size_t q = t.find(']', p);
        if (q == wstring::npos) Err(L"缺少 \"]\"");
        cs[c].label = Unquote(t.substr(p + 1, q - p - 1));
        p = q + 1;
        SkipWs(t, p);
      }
      CssClass(t, p, c);
      SkipWs(t, p);
      if (t.compare(p, 2, L"<<") == 0) {  // class A <<interface>>
        size_t q = t.find(L">>", p);
        if (q == wstring::npos) Err(L"缺少 \">>\"");
        cs[c].annots.push_back(TrimW(t.substr(p + 2, q - p - 2)));
        p = q + 2;
        SkipWs(t, p);
      }
      if (p < t.size() && t[p] == '{') return OpenBody(c, t, p + 1);
      if (p < t.size()) Err(Format(L"无法识别的内容 \"%s\"", t.substr(p, 24).c_str()));
      return;
    }
    if (t.compare(0, 2, L"<<") == 0) {  // <<interface>> Name
      size_t q = t.find(L">>");
      if (q == wstring::npos) Err(L"缺少 \">>\"");
      size_t p = q + 2;
      SkipWs(t, p);
      int c = Ref(t, p, false);
      if (c < 0) Err(L"注解后缺少类名");
      cs[c].annots.push_back(TrimW(t.substr(2, q - 2)));
      return;
    }
    if (Kw(t, L"note")) {
      wstring rest = TrimW(t.substr(4));
      if (Kw(rest, L"for")) {
        size_t p = 3;
        SkipWs(rest, p);
        int c = Ref(rest, p, false);
        if (c < 0) Err(L"note for 后缺少类名");
        Note(NoteText(rest.substr(p)), c);
      } else Note(NoteText(rest), -1);
      return;
    }
    if (StyleStatement(f, t)) return;
    if (Kw(t, L"cssClass")) {  // cssClass "A,B" name
      wstring rest = TrimW(t.substr(8));
      size_t q = rest.find_last_of(L" \t");
      if (q == wstring::npos) Err(L"cssClass 缺少样式类名");
      wstring cls = TrimW(rest.substr(q + 1));
      for (auto& id : Split(Unquote(rest.substr(0, q)), L',')) f.classAssign[TrimW(id)].push_back(cls);
      return;
    }
    if (Kw(t, L"title")) {
      f.title = TrimW(t.substr(5));
      return;
    }
    if (Kw(t, L"click") || Kw(t, L"callback") || Kw(t, L"link")) return;
    if (Relation(t)) return;
    // Name : member / Name / Name:::cls / Name {
    size_t p = 0;
    int c = Ref(t, p, false);
    if (c < 0) Err(Format(L"无法识别的语句 \"%s\"", t.substr(0, 24).c_str()));
    CssClass(t, p, c);
    SkipWs(t, p);
    if (p >= t.size()) return;
    if (t[p] == ':') return Member(c, t.substr(p + 1));
    if (t[p] == '{') return OpenBody(c, t, p + 1);
    Err(Format(L"无法识别的语句 \"%s\"", t.substr(0, 24).c_str()));
  }
};
}  // namespace

void BuildClass(const Source& src, Measurer& M, Diagram& d) {
  Flow f;
  f.type = 2;
  f.title = src.title;
  std::vector<CClass> cs;
  ClassParser P(f, cs);
  {
    wstring h = TrimW(src.header);
    size_t q = 0;
    while (q < h.size() && !Sp(h[q])) q++;
    if (TrimW(h.substr(q)).size()) Throw(src.headerLine, L"classDiagram 后不能有内容");
  }
  for (auto& l : src.lines) {
    P.line = l.no;
    P.Line(l.text);
  }
  if (P.body >= 0) Throw(0, L"Mermaid 语法错误: 类 \"" + cs[P.body].id + L"\" 缺少 \"}\"");
  if (!P.ns.empty()) Throw(0, L"Mermaid 语法错误: namespace 缺少 \"}\"");
  if (f.nodes.empty()) throw Fail{L"Mermaid 语法错误: 图表是空的"};
  ApplyClassDefs(f);
  SortClusters(f);

  const float k = M.fs / 14.f;
  const float padX = 10 * k, maxW = 420 * k;
  bool cards = false;
  for (auto& e : f.edges) cards = cards || !e.startText.empty() || !e.endText.empty();
  f.halfGap = cards ? 30 : 26;
  f.nodeSep = 40;
  f.edgeWidth = 1.2f;
  for (size_t i = 0; i < cs.size(); i++) {
    CClass& c = cs[i];
    FNode& n = f.nodes[i];
    if (c.note) {
      c.name = M.Make(CleanLabel(c.label), 240 * k);
      n.fw = std::max(LW(M, c.name) + 2 * 12 * k, 60 * k);
      n.fh = LH(M, c.name) + 2 * 9 * k;
      continue;
    }
    float w = 0;
    for (auto& a : c.annots) {
      int l = M.Make(L"«" + CleanLabel(a) + L"»", maxW, 0.86f);
      c.annotL.push_back(l);
      w = std::max(w, LW(M, l));
      c.hHead += LH(M, l);
    }
    wstring name = c.label.empty() ? c.id : CleanLabel(c.label);
    if (!c.generic.empty()) name += L"<" + Generics(c.generic) + L">";
    c.name = M.Make(name, maxW, 1, true);
    w = std::max(w, LW(M, c.name));
    c.hHead += LH(M, c.name) + 2 * 7 * k;
    auto rows = [&](std::vector<CMember>& ms, std::vector<int>& out, float& h) {
      for (auto& m : ms) {
        int l = MakeLeft(M, m.text, maxW);
        if (l >= 0) {
          auto* lay = M.d->labels[l].lay.Get();
          DWRITE_TEXT_RANGE all{0, (UINT32)m.text.size()};
          if (m.deco == 1) lay->SetUnderline(TRUE, all);
          if (m.deco == 2) lay->SetFontStyle(DWRITE_FONT_STYLE_ITALIC, all);
        }
        out.push_back(l);
        w = std::max(w, LW(M, l));
        h += std::max(LH(M, l), M.fs * 1.2f) + 1 * k;
      }
      h = out.empty() ? 9 * k : h - 1 * k + 2 * 6 * k;
    };
    rows(c.attrs, c.attrL, c.hAttr);
    rows(c.methods, c.methodL, c.hMeth);
    n.fw = std::max(w + 2 * padX, 90 * k);
    n.fh = c.hHead + c.hAttr + c.hMeth;
  }
  f.drawNode = [&](int i, const D2D1_RECT_F& r) {
    CClass& c = cs[i];
    FNode& n = f.nodes[i];
    if (c.note) return DrawNote(d, c.name, r, k);
    float sw = n.style.strokeW >= 0 ? std::max(0.5f, n.style.strokeW * 0.75f) : 1.2f * k;
    Item& box = AddShape(d, S_Rect, r, NodeFill, NodeStroke, sw);
    box.fill = n.style.fill;
    box.stroke = n.style.stroke;
    box.dash = n.style.dash > 0 ? 1 : 0;
    float cx = (r.left + r.right) / 2, y = r.top + 7 * k;
    for (int l : c.annotL) {
      AddText(d, l, cx, y + LH(M, l) / 2);
      TextColor(d, NodeText, n.style);
      y += LH(M, l);
    }
    AddText(d, c.name, cx, y + LH(M, c.name) / 2);
    TextColor(d, NodeText, n.style);
    float y1 = r.top + c.hHead, y2 = y1 + c.hAttr;
    for (float yy : {y1, y2}) {
      Item& ln = AddLine(d, {{r.left, yy}, {r.right, yy}}, NodeStroke, sw);
      ln.stroke = n.style.stroke;
    }
    auto rows = [&](const std::vector<int>& ls, float top) {
      float yy = top + 6 * k;
      for (int l : ls) {
        float h = std::max(LH(M, l), M.fs * 1.2f);
        AddTextLeft(d, l, r.left + padX, yy + h / 2);
        TextColor(d, NodeText, n.style);
        yy += h + 1 * k;
      }
    };
    rows(c.attrL, y1);
    rows(c.methodL, y2);
  };
  LayoutFlow(f, M, d);
}

// ================================================================ state diagrams
namespace {
enum SKind : uint8_t { K_State, K_Start, K_End, K_Choice, K_Fork, K_Join, K_Note };
struct SState {
  uint8_t kind = K_State;
  wstring label;               // shown name ("state "desc" as X"; empty: the id)
  std::vector<wstring> desc;   // "X : text" lines
  int name = -1;
  std::vector<int> descL;
  float hName = 0;
};

struct StateParser {
  Flow& f;
  std::vector<SState>& ss;
  std::vector<int> scope;  // open composite states / concurrent regions (clusters)
  std::vector<char> region;  // per cluster: a concurrent region
  std::unordered_map<wstring, int> composite;  // id -> cluster
  std::map<int, wstring> compositeLabel;
  int line = 0, autoId = 0;
  // a multi-line note being read
  int noteTarget = -2, noteSide = 0;
  wstring noteText;
  // notes left of / right of a state: drawn beside it (BuildState), not as nodes of their own
  struct SideNote {
    int target;  // (a node index before composite states are dropped)
    wstring text;
    int side;  // -1 left of, +1 right of
  };
  std::vector<SideNote> sideNotes;
  StateParser(Flow& fl, std::vector<SState>& s) : f(fl), ss(s) {}
  [[noreturn]] void Err(const wstring& m) { Throw(line, m); }
  int Scope() const { return scope.empty() ? -1 : scope.back(); }

  int Node(const wstring& id, uint8_t kind = K_State) {
    auto it = f.byId.find(id);
    if (it != f.byId.end()) return it->second;
    if ((int)f.nodes.size() >= kMaxNodes) throw Fail{Format(L"图太大: 状态超过 %d 个", kMaxNodes)};
    FNode n;
    n.id = id;
    n.cluster = Scope();
    f.nodes.push_back(std::move(n));
    SState s;
    s.kind = kind;
    ss.push_back(std::move(s));
    f.byId[id] = (int)f.nodes.size() - 1;
    return (int)f.nodes.size() - 1;
  }
  // an end of a transition: [*] (the scope's start or end), or a state id (with :::class)
  int End(wstring t, bool from) {
    t = TrimW(t);
    if (t == L"[*]") return Node(Format(L"[*]%s%d", from ? L"start" : L"end", Scope()), from ? K_Start : K_End);
    size_t p = 0;
    wstring id = ReadName(t, p, true);
    if (id.empty()) Err(Format(L"无法识别的状态 \"%s\"", t.substr(0, 24).c_str()));
    int n = Node(id);
    if (t.compare(p, 3, L":::") == 0) {
      p += 3;
      wstring cls = ReadName(t, p);
      if (cls.empty()) Err(L"\":::\" 后缺少样式类名");
      f.nodes[n].classes.push_back(cls);
    }
    SkipWs(t, p);
    if (p < t.size()) Err(Format(L"无法识别的内容 \"%s\"", t.substr(p, 24).c_str()));
    return n;
  }
  int NewCluster(const wstring& id, int parent, bool isRegion) {
    if (scope.size() >= (size_t)kMaxDepth) Err(L"复合状态嵌套过深");
    if ((int)f.clusters.size() >= kMaxClusters) throw Fail{L"图太大: 复合状态过多"};
    FCluster c;
    c.id = id;
    c.parent = parent;
    c.dashed = isRegion;
    c.dropEmpty = isRegion;
    c.emptyShape = S_Round;
    f.clusters.push_back(std::move(c));
    region.push_back(isRegion);
    return (int)f.clusters.size() - 1;
  }
  void Open(const wstring& id) {
    int c;
    auto it = composite.find(id);
    if (it != composite.end()) c = it->second;  // (a composite state opened again: more members)
    else {
      c = NewCluster(id, Scope(), false);
      composite[id] = c;
    }
    scope.push_back(c);
  }
  void Concurrency() {
    if (scope.empty()) Err(L"\"--\" 只能用在复合状态里");
    int top = scope.back();
    int comp = region[top] ? f.clusters[top].parent : top;
    if (!region[top]) {  // the first region: what the state has so far
      int r0 = NewCluster(Format(L"region#%d", autoId++), comp, true);
      for (auto& n : f.nodes)
        if (n.cluster == comp) n.cluster = r0;
      for (int c = 0; c < (int)f.clusters.size(); c++)
        if (c != r0 && f.clusters[c].parent == comp) f.clusters[c].parent = r0;
    } else scope.pop_back();
    scope.push_back(NewCluster(Format(L"region#%d", autoId++), comp, true));
  }
  void Close() {
    if (scope.empty()) Err(L"多余的 \"}\"");
    if (region[scope.back()]) scope.pop_back();
    if (scope.empty()) Err(L"多余的 \"}\"");
    scope.pop_back();
  }
  void AddNote(int target, const wstring& text, int side = 0) {
    if (side != 0) {
      if ((int)sideNotes.size() >= kMaxNodes) throw Fail{Format(L"图太大: 注释超过 %d 个", kMaxNodes)};
      sideNotes.push_back({target, text, side});
      return;
    }
    int n = Node(Format(L"note#%d", autoId++), K_Note);
    ss[n].label = text;
    f.nodes[n].cluster = f.nodes[target].cluster;
    if ((int)f.edges.size() >= kMaxEdges) throw Fail{Format(L"图太大: 转换超过 %d 条", kMaxEdges)};
    FEdge e;
    e.a = target;
    e.b = n;
    e.head = H_None;
    e.line = 1;
    f.edges.push_back(std::move(e));
  }

  void Line(const wstring& raw) {
    wstring t = TrimW(raw);
    if (t.empty()) return;
    if (noteTarget != -2) {  // inside "note ... end note"
      if (LowerW(t) == L"end note") {
        AddNote(noteTarget, noteText, noteSide);
        noteTarget = -2;
        noteText.clear();
      } else {
        if (noteText.size() < kMaxLabel) noteText += (noteText.empty() ? L"" : L"\n") + t;
      }
      return;
    }
    if (t == L"}") return Close();
    if (t == L"--") return Concurrency();
    if (Kw(t, L"direction")) {
      if (scope.empty()) f.dir = ParseDirection(t);  // (a composite state's own direction: not supported)
      return;
    }
    if (Kw(t, L"title")) {
      f.title = TrimW(t.substr(5));
      return;
    }
    if (Kw(t, L"hide") || Kw(t, L"scale") || Kw(t, L"click")) return;
    if (StyleStatement(f, t)) return;
    if (Kw(t, L"class")) {
      wstring rest = TrimW(t.substr(5));
      size_t q = rest.find_last_of(L" \t");
      if (q == wstring::npos) Err(L"class 语句缺少类名");
      wstring cls = TrimW(rest.substr(q + 1));
      for (auto& id : Split(rest.substr(0, q), L',')) f.classAssign[TrimW(id)].push_back(cls);
      return;
    }
    if (Kw(t, L"note")) {
      wstring rest = TrimW(t.substr(4));
      wstring lr = LowerW(rest);
      size_t p;
      int side = 0;
      if (lr.rfind(L"right of", 0) == 0) p = 8, side = 1;
      else if (lr.rfind(L"left of", 0) == 0) p = 7, side = -1;
      else if (lr.rfind(L"over", 0) == 0) p = 4;
      else Err(L"note 后应为 left of / right of");
      SkipWs(rest, p);
      size_t a = p;
      wstring id = ReadName(rest, p, true);
      if (id.empty()) Err(L"note 缺少状态名");
      (void)a;
      int target = Node(id);
      SkipWs(rest, p);
      if (p < rest.size() && rest[p] == ':') {
        AddNote(target, TrimW(rest.substr(p + 1)), side);
        return;
      }
      if (p < rest.size()) Err(Format(L"无法识别的内容 \"%s\"", rest.substr(p, 24).c_str()));
      noteTarget = target;
      noteSide = side;
      return;
    }
    if (Kw(t, L"state")) {
      wstring rest = TrimW(t.substr(5));
      wstring label, id;
      bool open = !rest.empty() && rest.back() == '{';
      if (open) rest = TrimW(rest.substr(0, rest.size() - 1));
      size_t p = 0;
      if (!rest.empty() && rest[0] == '"') {  // state "desc" as Id
        size_t q = rest.find('"', 1);
        if (q == wstring::npos) Err(L"引号未闭合");
        label = rest.substr(1, q - 1);
        p = q + 1;
        SkipWs(rest, p);
        if (!Kw(std::wstring_view(rest).substr(p), L"as")) Err(L"应为 state \"描述\" as 名称");
        p += 2;
        SkipWs(rest, p);
        id = ReadName(rest, p, true);
      } else {
        id = ReadName(rest, p, true);
        SkipWs(rest, p);
        if (Kw(std::wstring_view(rest).substr(p), L"as")) {  // state Id as "desc" (rare)
          p += 2;
          SkipWs(rest, p);
          label = Unquote(rest.substr(p));
          p = rest.size();
        }
      }
      if (id.empty()) Err(L"state 缺少名称");
      SkipWs(rest, p);
      uint8_t kind = K_State;
      if (rest.compare(p, 2, L"<<") == 0) {
        size_t q = rest.find(L">>", p);
        if (q == wstring::npos) Err(L"缺少 \">>\"");
        wstring a = LowerW(TrimW(rest.substr(p + 2, q - p - 2)));
        kind = a == L"choice" ? K_Choice : a == L"fork" ? K_Fork : a == L"join" ? K_Join : K_State;
        p = q + 2;
        SkipWs(rest, p);
      }
      if (p < rest.size() && rest[p] == ':') {  // state Id : desc
        int n = Node(id);
        ss[n].desc.push_back(TrimW(rest.substr(p + 1)));
        return;
      }
      if (p < rest.size()) Err(Format(L"无法识别的内容 \"%s\"", rest.substr(p, 24).c_str()));
      if (open) {
        Open(id);
        if (!label.empty()) compositeLabel[composite[id]] = label;
        return;
      }
      int n = Node(id, kind);
      ss[n].kind = kind;
      if (!label.empty()) ss[n].label = label;
      return;
    }
    // transitions: A --> B : text
    size_t arrow = t.find(L"-->");
    if (arrow != wstring::npos) {
      wstring left = t.substr(0, arrow), right = t.substr(arrow + 3), label;
      size_t colon = right.find(':');
      if (colon != wstring::npos) label = TrimW(right.substr(colon + 1)), right = right.substr(0, colon);
      if (TrimW(left).empty() || TrimW(right).empty()) Err(L"转换缺少起点或终点");
      int a = End(left, true), b = End(right, false);
      if ((int)f.edges.size() >= kMaxEdges) throw Fail{Format(L"图太大: 转换超过 %d 条", kMaxEdges)};
      FEdge e;
      e.a = a;
      e.b = b;
      e.text = label;
      f.edges.push_back(std::move(e));
      return;
    }
    // Id : description / Id / Id:::class / Id {
    size_t p = 0;
    wstring id = ReadName(t, p, true);
    if (id.empty()) Err(Format(L"无法识别的语句 \"%s\"", t.substr(0, 24).c_str()));
    SkipWs(t, p);
    if (p < t.size() && t[p] == ':' && t.compare(p, 3, L":::") != 0) {
      int n = Node(id);
      if (ss[n].desc.size() < 200) ss[n].desc.push_back(TrimW(t.substr(p + 1)));
      return;
    }
    End(t, true);
  }
};
}  // namespace

void BuildState(const Source& src, Measurer& M, Diagram& d) {
  Flow f;
  f.type = 3;
  f.title = src.title;
  std::vector<SState> ss;
  StateParser P(f, ss);
  {
    wstring h = TrimW(src.header);
    size_t q = 0;
    while (q < h.size() && !Sp(h[q])) q++;
    if (TrimW(h.substr(q)).size()) Throw(src.headerLine, L"stateDiagram 后不能有内容");
  }
  for (auto& l : src.lines) {
    P.line = l.no;
    P.Line(l.text);
  }
  if (P.noteTarget != -2) Throw(0, L"Mermaid 语法错误: note 缺少 \"end note\"");
  if (!P.scope.empty()) Throw(0, L"Mermaid 语法错误: 复合状态缺少 \"}\"");
  // notes left of / right of a composite state: as a note linked to its box (there is no node to put them beside)
  std::vector<std::pair<wstring, StateParser::SideNote>> sideNotes;  // (the state's id)
  for (auto& sn : P.sideNotes)
    if (P.composite.count(f.nodes[sn.target].id)) P.AddNote(sn.target, sn.text, 0);
    else sideNotes.push_back({f.nodes[sn.target].id, sn});
  if (f.nodes.empty() && f.clusters.empty()) throw Fail{L"Mermaid 语法错误: 图表是空的"};
  // composite states: their titles; nodes of the same name stand for them (edge ends) and are dropped
  for (auto& [id, c] : P.composite) {
    auto it = P.compositeLabel.find(c);
    f.clusters[c].title = it != P.compositeLabel.end() ? it->second : id;
  }
  {
    std::vector<int> drop(f.nodes.size(), -1);
    for (int n = 0; n < (int)f.nodes.size(); n++)
      if (auto it = P.composite.find(f.nodes[n].id); it != P.composite.end()) {
        drop[n] = it->second;
        if (!ss[n].label.empty() && !P.compositeLabel.count(it->second)) f.clusters[it->second].title = ss[n].label;
      }
    for (auto& e : f.edges) {
      if (drop[e.a] >= 0) e.ca = drop[e.a];
      if (drop[e.b] >= 0) e.cb = drop[e.b];
    }
    std::vector<int> remap(f.nodes.size(), -1);
    std::vector<FNode> kept;
    std::vector<SState> keptS;
    for (int n = 0; n < (int)f.nodes.size(); n++)
      if (drop[n] < 0) {
        remap[n] = (int)kept.size();
        kept.push_back(std::move(f.nodes[n]));
        keptS.push_back(std::move(ss[n]));
      }
    f.nodes = std::move(kept);
    ss = std::move(keptS);
    for (auto& e : f.edges) {
      e.a = e.ca >= 0 ? -1 : remap[e.a];
      e.b = e.cb >= 0 ? -1 : remap[e.b];
    }
    f.byId.clear();
    for (int n = 0; n < (int)f.nodes.size(); n++) f.byId[f.nodes[n].id] = n;
    // (a composite that contains itself through a node of its own name: the parent link is enough)
  }
  ApplyClassDefs(f);
  SortClusters(f);

  const float k = M.fs / 14.f;
  const bool lr = f.dir >= 2;
  f.halfGap = 22;
  f.nodeSep = 32;
  f.edgeWidth = 1.2f;
  for (size_t i = 0; i < ss.size(); i++) {
    SState& s = ss[i];
    FNode& n = f.nodes[i];
    switch (s.kind) {
      case K_Start: n.shape = S_Circle, n.fw = n.fh = 16 * k; break;
      case K_End: n.shape = S_Circle, n.fw = n.fh = 20 * k; break;
      case K_Choice: n.shape = S_Diamond, n.fw = n.fh = 28 * k; break;
      case K_Fork:
      case K_Join:
        n.shape = S_Rect;
        n.fw = lr ? 8 * k : 80 * k;
        n.fh = lr ? 80 * k : 8 * k;
        break;
      case K_Note:
        s.name = M.Make(CleanLabel(s.label), 220 * k);
        n.fw = std::max(LW(M, s.name) + 24 * k, 50 * k);
        n.fh = LH(M, s.name) + 18 * k;
        break;
      default: {
        n.shape = S_Round;
        s.name = M.Make(s.label.empty() ? n.id : CleanLabel(s.label), 220 * k);
        float w = LW(M, s.name), h = std::max(LH(M, s.name), M.fs * 1.2f);
        s.hName = h + 2 * 8 * k;
        if (!s.desc.empty()) {
          float dh = 0;
          for (auto& t : s.desc) {
            int l = M.Make(CleanLabel(t), 260 * k);
            s.descL.push_back(l);
            w = std::max(w, LW(M, l));
            dh += LH(M, l);
          }
          h = s.hName + dh + 2 * 6 * k;
        } else h = s.hName;
        n.fw = std::max(w + 2 * 14 * k, 60 * k);
        n.fh = h;
      }
    }
  }
  // notes beside their states: the layout keeps room for them on the cross axis (TB / BT: left / right; LR / RL:
  // above / below), stacked along the rank axis
  struct NoteBox {
    int label, side;
    float w, h;
  };
  const float noteGap = 18 * k, noteSep = 8 * k;
  std::vector<std::vector<NoteBox>> notes(f.nodes.size());
  for (auto& [id, sn] : sideNotes) {
    auto it = f.byId.find(id);
    if (it == f.byId.end()) continue;
    NoteBox nb;
    nb.label = M.Make(CleanLabel(sn.text), 220 * k);
    nb.side = sn.side;
    nb.w = std::max(LW(M, nb.label) + 24 * k, 50 * k);
    nb.h = LH(M, nb.label) + 18 * k;
    notes[it->second].push_back(nb);
  }
  for (size_t i = 0; i < notes.size(); i++) {
    if (notes[i].empty()) continue;
    float cross[2] = {0, 0}, along[2] = {0, 0};
    for (auto& nb : notes[i]) {
      int s = nb.side > 0;
      cross[s] = std::max(cross[s], lr ? nb.h : nb.w);
      along[s] += (along[s] > 0 ? noteSep : 0) + (lr ? nb.w : nb.h);
    }
    FNode& n = f.nodes[i];
    if (cross[0] > 0) n.crossBefore = noteGap + cross[0];
    if (cross[1] > 0) n.crossAfter = noteGap + cross[1];
    n.rankHalf = std::max(along[0], along[1]) / 2;
  }
  std::vector<GNode> noteNodes;
  auto drawSideNotes = [&](int i, const D2D1_RECT_F& r) {
    if (i < 0 || i >= (int)notes.size() || notes[i].empty()) return;
    float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    float loop = i < (int)f.loopExt.size() ? f.loopExt[i] : 0;  // (self loops reach that far on the "after" side)
    for (int s = 0; s < 2; s++) {
      float along = 0;
      for (auto& nb : notes[i])
        if ((nb.side > 0) == (s == 1)) along += (along > 0 ? noteSep : 0) + (lr ? nb.w : nb.h);
      float pos = (lr ? cx : cy) - along / 2;
      for (auto& nb : notes[i]) {
        if ((nb.side > 0) != (s == 1)) continue;
        D2D1_RECT_F q;
        D2D1_POINT_2F a, b;  // the connector: from the state to the note
        if (!lr) {
          float x = s ? r.right + loop + noteGap : r.left - noteGap - nb.w;
          q = {x, pos, x + nb.w, pos + nb.h};
          float y = (q.top + q.bottom) / 2;
          y = std::clamp(y, r.top + 4 * k, std::max(r.top + 4 * k, r.bottom - 4 * k));
          a = {s ? r.right + loop : r.left, y}, b = {s ? q.left : q.right, y};
        } else {
          float y = s ? r.bottom + loop + noteGap : r.top - noteGap - nb.h;
          q = {pos, y, pos + nb.w, y + nb.h};
          float x = (q.left + q.right) / 2;
          x = std::clamp(x, r.left + 4 * k, std::max(r.left + 4 * k, r.right - 4 * k));
          a = {x, s ? r.bottom + loop : r.top}, b = {x, s ? q.top : q.bottom};
        }
        pos += (lr ? nb.w : nb.h) + noteSep;
        AddLine(d, {a, b}, NoteStroke, 1 * k, 1);
        DrawNote(d, nb.label, q, k);
        GNode g;
        g.id = Format(L"note %s of %s", s ? L"right" : L"left", f.nodes[i].id.c_str());
        g.r = q;
        noteNodes.push_back(std::move(g));
      }
    }
  };
  f.drawNode = [&](int i, const D2D1_RECT_F& r) {
    drawSideNotes(i, r);
    SState& s = ss[i];
    FNode& n = f.nodes[i];
    float cx = (r.left + r.right) / 2, cy = (r.top + r.bottom) / 2;
    float sw = n.style.strokeW >= 0 ? std::max(0.5f, n.style.strokeW * 0.75f) : 1.2f * k;
    switch (s.kind) {
      case K_Start: {
        Item& it = AddShape(d, S_Ellipse, r, EdgeLine, EdgeLine, 1 * k);
        it.fill = it.stroke = n.style.fill;
        return;
      }
      case K_End: {
        Item& o = AddShape(d, S_Ellipse, r, Bg, EdgeLine, 1.3f * k);
        o.stroke = n.style.fill;
        float rr = 5.5f * k;
        Item& in = AddShape(d, S_Ellipse, {cx - rr, cy - rr, cx + rr, cy + rr}, EdgeLine, EdgeLine, 0);
        in.noStroke = true;
        in.fill = n.style.fill;
        return;
      }
      case K_Fork:
      case K_Join: {
        Item& it = AddShape(d, S_Round, r, EdgeLine, EdgeLine, 0);
        it.radius = 2 * k;
        it.noStroke = true;
        it.fill = n.style.fill;
        return;
      }
      case K_Note: return DrawNote(d, s.name, r, k);
      case K_Choice: {
        Item& it = AddShape(d, S_Diamond, r, NodeFill, NodeStroke, sw);
        it.fill = n.style.fill;
        it.stroke = n.style.stroke;
        return;
      }
      default: break;
    }
    Item& box = AddShape(d, S_Round, r, NodeFill, NodeStroke, sw);
    box.radius = 8 * k;
    box.fill = n.style.fill;
    box.stroke = n.style.stroke;
    box.dash = n.style.dash > 0 ? 1 : 0;
    if (s.descL.empty()) {
      AddText(d, s.name, cx, cy);
      TextColor(d, NodeText, n.style);
      return;
    }
    AddText(d, s.name, cx, r.top + s.hName / 2);
    TextColor(d, NodeText, n.style);
    Item& ln = AddLine(d, {{r.left, r.top + s.hName}, {r.right, r.top + s.hName}}, NodeStroke, sw);
    ln.stroke = n.style.stroke;
    float y = r.top + s.hName + 6 * k;
    for (int l : s.descL) {
      AddText(d, l, cx, y + LH(M, l) / 2);
      TextColor(d, NodeText, n.style);
      y += LH(M, l);
    }
  };
  LayoutFlow(f, M, d);
  for (auto& g : noteNodes) d.nodes.push_back(std::move(g));
}

// ================================================================ ER diagrams
namespace {
struct EAttr {
  wstring type, name, keys, comment;
};
struct Entity {
  wstring label;
  std::vector<EAttr> attrs;
  int name = -1;
  std::vector<std::array<int, 4>> cells;  // type, name, keys, comment
  float colW[4] = {0, 0, 0, 0};
  float hHead = 0, rowH = 0;
};

// crow's foot ends, as written left of the line ("|o") and right of it ("o|")
uint8_t CardLeft(std::wstring_view t) {
  if (t == L"|o") return H_ZeroOne;
  if (t == L"||") return H_One;
  if (t == L"}o") return H_ZeroMany;
  if (t == L"}|") return H_OneMany;
  return 0;
}
uint8_t CardRight(std::wstring_view t) {
  if (t == L"o|") return H_ZeroOne;
  if (t == L"||") return H_One;
  if (t == L"o{") return H_ZeroMany;
  if (t == L"|{") return H_OneMany;
  return 0;
}
// the word forms: "one or zero", "zero or more", "only one", "1+", ...
uint8_t CardWords(const wstring& w0) {
  wstring w;
  for (wchar_t c : LowerW(TrimW(w0)))
    if (!Sp(c) || (w.size() && w.back() != ' ')) w += Sp(c) ? L' ' : c;
  w = TrimW(w);
  if (w == L"one or zero" || w == L"zero or one") return H_ZeroOne;
  if (w == L"one or more" || w == L"one or many" || w == L"many(1)" || w == L"1+") return H_OneMany;
  if (w == L"zero or more" || w == L"zero or many" || w == L"many(0)" || w == L"0+") return H_ZeroMany;
  if (w == L"only one" || w == L"1") return H_One;
  return 0;
}

struct ErParser {
  Flow& f;
  std::vector<Entity>& es;
  int body = -1, line = 0, attrs = 0;
  ErParser(Flow& fl, std::vector<Entity>& e) : f(fl), es(e) {}
  [[noreturn]] void Err(const wstring& m) { Throw(line, m); }
  int Get(const wstring& id) {
    auto it = f.byId.find(id);
    if (it != f.byId.end()) return it->second;
    if ((int)f.nodes.size() >= kMaxNodes) throw Fail{Format(L"图太大: 实体超过 %d 个", kMaxNodes)};
    FNode n;
    n.id = id;
    f.nodes.push_back(std::move(n));
    es.push_back({});
    f.byId[id] = (int)f.nodes.size() - 1;
    return (int)f.nodes.size() - 1;
  }
  // NAME, "NAME", NAME["label"] / NAME[label]
  int Ent(const wstring& s, size_t& p) {
    SkipWs(s, p);
    wstring id;
    if (p < s.size() && s[p] == '"') {
      size_t q = s.find('"', p + 1);
      if (q == wstring::npos) Err(L"引号未闭合");
      id = s.substr(p + 1, q - p - 1);
      p = q + 1;
    } else id = ReadName(s, p);
    if (id.empty()) return -1;
    int e = Get(id);
    if (p < s.size() && s[p] == '[') {
      size_t q = s.find(']', p);
      if (q == wstring::npos) Err(L"缺少 \"]\"");
      es[e].label = Unquote(s.substr(p + 1, q - p - 1));
      p = q + 1;
    }
    return e;
  }
  void Attr(const wstring& t) {
    if (++attrs > kMaxMembers) throw Fail{Format(L"图太大: 属性超过 %d 个", kMaxMembers)};
    EAttr a;
    wstring s = t;
    size_t q = s.find('"');
    if (q != wstring::npos) {
      size_t q2 = s.rfind('"');
      a.comment = q2 > q ? s.substr(q + 1, q2 - q - 1) : s.substr(q + 1);
      s = s.substr(0, q);
    }
    std::vector<wstring> w;
    size_t p = 0;
    while (p < s.size()) {
      SkipWs(s, p);
      size_t a0 = p;
      while (p < s.size() && !Sp(s[p])) p++;
      if (p > a0) w.push_back(s.substr(a0, p - a0));
    }
    if (w.empty()) return;
    if (w.size() == 1) a.name = w[0];
    else {
      a.type = w[0];
      a.name = w[1];
      for (size_t i = 2; i < w.size(); i++) a.keys += (a.keys.empty() || a.keys.back() == ',' ? L"" : L" ") + w[i];
    }
    // "PK,FK" / "PK, FK" -> "PK, FK"
    wstring k2;
    for (wchar_t c : a.keys) k2 += c == ',' ? L", " : wstring(1, c);
    while (k2.find(L",  ") != wstring::npos) k2.replace(k2.find(L",  "), 3, L", ");
    a.keys = TrimW(k2);
    a.type = Generics(a.type);
    for (auto* x : {&a.type, &a.name, &a.keys, &a.comment})
      if (x->size() > kMaxLabel) *x = x->substr(0, kMaxLabel) + L"…";
    es[body].attrs.push_back(std::move(a));
  }
  bool Relation(const wstring& t) {
    size_t p = 0;
    int a = Ent(t, p);
    if (a < 0) return false;
    SkipWs(t, p);
    uint8_t ca = 0, cb = 0, line = 0;
    if (p + 6 <= t.size() && (ca = CardLeft(std::wstring_view(t).substr(p, 2))) &&
        (t.compare(p + 2, 2, L"--") == 0 || t.compare(p + 2, 2, L"..") == 0) &&
        (cb = CardRight(std::wstring_view(t).substr(p + 4, 2)))) {
      line = t[p + 2] == '.' ? 1 : 0;
      p += 6;
    } else {  // word forms: A one or more to zero or many B : x
      size_t colon = t.find(':', p);
      wstring mid = t.substr(p, colon == wstring::npos ? wstring::npos : colon - p);
      while (!mid.empty() && Sp(mid.back())) mid.pop_back();
      wstring lm = LowerW(mid);
      size_t to = lm.find(L" optionally to ");
      size_t toLen = 15;
      if (to == wstring::npos) to = lm.find(L" to "), toLen = 4;
      else line = 1;
      if (to == wstring::npos) return false;
      size_t lastSp = mid.find_last_of(L" \t");
      if (lastSp == wstring::npos || lastSp < to + toLen - 1) return false;
      ca = CardWords(mid.substr(0, to));
      cb = CardWords(mid.substr(to + toLen, lastSp - (to + toLen)));
      if (!ca || !cb) return false;
      p += lastSp + 1;
    }
    int b = Ent(t, p);
    if (b < 0) Err(L"关系后缺少实体名");
    SkipWs(t, p);
    wstring label;
    if (p < t.size()) {
      if (t[p] != ':') Err(Format(L"无法识别的内容 \"%s\"", t.substr(p, 24).c_str()));
      label = Unquote(t.substr(p + 1));
    }
    if ((int)f.edges.size() >= kMaxEdges) throw Fail{Format(L"图太大: 关系超过 %d 条", kMaxEdges)};
    FEdge e;
    e.a = a;
    e.b = b;
    e.tail = ca;
    e.head = cb;
    e.line = line;
    e.text = label;
    f.edges.push_back(std::move(e));
    return true;
  }
  void Line(const wstring& raw) {
    wstring t = TrimW(raw);
    if (t.empty()) return;
    if (body >= 0) {
      if (t == L"}") {
        body = -1;
        return;
      }
      bool close = t.back() == '}';
      if (close) t = TrimW(t.substr(0, t.size() - 1));
      if (!t.empty()) Attr(t);
      if (close) body = -1;
      return;
    }
    if (Kw(t, L"direction")) {
      f.dir = ParseDirection(t);
      return;
    }
    if (Kw(t, L"title")) {
      f.title = TrimW(t.substr(5));
      return;
    }
    if (Kw(t, L"classDef") || Kw(t, L"class") || Kw(t, L"style")) return;
    if (Relation(t)) return;
    size_t p = 0;
    int e = Ent(t, p);
    if (e < 0) Err(Format(L"无法识别的语句 \"%s\"", t.substr(0, 24).c_str()));
    SkipWs(t, p);
    if (p >= t.size()) return;
    if (t[p] != '{') Err(Format(L"无法识别的语句 \"%s\"", t.substr(0, 24).c_str()));
    wstring inner = TrimW(t.substr(p + 1));
    body = e;
    if (!inner.empty()) Line(inner);
  }
};
}  // namespace

void BuildEr(const Source& src, Measurer& M, Diagram& d) {
  Flow f;
  f.type = 4;
  f.title = src.title;
  std::vector<Entity> es;
  ErParser P(f, es);
  {
    wstring h = TrimW(src.header);
    size_t q = 0;
    while (q < h.size() && !Sp(h[q])) q++;
    if (TrimW(h.substr(q)).size()) Throw(src.headerLine, L"erDiagram 后不能有内容");
  }
  for (auto& l : src.lines) {
    P.line = l.no;
    P.Line(l.text);
  }
  if (P.body >= 0) Throw(0, L"Mermaid 语法错误: 实体 \"" + f.nodes[P.body].id + L"\" 缺少 \"}\"");
  if (f.nodes.empty()) throw Fail{L"Mermaid 语法错误: 图表是空的"};

  const float k = M.fs / 14.f;
  const float cpad = 8 * k, maxW = 260 * k;
  f.halfGap = 30;
  f.nodeSep = 44;
  f.edgeWidth = 1.2f;
  for (size_t i = 0; i < es.size(); i++) {
    Entity& e = es[i];
    FNode& n = f.nodes[i];
    e.name = M.Make(e.label.empty() ? n.id : CleanLabel(e.label), 300 * k, 1, true);
    e.hHead = std::max(LH(M, e.name), M.fs * 1.2f) + 2 * 7 * k;
    float rowText = M.fs * 1.2f;
    for (auto& a : e.attrs) {
      std::array<int, 4> c{};
      const wstring* parts[4] = {&a.type, &a.name, &a.keys, &a.comment};
      for (int j = 0; j < 4; j++) {
        c[j] = MakeLeft(M, *parts[j], maxW, j == 3 ? 0.9f : 1, false);
        e.colW[j] = std::max(e.colW[j], LW(M, c[j]));
        rowText = std::max(rowText, LH(M, c[j]));
      }
      e.cells.push_back(c);
    }
    e.rowH = rowText + 2 * 4.5f * k;
    float w = 0;
    for (float cw : e.colW)
      if (cw > 0) w += cw + 2 * cpad;
    float minW = std::max(LW(M, e.name) + 2 * 16 * k, 100 * k);
    if (w < minW) {  // extra room to the last column
      int last = 3;
      while (last > 0 && e.colW[last] <= 0) last--;
      if (e.colW[last] > 0 || !e.attrs.empty()) e.colW[last] += minW - w;
      w = minW;
    }
    n.fw = w;
    n.fh = e.hHead + e.rowH * e.attrs.size();
  }
  f.drawNode = [&](int i, const D2D1_RECT_F& r) {
    Entity& e = es[i];
    float sw = 1.2f * k;
    AddShape(d, S_Rect, r, Bg, NodeStroke, 0).noStroke = true;
    D2D1_RECT_F head{r.left, r.top, r.right, r.top + e.hHead};
    AddShape(d, S_Rect, head, NodeFill, NodeStroke, 0).noStroke = true;
    AddText(d, e.name, (r.left + r.right) / 2, r.top + e.hHead / 2);
    float y = r.top + e.hHead;
    for (size_t j = 0; j < e.cells.size(); j++, y += e.rowH) {
      if (j % 2) AddShape(d, S_Rect, {r.left, y, r.right, y + e.rowH}, LabelBg, LabelBg, 0).noStroke = true;
      float x = r.left;
      for (int c = 0; c < 4; c++) {
        if (e.colW[c] <= 0) continue;
        AddTextLeft(d, e.cells[j][c], x + cpad, y + e.rowH / 2);
        if (c >= 2 && e.cells[j][c] >= 0) d.items.back().fillRole = c == 2 ? EdgeText : ClusterText;
        x += e.colW[c] + 2 * cpad;
      }
    }
    if (!e.cells.empty()) {  // column rules
      float x = r.left;
      int shown = 0;
      for (int c = 0; c < 4; c++) {
        if (e.colW[c] <= 0) continue;
        if (shown++) AddLine(d, {{x, r.top + e.hHead}, {x, r.bottom}}, Grid, 1 * k);
        x += e.colW[c] + 2 * cpad;
      }
      AddLine(d, {{r.left, r.top + e.hHead}, {r.right, r.top + e.hHead}}, NodeStroke, sw);
    }
    AddShape(d, S_Rect, r, NodeFill, NodeStroke, sw).noFill = true;
  };
  LayoutFlow(f, M, d);
}
}  // namespace mermaid
