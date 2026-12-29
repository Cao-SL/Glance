// Compiled Java classes: a .class file and the classes nested in it, written as the Java source of their declarations.
// That text is what everything else works with, exactly as with a source file: the resolver parses it, and it is what
// "go to definition" shows for a library without sources. Damaged files give what could be read, or nothing.
#pragma once
#include "../../base.h"

namespace lang::java {

struct ClassSource {
  virtual ~ClassSource() = default;
  // The bytes of the class with this internal name ("java/util/Map$Entry"); false: it is not there.
  virtual bool Class(std::string_view name, string& bytes) const = 0;
  virtual bool Has(std::string_view name) const = 0;
};

// The source text for the top-level class `name`; `origin` is named in its first line. "" when it cannot be read.
string ClassText(const ClassSource& from, std::string_view name, std::string_view origin);

}  // namespace lang::java
