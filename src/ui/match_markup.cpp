#include "nexus/ui/match_markup.hpp"
#include <QVector>

namespace nexus::ui {

QString match_markup(const QString& title, const std::vector<size_t>& indices) {
    // Mark per code point, so an emoji (two QChars) counts once like the providers count it.
    const auto code_points = static_cast<size_t>(title.toUcs4().size());
    std::vector<bool> matched(code_points, false);
    for (size_t index : indices) {
        if (index < matched.size()) matched[index] = true;
    }

    // pre keeps runs of spaces that rich text would otherwise collapse.
    QString out = "<span style=\"white-space:pre\">";
    size_t code_point = 0;
    qsizetype run_start = 0;
    qsizetype pos = 0;
    auto flush = [&](qsizetype end, bool bold) {
        if (end == run_start) return;
        const QString run = title.mid(run_start, end - run_start).toHtmlEscaped();
        if (bold) {
            out += "<b>" + run + "</b>";
        } else {
            out += run;
        }
        run_start = end;
    };
    bool run_bold = false;
    while (pos < title.size()) {
        const bool bold = code_point < matched.size() && matched[code_point];
        if (bold != run_bold) {
            flush(pos, run_bold);
            run_bold = bold;
        }
        const bool pair =
            title.at(pos).isHighSurrogate() && pos + 1 < title.size() && title.at(pos + 1).isLowSurrogate();
        pos += pair ? 2 : 1;
        ++code_point;
    }
    flush(pos, run_bold);
    return out + "</span>";
}

}  // namespace nexus::ui
