// Matched characters become bold spans over a fully escaped title.
#include "nexus/ui/match_markup.hpp"
#include "check.hpp"
#include <QString>

using nexus::ui::match_markup;

namespace {
QString wrap(const QString& inner) { return "<span style=\"white-space:pre\">" + inner + "</span>"; }
}  // namespace

int main() {
    CHECK_EQ(match_markup("firefox", {0, 1}).toStdString(), wrap("<b>fi</b>refox").toStdString());
    CHECK_EQ(match_markup("firefox", {}).toStdString(), wrap("firefox").toStdString());
    CHECK_EQ(match_markup("a b", {0, 2}).toStdString(), wrap("<b>a</b> <b>b</b>").toStdString());

    // Code-point indices, not UTF-16 units: the ü is one character.
    CHECK_EQ(match_markup(QString::fromUtf8("über"), {0, 1}).toStdString(),
             wrap(QString::fromUtf8("<b>üb</b>er")).toStdString());

    // An emoji is two QChars but one index, so the match after it must not shift.
    const QString emoji = QString::fromUtf8("😀fox");
    CHECK_EQ(match_markup(emoji, {1, 2}).toStdString(), wrap(QString::fromUtf8("😀<b>fo</b>x")).toStdString());
    CHECK_EQ(match_markup(emoji, {0}).toStdString(), wrap(QString::fromUtf8("<b>😀</b>fox")).toStdString());

    // Out-of-range indices are ignored.
    CHECK_EQ(match_markup("ab", {1, 2, 99}).toStdString(), wrap("a<b>b</b>").toStdString());
    CHECK_EQ(match_markup("", {0}).toStdString(), wrap("").toStdString());

    // HTML in the title stays literal, matched or not.
    CHECK_EQ(match_markup("<b>x</b>", {}).toStdString(), wrap("&lt;b&gt;x&lt;/b&gt;").toStdString());
    CHECK_EQ(match_markup("a&<i>", {1, 2}).toStdString(), wrap("a<b>&amp;&lt;</b>i&gt;").toStdString());
    CHECK_EQ(match_markup("<img src=/tmp/x.png>", {0}).toStdString(),
             wrap("<b>&lt;</b>img src=/tmp/x.png&gt;").toStdString());
    return 0;
}
