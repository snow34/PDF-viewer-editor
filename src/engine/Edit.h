// Page-level editing: which pages a document has, in which order, their
// rotation and page boxes. Nothing on the pages themselves is changed.
//
// An edit is described as a list of output pages, each taken from a source
// file. The result is always built from the untouched source files, so the
// same description gives the same file, and undo is exact.
#pragma once

#include <QByteArray>
#include <QList>
#include <QMarginsF>
#include <QMetaType>
#include <QSizeF>
#include <QString>
#include <QStringList>

namespace engine {

// One change to the page boxes, applied to a page in this order: trim, bleed,
// crop, art. Sizes are in points, measured on the page before its own
// rotation (/Rotate) is applied.
struct BoxEdit {
    enum class Trim { Keep, Remove, Size, Margins } trim = Trim::Keep;
    QSizeF trimSize;       // Size: centred in the MediaBox
    QMarginsF trimMargins; // Margins: inset from the MediaBox edges (left, top, right, bottom)

    enum class Bleed { Keep, Remove, AroundTrim, Media } bleed = Bleed::Keep;
    double bleedAmount = 0; // AroundTrim: added on every side, kept inside the MediaBox

    enum class Crop { Keep, Remove, Media, Bleed, Trim } crop = Crop::Keep;
    enum class Art { Keep, Remove } art = Art::Keep;

    bool isEmpty() const
    {
        return trim == Trim::Keep && bleed == Bleed::Keep && crop == Crop::Keep && art == Art::Keep;
    }
};

struct EditedPage {
    int file = 0;   // index into EditState::files
    int page = 0;   // page number in that file
    bool blank = false;
    QSizeF blankSize; // points, for a blank page
    int rotate = 0;   // added to the page's own rotation: 0, 90, 180 or 270
    QList<BoxEdit> boxes;

    bool samePlacement() const { return rotate == 0 && boxes.isEmpty(); }
};

struct EditState {
    QStringList files; // files[0] is the document being edited
    QList<EditedPage> pages;

    // The document as it is: every page once, in order, unchanged.
    static EditState original(const QString &path, int pageCount);
    bool isOriginal() const;
};

// Builds the edited document. Everything that is not a page (output intents,
// metadata, document information, layers, ...) comes from files[0].
// Returns the PDF, or an empty array and sets `error`.
QByteArray buildPdf(const EditState &state, QString *error);

// Checks a saved file against the edit it was made from: it opens without
// repair, has the right pages in the right order, each page's content is
// byte-identical to its source page and uses the same resources, rotation is
// as intended, and pages whose placement was not changed render identically
// to their source. Returns the problems found; empty means the file is good.
QStringList verifySaved(const QString &path, const EditState &state);

// Writes `pdf` to `target` safely: first to a temporary file next to it, which
// is checked with verifySaved; only a file that passes replaces `target`.
// On failure the temporary file is removed and `target` is left as it was.
bool saveVerified(const QByteArray &pdf, const EditState &state, const QString &target, QString *error);

} // namespace engine

Q_DECLARE_METATYPE(engine::EditState)
Q_DECLARE_METATYPE(engine::BoxEdit)
