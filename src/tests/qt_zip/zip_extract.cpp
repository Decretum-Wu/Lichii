// SPDX-FileCopyrightText: Copyright 2026 Lichii Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstdint>
#include <string>
#include <vector>

#include <QDir>
#include <QFile>
#include <QTemporaryDir>
#include <QTest>
#include <zlib.h>

#include "qt_common/util/compress.h"

namespace {

struct Entry {
    std::string name;
    std::string data;
    uint32_t mode; // unix st_mode, e.g. 0100644 file, 0120777 symlink
};

void Put16(std::string& out, uint16_t value) {
    out.push_back(static_cast<char>(value & 0xFF));
    out.push_back(static_cast<char>(value >> 8));
}

void Put32(std::string& out, uint32_t value) {
    Put16(out, static_cast<uint16_t>(value & 0xFFFF));
    Put16(out, static_cast<uint16_t>(value >> 16));
}

// A minimal zip of stored entries with unix modes in the external attributes, which is how a
// symlink entry is marked.
std::string MakeZip(const std::vector<Entry>& entries) {
    std::string out;
    std::string central;
    for (const Entry& entry : entries) {
        const uint32_t offset = static_cast<uint32_t>(out.size());
        const uint32_t crc =
            static_cast<uint32_t>(crc32(0, reinterpret_cast<const Bytef*>(entry.data.data()),
                                        static_cast<uInt>(entry.data.size())));
        const uint32_t size = static_cast<uint32_t>(entry.data.size());
        Put32(out, 0x04034b50);
        Put16(out, 20);
        Put16(out, 0);
        Put16(out, 0);
        Put16(out, 0);
        Put16(out, 0x21);
        Put32(out, crc);
        Put32(out, size);
        Put32(out, size);
        Put16(out, static_cast<uint16_t>(entry.name.size()));
        Put16(out, 0);
        out += entry.name;
        out += entry.data;

        Put32(central, 0x02014b50);
        Put16(central, 0x031E);
        Put16(central, 20);
        Put16(central, 0);
        Put16(central, 0);
        Put16(central, 0);
        Put16(central, 0x21);
        Put32(central, crc);
        Put32(central, size);
        Put32(central, size);
        Put16(central, static_cast<uint16_t>(entry.name.size()));
        Put16(central, 0);
        Put16(central, 0);
        Put16(central, 0);
        Put16(central, 0);
        Put32(central, entry.mode << 16);
        Put32(central, offset);
        central += entry.name;
    }
    const uint32_t central_offset = static_cast<uint32_t>(out.size());
    out += central;
    Put32(out, 0x06054b50);
    Put16(out, 0);
    Put16(out, 0);
    Put16(out, static_cast<uint16_t>(entries.size()));
    Put16(out, static_cast<uint16_t>(entries.size()));
    Put32(out, static_cast<uint32_t>(central.size()));
    Put32(out, central_offset);
    Put16(out, 0);
    return out;
}

bool WriteZip(const QString& path, const std::vector<Entry>& entries) {
    QFile file{path};
    if (!file.open(QIODevice::WriteOnly)) {
        return false;
    }
    const std::string bytes = MakeZip(entries);
    return file.write(bytes.data(), static_cast<qint64>(bytes.size())) ==
           static_cast<qint64>(bytes.size());
}

constexpr uint32_t RegularFile = 0100644;
constexpr uint32_t Symlink = 0120777;

} // namespace

class ZipExtractTest : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
#ifdef _WIN32
        QSKIP("symlink entries are not extracted on Windows");
#endif
    }
    void extractsAnOrdinaryArchive();
    void symlinkOutsideThenFileDoesNotWriteOutside();
    void absoluteSymlinkThenFileDoesNotWriteOutside();
    void symlinkChainDoesNotOverwriteAFileOutside();
    void symlinkWithDotDotAfterANameIsRejected();
    void symlinkInsideTheFolderIsKept();
};

namespace {

QtCommon::QtProgressCallback Always() {
    return [](std::size_t, std::size_t) { return true; };
}

} // namespace

void ZipExtractTest::extractsAnOrdinaryArchive() {
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString zip = temp.filePath(QStringLiteral("a.zip"));
    QVERIFY(WriteZip(zip, {{"dir/file.txt", "hello", RegularFile}}));
    const QString out = temp.filePath(QStringLiteral("extract"));
    const QStringList result = QtCommon::Compress::extractDir(zip, out, Always());
    QCOMPARE(result.size(), 1);
    QFile file{out + QStringLiteral("/dir/file.txt")};
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), QByteArray("hello"));
}

void ZipExtractTest::symlinkOutsideThenFileDoesNotWriteOutside() {
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(QDir{}.mkpath(temp.filePath(QStringLiteral("outside"))));
    const QString zip = temp.filePath(QStringLiteral("evil.zip"));
    // "link" points at the folder next to the extraction folder, then a file is written under it.
    QVERIFY(WriteZip(zip, {{"link", "../outside", Symlink},
                           {"link/evil.txt", "owned", RegularFile}}));
    const QString out = temp.filePath(QStringLiteral("extract"));
    const QStringList result = QtCommon::Compress::extractDir(zip, out, Always());
    QVERIFY(result.isEmpty());
    QVERIFY(!QFile::exists(temp.filePath(QStringLiteral("outside/evil.txt"))));
}

void ZipExtractTest::absoluteSymlinkThenFileDoesNotWriteOutside() {
    QTemporaryDir temp;
    QTemporaryDir target;
    QVERIFY(temp.isValid() && target.isValid());
    const QString zip = temp.filePath(QStringLiteral("evil.zip"));
    QVERIFY(WriteZip(zip, {{"abs", target.path().toStdString(), Symlink},
                           {"abs/evil.txt", "owned", RegularFile}}));
    const QString out = temp.filePath(QStringLiteral("extract"));
    const QStringList result = QtCommon::Compress::extractDir(zip, out, Always());
    QVERIFY(result.isEmpty());
    QVERIFY(!QFile::exists(target.filePath(QStringLiteral("evil.txt"))));
}

void ZipExtractTest::symlinkChainDoesNotOverwriteAFileOutside() {
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString victim = temp.filePath(QStringLiteral("victim"));
    {
        QFile file{victim};
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("original");
    }
    const QString zip = temp.filePath(QStringLiteral("evil.zip"));
    // "x" points at the extraction folder itself. "x/l" then looks like it stays inside
    // ("<folder>/x/../victim") but really sits in the folder and points one level above it.
    // Writing a regular file named "l" would follow that link onto the file outside.
    QVERIFY(WriteZip(zip, {{"x", ".", Symlink},
                           {"x/l", "../victim", Symlink},
                           {"l", "owned", RegularFile}}));
    const QString out = temp.filePath(QStringLiteral("extract"));
    const QStringList result = QtCommon::Compress::extractDir(zip, out, Always());
    QVERIFY(result.isEmpty());
    QFile file{victim};
    QVERIFY(file.open(QIODevice::ReadOnly));
    QCOMPARE(file.readAll(), QByteArray("original"));
}

void ZipExtractTest::symlinkWithDotDotAfterANameIsRejected() {
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString zip = temp.filePath(QStringLiteral("evil.zip"));
    QVERIFY(WriteZip(zip, {{"d/file.txt", "data", RegularFile}, {"alias", "d/../d", Symlink}}));
    const QString out = temp.filePath(QStringLiteral("extract"));
    const QStringList result = QtCommon::Compress::extractDir(zip, out, Always());
    QVERIFY(result.isEmpty());
}

void ZipExtractTest::symlinkInsideTheFolderIsKept() {
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString zip = temp.filePath(QStringLiteral("ok.zip"));
    QVERIFY(WriteZip(zip, {{"real/file.txt", "data", RegularFile}, {"alias", "real", Symlink}}));
    const QString out = temp.filePath(QStringLiteral("extract"));
    const QStringList result = QtCommon::Compress::extractDir(zip, out, Always());
    QCOMPARE(result.size(), 2);
    QVERIFY(QFileInfo{out + QStringLiteral("/alias")}.isSymLink());
}

QTEST_APPLESS_MAIN(ZipExtractTest)
#include "zip_extract.moc"
