// Places in files that are shown now and gone to later: found again after the file was edited.
//
// A Loc (service.h) remembers, next to its line and column, hashes of its line and of the lines around it. When the
// text has changed since, Lines::Find looks for that line: the same one with the same neighbours first, the nearest of
// several; then the line between the same neighbours when only the line itself was edited. When neither is there it says
// so: a place is lost rather than guessed.
#pragma once
#include "service.h"

namespace lang::service {

class Lines {
 public:
  explicit Lines(std::shared_ptr<const string> t);
  std::shared_ptr<const string> text;
  std::vector<uint32_t> starts;

  // Sets line, column, length, name and what finds the place again, for a span of the text.
  void Fill(Loc& l, Span s) const;
  // Sets the preview: the line, trimmed, tabs as blanks, cut in front when the name is far in it.
  void Preview(Loc& l) const;
  // Brings l up to date with this text. `expected`: the line to start looking from (-1: the one it was on). False:
  // it is not there any more (l is unchanged).
  bool Find(Loc& l, int expected = -1) const;
  uint32_t PosOf(const Loc& l) const;  // the byte offset of a place that is up to date

 private:
  std::string_view LineAt(int line) const;     // without its line break
  static std::string_view Trimmed(std::string_view s);
  uint32_t Hash(int line) const;               // of the trimmed line; never 0
  // Puts l on that line, on the name as a whole word there: the one of as many as before, else the nearest to the column
  bool NameAt(Loc& l, int line, int col) const;
  void Note(Loc& l) const;  // what finds the place again
  mutable std::vector<std::pair<uint32_t, int>> byHash_;  // (made when first needed)
};

}  // namespace lang::service
