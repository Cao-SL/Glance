#include "lexstyle.h"

#include <ILexer.h>
#include <Lexilla.h>

#include "languages.h"

namespace {

// The part of Scintilla's Document a lexer talks to, over a string (UTF-8, Scintilla's line ends: \r\n, \n, \r).
class TextDoc final : public Scintilla::IDocument {
 public:
  TextDoc(const std::string& t, std::vector<uint8_t>& st) : t_(t), st_(st) {
    starts_.push_back(0);
    for (size_t i = 0; i < t.size(); i++) {
      if (t[i] == '\n') starts_.push_back((Sci_Position)i + 1);
      else if (t[i] == '\r') {
        if (i + 1 < t.size() && t[i + 1] == '\n') i++;
        starts_.push_back((Sci_Position)i + 1);
      }
    }
    states_.assign(starts_.size(), 0);
    levels_.assign(starts_.size(), SC_FOLDLEVELBASE);
  }
  Sci_Position Lines() const { return (Sci_Position)starts_.size(); }

  int SCI_METHOD Version() const override { return Scintilla::dvRelease4; }
  void SCI_METHOD SetErrorStatus(int) override {}
  Sci_Position SCI_METHOD Length() const override { return (Sci_Position)t_.size(); }
  void SCI_METHOD GetCharRange(char* buf, Sci_Position pos, Sci_Position len) const override {
    for (Sci_Position i = 0; i < len; i++) {
      Sci_Position p = pos + i;
      buf[i] = p >= 0 && p < Length() ? t_[(size_t)p] : 0;
    }
  }
  char SCI_METHOD StyleAt(Sci_Position p) const override { return p >= 0 && p < Length() ? (char)st_[(size_t)p] : 0; }
  Sci_Position SCI_METHOD LineFromPosition(Sci_Position p) const override {
    if (p <= 0) return 0;
    auto it = std::upper_bound(starts_.begin(), starts_.end(), p);
    return (Sci_Position)(it - starts_.begin()) - 1;
  }
  Sci_Position SCI_METHOD LineStart(Sci_Position line) const override {
    if (line <= 0) return 0;
    return line < Lines() ? starts_[(size_t)line] : Length();
  }
  int SCI_METHOD GetLevel(Sci_Position line) const override {
    return line >= 0 && line < Lines() ? levels_[(size_t)line] : SC_FOLDLEVELBASE;
  }
  int SCI_METHOD SetLevel(Sci_Position line, int level) override {
    if (line < 0 || line >= Lines()) return SC_FOLDLEVELBASE;
    int prev = levels_[(size_t)line];
    levels_[(size_t)line] = level;
    return prev;
  }
  int SCI_METHOD GetLineState(Sci_Position line) const override {
    return line >= 0 && line < Lines() ? states_[(size_t)line] : 0;
  }
  int SCI_METHOD SetLineState(Sci_Position line, int state) override {
    if (line < 0 || line >= Lines()) return 0;
    int prev = states_[(size_t)line];
    states_[(size_t)line] = state;
    return prev;
  }
  void SCI_METHOD StartStyling(Sci_Position p) override { pos_ = p; }
  bool SCI_METHOD SetStyleFor(Sci_Position len, char style) override {
    if (pos_ < 0 || len < 0 || pos_ + len > Length()) return false;
    std::fill(st_.begin() + (size_t)pos_, st_.begin() + (size_t)(pos_ + len), (uint8_t)style);
    pos_ += len;
    return true;
  }
  bool SCI_METHOD SetStyles(Sci_Position len, const char* styles) override {
    if (pos_ < 0 || len < 0 || pos_ + len > Length()) return false;
    memcpy(st_.data() + (size_t)pos_, styles, (size_t)len);
    pos_ += len;
    return true;
  }
  void SCI_METHOD DecorationSetCurrentIndicator(int) override {}
  void SCI_METHOD DecorationFillRange(Sci_Position, int, Sci_Position) override {}
  void SCI_METHOD ChangeLexerState(Sci_Position, Sci_Position) override {}
  int SCI_METHOD CodePage() const override { return SC_CP_UTF8; }
  bool SCI_METHOD IsDBCSLeadByte(char) const override { return false; }
  const char* SCI_METHOD BufferPointer() override { return t_.c_str(); }
  int SCI_METHOD GetLineIndentation(Sci_Position line) override {
    int ind = 0;
    for (Sci_Position p = LineStart(line); p < Length(); p++) {
      char c = t_[(size_t)p];
      if (c == ' ') ind++;
      else if (c == '\t') ind = (ind / 8 + 1) * 8;
      else break;
    }
    return ind;
  }
  Sci_Position SCI_METHOD LineEnd(Sci_Position line) const override {
    if (line < 0) return 0;
    if (line >= Lines() - 1) return Length();
    Sci_Position e = starts_[(size_t)line + 1];
    if (e >= 2 && t_[(size_t)e - 2] == '\r' && t_[(size_t)e - 1] == '\n') return e - 2;
    return e - 1;
  }
  Sci_Position SCI_METHOD GetRelativePosition(Sci_Position start, Sci_Position offset) const override {
    Sci_Position p = start;
    if (p < 0 || p > Length()) return -1;
    while (offset > 0) {
      if (p >= Length()) return -1;
      Sci_Position w = 1;
      GetCharacterAndWidth(p, &w);
      p += w, offset--;
    }
    while (offset < 0) {
      if (p <= 0) return -1;
      p--;
      // back over continuation bytes to the lead byte, if they form one valid character
      Sci_Position q = p;
      while (q > 0 && p - q < 3 && ((unsigned char)t_[(size_t)q] & 0xC0) == 0x80) q--;
      Sci_Position w = 1;
      if (q < p) {
        GetCharacterAndWidth(q, &w);
        if (q + w == p + 1) p = q;
      }
      offset++;
    }
    return p;
  }
  int SCI_METHOD GetCharacterAndWidth(Sci_Position p, Sci_Position* width) const override {
    if (width) *width = 1;
    if (p < 0 || p >= Length()) return 0;
    auto at = [&](Sci_Position i) -> unsigned { return i < Length() ? (unsigned char)t_[(size_t)i] : 0u; };
    unsigned c = at(p);
    if (c < 0x80) return (int)c;
    int n = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
    if (c >= 0xF5) n = 0;
    unsigned cp = n == 2 ? c & 0x1F : n == 3 ? c & 0x0F : c & 0x07;
    for (int k = 1; k < n; k++) {
      unsigned b = at(p + k);
      if ((b & 0xC0) != 0x80) {
        n = 0;
        break;
      }
      if (k == 1 && ((c == 0xE0 && b < 0xA0) || (c == 0xED && b >= 0xA0) || (c == 0xF0 && b < 0x90) || (c == 0xF4 && b >= 0x90))) {
        n = 0;
        break;
      }
      cp = cp << 6 | (b & 0x3F);
    }
    if (!n) return 0xDC80 + (int)c;  // invalid: a lone surrogate, like Scintilla
    if (width) *width = n;
    return (int)cp;
  }

 private:
  const std::string& t_;
  std::vector<uint8_t>& st_;
  std::vector<Sci_Position> starts_;
  std::vector<int> states_, levels_;
  Sci_Position pos_ = 0;
};

}  // namespace

namespace lexstyle {

Scintilla::ILexer5* MakeLexer(const Lang* lang) {
  if (!lang || !lang->lexer) return nullptr;
  Scintilla::ILexer5* lex = CreateLexer(lang->lexer);
  if (!lex) return nullptr;
  // same order as ApplyLang: keywords, then properties
  for (int i = 0; i < 4; i++)
    if (lang->kw[i]) lex->WordListSet(i, lang->kw[i]);
  for (auto& [k, v] : lang->props) lex->PropertySet(k, v);
  return lex;
}

bool Run(Scintilla::ILexer5* lex, const std::string& text, std::vector<uint8_t>& styles, const std::atomic<bool>* cancel) {
  styles.assign(text.size(), 0);
  if (!lex) return false;
  bool ok = true;
  TextDoc doc(text, styles);
  const Sci_Position len = (Sci_Position)text.size(), chunk = 512 * 1024;
  // in chunks that end at line starts, each continuing from the previous one's last style (as Scintilla does
  // when it styles a document piecewise), so a newer request can cancel a long run quickly
  for (Sci_Position pos = 0; pos < len;) {
    if (cancel && cancel->load()) {
      ok = false;
      break;
    }
    Sci_Position end = pos + chunk >= len ? len : doc.LineStart(doc.LineFromPosition(pos + chunk) + 1);
    if (end <= pos) end = len;
    int init = pos > 0 ? styles[(size_t)pos - 1] : 0;
    lex->Lex((Sci_PositionU)pos, end - pos, init, &doc);
    pos = end;
  }
  lex->Release();
  return ok;
}

}  // namespace lexstyle
