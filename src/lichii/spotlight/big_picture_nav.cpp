// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <limits>

#include <QAbstractButton>
#include <QAbstractItemView>
#include <QAbstractSlider>
#include <QApplication>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialog>
#include <QKeyEvent>
#include <QLineEdit>
#include <QListView>
#include <QMenu>
#include <QPlainTextEdit>
#include <QScopedValueRollback>
#include <QScrollArea>
#include <QScrollBar>
#include <QTextEdit>
#include <QTreeView>

#include "lichii/spotlight/big_picture_boot.h"
#include "lichii/spotlight/big_picture_nav.h"
#include "lichii/spotlight/widgets.h"

namespace Spotlight {

namespace {

bool IsFocusableControl(const QWidget* widget) {
    if (widget == nullptr || !widget->isVisible() || !widget->isEnabled()) {
        return false;
    }
    if ((widget->focusPolicy() & Qt::TabFocus) == 0 &&
        widget->focusPolicy() != Qt::StrongFocus) {
        return false;
    }
    if (widget->width() <= 0 || widget->height() <= 0) {
        return false;
    }
    if (qobject_cast<const QScrollBar*>(widget) != nullptr) {
        return false;
    }
    if (const auto* parent_view = qobject_cast<const QAbstractItemView*>(widget->parentWidget());
        parent_view != nullptr && parent_view->viewport() == widget) {
        return false;
    }
    if (const auto* parent_scroll = qobject_cast<const QScrollArea*>(widget->parentWidget());
        parent_scroll != nullptr && parent_scroll->viewport() == widget) {
        return false;
    }
    return qobject_cast<const QAbstractButton*>(widget) != nullptr ||
           qobject_cast<const QLineEdit*>(widget) != nullptr ||
           qobject_cast<const QComboBox*>(widget) != nullptr ||
           qobject_cast<const QAbstractSlider*>(widget) != nullptr ||
           qobject_cast<const QAbstractItemView*>(widget) != nullptr ||
           qobject_cast<const SegmentedControl*>(widget) != nullptr ||
           qobject_cast<const QPlainTextEdit*>(widget) != nullptr ||
           qobject_cast<const QTextEdit*>(widget) != nullptr;
}

bool IsDirectional(ControllerNavAction action) {
    return action == ControllerNavAction::Up || action == ControllerNavAction::Down ||
           action == ControllerNavAction::Left || action == ControllerNavAction::Right;
}

Qt::Key KeyFromAction(ControllerNavAction action) {
    switch (action) {
    case ControllerNavAction::Up:
        return Qt::Key_Up;
    case ControllerNavAction::Down:
        return Qt::Key_Down;
    case ControllerNavAction::Left:
        return Qt::Key_Left;
    case ControllerNavAction::Right:
        return Qt::Key_Right;
    case ControllerNavAction::Confirm:
        return Qt::Key_Return;
    case ControllerNavAction::Back:
        return Qt::Key_Escape;
    default:
        return Qt::Key_unknown;
    }
}

QPoint CenterInWindow(const QWidget* widget) {
    return widget->mapToGlobal(widget->rect().center());
}

QRect RectInGlobal(const QWidget* widget) {
    return QRect(widget->mapToGlobal(QPoint(0, 0)), widget->size());
}

QRect AnchorRectForSpatialSource(const QWidget* widget) {
    if (const auto* view = qobject_cast<const QAbstractItemView*>(widget);
        view != nullptr && view->viewport() != nullptr) {
        const QModelIndex idx = view->currentIndex();
        if (idx.isValid()) {
            const QRect item_rect = view->visualRect(idx);
            if (item_rect.isValid() && !item_rect.isEmpty() &&
                view->viewport()->rect().intersects(item_rect)) {
                return QRect(view->viewport()->mapToGlobal(item_rect.topLeft()), item_rect.size());
            }
        }
    }
    return RectInGlobal(widget);
}

bool IsTextInput(const QWidget* widget) {
    return qobject_cast<const QLineEdit*>(widget) != nullptr ||
           qobject_cast<const QTextEdit*>(widget) != nullptr ||
           qobject_cast<const QPlainTextEdit*>(widget) != nullptr;
}

QWidget* FindVisibleOverlay(QWidget* root) {
    if (root == nullptr) {
        return nullptr;
    }
    for (const auto& name :
         {QStringLiteral("spotlightInGameMenu"), QStringLiteral("spotlightBigPictureMenu")}) {
        const auto overlays = root->findChildren<QWidget*>(name);
        for (auto* overlay : overlays) {
            if (overlay != nullptr && overlay->isVisible()) {
                return overlay;
            }
        }
    }
    return nullptr;
}

BigPictureBootOverlay* FindVisibleBootOverlay(QWidget* root) {
    if (root == nullptr) {
        return nullptr;
    }
    auto* boot = root->findChild<BigPictureBootOverlay*>(QStringLiteral("spotlightBigPictureBoot"));
    if (boot != nullptr && boot->isVisible() && boot->IsRunning()) {
        return boot;
    }
    return nullptr;
}

bool HasLocalControllerNav(const QWidget* widget) {
    for (const QWidget* cur = widget; cur != nullptr; cur = cur->parentWidget()) {
        if (cur->property("ownsControllerNavigation").toBool()) {
            return true;
        }
    }
    return false;
}

bool IsSettingsSurface(const QWidget* root) {
    if (root == nullptr) {
        return false;
    }
    if (root->objectName() == QStringLiteral("spotlightSettingsPage")) {
        return true;
    }
    return root->findChild<QWidget*>(QStringLiteral("spotlightSettingsPage")) != nullptr;
}

QWidget* FindBestFocusableInside(QWidget* container) {
    if (container == nullptr) {
        return nullptr;
    }
    if (IsFocusableControl(container)) {
        return container;
    }
    const auto controls = BigPictureNav::CollectFocusableWidgets(container);
    return controls.isEmpty() ? nullptr : controls.first();
}

} // namespace

BigPictureNav::BigPictureNav(QWidget* root, QObject* parent)
    : QObject(parent), main_window(root) {}

BigPictureNav::~BigPictureNav() {
    SetEnabled(false);
}

void BigPictureNav::SetEnabled(bool on) {
    if (enabled == on) {
        return;
    }
    enabled = on;
    if (enabled) {
        qApp->installEventFilter(this);
        RefreshCues();
    } else {
        qApp->removeEventFilter(this);
        focus_stack.clear();
    }
}

void BigPictureNav::SetGameplayActive(bool active) {
    gameplay_active = active;
}

void BigPictureNav::SetGameplayActiveCallback(std::function<bool()> callback) {
    gameplay_active_fn = std::move(callback);
}

bool BigPictureNav::IsGameplayActive() const {
    return gameplay_active_fn ? gameplay_active_fn() : gameplay_active;
}

void BigPictureNav::SetCueBar(BigPictureCueBar* bar) {
    cue_bar = bar;
    if (enabled) {
        RefreshCues();
    }
}

void BigPictureNav::SetDefaultFocusTarget(QWidget* target) {
    default_target = target;
}

void BigPictureNav::SendSyntheticKey(QWidget* target, Qt::Key key) {
    if (target == nullptr || key == Qt::Key_unknown) {
        return;
    }
    QScopedValueRollback<bool> guard(dispatching_synthetic, true);
    QKeyEvent press(QEvent::KeyPress, key, Qt::NoModifier);
    QCoreApplication::sendEvent(target, &press);
    QKeyEvent release(QEvent::KeyRelease, key, Qt::NoModifier);
    QCoreApplication::sendEvent(target, &release);
}

void BigPictureNav::MarkKeyboardFocus(QWidget* widget) {
    if (widget == nullptr) {
        return;
    }
    if (QWidget* win = widget->window()) {
        win->setAttribute(Qt::WA_KeyboardFocusChange, true);
    }
    widget->setFocus(Qt::TabFocusReason);
    widget->update();
}

void BigPictureNav::EnsureWidgetVisible(QWidget* widget) {
    if (widget == nullptr) {
        return;
    }
    for (QWidget* parent = widget->parentWidget(); parent != nullptr;
         parent = parent->parentWidget()) {
        if (auto* area = qobject_cast<QScrollArea*>(parent)) {
            area->ensureWidgetVisible(widget, 36, 48);
        }
    }
}

void BigPictureNav::FocusWidget(QWidget* widget) {
    if (widget == nullptr || !widget->isVisible() || !widget->isEnabled()) {
        return;
    }
    EnsureWidgetVisible(widget);
    MarkKeyboardFocus(widget);
    if (auto* view = qobject_cast<QAbstractItemView*>(widget)) {
        if (view->model() != nullptr && view->model()->rowCount() > 0 &&
            !view->currentIndex().isValid()) {
            const QModelIndex first = view->model()->index(0, 0);
            view->setCurrentIndex(first);
            view->scrollTo(first, QAbstractItemView::PositionAtCenter);
        }
    }
    RefreshCues();
}

void BigPictureNav::PushFocusRestore(QWidget* widget) {
    QWidget* target = widget != nullptr ? widget : QApplication::focusWidget();
    if (target == nullptr) {
        return;
    }
    focus_stack.removeAll(QPointer<QWidget>(target));
    focus_stack.push_back(target);
    if (focus_stack.size() > 16) {
        focus_stack.removeFirst();
    }
}

void BigPictureNav::RestoreFocus() {
    while (!focus_stack.isEmpty()) {
        QPointer<QWidget> candidate = focus_stack.takeLast();
        if (candidate != nullptr && candidate->isVisible() && candidate->isEnabled()) {
            FocusWidget(candidate);
            return;
        }
    }
    FocusInitial();
}

void BigPictureNav::FocusInitial() {
    if (QWidget* root = ActiveRoot(); root != nullptr && root != main_window) {
        if (QWidget* target = FindBestFocusableInside(root)) {
            FocusWidget(target);
            return;
        }
    }
    if (default_target != nullptr && default_target->isVisible() && default_target->isEnabled()) {
        if (QWidget* target = FindBestFocusableInside(default_target)) {
            FocusWidget(target);
            return;
        }
    }
    if (main_window != nullptr) {
        if (QWidget* target = FindBestFocusableInside(main_window)) {
            FocusWidget(target);
        }
    }
}

QWidget* BigPictureNav::ActiveRoot() const {
    if (QWidget* popup = QApplication::activePopupWidget(); popup != nullptr && popup->isVisible()) {
        return popup;
    }
    if (QWidget* modal = QApplication::activeModalWidget(); modal != nullptr && modal->isVisible()) {
        return modal;
    }
    if (QWidget* overlay = FindVisibleOverlay(main_window); overlay != nullptr) {
        return overlay;
    }
    if (QWidget* active = QApplication::activeWindow(); active != nullptr && active->isVisible()) {
        if (QWidget* overlay = FindVisibleOverlay(active); overlay != nullptr) {
            return overlay;
        }
        return active;
    }
    return main_window;
}

QList<QWidget*> BigPictureNav::CollectFocusableWidgets(QWidget* root) {
    QList<QWidget*> result;
    if (root == nullptr) {
        return result;
    }
    const auto children = root->findChildren<QWidget*>();
    result.reserve(children.size());
    for (QWidget* child : children) {
        if (!IsFocusableControl(child)) {
            continue;
        }
        if (auto* parent_menu = qobject_cast<QMenu*>(child->window());
            parent_menu != nullptr && root != parent_menu) {
            continue;
        }
        result.push_back(child);
    }
    return result;
}

QWidget* BigPictureNav::FindSpatialNeighbor(QWidget* root, QWidget* current,
                                            ControllerNavAction direction) {
    if (root == nullptr || !IsDirectional(direction)) {
        return nullptr;
    }
    const QList<QWidget*> candidates = CollectFocusableWidgets(root);
    if (candidates.isEmpty()) {
        return nullptr;
    }
    if (current == nullptr || !candidates.contains(current)) {
        return candidates.first();
    }

    const QRect src = AnchorRectForSpatialSource(current);
    const QPoint src_center = src.center();
    QWidget* best = nullptr;
    double best_score = std::numeric_limits<double>::max();

    for (QWidget* candidate : candidates) {
        if (candidate == current) {
            continue;
        }
        const QRect dst = RectInGlobal(candidate);
        const QPoint dst_center = CenterInWindow(candidate);
        const double dx = dst_center.x() - src_center.x();
        const double dy = dst_center.y() - src_center.y();

        double primary = 0.0;
        double secondary = 0.0;
        bool overlaps_cross_axis = false;

        switch (direction) {
        case ControllerNavAction::Right:
            if (dx <= 2.0) {
                continue;
            }
            primary = dx;
            secondary = std::abs(dy);
            overlaps_cross_axis = dst.bottom() >= src.top() && dst.top() <= src.bottom();
            break;
        case ControllerNavAction::Left:
            if (dx >= -2.0) {
                continue;
            }
            primary = -dx;
            secondary = std::abs(dy);
            overlaps_cross_axis = dst.bottom() >= src.top() && dst.top() <= src.bottom();
            break;
        case ControllerNavAction::Down:
            if (dy <= 2.0) {
                continue;
            }
            primary = dy;
            secondary = std::abs(dx);
            overlaps_cross_axis = dst.right() >= src.left() && dst.left() <= src.right();
            break;
        case ControllerNavAction::Up:
            if (dy >= -2.0) {
                continue;
            }
            primary = -dy;
            secondary = std::abs(dx);
            overlaps_cross_axis = dst.right() >= src.left() && dst.left() <= src.right();
            break;
        default:
            continue;
        }

        const double weight = overlaps_cross_axis ? 1.15 : 2.6;
        const double score = primary + secondary * weight;
        if (score < best_score) {
            best_score = score;
            best = candidate;
        }
    }
    return best;
}

bool BigPictureNav::IsItemViewAtBoundary(QWidget* view_widget, ControllerNavAction direction) {
    auto* view = qobject_cast<QAbstractItemView*>(view_widget);
    if (view == nullptr || view->model() == nullptr) {
        return true;
    }
    const QModelIndex current = view->currentIndex();
    if (!current.isValid()) {
        return true;
    }

    if (auto* list_view = qobject_cast<QListView*>(view)) {
        const bool single_row_carousel =
            !list_view->isWrapping() && list_view->flow() == QListView::LeftToRight;
        if (single_row_carousel) {
            if (direction == ControllerNavAction::Up || direction == ControllerNavAction::Down) {
                return true;
            }
            if (direction == ControllerNavAction::Left) {
                return current.row() <= 0;
            }
            if (direction == ControllerNavAction::Right) {
                return current.row() >= view->model()->rowCount() - 1;
            }
        }
    }

    const QRect rect = view->visualRect(current);
    if (!rect.isValid()) {
        return false;
    }
    const int rows = view->model()->rowCount();
    if (direction == ControllerNavAction::Up) {
        for (int r = 0; r < rows; ++r) {
            const QRect other = view->visualRect(view->model()->index(r, 0));
            if (other.isValid() && other.center().y() < rect.top() - 4) {
                return false;
            }
        }
        return true;
    }
    if (direction == ControllerNavAction::Down) {
        for (int r = 0; r < rows; ++r) {
            const QRect other = view->visualRect(view->model()->index(r, 0));
            if (other.isValid() && other.center().y() > rect.bottom() + 4) {
                return false;
            }
        }
        return true;
    }
    if (direction == ControllerNavAction::Left) {
        return current.row() <= 0;
    }
    if (direction == ControllerNavAction::Right) {
        return current.row() >= rows - 1;
    }
    return false;
}

bool BigPictureNav::HandleMenuAction(QMenu* menu, ControllerNavAction action) {
    if (menu == nullptr) {
        return false;
    }
    const auto actions = menu->actions();
    QList<QAction*> enabled_actions;
    for (QAction* act : actions) {
        if (act != nullptr && act->isVisible() && act->isEnabled() && !act->isSeparator()) {
            enabled_actions.push_back(act);
        }
    }
    switch (action) {
    case ControllerNavAction::Up:
    case ControllerNavAction::Down: {
        if (enabled_actions.isEmpty()) {
            return true;
        }
        const int idx = enabled_actions.indexOf(menu->activeAction());
        const int delta = action == ControllerNavAction::Down ? 1 : -1;
        const int next = idx < 0 ? (delta > 0 ? 0 : enabled_actions.size() - 1)
                                 : (idx + delta + enabled_actions.size()) % enabled_actions.size();
        menu->setActiveAction(enabled_actions[next]);
        return true;
    }
    case ControllerNavAction::Right: {
        QAction* active = menu->activeAction();
        if (active != nullptr && active->menu() != nullptr) {
            QMenu* sub = active->menu();
            const QRect act_rect = menu->actionGeometry(active);
            sub->popup(menu->mapToGlobal(act_rect.topRight()));
            const auto sub_actions = sub->actions();
            for (QAction* sub_act : sub_actions) {
                if (sub_act != nullptr && sub_act->isVisible() && sub_act->isEnabled() &&
                    !sub_act->isSeparator()) {
                    sub->setActiveAction(sub_act);
                    break;
                }
            }
        }
        return true;
    }
    case ControllerNavAction::Left:
    case ControllerNavAction::Back: {
        menu->close();
        RestoreFocus();
        return true;
    }
    case ControllerNavAction::Confirm: {
        QAction* active = menu->activeAction();
        if (active == nullptr && !enabled_actions.isEmpty()) {
            active = enabled_actions.first();
            menu->setActiveAction(active);
        }
        if (active != nullptr) {
            if (active->menu() != nullptr) {
                return HandleMenuAction(menu, ControllerNavAction::Right);
            }
            menu->close();
            active->trigger();
            RestoreFocus();
        }
        return true;
    }
    default:
        return true;
    }
}

bool BigPictureNav::HandleItemViewAction(QWidget* view_widget, ControllerNavAction action) {
    auto* view = qobject_cast<QAbstractItemView*>(view_widget);
    if (view == nullptr) {
        return false;
    }
    if (action == ControllerNavAction::Confirm) {
        const QModelIndex current = view->currentIndex();
        if (current.isValid()) {
            SendSyntheticKey(view, Qt::Key_Return);
            return true;
        }
        return false;
    }
    if (IsDirectional(action)) {
        if (IsItemViewAtBoundary(view, action)) {
            return false;
        }
        if (auto* list_view = qobject_cast<QListView*>(view);
            list_view != nullptr && !list_view->isWrapping() &&
            list_view->flow() == QListView::LeftToRight) {
            const int delta = action == ControllerNavAction::Right ? 1 : -1;
            const int next_row =
                std::clamp(view->currentIndex().row() + delta, 0, view->model()->rowCount() - 1);
            const QModelIndex next = view->model()->index(next_row, 0);
            if (next.isValid()) {
                view->setCurrentIndex(next);
                view->scrollTo(next, QAbstractItemView::PositionAtCenter);
                return true;
            }
        }
        SendSyntheticKey(view, KeyFromAction(action));
        if (view->currentIndex().isValid()) {
            view->scrollTo(view->currentIndex(), QAbstractItemView::EnsureVisible);
        }
        return true;
    }
    return false;
}

bool BigPictureNav::HandlePageStep(QWidget* root, int delta) {
    if (root == nullptr) {
        return false;
    }
    QList<QAbstractButton*> category_buttons;
    const auto buttons = root->findChildren<QAbstractButton*>();
    for (auto* button : buttons) {
        if (button != nullptr && button->isVisible() && button->isEnabled() &&
            button->property("bigPictureCategoryButton").toBool()) {
            category_buttons.push_back(button);
        }
    }
    if (!category_buttons.isEmpty()) {
        int current = -1;
        for (int i = 0; i < category_buttons.size(); ++i) {
            if (category_buttons[i]->isChecked()) {
                current = i;
                break;
            }
        }
        const int next =
            current < 0
                ? 0
                : (current + delta + category_buttons.size()) % category_buttons.size();
        category_buttons[next]->click();
        FocusWidget(category_buttons[next]);
        return true;
    }
    if (root == main_window) {
        emit CyclePlatformRequested(delta);
        return true;
    }
    return false;
}

bool BigPictureNav::HandleBack(QWidget* root, QWidget* focused) {
    if (auto* combo = qobject_cast<QComboBox*>(focused);
        combo != nullptr && combo->view() != nullptr && combo->view()->isVisible()) {
        combo->hidePopup();
        return true;
    }
    if (auto* edit = qobject_cast<QLineEdit*>(focused)) {
        if (!edit->text().isEmpty()) {
            edit->clear();
            return true;
        }
        if (QWidget* pill = edit->parentWidget();
            pill != nullptr && pill->objectName() == QStringLiteral("spotlightBigPictureSearch")) {
            pill->hide();
        }
        RestoreFocus();
        return true;
    }
    if (root != nullptr &&
        (root->objectName() == QStringLiteral("spotlightInGameMenu") ||
         root->objectName() == QStringLiteral("spotlightBigPictureMenu"))) {
        SendSyntheticKey(root, Qt::Key_Escape);
        return true;
    }
    if (auto* dialog = qobject_cast<QDialog*>(root)) {
        dialog->reject();
        RestoreFocus();
        return true;
    }
    if (root != nullptr && root != main_window) {
        SendSyntheticKey(root, Qt::Key_Escape);
        return true;
    }
    if (default_target != nullptr && default_target->isVisible() && focused != default_target &&
        !default_target->isAncestorOf(focused)) {
        FocusInitial();
        return true;
    }
    return false;
}

bool BigPictureNav::HandleFocusedWidgetAction(QWidget* root, QWidget* focused,
                                              ControllerNavAction action) {
    if (focused == nullptr) {
        return false;
    }
    if (auto* slider = qobject_cast<QAbstractSlider*>(focused)) {
        if (action == ControllerNavAction::Left || action == ControllerNavAction::Right) {
            const int step = std::max(slider->singleStep(),
                                      (slider->maximum() - slider->minimum()) / 20);
            const int delta = action == ControllerNavAction::Right ? step : -step;
            slider->setValue(std::clamp(slider->value() + delta, slider->minimum(),
                                        slider->maximum()));
            return true;
        }
    }
    if (auto* segments = qobject_cast<SegmentedControl*>(focused)) {
        if (action == ControllerNavAction::Left || action == ControllerNavAction::Right) {
            const int step = action == ControllerNavAction::Right ? 1 : -1;
            if (segments->CanStep(step)) {
                SendSyntheticKey(segments, KeyFromAction(action));
                return true;
            }
        }
    }
    if (auto* combo = qobject_cast<QComboBox*>(focused)) {
        if (action == ControllerNavAction::Confirm) {
            combo->showPopup();
            return true;
        }
        if (action == ControllerNavAction::Left || action == ControllerNavAction::Right) {
            if (combo->count() > 0) {
                const int next =
                    (combo->currentIndex() + (action == ControllerNavAction::Right ? 1 : -1) +
                     combo->count()) %
                    combo->count();
                combo->setCurrentIndex(next);
            }
            return true;
        }
    }
    if (auto* button = qobject_cast<QAbstractButton*>(focused)) {
        if (action == ControllerNavAction::Confirm) {
            PushFocusRestore(button);
            button->click();
            return true;
        }
    }
    if (qobject_cast<QAbstractItemView*>(focused) != nullptr) {
        if (HandleItemViewAction(focused, action)) {
            return true;
        }
    }
    if (IsDirectional(action)) {
        if (QWidget* next = FindSpatialNeighbor(root, focused, action)) {
            FocusWidget(next);
            return true;
        }
    }
    return false;
}

bool BigPictureNav::HandleAction(ControllerNavAction action) {
    if (!enabled) {
        return false;
    }

    if (action == ControllerNavAction::Guide) {
        if (auto* modal = QApplication::activeModalWidget();
            modal != nullptr && modal->isVisible() && HasLocalControllerNav(modal)) {
            return false;
        }
        emit GuideRequested();
        RefreshCues();
        return true;
    }

    if (IsGameplayActive()) {
        return false;
    }

    if (auto* boot = FindVisibleBootOverlay(main_window)) {
        switch (action) {
        case ControllerNavAction::Confirm:
        case ControllerNavAction::Back:
        case ControllerNavAction::ContextMenu:
        case ControllerNavAction::Search:
        case ControllerNavAction::Settings:
        case ControllerNavAction::ExitBigPicture:
            boot->Skip();
            break;
        default:
            break;
        }
        return true;
    }

    if (auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
        menu != nullptr && menu->isVisible()) {
        return HandleMenuAction(menu, action);
    }

    QWidget* root = ActiveRoot();
    if (root == nullptr || HasLocalControllerNav(root)) {
        return false;
    }

    QWidget* focused = QApplication::focusWidget();
    if (focused == nullptr || !root->isAncestorOf(focused)) {
        if (focused != root) {
            focused = nullptr;
        }
    }

    if (action == ControllerNavAction::PagePrev) {
        return HandlePageStep(root, -1);
    }
    if (action == ControllerNavAction::PageNext) {
        return HandlePageStep(root, 1);
    }
    if (action == ControllerNavAction::Search && root == main_window) {
        PushFocusRestore(focused);
        emit OpenSearchRequested();
        RefreshCues();
        return true;
    }
    if (action == ControllerNavAction::ContextMenu && root == main_window) {
        PushFocusRestore(focused);
        emit ContextMenuRequested();
        return true;
    }
    if (action == ControllerNavAction::Settings && root == main_window) {
        PushFocusRestore(focused);
        emit OpenSettingsRequested();
        return true;
    }
    if (action == ControllerNavAction::ExitBigPicture && root == main_window) {
        emit ExitBigPictureRequested();
        return true;
    }
    if (action == ControllerNavAction::Back) {
        const bool handled = HandleBack(root, focused);
        RefreshCues();
        return handled;
    }

    if (focused == nullptr) {
        if (QWidget* first = FindBestFocusableInside(root)) {
            FocusWidget(first);
            return true;
        }
        return false;
    }

    const bool handled = HandleFocusedWidgetAction(root, focused, action);
    RefreshCues();
    return handled;
}

void BigPictureNav::RefreshCues() {
    QList<ControllerCue> cues;
    if (!enabled) {
        return;
    }
    if (qobject_cast<QMenu*>(QApplication::activePopupWidget()) != nullptr) {
        cues = {
            {ControllerGlyph::Dpad, tr("Move")},
            {ControllerGlyph::A, tr("Select")},
            {ControllerGlyph::B, tr("Back")},
        };
    } else {
        QWidget* root = ActiveRoot();
        QWidget* focused = QApplication::focusWidget();
        if (root != nullptr && root->objectName() == QStringLiteral("spotlightInGameMenu")) {
            cues = {
                {ControllerGlyph::Dpad, tr("Navigate")},
                {ControllerGlyph::A, tr("Select")},
                {ControllerGlyph::B, tr("Resume")},
            };
        } else if (root != nullptr &&
                   root->objectName() == QStringLiteral("spotlightBigPictureMenu")) {
            cues = {
                {ControllerGlyph::Dpad, tr("Navigate")},
                {ControllerGlyph::A, tr("Select")},
                {ControllerGlyph::B, tr("Close")},
            };
        } else if (IsSettingsSurface(root)) {
            cues = {
                {ControllerGlyph::Dpad, tr("Navigate")},
                {ControllerGlyph::A, tr("Select")},
                {ControllerGlyph::L, tr("Prev")},
                {ControllerGlyph::R, tr("Next")},
                {ControllerGlyph::B, tr("Back")},
            };
        } else if (qobject_cast<QDialog*>(root) != nullptr) {
            cues = {
                {ControllerGlyph::Dpad, tr("Navigate")},
                {ControllerGlyph::A, tr("Confirm")},
                {ControllerGlyph::B, tr("Back")},
            };
        } else if (IsTextInput(focused)) {
            cues = {
                {ControllerGlyph::B, tr("Done")},
            };
        } else if (qobject_cast<QAbstractItemView*>(focused) != nullptr ||
                   focused == default_target) {
            cues = {
                {ControllerGlyph::Dpad, tr("Choose a game")},
                {ControllerGlyph::A, tr("Play")},
            };
        } else {
            cues = {
                {ControllerGlyph::Dpad, tr("Navigate")},
                {ControllerGlyph::A, tr("Select")},
                {ControllerGlyph::B, tr("Back")},
            };
        }
    }

    if (cues != last_cues) {
        last_cues = cues;
        if (cue_bar != nullptr) {
            cue_bar->SetCues(cues);
        }
        emit CuesChanged(cues);
    }
}

bool BigPictureNav::eventFilter(QObject* watched, QEvent* event) {
    if (!enabled || dispatching_synthetic) {
        return QObject::eventFilter(watched, event);
    }
    if (IsGameplayActive()) {
        return QObject::eventFilter(watched, event);
    }
    if (event->type() == QEvent::FocusIn || event->type() == QEvent::Show ||
        event->type() == QEvent::Hide) {
        RefreshCues();
        return QObject::eventFilter(watched, event);
    }
    if (event->type() == QEvent::ShortcutOverride) {
        auto* key_event = static_cast<QKeyEvent*>(event);
        if (key_event->modifiers() == Qt::NoModifier &&
            (key_event->key() == Qt::Key_Escape || key_event->key() == Qt::Key_Menu)) {
            key_event->accept();
            return true;
        }
        return QObject::eventFilter(watched, event);
    }
    if (event->type() != QEvent::KeyPress) {
        return QObject::eventFilter(watched, event);
    }

    auto* key_event = static_cast<QKeyEvent*>(event);
    if (auto* boot = FindVisibleBootOverlay(main_window)) {
        if (!key_event->isAutoRepeat()) {
            switch (key_event->key()) {
            case Qt::Key_Escape:
            case Qt::Key_Return:
            case Qt::Key_Enter:
            case Qt::Key_Space:
                boot->Skip();
                return true;
            default:
                break;
            }
        }
        return true;
    }

    if (key_event->modifiers() != Qt::NoModifier) {
        return QObject::eventFilter(watched, event);
    }

    if (key_event->key() == Qt::Key_Menu && !key_event->isAutoRepeat()) {
        return HandleAction(ControllerNavAction::Guide);
    }

    QWidget* focused = QApplication::focusWidget();
    if (IsTextInput(focused) && key_event->key() != Qt::Key_Escape &&
        key_event->key() != Qt::Key_Down && key_event->key() != Qt::Key_Up) {
        return QObject::eventFilter(watched, event);
    }

    switch (key_event->key()) {
    case Qt::Key_Up:
        return HandleAction(ControllerNavAction::Up);
    case Qt::Key_Down:
        return HandleAction(ControllerNavAction::Down);
    case Qt::Key_Left:
        return HandleAction(ControllerNavAction::Left);
    case Qt::Key_Right:
        return HandleAction(ControllerNavAction::Right);
    case Qt::Key_Return:
    case Qt::Key_Enter:
    case Qt::Key_Space:
        if (IsTextInput(focused)) {
            return false;
        }
        return HandleAction(ControllerNavAction::Confirm);
    case Qt::Key_Escape:
        if (HandleAction(ControllerNavAction::Back)) {
            return true;
        }
        if (!key_event->isAutoRepeat()) {
            return HandleAction(ControllerNavAction::Guide);
        }
        return false;
    default:
        break;
    }
    return QObject::eventFilter(watched, event);
}

} // namespace Spotlight
