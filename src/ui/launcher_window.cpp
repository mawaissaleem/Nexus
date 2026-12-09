#include "nexus/ui/launcher_window.hpp"
#include "nexus/ui/result_widget.hpp"
#include "nexus/ui/run_action.hpp"
#include "nexus/core/query.hpp"
#include "nexus/core/config_manager.hpp"
#include "nexus/utils/logger.hpp"
#include <QStringList>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QKeyEvent>
#include <QScreen>
#include <QWindow>
#include <QGuiApplication>
#include <QGraphicsDropShadowEffect>
#include <QAccessible>

namespace nexus::ui {

LauncherWindow::LauncherWindow(std::shared_ptr<core::SearchEngine> search_engine, ThemeController& theme,
                               core::ConfigManager& config, ConfirmFn confirm, core::ShellFailureFn on_shell_failure,
                               QWidget* parent)
    : QWidget(parent), search_engine_(std::move(search_engine)), theme_(theme), config_(config),
      confirm_(confirm ? std::move(confirm) : ConfirmFn(ask_yes_no)), on_shell_failure_(std::move(on_shell_failure)) {
    query_manager_ = std::make_unique<QueryManager>(search_engine_, this);
    connect(query_manager_.get(), &QueryManager::results_ready, this, &LauncherWindow::on_search_results);

    setup_ui();
    apply_palette();
    connect(&theme_, &ThemeController::palette_changed, this, &LauncherWindow::apply_palette);

    debounce_timer_ = new QTimer(this);
    debounce_timer_->setSingleShot(true);
    connect(debounce_timer_, &QTimer::timeout, this, &LauncherWindow::perform_search);
}

void LauncherWindow::setup_ui() {
    setWindowFlags(Qt::FramelessWindowHint | Qt::WindowStaysOnTopHint | Qt::Tool);
    setAttribute(Qt::WA_TranslucentBackground);

    auto* main_layout = new QVBoxLayout(this);
    main_layout->setContentsMargins(10, 10, 10, 10);

    // Main rounded container
    container_ = new QWidget(this);
    container_->setObjectName("container");

    // Drop shadow effect
    shadow_ = new QGraphicsDropShadowEffect(this);
    shadow_->setBlurRadius(28);
    shadow_->setOffset(0, 10);
    container_->setGraphicsEffect(shadow_);

    auto* container_layout = new QVBoxLayout(container_);
    container_layout->setContentsMargins(16, 14, 16, 12);
    container_layout->setSpacing(10);

    // 1. Search Bar Layout
    auto* search_layout = new QHBoxLayout();
    search_layout->setContentsMargins(6, 2, 6, 2);
    search_layout->setSpacing(10);

    QLabel* search_icon = new QLabel(container_);
    QIcon s_icon = QIcon::fromTheme("system-search");
    if (!s_icon.isNull()) {
        search_icon->setPixmap(s_icon.pixmap(22, 22));
    }
    search_layout->addWidget(search_icon);

    search_input_ = new QLineEdit(container_);
    search_input_->setPlaceholderText("Search applications, calc 125 * 37, or > commands...");
    search_input_->setAccessibleName("Search");
    search_input_->setAccessibleDescription(search_input_->placeholderText());
    search_input_->installEventFilter(this);
    connect(search_input_, &QLineEdit::textChanged, this, &LauncherWindow::on_text_changed);
    search_layout->addWidget(search_input_, 1);

    container_layout->addLayout(search_layout);

    // Separator line
    separator_ = new QFrame(container_);
    separator_->setFrameShape(QFrame::HLine);
    container_layout->addWidget(separator_);

    // 2. Results List
    result_list_ = new QListWidget(container_);
    // No focus on purpose: the search field keeps typing focus and drives the list with Up/Down.
    result_list_->setFocusPolicy(Qt::NoFocus);
    result_list_->setAccessibleName("Results");
    connect(result_list_, &QListWidget::itemClicked, this, &LauncherWindow::on_item_clicked);
    connect(result_list_, &QListWidget::currentRowChanged, this, [this](int row) {
        // The list never has focus, so Qt would not announce the new current row on its own.
        if (row >= 0 && QAccessible::isActive()) {
            QAccessibleEvent announce(result_list_, QAccessible::Focus);
            announce.setChild(row);
            QAccessible::updateAccessibility(&announce);
        }
        for (int i = 0; i < result_list_->count(); ++i) {
            auto* item = result_list_->item(i);
            auto* widget = qobject_cast<ResultWidget*>(result_list_->itemWidget(item));
            if (widget) {
                widget->set_selected(i == row);
            }
        }
    });

    container_layout->addWidget(result_list_);

    // 3. Footer hints
    footer_ = new QWidget(container_);
    auto* footer_layout = new QHBoxLayout(footer_);
    footer_layout->setContentsMargins(6, 4, 6, 2);

    hint_label_ = new QLabel(footer_);
    update_footer_hint();
    footer_layout->addWidget(hint_label_);

    footer_layout->addStretch();

    brand_label_ = new QLabel("Nexus Launcher", footer_);
    footer_layout->addWidget(brand_label_);

    settings_btn_ = new QPushButton("⚙ Settings", footer_);
    settings_btn_->setCursor(Qt::PointingHandCursor);
    connect(settings_btn_, &QPushButton::clicked, this, &LauncherWindow::open_settings);
    footer_layout->addWidget(settings_btn_);

    container_layout->addWidget(footer_);

    main_layout->addWidget(container_);

    // Initial empty list state
    result_list_->hide();
    adjustSize();
}

void LauncherWindow::apply_palette() {
    const Palette& p = theme_.palette();
    container_->setStyleSheet("#container {"
                              "  background-color: " +
                              p.container_bg +
                              ";"
                              "  border: 1px solid " +
                              p.overlay("0.16") +
                              ";"
                              "  border-radius: 14px;"
                              "}");
    shadow_->setColor(p.shadow);
    search_input_->setStyleSheet("QLineEdit {"
                                 "  background: transparent;"
                                 "  border: none;"
                                 "  color: " +
                                 p.text_strong +
                                 ";"
                                 "  font-size: " +
                                 font_size(18) +
                                 ";"
                                 "  font-weight: 500;"
                                 "  padding: 4px;"
                                 "  selection-background-color: " +
                                 p.accent +
                                 ";"
                                 "}");
    separator_->setStyleSheet("background-color: " + p.overlay("0.08") + "; max-height: 1px;");
    result_list_->setStyleSheet("QListWidget {"
                                "  background: transparent;"
                                "  border: none;"
                                "  outline: none;"
                                "}"
                                "QListWidget::item {"
                                "  border-radius: 8px;"
                                "  padding: 0px;"
                                "}"
                                "QListWidget::item:selected {"
                                "  background: transparent;"
                                "}"
                                "QScrollBar:vertical {"
                                "  border: none;"
                                "  background: transparent;"
                                "  width: 6px;"
                                "  margin: 0px;"
                                "}"
                                "QScrollBar::handle:vertical {"
                                "  background: " +
                                p.overlay("0.2") +
                                ";"
                                "  min-height: 20px;"
                                "  border-radius: 3px;"
                                "}"
                                "QScrollBar::add-line:vertical, QScrollBar::sub-line:vertical {"
                                "  height: 0px;"
                                "}");
    hint_label_->setStyleSheet("color: " + p.hint + "; font-size: " + font_size(11) + "; font-weight: 500;");
    brand_label_->setStyleSheet("color: " + p.brand + "; font-size: " + font_size(11) + "; font-weight: 600;");
    settings_btn_->setStyleSheet("QPushButton {"
                                 "  background: transparent;"
                                 "  color: " +
                                 p.hint +
                                 ";"
                                 "  border: none;"
                                 "  font-size: " +
                                 font_size(11) +
                                 ";"
                                 "  font-weight: 600;"
                                 "  padding: 2px 6px;"
                                 "  border-radius: 4px;"
                                 "}"
                                 "QPushButton:hover {"
                                 "  color: " +
                                 p.accent +
                                 ";"
                                 "  background: " +
                                 p.overlay("0.05") +
                                 ";"
                                 "}");
    for (int i = 0; i < result_list_->count(); ++i) {
        if (auto* widget = qobject_cast<ResultWidget*>(result_list_->itemWidget(result_list_->item(i)))) {
            widget->set_palette(p);
        }
    }
    fit_width();
}

void LauncherWindow::fit_width() {
    // Design width at normal fonts; larger desktop fonts widen the window so the footer is not clipped.
    constexpr int kDesignWidth = 680;
    ensurePolished();
    const int wanted = std::max(kDesignWidth, minimumSizeHint().width());
    // Wider than the screen would push the window off its left edge; a clipped footer is the lesser harm.
    const QScreen* screen = target_screen();
    const int available = screen ? screen->availableGeometry().width() : wanted;
    setFixedWidth(std::min(wanted, available));
}

QScreen* LauncherWindow::target_screen() {
    // The screen under the cursor is where the user is working.
    QScreen* screen = QGuiApplication::screenAt(QCursor::pos());
    return screen ? screen : QGuiApplication::primaryScreen();
}

QPoint launcher_position(const QRect& available, int window_width) {
    const int x = available.x() + (available.width() - window_width) / 2;
    const int y = available.y() + available.height() / 4;
    return {x, y};
}

void LauncherWindow::center_on_screen() {
    QScreen* screen = target_screen();
    if (!screen) return;

    // Width is re-fitted for this screen: it may differ from the one used at construction.
    fit_width();
    // Update screen and geometry
    if (windowHandle()) {
        windowHandle()->setScreen(screen);
    }
    move(launcher_position(screen->availableGeometry(), width()));
}

void LauncherWindow::show_launcher() {
    update_footer_hint();
    center_on_screen();
    show();
    raise();
    activateWindow();
    setWindowState((windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
    search_input_->setFocus(Qt::OtherFocusReason);
    search_input_->selectAll();

    // Trigger initial search if there is text
    if (!search_input_->text().trimmed().isEmpty()) {
        perform_search();
    }
}

void LauncherWindow::hide_launcher() {
    if (query_manager_) {
        query_manager_->cancel_all();
    }
    debounce_timer_->stop();  // a pending search must not refill results after hiding (or under a confirm dialog)
    hide();
}

void LauncherWindow::toggle_launcher() {
    if (isVisible() && isActiveWindow()) {
        hide_launcher();
    } else {
        show_launcher();
    }
}

void LauncherWindow::on_text_changed(const QString& /*text*/) {
    debounce_timer_->start(25);  // 25 ms debounce
}

void LauncherWindow::perform_search() {
    // Only leading space is dropped: a trailing one lets a bare "web " reach its prefix owner.
    QString q_str = search_input_->text();
    if (q_str.trimmed().isEmpty()) {
        if (query_manager_) {
            query_manager_->cancel_all();
        }
        result_list_->clear();
        result_list_->hide();
        current_results_.clear();
        adjustSize();
        return;
    }

    query_manager_->search(q_str, static_cast<size_t>(config_.get_result_count()));
}

void LauncherWindow::on_search_results(const std::vector<core::SearchResult>& results, const QString& query_text) {
    if (search_input_->text().trimmed().isEmpty()) {
        return;
    }

    auto final_results = results;
    QString lower = query_text.trimmed().toLower();
    static const QStringList settings_words = {"settings", "setting", "config", "preferences", "prefs"};
    if (settings_words.contains(lower)) {
        core::SearchResult settings_res;
        settings_res.title = "Nexus Settings";
        settings_res.subtitle = "Manage aliases, search directories, navigation, theme, and search options";
        settings_res.provider_id = "settings";
        settings_res.icon = "preferences-system";
        settings_res.score = 3000.0;
        settings_res.action_kind = core::ActionKind::Internal;
        final_results.insert(final_results.begin(), settings_res);
    }

    update_results(final_results);
}

void LauncherWindow::update_results(const std::vector<core::SearchResult>& results) {
    result_list_->clear();
    current_results_ = results;

    if (results.empty()) {
        result_list_->hide();
        adjustSize();
        return;
    }

    for (const auto& res : results) {
        auto* item = new QListWidgetItem(result_list_);
        auto* widget = new ResultWidget(res, theme_.palette(), result_list_);
        item->setSizeHint(widget->sizeHint());
        item->setData(Qt::AccessibleTextRole, widget->accessibleName());
        item->setData(Qt::AccessibleDescriptionRole, widget->accessibleDescription());
        result_list_->addItem(item);
        result_list_->setItemWidget(item, widget);
    }

    // Row height follows the font, so add up the real rows instead of assuming one size.
    const int visible_items = std::min<int>(results.size(), 6);
    int list_height = 0;
    for (int i = 0; i < visible_items; ++i) {
        list_height += result_list_->item(i)->sizeHint().height();
    }
    result_list_->setFixedHeight(list_height);
    result_list_->show();

    result_list_->setCurrentRow(0);
    for (int i = 0; i < result_list_->count(); ++i) {
        auto* item = result_list_->item(i);
        auto* widget = qobject_cast<ResultWidget*>(result_list_->itemWidget(item));
        if (widget) {
            widget->set_selected(i == 0);
        }
    }
    adjustSize();
}

// "settings" is a launcher-owned result, not a provider's; everything else goes through the core dispatcher.
void LauncherWindow::run_result(core::SearchResult res) {
    if (res.provider_id == "settings") {
        open_settings();
        return;
    }
    // The window is already hidden here; on "no" it simply stays hidden, like Esc.
    if (!run_action(res, search_engine_->providers(), confirm_, on_shell_failure_)) {
        NEXUS_LOG_INFO("Declined: " + res.title);
    }
}

void LauncherWindow::execute_selected() {
    int row = result_list_->currentRow();
    if (row >= 0 && row < static_cast<int>(current_results_.size())) {
        hide_launcher();
        run_result(
            current_results_[row]);  // copied: a modal confirm runs an event loop that may replace current_results_
    }
}

void LauncherWindow::on_item_clicked(QListWidgetItem* item) {
    int row = result_list_->row(item);
    if (row >= 0 && row < static_cast<int>(current_results_.size())) {
        hide_launcher();
        run_result(
            current_results_[row]);  // copied: a modal confirm runs an event loop that may replace current_results_
    }
}

void LauncherWindow::update_footer_hint() {
    if (!hint_label_) return;
    if (config_.is_ctrl_np_navigation_enabled()) {
        hint_label_->setText("↑↓ or Ctrl+N/P Navigate   •   ↵ Launch   •   Esc Close");
    } else {
        hint_label_->setText("↑↓ Navigate   •   ↵ Launch   •   Esc Close");
    }
    fit_width();
}

void LauncherWindow::select_next_result() {
    if (result_list_->count() > 0) {
        int next_row = std::min(result_list_->currentRow() + 1, result_list_->count() - 1);
        result_list_->setCurrentRow(next_row);
    }
}

void LauncherWindow::select_prev_result() {
    if (result_list_->count() > 0) {
        int prev_row = std::max(result_list_->currentRow() - 1, 0);
        result_list_->setCurrentRow(prev_row);
    }
}

bool LauncherWindow::eventFilter(QObject* watched, QEvent* event) {
    if (watched == search_input_ && event->type() == QEvent::KeyPress) {
        auto* keyEvent = static_cast<QKeyEvent*>(event);
        bool ctrl_np_enabled = config_.is_ctrl_np_navigation_enabled();
        bool is_ctrl = (keyEvent->modifiers() == Qt::ControlModifier);

        bool is_next =
            (keyEvent->key() == Qt::Key_Down) || (ctrl_np_enabled && is_ctrl && keyEvent->key() == Qt::Key_N);
        bool is_prev = (keyEvent->key() == Qt::Key_Up) || (ctrl_np_enabled && is_ctrl && keyEvent->key() == Qt::Key_P);

        if (is_next) {
            select_next_result();
            return true;
        } else if (is_prev) {
            select_prev_result();
            return true;
        } else if (keyEvent->key() == Qt::Key_Return || keyEvent->key() == Qt::Key_Enter) {
            execute_selected();
            return true;
        } else if (keyEvent->key() == Qt::Key_Escape) {
            hide_launcher();
            return true;
        }
    }
    return QWidget::eventFilter(watched, event);
}

void LauncherWindow::keyPressEvent(QKeyEvent* event) {
    if (event->key() == Qt::Key_Escape) {
        hide_launcher();
    } else {
        bool ctrl_np_enabled = config_.is_ctrl_np_navigation_enabled();
        bool is_ctrl = (event->modifiers() == Qt::ControlModifier);
        if (event->key() == Qt::Key_Down || (ctrl_np_enabled && is_ctrl && event->key() == Qt::Key_N)) {
            select_next_result();
            event->accept();
            return;
        } else if (event->key() == Qt::Key_Up || (ctrl_np_enabled && is_ctrl && event->key() == Qt::Key_P)) {
            select_prev_result();
            event->accept();
            return;
        } else if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            execute_selected();
            event->accept();
            return;
        }
        QWidget::keyPressEvent(event);
    }
}

void LauncherWindow::changeEvent(QEvent* event) {
    if (event->type() == QEvent::ActivationChange) {
        if (!isActiveWindow() && isVisible()) {
            hide_launcher();
        }
    }
    QWidget::changeEvent(event);
}

void LauncherWindow::open_settings() {
    hide_launcher();
    emit settings_requested();
}

}  // namespace nexus::ui
