#include "RenderWorker.h"

#include "preflight/Preflight.h"


void RenderWorker::loadPages(QList<engine::PageInfo> *pages)
{
    for (int i = 0; i < m_doc->info().pageCount; ++i)
        pages->append(m_doc->pageInfo(i));
}

void RenderWorker::openDocument(const QString &path)
{
    QString error;
    auto doc = engine::Document::open(path, &error);
    if (!doc) {
        emit openFailed(path, error);
        return;
    }
    m_doc = std::move(doc);
    m_state = engine::EditState::original(path, m_doc->info().pageCount);
    m_pdf.clear();
    QList<engine::PageInfo> pages;
    loadPages(&pages);
    emit documentOpened(m_doc->info(), pages);
}

void RenderWorker::applyEdits(const engine::EditState &state, int editId)
{
    QString error;
    QByteArray pdf;
    std::unique_ptr<engine::Document> doc;
    if (state.isOriginal()) {
        doc = engine::Document::open(state.files.value(0), &error); // back to the file as it is
    } else {
        pdf = engine::buildPdf(state, &error);
        if (!pdf.isEmpty())
            doc = engine::Document::openBuffer(pdf, state.files.value(0), &error);
    }
    if (!doc) {
        emit editFailed(error, editId);
        return;
    }
    m_doc = std::move(doc);
    m_state = state;
    m_pdf = pdf;
    QList<engine::PageInfo> pages;
    loadPages(&pages);
    emit documentEdited(m_doc->info(), pages, editId);
}

void RenderWorker::save(const QString &path, int saveId)
{
    QString error;
    QByteArray pdf = m_pdf;
    if (pdf.isEmpty()) // nothing edited: save a copy, rebuilt the same way
        pdf = engine::buildPdf(m_state, &error);
    const bool ok = !pdf.isEmpty() && engine::saveVerified(pdf, m_state, path, &error);
    emit saveFinished(ok, path, error, saveId);
}

void RenderWorker::renderTiles(const QList<TileKey> &tiles, double zoom, int rotation, int generation, int batchId)
{
    for (const TileKey &key : tiles) {
        if (!m_doc || batchId < m_latestBatch.load())
            return; // the view has moved on; a newer batch has the tiles it needs
        emit tileRendered(key, m_doc->renderTile(key.page, zoom, rotation, key.area()), generation);
    }
}

void RenderWorker::renderThumbnail(int page, int size, int rotation, const engine::CompositeOptions &options,
                                   int generation)
{
    if (!m_doc)
        return;
    const QSizeF pt = m_doc->pageSize(page);
    const double longest = qMax(pt.width(), pt.height());
    const engine::PageRender render = m_doc->render(page, longest > 0 ? size / longest : 0.1, rotation);
    emit thumbnailRendered(page, render.image ? engine::composite(*render.image, options) : QImage(), generation);
}

void RenderWorker::search(const QString &text, int rotation, int searchId)
{
    QList<engine::SearchHit> hits;
    if (m_doc) {
        for (int page = 0; page < m_doc->info().pageCount; ++page) {
            if (searchId < m_latestSearch.load())
                return; // replaced by a newer search
            hits += m_doc->search(page, text, rotation);
        }
    }
    emit searchFinished(text, hits, searchId);
}

void RenderWorker::inspect(int page, QPointF point, int rotation)
{
    if (m_doc)
        emit objectsFound(page, m_doc->objectsAt(page, point, rotation));
}

void RenderWorker::runPreflight(int standard, int checkId)
{
    if (!m_doc)
        return;
    const preflight::Report report =
        preflight::run(*m_doc, preflight::Standard(standard), {}, [this, checkId](int page, int count) {
            emit preflightProgress(page, count, checkId);
            return checkId >= m_latestPreflight.load();
        });
    emit preflightFinished(report, checkId);
}
