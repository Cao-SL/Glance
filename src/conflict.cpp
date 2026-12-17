#include "conflict.h"

namespace conflict {
namespace {
// "<<<<<<<" (exactly seven) followed by the line end or a space / tab.
bool IsMarker(std::string_view line, char c, bool labelAllowed) {
  if (line.size() < 7) return false;
  for (int i = 0; i < 7; i++)
    if (line[i] != c) return false;
  if (line.size() == 7) return true;
  char n = line[7];
  if (labelAllowed) return n == ' ' || n == '\t';
  // "=======": only trailing white space
  for (size_t i = 7; i < line.size(); i++)
    if (line[i] != ' ' && line[i] != '\t') return false;
  return true;
}
}  // namespace

bool MayContain(std::string_view text) {
  size_t p = 0;
  while ((p = text.find("<<<<<<<", p)) != std::string_view::npos) {
    if (p == 0 || text[p - 1] == '\n' || text[p - 1] == '\r') return true;
    p += 7;
  }
  return false;
}

std::vector<Block> Scan(std::string_view text, size_t maxBlocks) {
  std::vector<Block> out;
  if (!MayContain(text)) return out;
  enum { Idle, InOurs, InBase, InTheirs } st = Idle;
  Block cur;
  const char* p = text.data();
  size_t n = text.size(), pos = 0;
  int line = 0;
  while (pos <= n) {
    // [pos, e) is the line, next is the start of the following line
    size_t e = pos;
    while (e < n && p[e] != '\n' && p[e] != '\r') e++;
    size_t next = e;
    if (next < n) next += (p[next] == '\r' && next + 1 < n && p[next + 1] == '\n') ? 2 : 1;
    std::string_view l(p + pos, e - pos);
    char c0 = l.empty() ? 0 : l[0];
    if (c0 == '<' && IsMarker(l, '<', true)) {  // (re)start: an unfinished block before is malformed
      st = InOurs;
      cur = Block{};
      cur.start = line;
      cur.startPos = pos;
      cur.oursPos = next;
    } else if (st != Idle) {
      if (c0 == '|' && IsMarker(l, '|', true)) {
        if (st == InOurs) {
          st = InBase;
          cur.base = line;
          cur.basePos = pos;
        } else if (st == InBase) st = Idle;  // a second base marker: malformed
        // inside the incoming part: ordinary text
      } else if (c0 == '=' && IsMarker(l, '=', false)) {
        if (st == InOurs || st == InBase) {
          if (st == InOurs) cur.basePos = pos;
          st = InTheirs;
          cur.sep = line;
          cur.sepPos = pos;
          cur.theirsPos = next;
        }
        // a second ======= inside the incoming part is ordinary text
      } else if (c0 == '>' && IsMarker(l, '>', true)) {
        if (st == InTheirs) {
          cur.end = line;
          cur.endPos = pos;
          cur.afterPos = next;
          out.push_back(cur);
          if (out.size() >= maxBlocks) return out;
        }
        st = Idle;  // >>>>>>> before ======= : malformed
      }
    }
    if (next == e) break;  // last line (no line break after it)
    pos = next;
    line++;
  }
  return out;
}

std::string_view Ours(std::string_view text, const Block& b) {
  return text.substr(b.oursPos, b.basePos - b.oursPos);
}

std::string_view Theirs(std::string_view text, const Block& b) {
  return text.substr(b.theirsPos, b.endPos - b.theirsPos);
}

string Resolution(std::string_view text, const Block& b, Pick pick) {
  string r;
  if (pick != Incoming) r += Ours(text, b);
  if (pick != Current) r += Theirs(text, b);
  return r;
}
}  // namespace conflict
