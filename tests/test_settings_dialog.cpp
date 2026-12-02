// Settings dialog: applying a shortcut shows the reason the application gave, and a success shows nothing.
// A change that can't be saved shows why, and the control goes back to the stored value.
// Offscreen Qt, temp config files, and a fake apply hook, so nothing is saved for real and no key is grabbed.
#include "nexus/core/alias_manager.hpp"
#include "nexus/core/config_manager.hpp"
#include "nexus/ui/settings_dialog.hpp"
#include "nexus/ui/theme.hpp"
#include "check.hpp"
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QSpinBox>
#include <QTableWidget>
#include <QTimer>
#include <cassert>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <sys/resource.h>
#include <unistd.h>

using namespace nexus;
namespace fs = std::filesystem;

static std::string read_all(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// The dialog's widgets by their accessible name, or by their label for check boxes and buttons.
template <typename Widget> static Widget* find_named(QWidget& parent, const QString& name) {
    for (auto* w : parent.findChildren<Widget*>()) {
        if (w->accessibleName() == name) return w;
    }
    return nullptr;
}

template <typename Button> static Button* find_labelled(QWidget& parent, const QString& text) {
    for (auto* b : parent.findChildren<Button*>()) {
        if (b->text() == text) return b;
    }
    return nullptr;
}

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    const fs::path dir = fs::temp_directory_path() / ("nexus_test_settings_" + std::to_string(getpid()));
    fs::create_directories(dir);
    core::ConfigManager config((dir / "config.json").string());
    core::AliasManager aliases((dir / "aliases.json").string());
    ui::ThemeController theme(utils::ThemeMode::Dark);

    utils::Status outcome = utils::Status::error("can't write /x/config.json: Read-only file system");
    std::string applied;
    ui::SettingsHooks hooks;
    hooks.apply_shortcut = [&](const std::string& text) {
        applied = text;
        return outcome;
    };
    ui::SettingsDialog dialog(config, aliases, theme, std::move(hooks));
    int changed = 0;
    QObject::connect(&dialog, &ui::SettingsDialog::settings_changed, [&] { ++changed; });

    QPushButton* apply = nullptr;
    for (auto* b : dialog.findChildren<QPushButton*>())
        if (b->text() == "Apply") apply = b;
    assert(apply);

    // The warning is modal: read it and close it from the event loop it runs.
    QString shown;
    auto read_warning = [&] {
        QTimer::singleShot(0, [&] {
            auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
            if (box == nullptr) return;
            shown = box->text();
            box->done(QMessageBox::Ok);
        });
    };

    read_warning();
    apply->click();
    CHECK_EQ(applied, config.get_shortcut());
    CHECK_EQ(shown.toStdString(), outcome.message());
    CHECK_EQ(changed, 0);

    outcome = {};
    shown.clear();
    read_warning();
    apply->click();
    assert(shown.isEmpty());
    CHECK_EQ(changed, 1);
    QApplication::processEvents();  // the unused reader above runs now, not inside the next warning

    // A shortcut that was not applied: the field goes back to the stored one, not the rejected text.
    outcome = utils::Status::error("can't write /x/config.json: Read-only file system");
    auto* shortcut_field = find_named<QLineEdit>(dialog, "Global shortcut");
    assert(shortcut_field);
    shortcut_field->setText("Ctrl+Shift+K");
    shown.clear();
    read_warning();
    apply->click();
    CHECK_EQ(applied, std::string("Ctrl+Shift+K"));
    assert(!shown.isEmpty());
    CHECK_EQ(shortcut_field->text().toStdString(), config.get_shortcut());
    CHECK_EQ(changed, 1);

    // Saves fail here: the config file's directory does not exist. A temp HOME makes the default search
    // directory list (HOME itself) the same on every machine.
    const char* real_home = std::getenv("HOME");
    const std::string saved_home = real_home ? real_home : "";
    setenv("HOME", dir.c_str(), 1);
    core::ConfigManager unsaved((dir / "missing_dir" / "config.json").string());
    if (real_home) setenv("HOME", saved_home.c_str(), 1);
    ui::SettingsHooks unsaved_hooks;
    unsaved_hooks.providers = {{"shell", "Shell commands"}};
    int rebuilds = 0;
    unsaved_hooks.directories_changed = [&] { ++rebuilds; };
    ui::SettingsDialog stuck(unsaved, aliases, theme, std::move(unsaved_hooks));
    int stuck_changed = 0;
    QObject::connect(&stuck, &ui::SettingsDialog::settings_changed, [&] { ++stuck_changed; });
    auto expect_not_saved = [&](const std::function<void()>& change) {
        shown.clear();
        read_warning();
        change();
        assert(shown.contains("missing_dir"));
    };

    auto* history = find_labelled<QCheckBox>(stuck, "Record usage and query history (used to rank results)");
    assert(history && history->isChecked());
    expect_not_saved([&] { history->setChecked(false); });
    assert(history->isChecked() && unsaved.is_history_enabled());

    auto* ctrl_np = find_labelled<QCheckBox>(stuck, "Enable Ctrl+N / Ctrl+P navigation for search results");
    assert(ctrl_np && ctrl_np->isChecked());
    expect_not_saved([&] { ctrl_np->setChecked(false); });
    assert(ctrl_np->isChecked() && unsaved.is_ctrl_np_navigation_enabled());

    auto* shell = find_labelled<QCheckBox>(stuck, "Shell commands");
    assert(shell && shell->isChecked());
    expect_not_saved([&] { shell->setChecked(false); });
    assert(shell->isChecked() && unsaved.is_provider_enabled("shell"));

    auto* theme_box = find_named<QComboBox>(stuck, "Theme");
    assert(theme_box);
    const int light = theme_box->findData(static_cast<int>(utils::ThemeMode::Light));
    expect_not_saved([&] { theme_box->setCurrentIndex(light); });
    CHECK_EQ(theme_box->currentData().toInt(), static_cast<int>(utils::ThemeMode::Dark));
    assert(theme.mode() == utils::ThemeMode::Dark);  // the palette was not switched either

    auto* count = find_named<QSpinBox>(stuck, "Results shown");
    assert(count);
    expect_not_saved([&] { count->setValue(12); });
    CHECK_EQ(count->value(), core::ConfigManager::kDefaultResultCount);

    auto* excluded = find_named<QListWidget>(stuck, "Excluded names");
    auto* exclude_edit = find_named<QLineEdit>(stuck, "Name to exclude");
    auto* exclude_add = find_named<QPushButton>(stuck, "Add excluded name");
    auto* exclude_remove = find_named<QPushButton>(stuck, "Remove selected excluded name");
    assert(excluded && exclude_edit && exclude_add && exclude_remove);
    const int stored_count = excluded->count();
    exclude_edit->setText("vendor");
    expect_not_saved([&] { exclude_add->click(); });
    CHECK_EQ(excluded->count(), stored_count);
    CHECK_EQ(exclude_edit->text().toStdString(), std::string("vendor"));  // kept, so the user can try again
    excluded->setCurrentRow(0);
    expect_not_saved([&] { exclude_remove->click(); });
    CHECK_EQ(excluded->count(), stored_count);

    // Removing a directory asks first: say Yes to the question, then read the warning that follows it.
    auto* dirs = find_named<QListWidget>(stuck, "Search directories");
    auto* remove_dir = find_labelled<QPushButton>(stuck, "Remove Selected");
    assert(dirs && remove_dir);
    CHECK_EQ(dirs->count(), 1);
    dirs->setCurrentRow(0);
    shown.clear();
    QTimer answer;
    QObject::connect(&answer, &QTimer::timeout, [&] {
        auto* box = qobject_cast<QMessageBox*>(QApplication::activeModalWidget());
        if (box == nullptr) return;
        // question() reads the clicked button, not the result code, so the button has to be clicked.
        if (auto* yes = box->button(QMessageBox::Yes)) {
            yes->click();
            return;
        }
        shown = box->text();
        box->done(QMessageBox::Ok);
    });
    answer.start(10);
    remove_dir->click();
    answer.stop();
    assert(shown.contains("missing_dir"));
    CHECK_EQ(dirs->count(), 1);  // still listed, because it is still stored
    CHECK_EQ(unsaved.get_search_directories().size(), std::size_t{1});

    CHECK_EQ(rebuilds, 0);
    CHECK_EQ(stuck_changed, 0);

    // Renaming an alias whose save fails keeps the old alias, in the file and in the list. The file-size limit
    // lets a one-alias file be written but not a two-alias one, so a remove-then-add rename would lose "a".
    const fs::path rename_file = dir / "rename_aliases.json";
    std::ofstream(rename_file) << "[{\"name\": \"a\", \"target\": \"https://a.example\"},"
                                  " {\"name\": \"b\", \"target\": \"https://b.example\"}]\n";
    core::AliasManager renamed(rename_file.string());
    assert(renamed.save());  // the file in the layout save() writes, so its size is what a two-alias save needs
    const std::string rename_before = read_all(rename_file);
    ui::SettingsDialog rename_dialog(config, renamed, theme, ui::SettingsHooks{});
    auto* alias_table = find_named<QTableWidget>(rename_dialog, "Aliases");
    auto* edit_alias = find_labelled<QPushButton>(rename_dialog, "Edit Selected");
    assert(alias_table && edit_alias);
    CHECK_EQ(alias_table->item(0, 0)->text().toStdString(), std::string("a"));
    alias_table->setCurrentCell(0, 0);

    // Type the new name into the edit dialog and save it, then read the warning that follows.
    shown.clear();
    QTimer rename_answer;
    QObject::connect(&rename_answer, &QTimer::timeout, [&] {
        QWidget* modal = QApplication::activeModalWidget();
        if (auto* box = qobject_cast<QMessageBox*>(modal)) {
            shown = box->text();
            box->done(QMessageBox::Ok);
            return;
        }
        auto* editor = qobject_cast<ui::AliasEditDialog*>(modal);
        if (editor == nullptr) return;
        for (auto* field : editor->findChildren<QLineEdit*>()) {
            if (field->text() == "a") field->setText("a2");
        }
        editor->accept();
    });
    signal(SIGXFSZ, SIG_IGN);
    rlimit old_limit{};
    getrlimit(RLIMIT_FSIZE, &old_limit);
    rlimit limited = old_limit;
    limited.rlim_cur = rename_before.size() - 5;
    setrlimit(RLIMIT_FSIZE, &limited);
    rename_answer.start(10);
    edit_alias->click();
    rename_answer.stop();
    setrlimit(RLIMIT_FSIZE, &old_limit);
    signal(SIGXFSZ, SIG_DFL);
    assert(shown.contains("File too large"));
    CHECK_EQ(read_all(rename_file), rename_before);
    CHECK_EQ(alias_table->rowCount(), 2);
    CHECK_EQ(alias_table->item(0, 0)->text().toStdString(), std::string("a"));
    CHECK_EQ(alias_table->item(1, 0)->text().toStdString(), std::string("b"));

    fs::remove_all(dir);
    return 0;
}
