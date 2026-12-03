#include "Edit.h"

#include "Document.h"
#include "MuPdfUtil.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSet>
#include <QRandomGenerator>

#include <cstring>
#include <memory>
#include <set>

namespace engine {

using namespace mu;

EditState EditState::original(const QString &path, int pageCount)
{
    EditState s;
    s.files = { path };
    for (int i = 0; i < pageCount; ++i) {
        EditedPage p;
        p.page = i;
        s.pages.append(p);
    }
    return s;
}

bool EditState::isOriginal() const
{
    if (files.size() != 1)
        return false;
    for (int i = 0; i < pages.size(); ++i) {
        const EditedPage &p = pages[i];
        if (p.file != 0 || p.page != i || p.blank || !p.samePlacement())
            return false;
    }
    return true;
}

namespace {

QByteArray fileName(const QString &path)
{
    return path.toUtf8(); // MuPDF takes UTF-8 file names on every platform
}

// Owns a MuPDF context and the documents opened in it.
struct Context {
    fz_context *ctx = fz_new_context(nullptr, nullptr, FZ_STORE_DEFAULT);
    std::vector<pdf_document *> docs;
    Context()
    {
        if (ctx)
            fz_register_document_handlers(ctx);
    }
    ~Context()
    {
        if (!ctx)
            return;
        for (pdf_document *d : docs)
            pdf_drop_document(ctx, d);
        fz_drop_context(ctx);
    }
    pdf_document *open(const QString &path) // throws
    {
        const QByteArray name = fileName(path);
        pdf_document *d = pdf_open_document(ctx, name.constData());
        docs.push_back(d);
        return d;
    }
};

// The page objects of a document in order, as indirect references, found by
// walking the page tree.
void collectPages(fz_context *ctx, pdf_obj *node, std::vector<pdf_obj *> &out, std::set<int> &seen, int depth = 0)
{
    if (depth > 64)
        return;
    pdf_obj *kids = pdf_dict_gets(ctx, node, "Kids");
    for (int i = 0; i < pdf_array_len(ctx, kids); ++i) {
        pdf_obj *kid = pdf_array_get(ctx, kids, i);
        const int num = pdf_to_num(ctx, kid);
        if (num > 0 && !seen.insert(num).second)
            continue; // a loop or a page used twice in a damaged tree
        if (pdf_dict_gets(ctx, kid, "Kids"))
            collectPages(ctx, kid, out, seen, depth + 1);
        else
            out.push_back(kid);
    }
}

fz_rect normalized(fz_rect r)
{
    return fz_make_rect(fz_min(r.x0, r.x1), fz_min(r.y0, r.y1), fz_max(r.x0, r.x1), fz_max(r.y0, r.y1));
}

bool readBox(fz_context *ctx, pdf_obj *page, const char *key, fz_rect *out)
{
    pdf_obj *o = pdf_dict_gets(ctx, page, key);
    if (!pdf_is_array(ctx, o) || pdf_array_len(ctx, o) != 4)
        return false;
    *out = normalized(pdf_to_rect(ctx, o));
    return true;
}

void writeBox(fz_context *ctx, pdf_document *doc, pdf_obj *page, const char *key, fz_rect r)
{
    pdf_dict_puts_drop(ctx, page, key, pdf_new_rect(ctx, doc, r));
}

void applyBoxEdit(fz_context *ctx, pdf_document *doc, pdf_obj *page, const BoxEdit &e)
{
    fz_rect media;
    if (!readBox(ctx, page, "MediaBox", &media))
        return;
    fz_rect trim;
    bool hasTrim = readBox(ctx, page, "TrimBox", &trim);

    switch (e.trim) {
    case BoxEdit::Trim::Keep: break;
    case BoxEdit::Trim::Remove:
        pdf_dict_dels(ctx, page, "TrimBox");
        hasTrim = false;
        break;
    case BoxEdit::Trim::Size: {
        const float w = float(e.trimSize.width()), h = float(e.trimSize.height());
        const float cx = (media.x0 + media.x1) / 2, cy = (media.y0 + media.y1) / 2;
        trim = fz_intersect_rect(fz_make_rect(cx - w / 2, cy - h / 2, cx + w / 2, cy + h / 2), media);
        writeBox(ctx, doc, page, "TrimBox", trim);
        hasTrim = true;
        break;
    }
    case BoxEdit::Trim::Margins: {
        const QMarginsF &m = e.trimMargins; // PDF y points up: "top" is measured from y1
        trim = fz_make_rect(media.x0 + float(m.left()), media.y0 + float(m.bottom()), media.x1 - float(m.right()),
                            media.y1 - float(m.top()));
        if (trim.x1 > trim.x0 && trim.y1 > trim.y0) {
            writeBox(ctx, doc, page, "TrimBox", trim);
            hasTrim = true;
        }
        break;
    }
    }

    fz_rect bleed;
    bool hasBleed = readBox(ctx, page, "BleedBox", &bleed);
    switch (e.bleed) {
    case BoxEdit::Bleed::Keep: break;
    case BoxEdit::Bleed::Remove:
        pdf_dict_dels(ctx, page, "BleedBox");
        hasBleed = false;
        break;
    case BoxEdit::Bleed::Media:
        bleed = media;
        writeBox(ctx, doc, page, "BleedBox", bleed);
        hasBleed = true;
        break;
    case BoxEdit::Bleed::AroundTrim:
        if (hasTrim) {
            const float d = float(e.bleedAmount);
            bleed = fz_intersect_rect(fz_make_rect(trim.x0 - d, trim.y0 - d, trim.x1 + d, trim.y1 + d), media);
            writeBox(ctx, doc, page, "BleedBox", bleed);
            hasBleed = true;
        }
        break;
    }

    switch (e.crop) {
    case BoxEdit::Crop::Keep: break;
    case BoxEdit::Crop::Remove:
        pdf_dict_dels(ctx, page, "CropBox");
        break;
    case BoxEdit::Crop::Media:
        writeBox(ctx, doc, page, "CropBox", media);
        break;
    case BoxEdit::Crop::Bleed:
        if (hasBleed)
            writeBox(ctx, doc, page, "CropBox", bleed);
        break;
    case BoxEdit::Crop::Trim:
        if (hasTrim)
            writeBox(ctx, doc, page, "CropBox", trim);
        break;
    }

    if (e.art == BoxEdit::Art::Remove)
        pdf_dict_dels(ctx, page, "ArtBox");
}

// Decompressed content of a page: all its content streams, in order.
QByteArray pageContent(fz_context *ctx, pdf_obj *page)
{
    QByteArray out;
    pdf_obj *contents = pdf_dict_gets(ctx, page, "Contents");
    const int n = pdf_is_array(ctx, contents) ? pdf_array_len(ctx, contents) : (contents ? 1 : 0);
    for (int i = 0; i < n; ++i) {
        pdf_obj *s = pdf_is_array(ctx, contents) ? pdf_array_get(ctx, contents, i) : contents;
        if (!pdf_is_stream(ctx, s))
            continue;
        fz_buffer *buf = pdf_load_stream(ctx, s);
        unsigned char *data = nullptr;
        const size_t len = fz_buffer_storage(ctx, buf, &data);
        out.append(reinterpret_cast<const char *>(data), qsizetype(len));
        out.append('\n');
        fz_drop_buffer(ctx, buf);
    }
    return out;
}

// Names of everything a page's content can refer to, e.g. "Font/F1".
QStringList resourceNames(fz_context *ctx, pdf_obj *page)
{
    QStringList names;
    pdf_obj *res = pdf_dict_get_inheritable(ctx, page, PDF_NAME(Resources));
    for (const char *kind : { "Font", "XObject", "ExtGState", "ColorSpace", "Pattern", "Shading", "Properties" }) {
        pdf_obj *dict = pdf_dict_gets(ctx, res, kind);
        for (int i = 0; i < pdf_dict_len(ctx, dict); ++i)
            names << QStringLiteral("%1/%2").arg(QLatin1String(kind),
                                                 QString::fromUtf8(pdf_to_name(ctx, pdf_dict_get_key(ctx, dict, i))));
    }
    names.sort();
    return names;
}

int pageRotation(fz_context *ctx, pdf_obj *page)
{
    const int r = pdf_to_int(ctx, pdf_dict_get_inheritable(ctx, page, PDF_NAME(Rotate)));
    return ((r % 360) + 360) % 360 / 90 * 90;
}

} // namespace

QByteArray buildPdf(const EditState &state, QString *error)
{
    Context c;
    fz_context *ctx = c.ctx;
    if (!ctx) {
        if (error)
            *error = QStringLiteral("Could not initialise the PDF engine.");
        return {};
    }
    QByteArray result;
    char message[512] = "";
    pdf_graft_map **maps = nullptr;
    fz_buffer *buf = nullptr;
    fz_output *out = nullptr;
    pdf_obj *kids = nullptr, *tree = nullptr;
    std::vector<pdf_graft_map *> graftMaps;
    fz_var(buf);
    fz_var(out);
    fz_var(kids);
    fz_var(tree);
    Q_UNUSED(maps);

    fz_try(ctx)
    {
        if (state.files.isEmpty())
            fz_throw(ctx, FZ_ERROR_GENERIC, "Nothing to build.");
        pdf_document *doc = c.open(state.files[0]);
        if (pdf_needs_password(ctx, doc))
            fz_throw(ctx, FZ_ERROR_GENERIC, "The document is password protected.");
        pdf_obj *root = pdf_dict_get(ctx, pdf_trailer(ctx, doc), PDF_NAME(Root));
        std::vector<pdf_obj *> own;
        std::set<int> seen;
        collectPages(ctx, pdf_dict_gets(ctx, root, "Pages"), own, seen);

        // Pages from other files are copied in, with what they use; each file
        // gets one graft map so shared fonts and images are copied once.
        std::vector<pdf_document *> sources(size_t(state.files.size()), nullptr);
        sources[0] = doc;
        graftMaps.assign(size_t(state.files.size()), nullptr);

        std::vector<pdf_obj *> order; // indirect references, in the new order
        std::set<int> used;
        for (const EditedPage &p : state.pages) {
            pdf_obj *ref = nullptr;
            if (p.blank) {
                pdf_obj *dict = pdf_new_dict(ctx, doc, 4);
                pdf_dict_puts_drop(ctx, dict, "Type", pdf_new_name(ctx, "Page"));
                pdf_dict_puts_drop(ctx, dict, "MediaBox",
                                   pdf_new_rect(ctx, doc, fz_make_rect(0, 0, float(p.blankSize.width()),
                                                                      float(p.blankSize.height()))));
                pdf_dict_puts_drop(ctx, dict, "Resources", pdf_new_dict(ctx, doc, 0));
                ref = pdf_add_object_drop(ctx, doc, dict);
                order.push_back(ref); // the reference is kept alive by `order` until the end
                continue;
            }
            if (p.file < 0 || p.file >= state.files.size())
                fz_throw(ctx, FZ_ERROR_GENERIC, "A page refers to an unknown file.");
            if (p.file == 0) {
                if (p.page < 0 || p.page >= int(own.size()))
                    fz_throw(ctx, FZ_ERROR_GENERIC, "A page number is out of range.");
                ref = own[size_t(p.page)];
                if (!used.insert(pdf_to_num(ctx, ref)).second)
                    fz_throw(ctx, FZ_ERROR_GENERIC, "A page is used twice.");
                order.push_back(pdf_keep_obj(ctx, ref));
                continue;
            }
            pdf_document *&src = sources[size_t(p.file)];
            if (!src) {
                src = c.open(state.files[p.file]);
                if (pdf_needs_password(ctx, src))
                    fz_throw(ctx, FZ_ERROR_GENERIC, "An inserted document is password protected.");
            }
            if (p.page < 0 || p.page >= pdf_count_pages(ctx, src))
                fz_throw(ctx, FZ_ERROR_GENERIC, "A page number in an inserted file is out of range.");
            pdf_graft_map *&map = graftMaps[size_t(p.file)];
            if (!map)
                map = pdf_new_graft_map(ctx, doc);
            // Appended to the page tree; it is picked up from there below.
            pdf_graft_mapped_page(ctx, map, -1, src, p.page);
            std::vector<pdf_obj *> now;
            std::set<int> seenNow;
            collectPages(ctx, pdf_dict_gets(ctx, root, "Pages"), now, seenNow);
            if (now.empty())
                fz_throw(ctx, FZ_ERROR_GENERIC, "Copying a page failed.");
            order.push_back(pdf_keep_obj(ctx, now.back()));
        }

        // Everything a page inherits from the page tree moves onto the page
        // itself, because the tree is replaced by a flat one.
        for (pdf_obj *ref : order)
            for (pdf_obj *key : { PDF_NAME(Resources), PDF_NAME(MediaBox), PDF_NAME(CropBox), PDF_NAME(Rotate) })
                if (!pdf_dict_get(ctx, ref, key))
                    if (pdf_obj *inherited = pdf_dict_get_inheritable(ctx, ref, key))
                        pdf_dict_put(ctx, ref, key, inherited);

        kids = pdf_new_array(ctx, doc, int(order.size()));
        for (pdf_obj *ref : order)
            pdf_array_push(ctx, kids, ref);
        pdf_obj *pages = pdf_new_dict(ctx, doc, 3);
        pdf_dict_puts_drop(ctx, pages, "Type", pdf_new_name(ctx, "Pages"));
        pdf_dict_puts(ctx, pages, "Kids", kids);
        pdf_dict_puts_drop(ctx, pages, "Count", pdf_new_int(ctx, int64_t(order.size())));
        tree = pdf_add_object_drop(ctx, doc, pages);
        for (pdf_obj *ref : order)
            pdf_dict_puts(ctx, ref, "Parent", tree);
        pdf_dict_puts(ctx, root, "Pages", tree);

        // Rotation and page boxes.
        for (size_t i = 0; i < order.size(); ++i) {
            const EditedPage &p = state.pages[int(i)];
            pdf_obj *page = order[i];
            if (p.rotate % 360 != 0) {
                const int r = (pageRotation(ctx, page) + p.rotate % 360 + 360) % 360;
                pdf_dict_puts_drop(ctx, page, "Rotate", pdf_new_int(ctx, r));
            }
            for (const BoxEdit &e : p.boxes)
                applyBoxEdit(ctx, doc, page, e);
        }

        // Unused objects (pages left out, the old page tree) are dropped;
        // streams are written as they are, without recompressing.
        pdf_write_options opts;
        pdf_parse_write_options(ctx, &opts, "garbage");
        buf = fz_new_buffer(ctx, 1 << 16);
        out = fz_new_output_with_buffer(ctx, buf);
        pdf_write_document(ctx, doc, out, &opts);
        fz_close_output(ctx, out);
        unsigned char *data = nullptr;
        const size_t len = fz_buffer_storage(ctx, buf, &data);
        result = QByteArray(reinterpret_cast<const char *>(data), qsizetype(len));

        for (pdf_obj *ref : order)
            pdf_drop_obj(ctx, ref);
    }
    fz_always(ctx)
    {
        fz_drop_output(ctx, out);
        fz_drop_buffer(ctx, buf);
        pdf_drop_obj(ctx, kids);
        pdf_drop_obj(ctx, tree);
        for (pdf_graft_map *m : graftMaps)
            pdf_drop_graft_map(ctx, m);
    }
    fz_catch(ctx)
    {
        std::strncpy(message, fz_caught_message(ctx), sizeof message - 1);
    }
    if (message[0]) {
        if (error)
            *error = QString::fromUtf8(message);
        return {};
    }
    return result;
}

QStringList verifySaved(const QString &path, const EditState &state)
{
    QStringList problems;
    Context c;
    fz_context *ctx = c.ctx;
    if (!ctx)
        return { QStringLiteral("Could not initialise the PDF engine.") };

    char message[512] = "";
    fz_try(ctx)
    {
        pdf_document *saved = c.open(path);
        if (pdf_was_repaired(ctx, saved))
            problems << QStringLiteral("The saved file is damaged: it only opens after repair.");
        pdf_obj *root = pdf_dict_get(ctx, pdf_trailer(ctx, saved), PDF_NAME(Root));
        std::vector<pdf_obj *> pages;
        std::set<int> seen;
        collectPages(ctx, pdf_dict_gets(ctx, root, "Pages"), pages, seen);
        if (int(pages.size()) != state.pages.size() || pdf_count_pages(ctx, saved) != state.pages.size())
            problems << QStringLiteral("The saved file has %1 pages instead of %2.")
                            .arg(pdf_count_pages(ctx, saved))
                            .arg(state.pages.size());

        std::vector<pdf_document *> sources(size_t(state.files.size()), nullptr);
        std::vector<std::vector<pdf_obj *>> sourcePages(size_t(state.files.size()));
        const int n = qMin(int(pages.size()), int(state.pages.size()));
        for (int i = 0; i < n && problems.size() < 20; ++i) {
            const EditedPage &p = state.pages[i];
            pdf_obj *out = pages[size_t(i)];
            if (p.blank) {
                if (!pageContent(ctx, out).trimmed().isEmpty())
                    problems << QStringLiteral("Page %1 should be blank but has content.").arg(i + 1);
                continue;
            }
            if (!sources[size_t(p.file)]) {
                sources[size_t(p.file)] = c.open(state.files[p.file]);
                std::set<int> s;
                collectPages(ctx,
                             pdf_dict_gets(ctx, pdf_dict_get(ctx, pdf_trailer(ctx, sources[size_t(p.file)]), PDF_NAME(Root)),
                                           "Pages"),
                             sourcePages[size_t(p.file)], s);
            }
            const auto &src = sourcePages[size_t(p.file)];
            if (p.page < 0 || p.page >= int(src.size())) {
                problems << QStringLiteral("Page %1 refers to a page that does not exist.").arg(i + 1);
                continue;
            }
            pdf_obj *in = src[size_t(p.page)];
            if (pageContent(ctx, out) != pageContent(ctx, in))
                problems << QStringLiteral("The content of page %1 differs from the original.").arg(i + 1);
            if (resourceNames(ctx, out) != resourceNames(ctx, in))
                problems << QStringLiteral("Page %1 lost or gained fonts, images or other resources.").arg(i + 1);
            const int wanted = (pageRotation(ctx, in) + p.rotate % 360 + 360) % 360;
            if (pageRotation(ctx, out) != wanted)
                problems << QStringLiteral("Page %1 has rotation %2° instead of %3°.")
                                .arg(i + 1)
                                .arg(pageRotation(ctx, out))
                                .arg(wanted);
        }
    }
    fz_catch(ctx)
    {
        std::strncpy(message, fz_caught_message(ctx), sizeof message - 1);
    }
    if (message[0])
        return problems << QStringLiteral("The saved file cannot be read: %1").arg(QString::fromUtf8(message));
    if (!problems.isEmpty())
        return problems;

    // Pages placed exactly as before must also look exactly as before.
    QString err;
    auto saved = Document::open(path, &err);
    if (!saved)
        return { QStringLiteral("The saved file cannot be opened: %1").arg(err) };
    std::vector<std::unique_ptr<Document>> sources(size_t(state.files.size()));
    for (int i = 0; i < state.pages.size(); ++i) {
        const EditedPage &p = state.pages[i];
        if (p.blank || !p.samePlacement())
            continue;
        auto &src = sources[size_t(p.file)];
        if (!src && !(src = Document::open(state.files[p.file], &err)))
            return { QStringLiteral("A source file cannot be opened for checking: %1").arg(err) };
        const PageRender a = saved->render(i, 0.25), b = src->render(p.page, 0.25);
        if (!a.image)
            problems << QStringLiteral("Page %1 of the saved file cannot be drawn: %2").arg(i + 1).arg(a.error);
        else if (!b.image || a.image->width != b.image->width || a.image->height != b.image->height
                 || a.image->data != b.image->data || a.image->inks != b.image->inks)
            problems << QStringLiteral("Page %1 does not look the same as in the original.").arg(i + 1);
    }
    return problems;
}

bool saveVerified(const QByteArray &pdf, const EditState &state, const QString &target, QString *error)
{
    // A plain file with a unique name next to the target: QTemporaryFile keeps
    // a hold on its file on Windows, so it cannot be renamed into place.
    const QFileInfo info(target);
    QString tempPath;
    for (int attempt = 0; attempt < 100 && tempPath.isEmpty(); ++attempt) {
        const QString candidate = info.absolutePath()
                                  + QStringLiteral("/.%1-%2.pdf")
                                        .arg(info.completeBaseName())
                                        .arg(QRandomGenerator::global()->generate(), 8, 16, QLatin1Char('0'));
        if (!QFile::exists(candidate))
            tempPath = candidate;
    }
    {
        QFile temp(tempPath);
        if (tempPath.isEmpty() || !temp.open(QIODevice::WriteOnly | QIODevice::NewOnly) || temp.write(pdf) != pdf.size()
            || !temp.flush()) {
            if (temp.isOpen()) {
                temp.close();
                QFile::remove(tempPath);
            }
            if (error)
                *error = QStringLiteral("Could not write to %1.").arg(QDir::toNativeSeparators(info.absolutePath()));
            return false;
        }
    } // closed here

    const QStringList problems = verifySaved(tempPath, state);
    if (!problems.isEmpty()) {
        QFile::remove(tempPath);
        if (error)
            *error = QStringLiteral("The file was not saved because the check after writing failed:\n- %1")
                         .arg(problems.join(QStringLiteral("\n- ")));
        return false;
    }

    // Move the checked file into place. An existing file is moved aside first
    // and put back if anything goes wrong.
    const QString backup = target + QStringLiteral(".previous");
    const bool replacing = QFile::exists(target);
    if (replacing) {
        QFile::remove(backup);
        if (!QFile::rename(target, backup)) {
            QFile::remove(tempPath);
            if (error)
                *error = QStringLiteral("%1 could not be replaced (is it open in another program?).")
                             .arg(QDir::toNativeSeparators(target));
            return false;
        }
    }
    if (!QFile::rename(tempPath, target)) {
        QFile::remove(tempPath);
        if (replacing)
            QFile::rename(backup, target);
        if (error)
            *error = QStringLiteral("Could not create %1.").arg(QDir::toNativeSeparators(target));
        return false;
    }
    if (replacing)
        QFile::remove(backup);
    return true;
}

} // namespace engine
