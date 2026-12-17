#include "linediff.h"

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

static uint64_t Hash(std::string_view s) {
  uint64_t h = 1469598103934665603ull;
  for (unsigned char c : s) h = (h ^ c) * 1099511628211ull;
  return h;
}

// Myers' O(ND) algorithm on hashed lines; returns false when more than maxD edits are needed.
static bool Myers(const std::vector<uint64_t>& A, const std::vector<uint64_t>& B, int maxD, std::vector<Hunk>& hunks) {
  int N = (int)A.size(), M = (int)B.size();
  int maxPossible = N + M;
  int limit = std::min(maxD, maxPossible);
  int off = limit + 1;
  std::vector<int> V(2 * off + 1, 0);
  std::vector<std::vector<int>> trace;
  int found = -1;
  for (int d = 0; d <= limit; d++) {
    trace.emplace_back(V.begin() + (off - d - 1 < 0 ? 0 : off - d - 1), V.begin() + std::min((int)V.size(), off + d + 2));
    for (int k = -d; k <= d; k += 2) {
      int x;
      if (k == -d || (k != d && V[off + k - 1] < V[off + k + 1])) x = V[off + k + 1];
      else x = V[off + k - 1] + 1;
      int y = x - k;
      while (x < N && y < M && A[x] == B[y]) x++, y++;
      V[off + k] = x;
      if (x >= N && y >= M) {
        found = d;
        break;
      }
    }
    if (found >= 0) break;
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

std::vector<Hunk> Hunks(const std::vector<std::string_view>& base, const std::vector<std::string_view>& cur, int maxEdits) {
  int n = (int)base.size(), m = (int)cur.size();
  int pre = 0;
  while (pre < n && pre < m && base[pre] == cur[pre]) pre++;
  int suf = 0;
  while (suf < n - pre && suf < m - pre && base[n - 1 - suf] == cur[m - 1 - suf]) suf++;
  std::vector<uint64_t> A, B;
  for (int i = pre; i < n - suf; i++) A.push_back(Hash(base[i]));
  for (int i = pre; i < m - suf; i++) B.push_back(Hash(cur[i]));
  std::vector<Hunk> hunks;
  if (A.empty() && B.empty()) return hunks;
  if (!Myers(A, B, maxEdits, hunks)) hunks = {Hunk{0, (int)A.size(), 0, (int)B.size()}};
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
}  // namespace linediff
