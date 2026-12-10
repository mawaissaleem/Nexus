#pragma once

#include <QString>
#include <cstddef>
#include <vector>

namespace nexus::ui {

// Rich text for a result title with the matched characters in bold. `indices` are code-point
// positions in `title`; out-of-range ones are ignored. Every character is HTML-escaped.
[[nodiscard]] QString match_markup(const QString& title, const std::vector<size_t>& indices);

}  // namespace nexus::ui
