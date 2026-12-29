// See place.h.
#include "place.h"

namespace lang::service {
namespace {
int Len16(std::string_view s) { return s.empty() ? 0 : MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0); }
bool Wordy(char c) { return isalnum((unsigned char)c) || c == '_' || c == '$' || (unsigned char)c >= 0x80; }
// The byte offset of a UTF-16 column in a line (its end when the line is shorter).
size_t ByteCol(std::string_view s, int col16) {
  size_t i = 0;
  for (int c = 0; i < s.size() && c < col16;) {
    const unsigned char b = (unsigned char)s[i];
    const size_t n = b < 0x80 ? 1 : b < 0xE0 ? 2 : b < 0xF0 ? 3 : 4;
    c += n == 4 ? 2 : 1;
    i = std::min(s.size(), i + n);
  }
  return i;
}
}  // namespace

Lines::Lines(std::shared_ptr<const string> t) : text(std::move(t)) {
  starts.push_back(0);
  if (text)
    for (size_t i = 0; i < text->size(); i++)
      if ((*text)[i] == '\n') starts.push_back((uint32_t)i + 1);
}

std::string_view Lines::LineAt(int line) const {
  if (!text || line < 0 || (size_t)line >= starts.size()) return {};
  size_t a = starts[line], b = (size_t)line + 1 < starts.size() ? starts[line + 1] - 1 : text->size();
  if (b > a && (*text)[b - 1] == '\r') b--;
  return std::string_view(*text).substr(a, b - a);
}

std::string_view Lines::Trimmed(std::string_view s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  while (!s.empty() && (s[0] == ' ' || s[0] == '\t')) s.remove_prefix(1);
  return s;
}

uint32_t Lines::Hash(int line) const {
  if (line < 0 || (size_t)line >= starts.size()) return 2;  // (before the first line, behind the last one)
  uint32_t h = 2166136261u;
  for (char c : Trimmed(LineAt(line))) h = (h ^ (unsigned char)c) * 16777619u;
  return h > 2 ? h : h + 3;
}

void Lines::Fill(Loc& l, Span s) const {
  if (!text) return;
  const uint32_t pos = std::min<uint32_t>(s.pos, (uint32_t)text->size()), len = std::min<uint32_t>(s.len, (uint32_t)text->size() - pos);
  l.line = (int)(std::upper_bound(starts.begin(), starts.end(), pos) - starts.begin()) - 1;
  const std::string_view all = *text, line = LineAt(l.line);
  l.col16 = Len16(all.substr(starts[l.line], pos - starts[l.line]));
  l.len16 = Len16(all.substr(pos, len));
  l.name.assign(all.substr(pos, len));
  Note(l);
}

namespace {
// Where a name is in a line, as a whole word: byte offsets.
void Occurrences(std::string_view s, std::string_view name, std::vector<size_t>& at) {
  if (name.empty()) return;
  const bool first = Wordy(name.front()), last = Wordy(name.back());
  for (size_t p = s.find(name); p != s.npos; p = s.find(name, p + 1)) {
    const size_t e = p + name.size();
    if (!((first && p && Wordy(s[p - 1])) || (last && e < s.size() && Wordy(s[e])))) at.push_back(p);
  }
}
}  // namespace

void Lines::Note(Loc& l) const {
  const std::string_view s = LineAt(l.line);
  const size_t lead = s.find_first_not_of(" \t");
  l.indent = lead == s.npos ? 0 : (int)lead;
  for (int i = 0; i < 3; i++) l.hash[i] = Hash(l.line - 1 + i);
  std::vector<size_t> at;
  Occurrences(s, l.name, at);
  l.times = (int)at.size();
  l.nth = (int)(std::lower_bound(at.begin(), at.end(), ByteCol(s, l.col16)) - at.begin());
}

void Lines::Preview(Loc& l) const {
  const std::string_view line = LineAt(l.line);
  size_t a = line.find_first_not_of(" \t");
  if (a == line.npos) a = 0;
  const size_t at = std::max(a, ByteCol(line, l.col16));
  const bool cut = at - a > 60;
  if (cut) {
    a = at - 34;
    while (a < at && ((unsigned char)line[a] & 0xC0) == 0x80) a++;
  }
  size_t b = std::min(line.size(), a + 240);
  while (b > a && b < line.size() && ((unsigned char)line[b] & 0xC0) == 0x80) b--;
  const string part(Trimmed(line.substr(a, b - a)));
  l.preview = (cut ? "\xE2\x80\xA6" : "") + part;
  std::replace(l.preview.begin(), l.preview.end(), '\t', ' ');
  while (a < at && (line[a] == ' ' || line[a] == '\t')) a++;  // (what Trimmed took off in front)
  l.pvStart = Len16(line.substr(a, at - a)) + (cut ? 1 : 0);
}

bool Lines::NameAt(Loc& l, int line, int col) const {
  const std::string_view s = LineAt(line);
  if (l.name.empty()) {  // (a place without a name: a file's start, an anonymous class)
    l.line = line, l.col16 = std::min(col, Len16(s)), l.len16 = 0;
  } else {
    std::vector<size_t> at;
    Occurrences(s, l.name, at);
    if (at.empty()) {  // (a name that is not a word of its own, "~Dog": only where it was)
      if (l.times || Hash(line) != l.hash[1]) return false;
      l.line = line, l.col16 = col;
      return Note(l), true;
    }
    size_t best = 0;
    if ((int)at.size() == l.times && l.nth < l.times) best = l.nth;
    else
      for (size_t i = 1; i < at.size(); i++)
        if (abs(Len16(s.substr(0, at[i])) - col) < abs(Len16(s.substr(0, at[best])) - col)) best = i;
    l.line = line, l.col16 = Len16(s.substr(0, at[best])), l.len16 = Len16(l.name);
  }
  Note(l);
  return true;
}

bool Lines::Find(Loc& l, int expected) const {
  if (!text) return false;
  if (!l.hash[1]) return (size_t)l.line < starts.size() && NameAt(l, l.line, l.col16);  // (nothing known of it but where it is)
  if (Hash(l.line) == l.hash[1] && Hash(l.line - 1) == l.hash[0] && Hash(l.line + 1) == l.hash[2] && (expected < 0 || expected == l.line))
    return NameAt(l, l.line, l.col16);
  if (byHash_.empty()) {
    byHash_.reserve(starts.size());
    for (size_t i = 0; i < starts.size(); i++) byHash_.push_back({Hash((int)i), (int)i});
    std::sort(byHash_.begin(), byHash_.end());
  }
  const int from = expected < 0 ? l.line : expected;
  auto each = [&](uint32_t hash, auto f) {
    for (auto it = std::lower_bound(byHash_.begin(), byHash_.end(), std::pair<uint32_t, int>{hash, -1}); it != byHash_.end() && it->first == hash; ++it) f(it->second);
  };
  // the same line: the one with the most of its neighbours, then the nearest
  int best = -1, bestAround = -1;
  each(l.hash[1], [&](int i) {
    const int around = (Hash(i - 1) == l.hash[0]) + (Hash(i + 1) == l.hash[2]);
    if (around > bestAround || (around == bestAround && abs(i - from) < abs(best - from))) best = i, bestAround = around;
  });
  if (best >= 0) {
    const std::string_view s = LineAt(best);
    const size_t lead = s.find_first_not_of(" \t");
    return NameAt(l, best, std::max(0, l.col16 - l.indent + (lead == s.npos ? 0 : (int)lead)));
  }
  // the line itself was edited: the one between the same neighbours, when it still has the name
  each(l.hash[0], [&](int i) {
    if (Hash(i + 2) == l.hash[2] && (best < 0 || abs(i + 1 - from) < abs(best - from))) best = i + 1;
  });
  if (best < 0 && l.hash[0] == 2 && Hash(1) == l.hash[2]) best = 0;  // (the first line)
  return best >= 0 && NameAt(l, best, l.col16);
}

uint32_t Lines::PosOf(const Loc& l) const {
  if (!text || l.line < 0) return 0;
  if ((size_t)l.line >= starts.size()) return (uint32_t)text->size();
  return starts[l.line] + (uint32_t)ByteCol(LineAt(l.line), l.col16);
}

}  // namespace lang::service
