// The members Lombok generates, as declarations with F_Implicit | F_Generator that lead to what they are made from. The
// parser adds them at the end of a Unit (Parser::AddLombok), from the annotations alone: lombok.jar need not be there.
// So the index knows them, and nothing is worked out twice. A file without Lombok costs nothing.
//
// How such a declaration looks:
//  - nameSpan: the field, for an accessor, a setter of a builder and a with...(); the name of the class for a
//    constructor; the name of the annotation for everything else. The name itself is another one.
//  - doc: the annotation, from its '@' on (not a comment).
//  - A type that is generated, and a type parameter with a name of its own (C and B of a @SuperBuilder), are named by a
//    Name with an empty name span at that annotation: Binder::Generated finds them.
//  - A @Delegate is known by the types it names only once these are resolved. So there is just a note of it: an Event
//    without a name, with the field's or method's name span and its type, and in `bases` what `types` (as many as
//    paramIndex says) and then `excludes` name. Binder::Delegates has the methods.
//  - Static methods and builders of a generic class have type parameters of their own with the names of those of the
//    class; the types of fields they use name the ones of the class: Binder::Renew puts theirs in.
//
// "val x = ..." is a local variable with a type of that name for the parser; Binder::IsVal knows better.
//
// What lombok.config says (and LombokConfig::own) is not in the text, and so not in the index: when there is one that says something else than
// the default, the resolver parses the files it reads again (WithConfig).
#pragma once
#include "../model.h"

namespace lang::java {

struct LombokConfig {
  int8_t fluent = -1, chain = -1;   // -1: not said
  bool beanSpec = false;            // lombok.accessors.capitalization
  bool noIsPrefix = false;          // lombok.getter.noIsPrefix
  bool logStatic = true;
  std::vector<string> prefix;
  string logField = "log", customLog;
  string builder = "*Builder";      // lombok.builder.className
  string constants = "Fields";      // lombok.fieldNameConstants.innerTypeName
  bool upperConstants = false;      // lombok.fieldNameConstants.uppercase
  std::vector<string> own;          // not in the file: annotations of the package with a name of Lombok's, which go before import lombok.*
  bool operator==(const LombokConfig&) const = default;
};

// nullptr: the default
std::shared_ptr<const LombokConfig> LombokConfigFor(const wstring& dir);
// The Unit of a file under this configuration. The last ones are kept.
std::shared_ptr<const Unit> WithConfig(const std::shared_ptr<const Unit>& unit, std::string_view text, const wstring& path,
                                       const std::shared_ptr<const LombokConfig>& config, const std::atomic<bool>* cancel);
bool HasLombok(const Unit& u);
void DropLombok();

// For a rename: what the members made from a field (or from a parameter of what has a @Builder) are called, and would be
// if it had another name. The file is parsed as it would be then, so the answer is what Lombok makes, whatever the
// annotations and lombok.config say.
struct LombokRename {
  struct Made {
    string name, to;  // to: empty when it would not be made any more
    bool getter;      // (isOpen() of a field isOpen, and isOpen(..) of its builder, can become different names)
    bool constant;    // of @FieldNameConstants: no method
  };
  std::vector<Made> made;   // each name once per `getter` and `constant`
  std::vector<Span> texts;  // where annotations name the field in a string: @ToString(exclude = "name"), @Locked("name")
};
LombokRename LombokIf(const string& text, const wstring& path, Span field, std::string_view newName, const std::atomic<bool>* cancel);

}  // namespace lang::java
