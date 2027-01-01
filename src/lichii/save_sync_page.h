// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <QWidget>

#include "qt_common/util/save_sync.h"

class QVBoxLayout;

/// Settings → Saves → Sync
class SaveSyncPage final : public QWidget {
    Q_OBJECT

public:
    explicit SaveSyncPage(QWidget* parent = nullptr);

    /// The words that the search of the settings finds this page by.
    static QString SearchText();

protected:
    void showEvent(QShowEvent* event) override;

private:
    void Rebuild();
    void BuildOff();
    void BuildOn();
    QWidget* MakePlace();
    QWidget* MakeRow(const QtCommon::SaveSync::Item& item, bool first);

    void ChooseFolder();
    /// Looks at the place and asks whether to start, with what goes up.
    void Prepare(QtCommon::SaveSync::Settings next);
    void Confirm(QtCommon::SaveSync::Settings next, const QtCommon::SaveSync::Preview& preview,
                 std::size_t saves, u64 bytes);
    void TurnOff();
    void StartAgain();
    void Get(const QtCommon::SaveSync::Item& item);
    void ShowProblem(const QString& title, const QtCommon::SaveSync::Error& error);

    /// What runs now, such as "Looking at the folder…".
    QString busy;
    qreal scale = 1.0;
    QVBoxLayout* column;
};
