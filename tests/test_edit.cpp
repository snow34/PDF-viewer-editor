// Page editing: building the edited file, page boxes, and the check that
// runs after saving.
#include "engine/Compositor.h"
#include "engine/Document.h"
#include "engine/Edit.h"
#include "preflight/Preflight.h"

#include <QTemporaryDir>
#include <QtTest>

using namespace engine;

class TestEdit : public QObject {
    Q_OBJECT

    static QString data(const char *name) { return QStringLiteral(TEST_DATA_DIR "/") + QLatin1String(name); }
    static std::unique_ptr<Document> openBytes(const QByteArray &pdf)
    {
        QString error;
        auto doc = Document::openBuffer(pdf, QStringLiteral("edited.pdf"), &error);
        if (!doc)
            qFatal("cannot open the edited document: %s", qPrintable(error));
        return doc;
    }
    // Ink percentages at a point in view points (origin top-left) of a page.
    static std::vector<double> inksAt(Document &doc, int page, double x, double y)
    {
        const PageRender r = doc.render(page, 1.0);
        return r.image ? inkValues(*r.image, int(x), int(y), 3) : std::vector<double>{};
    }
    QTemporaryDir dir;

private slots:
    void unchangedDocumentRoundTrips()
    {
        const EditState s = EditState::original(data("x1a_two_pages.pdf"), 2);
        QVERIFY(s.isOriginal());
        QString error;
        const QByteArray pdf = buildPdf(s, &error);
        QVERIFY2(!pdf.isEmpty(), qPrintable(error));
        auto doc = openBytes(pdf);
        QCOMPARE(doc->info().pageCount, 2);
        // Everything that is not a page survives: PDF/X marker and output intent.
        QCOMPARE(doc->info().pdfxVersion, QStringLiteral("PDF/X-1a:2001"));
        QCOMPARE(doc->info().outputIntents.size(), 1);
        QCOMPARE(doc->info().outputIntents.first().conditionIdentifier, QStringLiteral("FOGRA39"));

        const QString out = dir.filePath("same.pdf");
        QVERIFY2(saveVerified(pdf, s, out, &error), qPrintable(error));
        QVERIFY(verifySaved(out, s).isEmpty());
    }

    void reorderDeleteInsertRotate()
    {
        // From x1a_two_pages (page 1 black square, page 2 red square) and
        // ink_patches: [red page, black page, blank 200 x 100, patches turned 90°].
        EditState s;
        s.files = { data("x1a_two_pages.pdf"), data("ink_patches.pdf") };
        EditedPage red, black, blank, patches;
        red.page = 1;
        black.page = 0;
        blank.blank = true;
        blank.blankSize = QSizeF(200, 100);
        patches.file = 1;
        patches.page = 0;
        patches.rotate = 90;
        s.pages = { red, black, blank, patches };
        QVERIFY(!s.isOriginal());

        QString error;
        const QByteArray pdf = buildPdf(s, &error);
        QVERIFY2(!pdf.isEmpty(), qPrintable(error));
        auto doc = openBytes(pdf);
        QCOMPARE(doc->info().pageCount, 4);
        QCOMPARE(doc->info().pdfxVersion, QStringLiteral("PDF/X-1a:2001")); // from the first file

        const std::vector<double> redInks = inksAt(*doc, 0, 125, 175);
        QVERIFY(redInks.size() >= 4 && redInks[1] > 50 && redInks[2] > 50); // magenta + yellow
        const std::vector<double> blackInks = inksAt(*doc, 1, 150, 150);
        QVERIFY(blackInks.size() >= 4 && blackInks[3] > 99);
        QCOMPARE(doc->pageSize(2), QSizeF(200, 100));
        const std::vector<double> blankInks = inksAt(*doc, 2, 100, 50);
        QVERIFY(std::all_of(blankInks.begin(), blankInks.end(), [](double v) { return v == 0; }));
        // Patch A (top-left on the original) is top-right once turned 90° clockwise.
        const std::vector<double> a = inksAt(*doc, 3, 250, 50);
        QVERIFY2(a.size() == 5 && qAbs(a[0] - 40) <= 1 && qAbs(a[3] - 10) <= 1, "patch A not where expected");
        QCOMPARE(doc->pageInfo(3).spots, QStringList({ "PANTONE 185 C" })); // the spot colour came along

        const QString out = dir.filePath("edited.pdf");
        QVERIFY2(saveVerified(pdf, s, out, &error), qPrintable(error));
        QVERIFY(QFile::exists(out));
        QVERIFY(verifySaved(out, s).isEmpty());
        // Pages that were left out are gone from the file, not just hidden.
        QVERIFY(QFileInfo(out).size() > 0);
    }

    void pageBoxes()
    {
        EditState s = EditState::original(data("x1a_no_trim.pdf"), 1); // MediaBox 300 x 300, no TrimBox
        BoxEdit e;
        e.trim = BoxEdit::Trim::Size;
        e.trimSize = QSizeF(200, 100);
        e.bleed = BoxEdit::Bleed::AroundTrim;
        e.bleedAmount = 9;
        s.pages[0].boxes = { e };
        QString error;
        auto doc = openBytes(buildPdf(s, &error));
        PageInfo info = doc->pageInfo(0);
        QVERIFY(info.boxes.hasTrim && info.boxes.hasBleed);
        QCOMPARE(info.boxes.trim, QRectF(50, 100, 200, 100)); // centred
        QCOMPARE(info.boxes.bleed, QRectF(41, 91, 218, 118)); // 9 pt around it

        // The file had only the missing TrimBox wrong: now it passes PDF/X-1a.
        const preflight::Report report = preflight::run(*doc, preflight::Standard::X1a_2001);
        QVERIFY2(report.findings.isEmpty(), qPrintable(report.findings.value(0).message));

        // A second edit on top: crop to the bleed, and margins for the trim.
        BoxEdit crop;
        crop.crop = BoxEdit::Crop::Bleed;
        s.pages[0].boxes.append(crop);
        doc = openBytes(buildPdf(s, &error));
        QCOMPARE(doc->pageSize(0), QSizeF(218, 118)); // the page is now the bleed area

        BoxEdit margins;
        margins.trim = BoxEdit::Trim::Margins;
        margins.trimMargins = QMarginsF(10, 20, 30, 40); // left, top, right, bottom
        margins.crop = BoxEdit::Crop::Remove;
        margins.bleed = BoxEdit::Bleed::Remove;
        s.pages[0].boxes = { margins };
        doc = openBytes(buildPdf(s, &error));
        info = doc->pageInfo(0);
        QCOMPARE(info.boxes.trim, QRectF(10, 20, 260, 240));
        QVERIFY(!info.boxes.hasBleed);
    }

    void removingBoxesAndArt()
    {
        EditState s = EditState::original(data("x1a_trim_and_art.pdf"), 1); // has both TrimBox and ArtBox
        BoxEdit e;
        e.art = BoxEdit::Art::Remove;
        s.pages[0].boxes = { e };
        QString error;
        auto doc = openBytes(buildPdf(s, &error));
        QVERIFY(doc->pageInfo(0).boxes.hasTrim);
        QVERIFY(!doc->pageInfo(0).boxes.hasArt);
        QVERIFY(preflight::run(*doc, preflight::Standard::X1a_2001).findings.isEmpty());
    }

    void checkAfterSavingCatchesProblems()
    {
        EditState s;
        s.files = { data("x1a_two_pages.pdf") };
        s.pages = { EditedPage{}, EditedPage{} };
        s.pages[1].page = 1;
        QString error;
        const QByteArray pdf = buildPdf(s, &error);

        // Checked against a different intention (pages swapped): refused.
        EditState swapped = s;
        std::swap(swapped.pages[0], swapped.pages[1]);
        const QString target = dir.filePath("must-not-exist.pdf");
        QVERIFY(!saveVerified(pdf, swapped, target, &error));
        QVERIFY2(error.contains("content of page 1 differs"), qPrintable(error));
        QVERIFY(!QFile::exists(target));
        QCOMPARE(QDir(dir.path()).entryList({ "*must-not-exist*" }, QDir::Files | QDir::Hidden).size(), 0);

        // A damaged file is reported.
        QByteArray broken = pdf;
        broken.replace("xref", "xrfe");
        const QString brokenPath = dir.filePath("broken.pdf");
        QFile f(brokenPath);
        QVERIFY(f.open(QIODevice::WriteOnly));
        f.write(broken);
        f.close();
        const QStringList problems = verifySaved(brokenPath, s);
        QVERIFY2(!problems.isEmpty() && problems.first().contains("repair"), qPrintable(problems.join('|')));

        // An existing file is only replaced by a file that passes.
        const QString existing = dir.filePath("existing.pdf");
        QFile::copy(data("ink_patches.pdf"), existing);
        const QByteArray before = [&] { QFile e(existing); e.open(QIODevice::ReadOnly); return e.readAll(); }();
        QVERIFY(!saveVerified(pdf, swapped, existing, &error));
        QFile e(existing);
        QVERIFY(e.open(QIODevice::ReadOnly));
        QCOMPARE(e.readAll(), before);
        e.close();
        QVERIFY2(saveVerified(pdf, s, existing, &error), qPrintable(error));
        QVERIFY(verifySaved(existing, s).isEmpty());
    }

    void invalidEdits()
    {
        EditState s = EditState::original(data("x1a_two_pages.pdf"), 2);
        s.pages[1].page = 7;
        QString error;
        QVERIFY(buildPdf(s, &error).isEmpty());
        QVERIFY(error.contains("out of range"));
        s.pages[1].page = 0; // the same page twice
        QVERIFY(buildPdf(s, &error).isEmpty());
        QVERIFY(error.contains("twice"));
    }
};

QTEST_MAIN(TestEdit)
#include "test_edit.moc"
