// Launcher and settings expose screen-reader names, and style-sheet fonts follow the application font.
// Offscreen Qt with a fake provider and temp config files; nothing real is launched or saved.
#include "nexus/core/alias_manager.hpp"
#include "nexus/core/config_manager.hpp"
#include "nexus/core/search_engine.hpp"
#include "nexus/ui/launcher_window.hpp"
#include "nexus/ui/result_widget.hpp"
#include "nexus/ui/settings_dialog.hpp"
#include "nexus/ui/theme.hpp"
#include "nexus/utils/fuzzy.hpp"
#include "check.hpp"
#include <QApplication>
#include <QElapsedTimer>
#include <QFont>
#include <QGuiApplication>
#include <QScreen>
#include <QLayout>
#include <QLabel>
#include <QTabWidget>
#include <QTextDocument>
#include <unistd.h>
#include <cassert>
#include <filesystem>
#include <iostream>

using namespace nexus;
namespace fs = std::filesystem;

namespace {
class TwoResults : public core::ISearchProvider {
public:
    std::string id() const override { return "fake"; }
    std::string name() const override { return "Fake"; }
    std::vector<core::SearchResult> search(const core::Query&, const std::atomic<bool>&) override {
        std::vector<core::SearchResult> out;
        for (const char* title : {"First app", "Second app"}) {
            core::SearchResult r;
            r.id = title;
            r.title = title;
            r.subtitle = std::string("about ") + title;
            r.provider_id = "fake";
            r.score = 1.0;
            out.push_back(std::move(r));
        }
        return out;
    }
};

// Title label of a result row; its font comes from the style sheet, so polish first.
double title_point_size(const core::SearchResult& result, const ui::Palette& palette) {
    ui::ResultWidget widget(result, palette);
    auto* title = widget.findChildren<QLabel*>().at(1);  // icon, then title
    title->ensurePolished();
    return title->font().pointSizeF();
}

// What a label actually shows, after any rich text is rendered.
std::string shown_text(const QLabel& label) {
    if (label.textFormat() == Qt::PlainText) return label.text().toStdString();
    QTextDocument doc;
    doc.setHtml(label.text());
    return doc.toPlainText().toStdString();
}

QWidget* find_by_name(QWidget& root, const QString& name) {
    for (auto* w : root.findChildren<QWidget*>()) {
        if (w->accessibleName() == name) return w;
    }
    return nullptr;
}

bool fits(const QWidget& widget) {
    const QSize need = widget.minimumSizeHint();
    return need.width() <= widget.width() && need.height() <= widget.height();
}

// Shows the launcher and every settings tab, and checks nothing is squeezed below its minimum size.
void check_layout_fits(core::ConfigManager& config, core::AliasManager& aliases, ui::ThemeController& theme) {
    auto engine = std::make_shared<core::SearchEngine>();
    ui::LauncherWindow launcher(engine, theme, config);
    launcher.show();
    QApplication::processEvents();
    assert(launcher.width() >= 680);  // the design width at normal fonts
    // Only a screen narrower than the content may squeeze it (the window never exceeds the screen).
    const int screen_width = QGuiApplication::primaryScreen()->availableGeometry().width();
    assert(fits(launcher) || launcher.width() == screen_width);
    launcher.hide();

    ui::SettingsDialog dialog(config, aliases, theme, ui::SettingsHooks{});
    auto* tabs = dialog.findChild<QTabWidget*>();
    assert(tabs);
    dialog.show();
    QApplication::processEvents();
    assert(fits(dialog));
    for (int i = 0; i < tabs->count(); ++i) {
        tabs->setCurrentIndex(i);
        QApplication::processEvents();
        assert(fits(*tabs->widget(i)));
    }
    dialog.hide();
}

// A font whose launcher needs more than the design width but less than the screen: it grows and clips nothing.
// The size is searched, not fixed, because the needed width depends on the default font family and the Qt version.
void check_launcher_grows_to_fit(core::ConfigManager& config, ui::ThemeController& theme) {
    constexpr int kDesignWidth = 680;
    const QFont original = QApplication::font();
    const int screen_width = QGuiApplication::primaryScreen()->availableGeometry().width();
    auto engine = std::make_shared<core::SearchEngine>();
    bool grew = false;
    bool checked = false;
    for (double pt = 8; pt <= 30; pt += 0.5) {
        QFont font = original;
        font.setPointSizeF(pt);
        QApplication::setFont(font);
        ui::LauncherWindow launcher(engine, theme, config);
        launcher.show();
        QApplication::processEvents();
        const int width = launcher.width();
        if (width > kDesignWidth) grew = true;
        const bool in_range = width > kDesignWidth && width < screen_width;
        if (in_range) {
            assert(fits(launcher));
            checked = true;
        }
        launcher.hide();
        // Width only grows with the font, so once one size is checked or the screen is full, the rest add nothing.
        if (checked || width >= screen_width) break;
    }
    QApplication::setFont(original);
    assert(grew);
    if (!checked) std::cerr << "skipped launcher grow-to-fit check: no font size lands between 680 px and the screen\n";
}

void check_window_polish(core::ConfigManager& config, core::AliasManager& aliases, ui::ThemeController& theme) {
    const QFont original = QApplication::font();
    auto engine = std::make_shared<core::SearchEngine>();
    ui::LauncherWindow launcher(engine, theme, config);

    // A live font change re-applies the style sheets of open windows.
    auto* search = find_by_name(launcher, "Search");
    assert(search);
    const QString before = search->styleSheet();
    QFont big = original;
    big.setPointSizeF(original.pointSizeF() * 1.3);
    QApplication::setFont(big);
    assert(search->styleSheet() != before);

    // A huge font must not make the launcher wider than the screen or push it off the left edge.
    QFont huge = original;
    huge.setPointSizeF(original.pointSizeF() * 8);
    QApplication::setFont(huge);
    launcher.show_launcher();
    const QScreen* screen = QGuiApplication::primaryScreen();
    assert(launcher.width() <= screen->availableGeometry().width());
    assert(launcher.x() >= screen->geometry().x());
    launcher.hide();
    QApplication::setFont(original);

    // The dialog's smallest size comes from its layout, so the tabs can't be dragged smaller than they need.
    // A small font makes that layout minimum drop below any hard-coded size.
    QFont small = original;
    small.setPointSizeF(original.pointSizeF() * 0.5);
    QApplication::setFont(small);
    ui::SettingsDialog dialog(config, aliases, theme, ui::SettingsHooks{});
    dialog.show();
    QApplication::processEvents();
    CHECK_EQ(dialog.minimumSize().width(), dialog.layout()->totalMinimumSize().width());
    CHECK_EQ(dialog.minimumSize().height(), dialog.layout()->totalMinimumSize().height());
    dialog.hide();
    QApplication::setFont(original);
}
}  // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    const fs::path dir = fs::temp_directory_path() / ("nexus_test_a11y_" + std::to_string(getpid()));
    fs::create_directories(dir);
    core::ConfigManager config((dir / "config.json").string());
    core::AliasManager aliases((dir / "aliases.json").string());
    ui::ThemeController theme(utils::ThemeMode::Dark);

    // Placement follows the usable area: a 40px top panel and a 60px left dock push the window in, not under.
    const QPoint placed = ui::launcher_position(QRect(60, 40, 1860, 1040), 680);
    CHECK_EQ(placed.x(), 60 + (1860 - 680) / 2);
    CHECK_EQ(placed.y(), 40 + 1040 / 4);

    // Larger application font -> larger result fonts.
    core::SearchResult sample;
    sample.title = "T";
    sample.subtitle = "S";
    sample.provider_id = "fake";
    const QFont original = QApplication::font();
    QFont big = original;
    big.setPointSizeF(original.pointSizeF() * 1.5);
    const double normal_pt = title_point_size(sample, theme.palette());
    QApplication::setFont(big);
    const double big_pt = title_point_size(sample, theme.palette());
    assert(big_pt > normal_pt);

    // At 1.5x font size settings grow instead of clipping and the launcher stops at the screen width;
    // at a size between the design width and the screen the launcher grows and fits; at normal size everything fits.
    check_layout_fits(config, aliases, theme);
    QApplication::setFont(original);
    check_launcher_grows_to_fit(config, theme);
    check_layout_fits(config, aliases, theme);

    // Launcher: named search field and list, named rows, current row in step with the selection.
    auto engine = std::make_shared<core::SearchEngine>();
    engine->register_provider(std::make_shared<TwoResults>());
    ui::LauncherWindow launcher(engine, theme, config);
    auto* search = qobject_cast<QLineEdit*>(find_by_name(launcher, "Search"));
    auto* list = qobject_cast<QListWidget*>(find_by_name(launcher, "Results"));
    assert(search && list);
    assert(list->focusPolicy() == Qt::NoFocus);  // the search field keeps typing focus

    search->setText("app");
    QElapsedTimer timer;
    timer.start();
    while (list->count() < 2 && timer.elapsed() < 5000) QApplication::processEvents();
    CHECK_EQ(list->count(), 2);
    CHECK_EQ(list->currentRow(), 0);

    CHECK_EQ(list->item(0)->data(Qt::AccessibleTextRole).toString().toStdString(), "First app");
    CHECK_EQ(list->item(0)->data(Qt::AccessibleDescriptionRole).toString().toStdString(), "about First app, fake");
    auto* row_widget = qobject_cast<ui::ResultWidget*>(list->itemWidget(list->item(1)));
    assert(row_widget);
    CHECK_EQ(row_widget->accessibleName().toStdString(), "Second app");
    list->setCurrentRow(1);
    CHECK_EQ(list->currentRow(), 1);

    // Titles that look like HTML show literally, with or without matched characters.
    for (const std::vector<size_t>& indices : {std::vector<size_t>{}, std::vector<size_t>{0, 1}}) {
        core::SearchResult html;
        html.title = "<b>x</b>";
        html.subtitle = "<img src=/tmp/x.png>";
        html.provider_id = "fake";
        html.matched_indices = indices;
        ui::ResultWidget row(html, theme.palette());
        const auto labels = row.findChildren<QLabel*>();  // icon, title, subtitle, badge
        assert(labels.size() == 4);
        CHECK_EQ(row.accessibleName().toStdString(), "<b>x</b>");
        const bool plain_title = indices.empty();
        CHECK_EQ(labels[1]->textFormat() == Qt::PlainText, plain_title);
        CHECK_EQ(shown_text(*labels[1]), "<b>x</b>");
        CHECK_EQ(labels[2]->textFormat() == Qt::PlainText, true);
        CHECK_EQ(labels[3]->textFormat() == Qt::PlainText, true);
    }

    // Matches stay visible on the selected row: its title is not bold as a whole.
    {
        core::SearchResult match;
        match.title = "firefox";
        match.provider_id = "fake";
        match.matched_indices = {0, 1};
        ui::ResultWidget row(match, theme.palette());
        auto* title = row.findChildren<QLabel*>().at(1);
        title->ensurePolished();
        const int unselected_weight = title->font().weight();
        row.set_selected(true);
        title->ensurePolished();
        CHECK_EQ(title->font().weight(), unselected_weight);
        assert(!title->styleSheet().contains("font-weight: 700"));
    }

    // Invalid UTF-8 counts one character per bad byte, as the matcher counts it, so the highlight does not shift.
    for (const char* bad : {"\xC3", "\xE2\x82", "\xED\xA0\x80", "\xF0\x9F\x98"}) {
        core::SearchResult broken;
        broken.title = std::string(bad) + "abc";
        broken.provider_id = "fake";
        broken.matched_indices = utils::FuzzyMatcher::match("abc", broken.title).matched_indices;
        ui::ResultWidget row(broken, theme.palette());
        const QString text = row.findChildren<QLabel*>().at(1)->text();
        assert(text.endsWith("<b>abc</b></span>"));
        CHECK_EQ(text.count("<b>"), 1);
    }

    // Settings: every control without its own visible label has a name.
    ui::SettingsDialog dialog(config, aliases, theme, ui::SettingsHooks{});
    for (const char* name :
         {"Filter aliases", "Aliases", "Search directories", "Excluded names", "Name to exclude", "Add excluded name",
          "Remove selected excluded name", "Theme", "Global shortcut", "Results shown"}) {
        if (find_by_name(dialog, name) == nullptr) qCritical("missing accessible name: %s", name);
        assert(find_by_name(dialog, name) != nullptr);
    }

    check_window_polish(config, aliases, theme);

    fs::remove_all(dir);
    return 0;
}
