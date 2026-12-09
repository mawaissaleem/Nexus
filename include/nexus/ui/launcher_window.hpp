#pragma once

#include "nexus/core/config_manager.hpp"
#include "nexus/core/search_engine.hpp"
#include "nexus/ui/query_manager.hpp"
#include "nexus/ui/run_action.hpp"
#include "nexus/ui/theme.hpp"
#include <QPoint>
#include <QRect>
#include <QWidget>
#include <QLineEdit>
#include <QListWidget>
#include <QLabel>
#include <QPushButton>
#include <QGraphicsDropShadowEffect>
#include <QTimer>
#include <memory>

class QScreen;

namespace nexus::ui {

// Top-left of the launcher: centred horizontally in the screen's usable area (panels excluded), a quarter
// down from its top.
QPoint launcher_position(const QRect& available, int window_width);

class LauncherWindow : public QWidget {
    Q_OBJECT

public:
    explicit LauncherWindow(
        std::shared_ptr<core::SearchEngine> search_engine, ThemeController& theme, core::ConfigManager& config,
        ConfirmFn confirm = {},  // asked before results with `confirm` set; default is a yes/no QMessageBox
        core::ShellFailureFn on_shell_failure = {},  // told when a command started with `>` exits with an error
        QWidget* parent = nullptr);

    void toggle_launcher();
    void show_launcher();
    void hide_launcher();
    void open_settings();

signals:
    void settings_requested();  // the settings button / "settings" result; the application owns the dialog

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void changeEvent(QEvent* event) override;

private slots:
    void on_text_changed(const QString& text);
    void perform_search();
    void on_search_results(const std::vector<core::SearchResult>& results, const QString& query_text);
    void on_item_clicked(QListWidgetItem* item);
    void execute_selected();

private:
    void setup_ui();
    void apply_palette();
    void center_on_screen();
    void update_results(const std::vector<core::SearchResult>& results);
    void update_footer_hint();
    void fit_width();
    static QScreen* target_screen();
    void run_result(core::SearchResult res);  // by value: must outlive current_results_ changes
    void select_next_result();
    void select_prev_result();

    std::shared_ptr<core::SearchEngine> search_engine_;
    ThemeController& theme_;
    core::ConfigManager& config_;
    ConfirmFn confirm_;
    core::ShellFailureFn on_shell_failure_;
    QLineEdit* search_input_{nullptr};
    QListWidget* result_list_{nullptr};
    QWidget* container_{nullptr};
    QWidget* footer_{nullptr};
    QLabel* hint_label_{nullptr};
    QLabel* brand_label_{nullptr};
    QFrame* separator_{nullptr};
    QPushButton* settings_btn_{nullptr};
    QGraphicsDropShadowEffect* shadow_{nullptr};
    QTimer* debounce_timer_{nullptr};
    std::vector<core::SearchResult> current_results_;
    std::unique_ptr<QueryManager> query_manager_{nullptr};
};

}  // namespace nexus::ui
