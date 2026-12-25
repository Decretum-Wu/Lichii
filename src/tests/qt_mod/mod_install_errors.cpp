// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <QDir>
#include <QTemporaryDir>
#include <QTest>

#include "qt_common/abstract/frontend.h"
#include "qt_common/qt_common.h"
#include "qt_common/util/mod.h"

namespace {
QStringList messages;
QString typed_name;
} // namespace

// What the mod installer needs from the app: its window and its dialogs.
namespace QtCommon {
QWidget* rootObject = nullptr;
}

namespace QtCommon::Frontend {

StandardButton ShowMessage(Icon, const QString&, const QString& text, StandardButtons, QObject*) {
    messages << text;
    return StandardButton::Ok;
}

int Choice(const QString&, const QString&, const QStringList&) {
    return 0;
}

const QString GetTextInput(const QString&, const QString&, const QString&) {
    return typed_name;
}

} // namespace QtCommon::Frontend

class ModInstallErrorTest : public QObject {
    Q_OBJECT

private slots:
    void init();
    void aNameThatCannotBeAFolderIsReported();
    void aMissingTemporaryFolderIsReported();
};

void ModInstallErrorTest::init() {
    messages.clear();
    typed_name.clear();
}

void ModInstallErrorTest::aNameThatCannotBeAFolderIsReported() {
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString romfs = temp.filePath(QStringLiteral("Textures/romfs"));
    QVERIFY(QDir{}.mkpath(romfs));

    typed_name = QStringLiteral("Textures 1/2");
    QCOMPARE(QtCommon::Mod::GetModFolders(temp.path(), {}), QStringList{});
    QCOMPARE(messages.size(), 1);
    QVERIFY(QDir{romfs}.exists());

    typed_name = QStringLiteral("Better Textures");
    QCOMPARE(QtCommon::Mod::GetModFolders(temp.path(), {}).size(), 1);
    QCOMPARE(messages.size(), 1);
    QVERIFY(QDir{temp.filePath(QStringLiteral("Better Textures/romfs"))}.exists());
}

void ModInstallErrorTest::aMissingTemporaryFolderIsReported() {
#ifdef _WIN32
    constexpr const char* variable = "TMP";
#else
    constexpr const char* variable = "TMPDIR";
#endif
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QByteArray previous = qgetenv(variable);
    qputenv(variable,
            QDir::toNativeSeparators(temp.filePath(QStringLiteral("missing"))).toLocal8Bit());
    const QString extracted =
        QtCommon::Mod::ExtractMod(temp.filePath(QStringLiteral("mod.zip")));
    if (previous.isEmpty()) {
        qunsetenv(variable);
    } else {
        qputenv(variable, previous);
    }
    QCOMPARE(extracted, QString{});
    QCOMPARE(messages.size(), 1);
}

QTEST_APPLESS_MAIN(ModInstallErrorTest)
#include "mod_install_errors.moc"
