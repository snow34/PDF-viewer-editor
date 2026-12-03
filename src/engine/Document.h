// Wraps a MuPDF document. Not thread-safe: use one Document from one thread.
#pragma once

#include "Types.h"

#include <memory>
#include <vector>

struct fz_context;
struct fz_document;
struct fz_page;
struct fz_display_list;
struct fz_separations;

namespace engine {

class Document {
public:
    static std::unique_ptr<Document> open(const QString &path, QString *error);
    // Opens a PDF held in memory (an edited document). `displayPath` is what
    // info().path reports.
    static std::unique_ptr<Document> openBuffer(const QByteArray &pdf, const QString &displayPath, QString *error);
    ~Document();

    Document(const Document &) = delete;
    Document &operator=(const Document &) = delete;

    const DocumentInfo &info() const { return m_info; }

    // Renders a page to ink channels with overprint simulated. The ink values
    // are the file's own values: content is rendered in the document's CMYK
    // output intent when it has one, in DeviceCMYK otherwise.
    // `rotation` turns the view clockwise by 0, 90, 180 or 270 degrees.
    PageRender render(int page, double zoom, int rotation = 0);
    // Renders only `area` of the page (pixels at `zoom`, origin at the page's
    // top-left corner). The result is clipped to the page.
    PageRender renderTile(int page, double zoom, int rotation, const QRect &area);

    // Size, boxes and spot colours of a page, without rendering it.
    PageInfo pageInfo(int page);

    // Page size in points, display orientation, before view rotation.
    QSizeF pageSize(int page);

    // Places on one page where `text` occurs (case-insensitive).
    QList<SearchHit> search(int page, const QString &text, int rotation = 0);

    // Objects whose bounding box contains `point` (view coordinates in
    // points), topmost first. Clipping is not taken into account.
    QList<ObjectInfo> objectsAt(int page, QPointF point, int rotation = 0);

    // For engine-side code only (the preflight checker); the UI never
    // touches MuPDF.
    fz_context *context() const { return m_ctx; }
    fz_document *handle() const { return m_doc; }

private:
    Document() = default;
    static std::unique_ptr<Document> openImpl(const QString &path, const QByteArray *pdf, QString *error);
    void readInfo(const QString &path);

    // A page prepared for drawing: kept for the last few pages used, so
    // drawing many tiles of one page does not interpret the page each time.
    struct Prepared {
        int page = -1;
        fz_page *fzPage = nullptr;
        fz_display_list *list = nullptr;
        fz_separations *seps = nullptr;
        PageBoxes boxes; // rotation 0
    };
    Prepared *prepare(int page); // throws a MuPDF error on failure
    void dropPrepared(Prepared &p);

    fz_context *m_ctx = nullptr;
    fz_document *m_doc = nullptr;
    DocumentInfo m_info;
    std::vector<Prepared> m_prepared; // most recently used first
};

} // namespace engine
