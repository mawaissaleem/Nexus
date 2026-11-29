// Launcher and settings expose screen-reader names, and style-sheet fonts follow the application font.
// Offscreen Qt with a fake provider and temp config files; nothing real is launched or saved.
#include "nexus/core/alias_manager.hpp"
#include "nexus/core/config_manager.hpp"
#include "nexus/core/search_engine.hpp"
#include "nexus/ui/launcher_window.hpp"
#include "nexus/ui/result_widget.hpp"
#include "nexus/ui/settings_dialog.hpp"
#include "nexus/ui/theme.hpp"
#include "check.hpp"
#include <QApplication>
#include <QElapsedTimer>
#include <QFont>
#include <QLabel>
#include <QTabWidget>
#include <unistd.h>
#include <cassert>
#include <filesystem>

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
    assert(fits(launcher));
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
}  // namespace

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    const fs::path dir = fs::temp_directory_path() / ("nexus_test_a11y_" + std::to_string(getpid()));
    fs::create_directories(dir);
    core::ConfigManager config((dir / "config.json").string());
    core::AliasManager aliases((dir / "aliases.json").string());
    ui::ThemeController theme(utils::ThemeMode::Dark);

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

    // At 1.5x font size the launcher and settings grow instead of clipping; at normal size they still fit.
    check_layout_fits(config, aliases, theme);
    QApplication::setFont(original);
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

    // Settings: every control without its own visible label has a name.
    ui::SettingsDialog dialog(config, aliases, theme, ui::SettingsHooks{});
    for (const char* name :
         {"Filter aliases", "Aliases", "Search directories", "Excluded names", "Name to exclude", "Add excluded name",
          "Remove selected excluded name", "Theme", "Global shortcut", "Results shown"}) {
        if (find_by_name(dialog, name) == nullptr) qCritical("missing accessible name: %s", name);
        assert(find_by_name(dialog, name) != nullptr);
    }

    fs::remove_all(dir);
    return 0;
}
