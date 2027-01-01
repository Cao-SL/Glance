#include "linediff.h"

#include <bit>
#include <climits>

namespace linediff {

std::vector<std::string_view> SplitLines(std::string_view text) {
  std::vector<std::string_view> out;
  size_t s = 0;
  for (;;) {
    size_t e = text.find('\n', s);
    std::string_view l = text.substr(s, e == std::string_view::npos ? std::string_view::npos : e - s);
    if (!l.empty() && l.back() == '\r') l.remove_suffix(1);
    out.push_back(l);
    if (e == std::string_view::npos) break;
    s = e + 1;
  }
  return out;
}

// ---------------------------------------------------------------- lines as numbers
static uint64_t Hash(std::string_view s) {
  uint64_t h = 0x9E3779B97F4A7C15ull ^ s.size();
  const char* p = s.data();
  size_t n = s.size();
  auto mix = [&](uint64_t v) { h = (h ^ v) * 0xff51afd7ed558ccdull, h ^= h >> 32; };
  for (uint64_t v; n >= 8; p += 8, n -= 8) memcpy(&v, p, 8), mix(v);
  uint64_t v = 0;
  memcpy(&v, p, n);
  mix(v);
  return h;
}

namespace {
// Equal lines get equal numbers 0, 1, 2... (compared as text, not only by hash: a difference is never missed)
class Numbers {
 public:
  explicit Numbers(size_t lines) : mask_(std::bit_ceil(lines * 2 + 2) - 1), slot_(mask_ + 1, -1) {}
  int Of(std::string_view s) {
    const uint64_t h = Hash(s);
    for (size_t i = h & mask_;; i = (i + 1) & mask_) {
      int& id = slot_[i];
      if (id < 0) {
        id = (int)text_.size();
        text_.push_back({s, h});
        return id;
      }
      if (text_[id].second == h && text_[id].first == s) return id;
    }
  }
  int Count() const { return (int)text_.size(); }

 private:
  size_t mask_;
  std::vector<int> slot_;
  std::vector<std::pair<std::string_view, uint64_t>> text_;
};

// ---------------------------------------------------------------- the direct search
constexpr int kDirectEdits = 1000;         // it keeps 4 * edits^2 bytes: 4 MB
constexpr int64_t kDirectSteps = 20000000;  // equal lines walked along (texts of a few lines repeated a lot)

// Myers' O(ND) algorithm; returns false when more than maxD edits (or too many steps) are needed.
bool Myers(const std::vector<int>& A, const std::vector<int>& B, int maxD, std::vector<Hunk>& hunks) {
  int N = (int)A.size(), M = (int)B.size();
  int limit = std::min(maxD, N + M);
  // (more lines one side has than the other are edits already)
  if (std::abs(N - M) > limit) return false;
  int off = limit + 1;
  std::vector<int> V(2 * off + 1, 0);
  std::vector<std::vector<int>> trace;
  int found = -1;
  int64_t steps = 0;
  for (int d = 0; d <= limit; d++) {
    trace.emplace_back(V.begin() + (off - d - 1 < 0 ? 0 : off - d - 1), V.begin() + std::min((int)V.size(), off + d + 2));
    for (int k = -d; k <= d; k += 2) {
      int x;
      if (k == -d || (k != d && V[off + k - 1] < V[off + k + 1])) x = V[off + k + 1];
      else x = V[off + k - 1] + 1;
      int y = x - k;
      const int x0 = x;
      while (x < N && y < M && A[x] == B[y]) x++, y++;
      steps += x - x0;
      V[off + k] = x;
      if (x >= N && y >= M) {
        found = d;
        break;
      }
    }
    if (found >= 0) break;
    if (steps > kDirectSteps) return false;
  }
  if (found < 0) return false;
  // backtrack: snapshot d holds V[-d-1 .. d+1] as it was before step d
  int x = N, y = M;
  struct Edit {
    bool insert;
    int x, y;  // position before the edit
  };
  std::vector<Edit> edits;
  for (int d = found; d > 0; d--) {
    const std::vector<int>& Vd = trace[d];  // V before step d, indexes -d-1..d+1
    auto at = [&](int k) { return Vd[k + d + 1]; };
    int k = x - y;
    int prevK;
    if (k == -d || (k != d && at(k - 1) < at(k + 1))) prevK = k + 1;  // came by insertion (down)
    else prevK = k - 1;                                              // came by deletion (right)
    int prevX = at(prevK);
    int prevY = prevX - prevK;
    // one edit from (prevX, prevY), then a snake of equal lines up to (x, y)
    edits.push_back({prevK == k + 1, prevX, prevY});
    x = prevX, y = prevY;
  }
  std::reverse(edits.begin(), edits.end());
  // merge adjacent edits into hunks
  for (auto& e : edits) {
    int a = e.x, b = e.y;
    if (!hunks.empty() && hunks.back().a1 == a && hunks.back().b1 == b) {
      if (e.insert) hunks.back().b1++;
      else hunks.back().a1++;
    } else {
      hunks.push_back(e.insert ? Hunk{a, a, b, b + 1} : Hunk{a, a + 1, b, b});
    }
  }
  return true;
}

// ---------------------------------------------------------------- texts far apart
// Pairs up equal lines, in order on both sides, by divide and conquer. Lines only one side has are left out first (they
// are changed whatever else is, and in an edited text they are most of the difference). A region is split at the middle
// of its shortest script (Myers' search from both ends at once, in linear memory). When that is too far away, the region
// is split at the lines that occur once on either side of it (patience diff); where those are too few to say how the
// sides correspond, at the furthest point the search got to, which leaves the parts before it exact. So the work is
// about the number of lines times kCost; past kSteps the searches get shorter, and the script a little longer.
class Splitter {
 public:
  // mate[i]: the line of B that line i of A is paired with, -1 none. ids: how many different lines there are.
  Splitter(const std::vector<int>& A, const std::vector<int>& B, int ids, std::vector<int>& mate) : mate_(mate) {
    std::vector<uint8_t> in(ids, 0);
    for (int v : A) in[v] |= 1;
    for (int v : B) in[v] |= 2;
    auto keep = [&](const std::vector<int>& from, std::vector<int>& to, std::vector<int>& at) {
      size_t n = 0;
      for (int v : from) n += in[v] == 3;
      to.reserve(n), at.reserve(n);
      for (int i = 0; i < (int)from.size(); i++)
        if (in[from[i]] == 3) to.push_back(from[i]), at.push_back(i);
    };
    keep(A, a_, atA_), keep(B, b_, atB_);
    seen_.resize(ids);
    const size_t diagonals = a_.size() + b_.size() + 3;
    fwd_.resize(diagonals), bwd_.resize(diagonals);
    budget_ = kSteps;
  }

  void Run() {
    std::vector<Box> todo{{0, (int)a_.size(), 0, (int)b_.size(), INT_MAX}};
    while (!todo.empty()) {
      Box r = todo.back();
      todo.pop_back();
      while (r.a0 < r.a1 && r.b0 < r.b1 && a_[r.a0] == b_[r.b0]) Pair(r.a0++, r.b0++);
      while (r.a0 < r.a1 && r.b0 < r.b1 && a_[r.a1 - 1] == b_[r.b1 - 1]) Pair(--r.a1, --r.b1);
      if (r.a0 == r.a1 || r.b0 == r.b1) continue;
      int x, y;
      if (!Middle(r, x, y)) {
        const int lines = r.a1 - r.a0 + r.b1 - r.b0;
        if (lines <= r.anchors) {
          if (Anchors(r, todo)) continue;
          r.anchors = lines / 2;  // (looking again after every split would take the square of the lines)
        }
      }
      todo.push_back({r.a0, x, r.b0, y, r.anchors});
      todo.push_back({x, r.a1, y, r.b1, r.anchors});
    }
  }

 private:
  struct Box {
    int a0, a1, b0, b1;
    int anchors;  // unique lines are looked for when it has at most this many lines
  };
  // edits looked for from either end before a region counts as hard; the same once kSteps are used up
  static constexpr int kCost = 256, kCostSpent = 24;
  static constexpr int64_t kSteps = 60000000;  // some 50 ms
  std::vector<int> a_, b_, atA_, atB_;           // the lines both sides have, and which they are
  std::vector<int>& mate_;
  std::vector<int> fwd_, bwd_;  // per diagonal: how far the paths from either end got
  struct Seen {
    int stamp = 0, na = 0, nb = 0, a = 0;
  };
  std::vector<Seen> seen_;  // per line number, of the region with that stamp
  int stamp_ = 0;
  int64_t budget_;

  void Pair(int i, int j) { mate_[atA_[i]] = atB_[j]; }

  // Where the shortest script of r crosses its middle; false when that is too far away: then the furthest point reached.
  // (r is not empty on either side and differs at both of its ends: both parts are smaller than r.)
  bool Middle(const Box& r, int& x, int& y) {
    const int* A = a_.data() + r.a0;
    const int* B = b_.data() + r.b0;
    const int N = r.a1 - r.a0, M = r.b1 - r.b0, lo = -M, hi = N, delta = N - M;
    const bool odd = delta & 1;
    int* F = fwd_.data() + M + 1;  // diagonals x - y from -M - 1 to N + 1
    int* R = bwd_.data() + M + 1;
    int f0 = 0, f1 = 0, r0 = delta, r1 = delta;  // the diagonals in use
    F[0] = 0, R[delta] = N;
    const int most = budget_ > 0 ? kCost : kCostSpent;
    int64_t steps = 0;
    bool found = false;
    for (int cost = 1; !found; cost++) {
      if (f0 > lo) F[--f0 - 1] = -1;
      else f0++;
      if (f1 < hi) F[++f1 + 1] = -1;
      else f1--;
      for (int k = f1; k >= f0; k -= 2) {
        int i = F[k - 1] >= F[k + 1] ? F[k - 1] + 1 : F[k + 1], j = i - k;
        const int from = i;
        while (i < N && j < M && A[i] == B[j]) i++, j++;
        steps += i - from;
        F[k] = i;
        if (odd && r0 <= k && k <= r1 && R[k] <= i) {
          x = i, y = j, found = true;
          break;
        }
      }
      if (found) break;
      if (r0 > lo) R[--r0 - 1] = INT_MAX;
      else r0++;
      if (r1 < hi) R[++r1 + 1] = INT_MAX;
      else r1--;
      for (int k = r1; k >= r0; k -= 2) {
        int i = R[k - 1] < R[k + 1] ? R[k - 1] : R[k + 1] - 1, j = i - k;
        const int from = i;
        while (i > 0 && j > 0 && A[i - 1] == B[j - 1]) i--, j--;
        steps += from - i;
        R[k] = i;
        if (!odd && f0 <= k && k <= f1 && i <= F[k]) {
          x = i, y = j, found = true;
          break;
        }
      }
      if (found) break;
      steps += f1 - f0 + r1 - r0 + 8;
      if (cost < most) continue;
      // too far: the point furthest along from either end
      int fs = -1, rs = INT_MAX, fx = 0, fy = 0, rx = 0, ry = 0;
      for (int k = f1; k >= f0; k -= 2) {
        int i = std::min(F[k], N), j = i - k;
        if (j > M) i = M + k, j = M;
        if (i + j > fs) fs = i + j, fx = i, fy = j;
      }
      for (int k = r1; k >= r0; k -= 2) {
        int i = std::max(R[k], 0), j = i - k;
        if (j < 0) i = k, j = 0;
        if (i + j < rs) rs = i + j, rx = i, ry = j;
      }
      if (fs > N + M - rs) x = fx, y = fy;
      else x = rx, y = ry;
      break;
    }
    budget_ -= steps;
    x += r.a0, y += r.b0;
    return found;
  }

  // Pairs the lines that occur once on either side of r, the most of them that keep their order, and adds the regions
  // between to `todo`. False when they are too few: a line that occurs once here and there may still not be the same.
  bool Anchors(const Box& r, std::vector<Box>& todo) {
    stamp_++;
    budget_ -= 4 * ((int64_t)(r.a1 - r.a0) + (r.b1 - r.b0));
    for (int i = r.a0; i < r.a1; i++) {
      Seen& s = seen_[a_[i]];
      if (s.stamp != stamp_) s = {stamp_, 0, 0, 0};
      s.na++, s.a = i;
    }
    for (int j = r.b0; j < r.b1; j++)
      if (Seen& s = seen_[b_[j]]; s.stamp == stamp_) s.nb++;
    // the longest run of them in both orders: tails[n] ends the best run of n + 1
    struct Cand {
      int a, b, prev;
    };
    std::vector<Cand> cand;
    std::vector<int> tails;
    for (int j = r.b0; j < r.b1; j++) {
      const Seen& s = seen_[b_[j]];
      if (s.stamp != stamp_ || s.na != 1 || s.nb != 1) continue;
      auto at = std::lower_bound(tails.begin(), tails.end(), s.a, [&](int t, int a) { return cand[t].a < a; });
      cand.push_back({s.a, j, at == tails.begin() ? -1 : *(at - 1)});
      if (at == tails.end()) tails.push_back((int)cand.size() - 1);
      else *at = (int)cand.size() - 1;
    }
    if ((int)tails.size() <= std::min(r.a1 - r.a0, r.b1 - r.b0) / 32) return false;
    int a1 = r.a1, b1 = r.b1;
    for (int k = tails.back(); k >= 0; k = cand[k].prev) {
      Pair(cand[k].a, cand[k].b);
      todo.push_back({cand[k].a + 1, a1, cand[k].b + 1, b1, INT_MAX});
      a1 = cand[k].a, b1 = cand[k].b;
    }
    todo.push_back({r.a0, a1, r.b0, b1, INT_MAX});
    return true;
  }
};

// The hunks between the pairs. A block of lines added or removed that could as well stand further down does (as git
// and the direct search place it), and joins the next change when it gets there.
std::vector<Hunk> Between(const std::vector<int>& A, const std::vector<int>& B, const std::vector<int>& mate) {
  const int n = (int)A.size(), m = (int)B.size();
  std::vector<Hunk> raw, out;
  int i = 0, j = 0;
  for (int k = 0; k <= n; k++) {
    if (k < n && mate[k] < 0) continue;
    const int b = k < n ? mate[k] : m;
    if (k > i || b > j) raw.push_back({i, k, j, b});
    i = k + 1, j = b + 1;
  }
  for (size_t k = 0; k < raw.size(); k++) {
    Hunk h = raw[k];
    for (;;) {
      const int end = k + 1 < raw.size() ? raw[k + 1].a0 : n;  // (the lines up to there are paired)
      if (h.a0 == h.a1)
        while (h.a1 < end && B[h.b0] == B[h.b1]) h.a0++, h.a1++, h.b0++, h.b1++;
      else if (h.b0 == h.b1)
        while (h.a1 < end && A[h.a0] == A[h.a1]) h.a0++, h.a1++, h.b0++, h.b1++;
      if (h.a1 < end || k + 1 >= raw.size()) break;
      k++;
      h.a1 = raw[k].a1, h.b1 = raw[k].b1;
    }
    out.push_back(h);
  }
  return out;
}
}  // namespace

std::vector<Hunk> Hunks(const std::vector<std::string_view>& base, const std::vector<std::string_view>& cur, int maxEdits) {
  int n = (int)base.size(), m = (int)cur.size();
  int pre = 0;
  while (pre < n && pre < m && base[pre] == cur[pre]) pre++;
  int suf = 0;
  while (suf < n - pre && suf < m - pre && base[n - 1 - suf] == cur[m - 1 - suf]) suf++;
  std::vector<Hunk> hunks;
  const int na = n - pre - suf, nb = m - pre - suf;
  if (!na && !nb) return hunks;
  if (!na || !nb) return {Hunk{pre, pre + na, pre, pre + nb}};
  std::vector<int> A(na), B(nb);
  int ids;
  {
    Numbers num((size_t)na + nb);
    for (int i = 0; i < na; i++) A[i] = num.Of(base[pre + i]);
    for (int i = 0; i < nb; i++) B[i] = num.Of(cur[pre + i]);
    ids = num.Count();
  }
  if (!Myers(A, B, std::min(maxEdits, kDirectEdits), hunks)) {
    std::vector<int> mate(na, -1);
    Splitter(A, B, ids, mate).Run();
    hunks = Between(A, B, mate);
  }
  for (auto& h : hunks) h.a0 += pre, h.a1 += pre, h.b0 += pre, h.b1 += pre;
  return hunks;
}

Result Diff(const std::vector<std::string_view>& base, const std::vector<std::string_view>& cur, int maxEdits) {
  Result r;
  r.lines.assign(cur.size(), Mark::None);
  for (auto& h : Hunks(base, cur, maxEdits)) {
    int b0 = h.b0, b1 = h.b1;
    if (h.a1 == h.a0) {
      for (int i = b0; i < b1; i++) r.lines[i] = Mark::Added;
    } else if (h.b1 == h.b0) {
      r.deletedAt.push_back(b0);
    } else {
      // like VS Code: pair up replaced lines as modified, extra new lines are added
      int mod = std::min(h.a1 - h.a0, b1 - b0);
      for (int i = b0; i < b1; i++) r.lines[i] = i < b0 + mod ? Mark::Modified : Mark::Added;
    }
  }
  return r;
}

std::vector<std::string_view> SqueezeSpace(const std::vector<std::string_view>& lines, string& store) {
  auto space = [](char c) { return c == ' ' || (c >= '\t' && c <= '\r'); };
  std::vector<std::string_view> out(lines.size());
  std::vector<size_t> rewrite;  // lines with more than single spaces inside
  size_t need = 0;
  for (size_t i = 0; i < lines.size(); i++) {
    std::string_view s = lines[i];
    while (!s.empty() && space(s.front())) s.remove_prefix(1);
    while (!s.empty() && space(s.back())) s.remove_suffix(1);
    out[i] = s;
    for (size_t k = 0; k < s.size(); k++)
      if (space(s[k]) && (s[k] != ' ' || space(s[k + 1]))) {  // (it does not end in a space)
        rewrite.push_back(i), need += s.size();
        break;
      }
  }
  store.clear();
  store.reserve(need);  // the views stay where they are
  for (size_t i : rewrite) {
    const size_t at = store.size();
    for (size_t k = 0; k < out[i].size(); k++) {
      const char c = out[i][k];
      if (!space(c)) store += c;
      else if (!space(out[i][k + 1])) store += ' ';
    }
    out[i] = std::string_view(store).substr(at);
  }
  return out;
}

// ---------------------------------------------------------------- self test
wstring SelfTest() {
  int n = 0;
  wstring fails;
  uint32_t seed = 12345;
  auto rnd = [&](int below) { return (int)((seed = seed * 1664525 + 1013904223) >> 8) % below; };
  using Text = std::vector<string>;
  // the hunks fit the texts: in order, apart, equal lines between them; `most`: more changed lines than that are wrong
  auto check = [&](const wchar_t* name, const Text& a, const Text& b, int most, int maxEdits = 2000) {
    n++;
    std::vector<std::string_view> A(a.begin(), a.end()), B(b.begin(), b.end());
    auto hs = Hunks(A, B, maxEdits);
    int i = 0, j = 0, changed = 0;
    bool ok = true, first = true;
    auto same = [&](int a1) {
      if (!first && a1 == i) ok = false;  // (two hunks side by side)
      while (ok && i < a1) ok = j < (int)B.size() && A[i] == B[j], i++, j++;
    };
    for (auto& h : hs) {
      if (h.a0 < i || h.a1 < h.a0 || h.b1 < h.b0 || h.a1 > (int)A.size() || h.b1 > (int)B.size() || (h.a0 == h.a1 && h.b0 == h.b1)) ok = false;
      if (ok) same(h.a0);
      ok = ok && j == h.b0;
      if (!ok) break;
      i = h.a1, j = h.b1, first = false;
      changed += h.a1 - h.a0 + h.b1 - h.b0;
    }
    if (ok && i < (int)A.size()) same((int)A.size());
    if (!ok || i != (int)A.size() || j != (int)B.size()) fails += Format(L"\n  %s: not a script of the texts", name);
    else if (changed > most) fails += Format(L"\n  %s: %d lines changed, %d is right", name, changed, most);
    return hs;
  };
  auto shortest = [](const Text& a, const Text& b) {  // edits of the shortest script, from the longest common sequence
    std::vector<int> row(b.size() + 1, 0);
    for (auto& s : a) {
      int diag = 0;
      for (size_t j = 0; j < b.size(); j++) {
        const int up = row[j + 1];
        row[j + 1] = s == b[j] ? diag + 1 : std::max(up, row[j]);
        diag = up;
      }
    }
    return (int)(a.size() + b.size()) - 2 * row.back();
  };
  // small texts of few different lines: the shortest script; the splitting search (no direct one) finds it as well
  for (int t = 0; t < 400; t++) {
    const int kinds = 1 + rnd(6);
    Text a, b;
    for (int k = rnd(24); k > 0; k--) a.push_back(string(1, (char)('a' + rnd(kinds))));
    for (int k = rnd(24); k > 0; k--) b.push_back(string(1, (char)('a' + rnd(kinds))));
    const int d = shortest(a, b);
    check(L"small", a, b, d);
    check(L"small, split", a, b, d, 0);
  }
  // many separate edits: each one stays its own
  {
    Text a, b;
    for (int i = 0; i < 6000; i++) a.push_back("line " + std::to_string(i));
    b = a;
    for (int i = 2; i < 6000; i += 4) b[i] += " edited";
    if (check(L"1500 edits", a, b, 3000).size() != 1500) fails += L"\n  1500 edits: not 1500 hunks";
    b.insert(b.begin() + 3000, 2500, "new");
    if (check(L"1500 edits and a block", a, b, 5500).size() != 1501) fails += L"\n  1500 edits and a block: not 1501 hunks";
  }
  // lines that repeat, edited everywhere: no unique line to hold on to
  {
    Text a, b;
    for (int i = 0; i < 8000; i++) a.push_back(string(1, (char)('a' + rnd(9))));
    int edits = 0;
    for (auto& s : a) {
      const int what = rnd(5);
      if (what == 0) edits++;
      else b.push_back(s);
      if (what == 1) b.push_back(string(1, (char)('a' + rnd(9)))), edits++;
    }
    check(L"repeated lines", a, b, edits);
  }
  // nothing in common, and a block that moved
  {
    Text a, b, c;
    for (int i = 0; i < 5000; i++) a.push_back("a" + std::to_string(i)), b.push_back("b" + std::to_string(i));
    if (check(L"all different", a, b, 10000).size() != 1) fails += L"\n  all different: not one hunk";
    c.assign(a.begin() + 2000, a.end());
    c.insert(c.end(), a.begin(), a.begin() + 2000);
    check(L"moved block", a, c, 4000);
  }
  // white space
  {
    n++;
    std::vector<std::string_view> v{"  a  b\t", "a b", "", " \t", "a\t b", "ab", "\xE4\xB8\xAD  x"};
    string store;
    auto s = SqueezeSpace(v, store);
    if (s != std::vector<std::string_view>{"a b", "a b", "", "", "a b", "ab", "\xE4\xB8\xAD x"}) fails += L"\n  white space";
  }
  return fails.empty() ? Format(L"ok %d", n) : Format(L"FAILED of %d:", n) + fails;
}
}  // namespace linediff
