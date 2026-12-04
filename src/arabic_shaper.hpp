#pragma once

#include <string>

namespace arabic {

// Returns true if UTF-8 text contains any Arabic codepoints (U+0600..U+06FF or Presentation Forms).
bool contains_arabic(const std::string& utf8);

// Shapes Arabic letters into Unicode Presentation Forms-B (isolated/initial/medial/final + Lam-Alef)
// and reorders runs visually for left-to-right SDL2_ttf rendering while keeping embedded LTR runs
// (URLs, numbers, Latin identifiers, units) readable left-to-right.
std::string shape_for_render(const std::string& utf8);

} // namespace arabic
