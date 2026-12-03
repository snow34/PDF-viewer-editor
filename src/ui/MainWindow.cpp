#include "MainWindow.h"

#include "OutputPreviewPanel.h"
#include "PageBoxesDialog.h"
#include "PageView.h"
#include "PreflightPanel.h"
#include "ProfileDialog.h"
#include "CompositeWorker.h"
#include "RenderWorker.h"
#include "engine/Compositor.h"

#include <QApplication>

#include <cmath>
#include <tuple>
#include <QCloseEvent>
#include <QDesktopServices>
#include <QHBoxLayout>
#include <QMenu>
#include <QUrl>
#include <QWidgetAction>
#include <QDir>
#include <QLineEdit>
#include <QListWidget>
#include <QPainter>
#include <QTreeWidget>
#include <QDockWidget>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QMenuBar>
#include <QMessageBox>
#include <QScreen>
#include <QSet>
#include <QScrollBar>
#include <QSettings>
#include <QSpinBox>
#include <QStatusBar>
#include <QStyle>
#include <QTimer>
#include <QToolBar>

namespace {
const double kMinZoom = 0.05;
const double kMaxZoom = 64.0;
const int kMaxStoredTiles = 160; // ink channels kept, about 1 MB each with four inks
const double kMmPerPoint = 25.4 / 72.0;
const int kThumbnailSize = 120;
} // namespace

MainWindow::MainWindow(bool safeMode) : m_safeMode(safeMode)
{
    qRegisterMetaType<engine::PageRender>();
    qRegisterMetaType<engine::DocumentInfo>();
    qRegisterMetaType<QList<QSizeF>>();
    qRegisterMetaType<QList<engine::SearchHit>>();
    qRegisterMetaType<QList<engine::ObjectInfo>>();
    qRegisterMetaType<preflight::Report>();
    qRegisterMetaType<engine::PageInfo>();
    qRegisterMetaType<QList<engine::PageInfo>>();
    qRegisterMetaType<TileKey>();
    qRegisterMetaType<QList<TileKey>>();
    qRegisterMetaType<engine::EditState>();

    // Created before anything that can make the system send a resize event:
    // on Windows that happens while the panels below are still being built.
    // While the window is being dragged to a new size, the page is rendered
    // again only once the resizing pauses.
    m_resizeTimer = new QTimer(this);
    m_resizeTimer->setSingleShot(true);
    m_resizeTimer->setInterval(120);
    connect(m_resizeTimer, &QTimer::timeout, this, [this] {
        if (m_fit && m_info.pageCount > 0)
            setZoom(fitZoom());
    });
    // Scrolling produces many small view changes; tiles are asked for once
    // per pass of the event loop.
    m_scheduleTimer = new QTimer(this);
    m_scheduleTimer->setSingleShot(true);
    m_scheduleTimer->setInterval(0);
    connect(m_scheduleTimer, &QTimer::timeout, this, &MainWindow::scheduleTiles);

    setWindowTitle(QApplication::applicationDisplayName());
    resize(1200, 820);

    m_view = new PageView;
    setCentralWidget(m_view);

    m_panel = new OutputPreviewPanel;
    // Output Preview is its own window that floats above the main window and
    // can be dragged anywhere, including onto another screen.
    m_previewWindow = new QDockWidget(tr("Output Preview"), this);
    m_previewWindow->setObjectName(QStringLiteral("outputPreview"));
    m_previewWindow->setWidget(m_panel);
    m_previewWindow->setAllowedAreas(Qt::NoDockWidgetArea);
    m_previewWindow->setFeatures(QDockWidget::DockWidgetClosable | QDockWidget::DockWidgetMovable
                                 | QDockWidget::DockWidgetFloatable);
    addDockWidget(Qt::RightDockWidgetArea, m_previewWindow);
    m_previewWindow->setFloating(true);

    // Thumbnails and the object inspector are ordinary panels: docked by
    // default, and they can be dragged out into their own windows.
    m_thumbnails = new QListWidget;
    m_thumbnails->setObjectName(QStringLiteral("thumbnails"));
    m_thumbnails->setViewMode(QListView::IconMode);
    m_thumbnails->setIconSize(QSize(kThumbnailSize, kThumbnailSize));
    m_thumbnails->setFlow(QListView::TopToBottom);
    m_thumbnails->setWrapping(false);
    m_thumbnails->setMovement(QListView::Static);
    // Select several pages with Ctrl/Shift; drag them to reorder.
    m_thumbnails->setSelectionMode(QAbstractItemView::ExtendedSelection);
    m_thumbnails->setDragDropMode(QAbstractItemView::InternalMove);
    m_thumbnails->setDefaultDropAction(Qt::MoveAction);
    m_thumbnails->setContextMenuPolicy(Qt::CustomContextMenu);
    connect(m_thumbnails, &QWidget::customContextMenuRequested, this, &MainWindow::showThumbnailMenu);
    // Handled once the drop has finished, not while the list is moving rows.
    connect(m_thumbnails->model(), &QAbstractItemModel::rowsMoved, this, &MainWindow::onThumbnailsReordered,
            Qt::QueuedConnection);
    m_thumbnails->setSpacing(6);
    m_thumbnails->setMinimumWidth(kThumbnailSize + 40);
    m_thumbnails->setMaximumWidth(kThumbnailSize + 60);
    m_thumbnailDock = new QDockWidget(tr("Pages"), this);
    m_thumbnailDock->setObjectName(QStringLiteral("thumbnailPanel"));
    m_thumbnailDock->setWidget(m_thumbnails);
    addDockWidget(Qt::LeftDockWidgetArea, m_thumbnailDock);
    connect(m_thumbnails, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row >= 0)
            goToPage(row);
    });

    m_inspector = new QTreeWidget;
    m_inspector->setObjectName(QStringLiteral("inspector"));
    m_inspector->setHeaderLabels({ tr("Property"), tr("Value") });
    m_inspector->setMinimumWidth(260);
    m_inspectorDock = new QDockWidget(tr("Object Inspector"), this);
    m_inspectorDock->setObjectName(QStringLiteral("inspectorPanel"));
    m_inspectorDock->setWidget(m_inspector);
    addDockWidget(Qt::RightDockWidgetArea, m_inspectorDock);
    new QTreeWidgetItem(m_inspector, { tr("Click on the page to inspect what is there.") });
    m_inspector->setFirstColumnSpanned(0, QModelIndex(), true);

    m_preflight = new PreflightPanel;
    m_preflightDock = new QDockWidget(tr("Preflight"), this);
    m_preflightDock->setObjectName(QStringLiteral("preflightPanel"));
    m_preflightDock->setWidget(m_preflight);
    addDockWidget(Qt::RightDockWidgetArea, m_preflightDock);
    tabifyDockWidget(m_inspectorDock, m_preflightDock);
    m_inspectorDock->raise();
    connect(m_preflight, &PreflightPanel::checkRequested, this, &MainWindow::startPreflight);
    connect(m_preflight, &PreflightPanel::stopRequested, this, [this] {
        m_worker->setLatestPreflight(m_preflightId + 1); // the running check sees a newer id and stops
    });
    connect(m_preflight, &PreflightPanel::findingActivated, this, &MainWindow::showFinding);

    m_searchBar = new QToolBar(tr("Search"), this);
    m_searchBar->setObjectName(QStringLiteral("searchBar"));
    m_searchBar->setMovable(false);
    m_searchField = new QLineEdit;
    m_searchField->setObjectName(QStringLiteral("searchField"));
    m_searchField->setPlaceholderText(tr("Find text in the document"));
    m_searchField->setClearButtonEnabled(true);
    m_searchField->setMaximumWidth(320);
    m_searchStatus = new QLabel;
    m_searchStatus->setObjectName(QStringLiteral("searchStatus"));
    m_searchBar->addWidget(new QLabel(tr(" Find: ")));
    m_searchBar->addWidget(m_searchField);
    addToolBar(Qt::BottomToolBarArea, m_searchBar);
    m_searchBar->hide();
    connect(m_searchField, &QLineEdit::returnPressed, this, [this] {
        if (m_searchField->text() == m_searchText && !m_hits.isEmpty())
            stepSearch(1);
        else
            startSearch();
    });

    m_banner = new QLabel;
    m_sizeLabel = new QLabel;
    m_zoomLabel = new QLabel;
    statusBar()->addWidget(m_banner, 1);
    statusBar()->addPermanentWidget(m_sizeLabel);
    statusBar()->addPermanentWidget(m_zoomLabel);

    buildActions();
    connect(&m_customization, &Customization::changed, this, &MainWindow::applyCustomization);
    m_customization.setWatching(m_devModeAction->isChecked());
    applyCustomization();

    m_worker = new RenderWorker;
    m_worker->moveToThread(&m_thread);
    connect(&m_thread, &QThread::finished, m_worker, &QObject::deleteLater);
    connect(this, &MainWindow::requestOpen, m_worker, &RenderWorker::openDocument);
    connect(this, &MainWindow::requestTiles, m_worker, &RenderWorker::renderTiles);
    connect(m_worker, &RenderWorker::documentOpened, this, &MainWindow::onOpened);
    connect(m_worker, &RenderWorker::tileRendered, this, &MainWindow::onTileRendered);
    connect(this, &MainWindow::requestThumbnail, m_worker, &RenderWorker::renderThumbnail);
    connect(this, &MainWindow::requestSearch, m_worker, &RenderWorker::search);
    connect(this, &MainWindow::requestInspect, m_worker, &RenderWorker::inspect);
    connect(m_worker, &RenderWorker::thumbnailRendered, this, &MainWindow::onThumbnail);
    connect(m_worker, &RenderWorker::searchFinished, this, &MainWindow::onSearchFinished);
    connect(m_worker, &RenderWorker::objectsFound, this, &MainWindow::onObjectsFound);
    connect(this, &MainWindow::requestPreflight, m_worker, &RenderWorker::runPreflight);
    connect(m_worker, &RenderWorker::preflightProgress, this, [this](int page, int count, int id) {
        if (id == m_preflightId)
            m_preflight->setProgress(page, count);
    });
    connect(m_worker, &RenderWorker::preflightFinished, this, [this](const preflight::Report &report, int id) {
        if (id != m_preflightId)
            return; // belongs to a document that has been closed since
        m_preflight->setReport(report);
        updateBanner();
    });
    connect(this, &MainWindow::requestEdits, m_worker, &RenderWorker::applyEdits);
    connect(this, &MainWindow::requestSave, m_worker, &RenderWorker::save);
    connect(m_worker, &RenderWorker::documentEdited, this, &MainWindow::onDocumentEdited);
    connect(m_worker, &RenderWorker::saveFinished, this, &MainWindow::onSaveFinished);
    connect(m_worker, &RenderWorker::editFailed, this, [this](const QString &error, int editId) {
        if (editId != m_editId)
            return;
        // Go back to the last state that worked.
        if (!m_undo.isEmpty()) {
            m_edit = m_undo.takeLast();
            m_undoText.removeLast();
        }
        updateEditActions();
        m_editShown = editId;
        QMessageBox::warning(this, tr("Edit pages"), tr("The change could not be made:\n\n%1").arg(error));
        sendEdit(m_page);
    });
    connect(m_worker, &RenderWorker::openFailed, this, [this](const QString &path, const QString &error) {
        QMessageBox::warning(this, windowTitle(),
                             tr("Could not open %1\n\n%2").arg(QDir::toNativeSeparators(path), error));
    });
    m_thread.start();

    qRegisterMetaType<std::shared_ptr<engine::SeparatedImage>>();
    qRegisterMetaType<engine::CompositeOptions>();
    m_compositor = new CompositeWorker;
    m_compositor->moveToThread(&m_compositeThread);
    connect(&m_compositeThread, &QThread::finished, m_compositor, &QObject::deleteLater);
    connect(this, &MainWindow::requestTileComposite, m_compositor, &CompositeWorker::composeTile);
    connect(m_compositor, &CompositeWorker::tileComposed, this, &MainWindow::onTileComposed);
    m_compositeThread.start();

    m_systemMonitorProfile = engine::ProfileLibrary::systemMonitorProfile();

    connect(m_view, &PageView::zoomRequested, this, &MainWindow::zoomBy);
    connect(m_view, &PageView::fileDropped, this, &MainWindow::openFile);
    connect(m_view, &PageView::viewChanged, m_scheduleTimer, qOverload<>(&QTimer::start));
    connect(m_view, &PageView::currentPageChanged, this, &MainWindow::onCurrentPageChanged);
    connect(m_view, &PageView::hovered, this, [this](int page, QPointF point) {
        m_hoverPage = page;
        m_hoverPoint = point;
        showInkValues();
    });
    connect(m_view, &PageView::clicked, this, [this](int page, QPointF point) {
        if (m_info.pageCount > 0)
            emit requestInspect(page, point, m_rotation);
    });
    connect(m_view, &PageView::hoverLeft, this, [this] {
        m_hoverPage = -1;
        m_panel->setInkValues({});
    });
    connect(m_panel, &OutputPreviewPanel::displayChanged, this, &MainWindow::recomposite);
    m_panel->setBoxActions({ m_boxTrim, m_boxBleed, m_boxCrop, m_boxArt, m_boxMedia });
    applyBoxVisibility();

    refreshProfiles();
    updateBanner();
}

MainWindow::~MainWindow()
{
    m_thread.quit();
    m_compositeThread.quit();
    m_thread.wait();
    m_compositeThread.wait();
}

QAction *MainWindow::addItem(const QString &id, const QString &text, const QString &help,
                             const QKeySequence &shortcut)
{
    auto *action = new QAction(text, this);
    action->setShortcut(shortcut);
    addAction(action); // keeps the shortcut working when the item is in no menu
    m_items.insert(id, action);
    m_defaultShortcuts.insert(id, shortcut);
    m_itemHelp.append({ id, help });
    return action;
}

void MainWindow::buildActions()
{
    // Every item gets an id. layout.json decides where the items appear.
    connect(addItem(QStringLiteral("file.open"), tr("&Open…"), tr("Open a PDF file"), QKeySequence::Open),
            &QAction::triggered, this, &MainWindow::chooseFile);
    connect(addItem(QStringLiteral("file.properties"), tr("&Properties…"), tr("Document properties"),
                    QKeySequence(tr("Ctrl+D"))),
            &QAction::triggered, this, &MainWindow::showProperties);
    connect(addItem(QStringLiteral("file.quit"), tr("&Quit"), tr("Close the app"), QKeySequence::Quit),
            &QAction::triggered, this, &QWidget::close); // closing asks about unsaved changes
    m_saveAction = addItem(QStringLiteral("file.save"), tr("&Save"), tr("Save the edited document"), QKeySequence::Save);
    connect(m_saveAction, &QAction::triggered, this, &MainWindow::save);
    connect(addItem(QStringLiteral("file.saveAs"), tr("Save &as…"), tr("Save the document under a new name"),
                    QKeySequence::SaveAs),
            &QAction::triggered, this, &MainWindow::saveAs);

    m_undoAction = addItem(QStringLiteral("edit.undo"), tr("&Undo"), tr("Undo the last page change"), QKeySequence::Undo);
    connect(m_undoAction, &QAction::triggered, this, &MainWindow::undo);
    m_redoAction = addItem(QStringLiteral("edit.redo"), tr("&Redo"), tr("Redo the page change that was undone"),
                           QKeySequence::Redo);
    connect(m_redoAction, &QAction::triggered, this, &MainWindow::redo);

    // Pages menu: changes to the document's pages, all undoable.
    connect(addItem(QStringLiteral("pages.rotateLeft"), tr("Rotate pages &left"),
                    tr("Turn the selected pages 90° anticlockwise in the document")),
            &QAction::triggered, this, [this] { rotatePages(-90); });
    connect(addItem(QStringLiteral("pages.rotateRight"), tr("Rotate pages &right"),
                    tr("Turn the selected pages 90° clockwise in the document")),
            &QAction::triggered, this, [this] { rotatePages(90); });
    connect(addItem(QStringLiteral("pages.rotate180"), tr("Rotate pages &180°"),
                    tr("Turn the selected pages upside down in the document")),
            &QAction::triggered, this, [this] { rotatePages(180); });
    connect(addItem(QStringLiteral("pages.delete"), tr("&Delete pages"), tr("Remove the selected pages")),
            &QAction::triggered, this, &MainWindow::deletePages);
    connect(addItem(QStringLiteral("pages.insertFile"), tr("&Insert pages from file…"),
                    tr("Insert all pages of other PDFs after the selected page (merge)")),
            &QAction::triggered, this, &MainWindow::insertPagesFromFiles);
    connect(addItem(QStringLiteral("pages.insertBlank"), tr("Insert &blank page"),
                    tr("Insert an empty page of the same size after the selected page")),
            &QAction::triggered, this, &MainWindow::insertBlankPage);
    connect(addItem(QStringLiteral("pages.boxes"), tr("Page &boxes…"),
                    tr("Set the TrimBox, BleedBox, CropBox and ArtBox")),
            &QAction::triggered, this, &MainWindow::editPageBoxes);

    // In the Pages panel the Delete key removes the selected pages.
    auto *deleteKey = new QAction(this);
    deleteKey->setShortcut(QKeySequence::Delete);
    deleteKey->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    connect(deleteKey, &QAction::triggered, this, &MainWindow::deletePages);
    m_thumbnails->addAction(deleteKey);

    connect(addItem(QStringLiteral("view.zoomIn"), tr("Zoom &in"), tr("Zoom in"), QKeySequence::ZoomIn),
            &QAction::triggered, this, [this] { zoomBy(1); });
    connect(addItem(QStringLiteral("view.zoomOut"), tr("Zoom &out"), tr("Zoom out"), QKeySequence::ZoomOut),
            &QAction::triggered, this, [this] { zoomBy(-1); });
    connect(addItem(QStringLiteral("view.actualSize"), tr("&Actual size"), tr("Show the page at 100 %"),
                    QKeySequence(tr("Ctrl+1"))),
            &QAction::triggered, this, [this] {
                m_fit = false;
                m_fitAction->setChecked(false);
                setZoom(logicalDpiX() / 72.0);
            });
    m_fitAction = addItem(QStringLiteral("view.fitPage"), tr("&Fit page"), tr("Fit the whole page in the window"),
                          QKeySequence(tr("Ctrl+0")));
    m_fitAction->setCheckable(true);
    m_fitAction->setChecked(true);
    connect(m_fitAction, &QAction::triggered, this, &MainWindow::setFit);
    connect(addItem(QStringLiteral("view.previousPage"), tr("&Previous page"), tr("Go to the previous page"),
                    QKeySequence(Qt::Key_PageUp)),
            &QAction::triggered, this, [this] { goToPage(m_page - 1); });
    connect(addItem(QStringLiteral("view.nextPage"), tr("&Next page"), tr("Go to the next page"),
                    QKeySequence(Qt::Key_PageDown)),
            &QAction::triggered, this, [this] { goToPage(m_page + 1); });

    connect(addItem(QStringLiteral("view.rotateLeft"), tr("Rotate &left"), tr("Turn the view 90° anticlockwise (the file is not changed)"),
                    QKeySequence(tr("Ctrl+Shift+-"))),
            &QAction::triggered, this, [this] { rotateBy(-90); });
    connect(addItem(QStringLiteral("view.rotateRight"), tr("Rotate &right"), tr("Turn the view 90° clockwise"),
                    QKeySequence(tr("Ctrl+Shift++"))),
            &QAction::triggered, this, [this] { rotateBy(90); });

    // One switch per page box. The colour (kept in data()) matches the line drawn on the page.
    {
        QSettings settings;
        // An older version had a single switch for all boxes; honour it when it was off.
        const bool allOff = !settings.value(QStringLiteral("showBoxes"), true).toBool();
        struct Box {
            QAction **action;
            const char *id, *key;
            QString text, help, colour;
            bool on;
        };
        const Box boxes[] = {
            { &m_boxTrim, "view.boxTrim", "showBox/trim", tr("&Trim box"), tr("Show the TrimBox (green)"), "#00aa00", true },
            { &m_boxBleed, "view.boxBleed", "showBox/bleed", tr("&Bleed box"), tr("Show the BleedBox (blue)"), "#0078ff", true },
            { &m_boxCrop, "view.boxCrop", "showBox/crop", tr("&Crop box"), tr("Show the CropBox (purple)"), "#9600c8", false },
            { &m_boxArt, "view.boxArt", "showBox/art", tr("&Art box"), tr("Show the ArtBox (red)"), "#dc0000", true },
            { &m_boxMedia, "view.boxMedia", "showBox/media", tr("&Media box"), tr("Show the MediaBox (grey)"), "#5a5a5a", false },
        };
        for (const Box &box : boxes) {
            QAction *action = addItem(QString::fromLatin1(box.id), box.text, box.help);
            action->setCheckable(true);
            action->setData(box.colour);
            action->setToolTip(box.help);
            const QString key = QString::fromLatin1(box.key);
            action->setChecked(settings.value(key, box.on && !allOff).toBool());
            connect(action, &QAction::toggled, this, [this, key](bool on) {
                QSettings().setValue(key, on);
                applyBoxVisibility();
            });
            *box.action = action;
        }
    }

    connect(addItem(QStringLiteral("edit.find"), tr("&Find…"), tr("Search for text"), QKeySequence::Find),
            &QAction::triggered, this, &MainWindow::showSearchBar);
    connect(addItem(QStringLiteral("edit.findNext"), tr("Find &next"), tr("Go to the next search result"),
                    QKeySequence::FindNext),
            &QAction::triggered, this, [this] { stepSearch(1); });
    connect(addItem(QStringLiteral("edit.findPrevious"), tr("Find &previous"),
                    tr("Go to the previous search result"), QKeySequence::FindPrevious),
            &QAction::triggered, this, [this] { stepSearch(-1); });
    m_searchBar->addAction(m_items.value(QStringLiteral("edit.findPrevious")));
    m_searchBar->addAction(m_items.value(QStringLiteral("edit.findNext")));
    m_searchBar->addWidget(m_searchStatus);
    auto *spacer = new QWidget;
    spacer->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    m_searchBar->addWidget(spacer);
    m_searchBar->addAction(tr("Close"), this, [this] {
        m_searchBar->hide();
        m_hits.clear();
        m_currentHit = -1;
        m_searchText.clear();
        m_searchStatus->clear();
        m_view->setSearchHits({}, -1, {});
    });

    for (const auto &panel : { std::make_tuple(QStringLiteral("window.thumbnails"), m_thumbnailDock,
                                               tr("Show or hide the page thumbnails")),
                               std::make_tuple(QStringLiteral("window.inspector"), m_inspectorDock,
                                               tr("Show or hide the Object Inspector")) }) {
        QAction *toggle = std::get<1>(panel)->toggleViewAction();
        m_items.insert(std::get<0>(panel), toggle);
        m_itemHelp.append({ std::get<0>(panel), std::get<2>(panel) });
    }

    connect(addItem(QStringLiteral("tools.preflight"), tr("Pre&flight"),
                    tr("Check the file against a PDF/X standard"), QKeySequence(tr("Ctrl+Shift+X"))),
            &QAction::triggered, this, [this] {
                m_preflightDock->show();
                m_preflightDock->raise();
                startPreflight();
            });
    m_items.insert(QStringLiteral("window.preflight"), m_preflightDock->toggleViewAction());
    m_itemHelp.append({ QStringLiteral("window.preflight"), tr("Show or hide the Preflight panel") });

    connect(addItem(QStringLiteral("help.about"), tr("&About Prepress PDF"), tr("Version and licences")),
            &QAction::triggered, this, [this] {
                QMessageBox::about(
                    this, tr("About Prepress PDF"),
                    tr("<h3>Prepress PDF %1</h3>"
                       "<p>A PDF viewer for print production.</p>"
                       "<p>Free software under the GNU Affero General Public License v3. "
                       "Source code: <a href=\"https://github.com/snow34/PDF-viewer-editor\">"
                       "github.com/snow34/PDF-viewer-editor</a></p>"
                       "<p>Built with MuPDF (AGPL), Qt %2 (LGPL) and Little CMS (MIT). "
                       "See THIRD-PARTY-NOTICES.txt for details.</p>")
                        .arg(QStringLiteral(APP_VERSION), QString::fromLatin1(qVersion())));
            });

    connect(addItem(QStringLiteral("tools.profiles"), tr("&Colour profiles…"), tr("Manage ICC profiles")),
            &QAction::triggered, this, &MainWindow::showProfiles);

    QAction *togglePreview = m_previewWindow->toggleViewAction();
    togglePreview->setShortcut(QKeySequence(tr("Ctrl+Shift+Y")));
    addAction(togglePreview);
    m_items.insert(QStringLiteral("window.outputPreview"), togglePreview);
    m_defaultShortcuts.insert(QStringLiteral("window.outputPreview"), togglePreview->shortcut());
    m_itemHelp.append({ QStringLiteral("window.outputPreview"), tr("Show or hide the Output Preview window") });

    // Two items that are not plain commands.
    m_recent = new QMenu(tr("Open &recent"), this);
    m_items.insert(QStringLiteral("file.recent"), m_recent->menuAction());
    m_itemHelp.append({ QStringLiteral("file.recent"), tr("Submenu with recently opened files (menus only)") });

    auto *pageBox = new QWidget;
    auto *pageLayout = new QHBoxLayout(pageBox);
    pageLayout->setContentsMargins(0, 0, 0, 0);
    m_pageSpin = new QSpinBox;
    m_pageSpin->setRange(0, 0);
    m_pageSpin->setKeyboardTracking(false);
    m_pageCount = new QLabel;
    pageLayout->addWidget(m_pageSpin);
    pageLayout->addWidget(m_pageCount);
    auto *pageAction = new QWidgetAction(this);
    pageAction->setDefaultWidget(pageBox);
    m_items.insert(QStringLiteral("pageNumber"), pageAction);
    m_itemHelp.append({ QStringLiteral("pageNumber"), tr("Page number box (toolbar only)") });
    connect(m_pageSpin, &QSpinBox::valueChanged, this, [this](int v) { goToPage(v - 1); });

    m_toolBar = addToolBar(tr("Main"));
    m_toolBar->setObjectName(QStringLiteral("mainToolBar"));
    m_toolBar->setMovable(false);
    m_toolBar->setToolButtonStyle(Qt::ToolButtonTextOnly);

    // The Customise menu is always added by the app and cannot be removed
    // through layout.json, so there is always a way back.
    m_customiseMenu = new QMenu(tr("&Customise"), this);
    m_devModeAction = m_customiseMenu->addAction(tr("&Developer mode"));
    m_devModeAction->setObjectName(QStringLiteral("devMode"));
    m_devModeAction->setCheckable(true);
    m_devModeAction->setChecked(!m_safeMode && QSettings().value(QStringLiteral("devMode"), false).toBool());
    connect(m_devModeAction, &QAction::toggled, this, &MainWindow::setDevMode);
    m_customiseMenu->addSeparator();
    auto open = [](const QString &path) { QDesktopServices::openUrl(QUrl::fromLocalFile(path)); };
    m_devActions << m_customiseMenu->addAction(tr("Open customisation &folder"),
                                               this, [open] { open(Customization::dir()); })
                 << m_customiseMenu->addAction(tr("Edit &theme (theme.qss)"),
                                               this, [open] { open(Customization::themePath()); })
                 << m_customiseMenu->addAction(tr("Edit &layout (layout.json)"),
                                               this, [open] { open(Customization::layoutPath()); })
                 << m_customiseMenu->addAction(tr("&Reload now"), this, &MainWindow::applyCustomization)
                 << m_customiseMenu->addAction(tr("&Available items…"), this, &MainWindow::showItemList)
                 << m_customiseMenu->addAction(tr("Reset to &defaults…"), this, &MainWindow::resetCustomization);
    for (QAction *action : m_devActions)
        action->setEnabled(m_devModeAction->isChecked());
    if (m_devModeAction->isChecked())
        Customization::writeMissingFiles(m_itemHelp);

    updateRecentMenu();
}

void MainWindow::applyBoxVisibility()
{
    PageView::BoxVisibility show;
    show.trim = m_boxTrim->isChecked();
    show.bleed = m_boxBleed->isChecked();
    show.crop = m_boxCrop->isChecked();
    show.art = m_boxArt->isChecked();
    show.media = m_boxMedia->isChecked();
    m_view->setVisibleBoxes(show);
}

void MainWindow::setDevMode(bool on)
{
    QSettings().setValue(QStringLiteral("devMode"), on);
    for (QAction *action : m_devActions)
        action->setEnabled(on);
    if (on)
        Customization::writeMissingFiles(m_itemHelp);
    m_customization.setWatching(on);
    applyCustomization();
    if (on)
        statusBar()->showMessage(tr("Developer mode is on. Files are in %1")
                                     .arg(QDir::toNativeSeparators(Customization::dir())), 10000);
}

void MainWindow::applyCustomization()
{
    QStringList problems;
    QString error;
    const Layout layout = m_safeMode ? Customization::defaultLayout() : Customization::loadLayout(&error);
    if (!error.isEmpty())
        problems << error;
    applyLayout(layout, &problems);
    qApp->setStyleSheet(m_safeMode ? QString() : Customization::loadTheme());
    if (!problems.isEmpty())
        statusBar()->showMessage(tr("Customisation: %1").arg(problems.join(QStringLiteral("; "))), 15000);
    else if (m_devModeAction->isChecked())
        statusBar()->showMessage(tr("Theme and layout loaded."), 3000);
}

void MainWindow::applyLayout(const Layout &layout, QStringList *problems)
{
    // Separators belong to one layout and are thrown away with it.
    m_toolBar->clear();
    menuBar()->clear();
    delete m_layoutObjects;
    m_layoutObjects = new QObject(this);
    auto fill = [&](QWidget *target, const QStringList &ids, bool isToolBar) {
        for (const QString &id : ids) {
            if (id == QLatin1String("-")) {
                auto *separator = new QAction(m_layoutObjects);
                separator->setSeparator(true);
                target->addAction(separator);
                continue;
            }
            QAction *action = m_items.value(id);
            const bool wrongPlace = (isToolBar && id == QLatin1String("file.recent"))
                                    || (!isToolBar && id == QLatin1String("pageNumber"));
            if (!action || wrongPlace) {
                problems->append(action ? tr("\"%1\" cannot be used there").arg(id)
                                        : tr("unknown item \"%1\"").arg(id));
                continue;
            }
            target->addAction(action);
        }
    };

    fill(m_toolBar, layout.toolbar, true);
    m_toolBar->setVisible(!layout.toolbar.isEmpty());

    // Menus made for the previous layout are deleted; the items themselves
    // belong to the window and are reused.
    const auto oldMenus = menuBar()->findChildren<QMenu *>(QString(), Qt::FindDirectChildrenOnly);
    for (QMenu *menu : oldMenus)
        menu->deleteLater();
    for (const MenuLayout &m : layout.menus) {
        auto *menu = new QMenu(m.title, menuBar());
        fill(menu, m.items, false);
        menuBar()->addMenu(menu);
    }
    menuBar()->addMenu(m_customiseMenu);

    for (auto it = m_defaultShortcuts.begin(); it != m_defaultShortcuts.end(); ++it)
        m_items.value(it.key())->setShortcut(it.value());
    for (auto it = layout.shortcuts.begin(); it != layout.shortcuts.end(); ++it) {
        QAction *action = m_defaultShortcuts.contains(it.key()) ? m_items.value(it.key()) : nullptr;
        if (!action) {
            problems->append(tr("shortcut for unknown item \"%1\"").arg(it.key()));
            continue;
        }
        const QKeySequence keys(it.value());
        if (!it.value().isEmpty() && keys.isEmpty())
            problems->append(tr("\"%1\" is not a valid shortcut").arg(it.value()));
        else
            action->setShortcut(keys);
    }
}

void MainWindow::showItemList()
{
    QStringList lines;
    for (const auto &item : m_itemHelp)
        lines << QStringLiteral("%1 — %2").arg(item.first, item.second);
    lines << QString() << tr("Use \"-\" for a separator. The same list is in HOW-TO.txt in the customisation folder.");
    QMessageBox::information(this, tr("Available items"), lines.join(QLatin1Char('\n')));
}

void MainWindow::resetCustomization()
{
    if (QMessageBox::question(this, tr("Reset to defaults"),
                              tr("Delete your theme.qss and layout.json and go back to the standard "
                                 "look and layout? This cannot be undone."))
        != QMessageBox::Yes)
        return;
    if (!Customization::removeFiles())
        QMessageBox::warning(this, tr("Reset to defaults"), tr("The files could not be deleted."));
    if (m_devModeAction->isChecked())
        Customization::writeMissingFiles(m_itemHelp);
    applyCustomization();
}

void MainWindow::chooseFile()
{
    const QString dir = QFileInfo(m_info.path).absolutePath();
    const QString path = QFileDialog::getOpenFileName(this, tr("Open PDF"), dir, tr("PDF files (*.pdf)"));
    if (!path.isEmpty())
        openFile(path);
}

void MainWindow::openFile(const QString &path)
{
    if (!confirmDiscard())
        return;
    m_worker->setLatestBatch(++m_batchId); // stop drawing tiles of the current file first
    emit requestOpen(QFileInfo(path).absoluteFilePath());
}

void MainWindow::onOpened(const engine::DocumentInfo &info, const QList<engine::PageInfo> &pages)
{
    m_info = info;
    m_pages = pages;
    m_edit = engine::EditState::original(info.path, info.pageCount);
    m_undo.clear();
    m_redo.clear();
    m_undoText.clear();
    m_redoText.clear();
    m_dirty = false;
    m_sizes.clear();
    for (const engine::PageInfo &page : pages)
        m_sizes.append(page.size);
    m_page = 0;
    m_rotation = 0;
    m_hits.clear();
    m_currentHit = -1;
    m_searchText.clear();
    m_searchStatus->clear();
    m_hoverPage = -1;
    m_worker->setLatestPreflight(++m_preflightId); // stops a check of the previous document
    m_preflight->setRunning(false);
    m_preflight->setDocument(info.path, info.pdfxVersion);
    setWindowTitle(QStringLiteral("%1 – %2").arg(QFileInfo(info.path).fileName(),
                                                 QApplication::applicationDisplayName()));

    QSettings settings;
    QStringList recent = settings.value(QStringLiteral("recentFiles")).toStringList();
    recent.removeAll(info.path);
    recent.prepend(info.path);
    settings.setValue(QStringLiteral("recentFiles"), recent.mid(0, 10));
    updateRecentMenu();

    // The separations list covers the whole document, not just one page.
    m_allInks = QStringList{ QStringLiteral("Cyan"), QStringLiteral("Magenta"), QStringLiteral("Yellow"),
                             QStringLiteral("Black") };
    for (const engine::PageInfo &page : pages)
        for (const QString &spot : page.spots)
            if (!m_allInks.contains(spot))
                m_allInks << spot;
    m_panel->setInks(m_allInks);

    {
        QSignalBlocker block(m_pageSpin);
        m_pageSpin->setRange(1, qMax(1, info.pageCount));
        m_pageSpin->setValue(1);
    }
    m_pageCount->setText(tr(" of %1 ").arg(info.pageCount));
    refreshProfiles();
    updateBanner();
    layoutPages();
    if (m_keepView.active) {
        // The file that was just saved, reopened: stay where we were.
        m_keepView.active = false;
        m_fit = m_keepView.fit;
        m_fitAction->setChecked(m_fit);
        m_page = qBound(0, m_keepView.page, qMax(0, info.pageCount - 1));
        setZoom(m_fit ? fitZoom() : m_keepView.zoom);
        m_view->scrollToPage(m_page);
    } else {
        m_fit = true;
        m_fitAction->setChecked(true);
        setZoom(fitZoom());
        m_view->scrollToPage(0);
    }
    onCurrentPageChanged(m_view->currentPage());
    restartThumbnails(true);
    updateEditActions();
}

// ------------------------------------------------------------ page editing

QList<int> MainWindow::selectedPages() const
{
    QList<int> rows;
    for (QListWidgetItem *item : m_thumbnails->selectedItems())
        rows.append(m_thumbnails->row(item));
    if (rows.isEmpty() && m_info.pageCount > 0)
        rows.append(m_page);
    std::sort(rows.begin(), rows.end());
    return rows;
}

void MainWindow::applyEdit(const engine::EditState &state, const QString &description, int pageAfter)
{
    m_undo.append(m_edit);
    m_undoText.append(description);
    m_redo.clear();
    m_redoText.clear();
    m_edit = state;
    m_dirty = true;
    statusBar()->showMessage(tr("%1 (not saved yet)").arg(description), 8000);
    sendEdit(pageAfter);
}

void MainWindow::sendEdit(int pageAfter)
{
    m_pageAfterEdit = pageAfter;
    m_worker->setLatestBatch(++m_batchId);
    emit requestEdits(m_edit, ++m_editId);
    updateEditActions();
}

void MainWindow::onDocumentEdited(const engine::DocumentInfo &info, const QList<engine::PageInfo> &pages, int editId)
{
    if (editId != m_editId)
        return; // a newer edit is on its way
    m_editShown = editId;
    m_info = info;
    m_pages = pages;
    m_sizes.clear();
    for (const engine::PageInfo &page : pages)
        m_sizes.append(page.size);
    m_hits.clear();
    m_currentHit = -1;
    m_searchStatus->clear();
    m_hoverPage = -1;
    // Old results describe a document that no longer exists.
    m_worker->setLatestPreflight(++m_preflightId);
    m_preflight->setRunning(false);
    m_preflight->setDocument(info.path, info.pdfxVersion);
    m_allInks = QStringList{ QStringLiteral("Cyan"), QStringLiteral("Magenta"), QStringLiteral("Yellow"),
                             QStringLiteral("Black") };
    for (const engine::PageInfo &page : pages)
        for (const QString &spot : page.spots)
            if (!m_allInks.contains(spot))
                m_allInks << spot;
    m_panel->setInks(m_allInks);
    {
        QSignalBlocker block(m_pageSpin);
        m_pageSpin->setRange(1, qMax(1, info.pageCount));
    }
    m_pageCount->setText(tr(" of %1 ").arg(info.pageCount));

    const int page = qBound(0, m_pageAfterEdit, qMax(0, info.pageCount - 1));
    layoutPages();
    setZoom(m_fit ? fitZoom() : m_view->zoom());
    m_page = page;
    m_view->scrollToPage(page);
    onCurrentPageChanged(m_view->currentPage());
    restartThumbnails(true);
    {
        QSignalBlocker block(m_thumbnails);
        m_thumbnails->clearSelection();
        m_thumbnails->setCurrentRow(page);
    }
    updateBanner();
    updateEditActions();
}

void MainWindow::updateEditActions()
{
    const QString name = QFileInfo(m_info.path).fileName();
    setWindowTitle(name.isEmpty() ? QApplication::applicationDisplayName()
                                  : QStringLiteral("%1%2 – %3")
                                        .arg(name, m_dirty ? QStringLiteral("*") : QString(),
                                             QApplication::applicationDisplayName()));
    m_undoAction->setEnabled(!m_undo.isEmpty());
    m_undoAction->setText(m_undo.isEmpty() ? tr("&Undo") : tr("&Undo: %1").arg(m_undoText.last()));
    m_redoAction->setEnabled(!m_redo.isEmpty());
    m_redoAction->setText(m_redo.isEmpty() ? tr("&Redo") : tr("&Redo: %1").arg(m_redoText.last()));
    m_saveAction->setEnabled(m_dirty);
}

void MainWindow::undo()
{
    if (m_undo.isEmpty())
        return;
    m_redo.append(m_edit);
    m_redoText.append(m_undoText.takeLast());
    m_edit = m_undo.takeLast();
    m_dirty = true; // even back at the start: the file on disk may be another one
    if (m_undo.isEmpty() && m_edit.isOriginal())
        m_dirty = false;
    statusBar()->showMessage(tr("Undone: %1").arg(m_redoText.last()), 5000);
    sendEdit(m_page);
}

void MainWindow::redo()
{
    if (m_redo.isEmpty())
        return;
    m_undo.append(m_edit);
    m_undoText.append(m_redoText.takeLast());
    m_edit = m_redo.takeLast();
    m_dirty = true;
    statusBar()->showMessage(tr("Redone: %1").arg(m_undoText.last()), 5000);
    sendEdit(m_page);
}

void MainWindow::rotatePages(int degrees)
{
    if (m_info.pageCount == 0)
        return;
    engine::EditState s = m_edit;
    const QList<int> rows = selectedPages();
    for (int row : rows)
        s.pages[row].rotate = ((s.pages[row].rotate + degrees) % 360 + 360) % 360;
    applyEdit(s, rows.size() == 1 ? tr("Rotated page %1").arg(rows.first() + 1)
                                  : tr("Rotated %1 pages").arg(rows.size()),
              rows.first());
}

void MainWindow::deletePages()
{
    if (m_info.pageCount == 0)
        return;
    const QList<int> rows = selectedPages();
    if (rows.size() >= m_edit.pages.size()) {
        QMessageBox::information(this, tr("Delete pages"), tr("A PDF needs at least one page; not every page can be deleted."));
        return;
    }
    engine::EditState s = m_edit;
    for (int i = int(rows.size()) - 1; i >= 0; --i)
        s.pages.removeAt(rows[i]);
    applyEdit(s, rows.size() == 1 ? tr("Deleted page %1").arg(rows.first() + 1)
                                  : tr("Deleted %1 pages").arg(rows.size()),
              rows.first());
}

void MainWindow::insertPagesFromFiles()
{
    if (m_info.pageCount == 0)
        return;
    const QStringList files = QFileDialog::getOpenFileNames(
        this, tr("Insert pages from"), QFileInfo(m_info.path).absolutePath(), tr("PDF files (*.pdf)"));
    if (files.isEmpty())
        return;
    engine::EditState s = m_edit;
    int at = selectedPages().last() + 1;
    const int first = at;
    int added = 0;
    for (const QString &file : files) {
        QString error;
        auto doc = engine::Document::open(file, &error);
        if (!doc || !doc->info().isPdf) {
            QMessageBox::warning(this, tr("Insert pages"),
                                 tr("%1 cannot be inserted:\n\n%2")
                                     .arg(QDir::toNativeSeparators(file), doc ? tr("it is not a PDF") : error));
            return;
        }
        s.files.append(QFileInfo(file).absoluteFilePath());
        for (int i = 0; i < doc->info().pageCount; ++i) {
            engine::EditedPage p;
            p.file = int(s.files.size()) - 1;
            p.page = i;
            s.pages.insert(at++, p);
            ++added;
        }
    }
    applyEdit(s, added == 1 ? tr("Inserted 1 page") : tr("Inserted %1 pages").arg(added), first);
}

void MainWindow::insertBlankPage()
{
    if (m_info.pageCount == 0)
        return;
    const int after = selectedPages().last();
    engine::EditState s = m_edit;
    engine::EditedPage p;
    p.blank = true;
    p.blankSize = m_pages.value(after).size; // same size as the page it follows, as it is shown
    s.pages.insert(after + 1, p);
    applyEdit(s, tr("Inserted a blank page"), after + 1);
}

void MainWindow::editPageBoxes()
{
    if (m_info.pageCount == 0)
        return;
    const QList<int> rows = selectedPages();
    PageBoxesDialog dialog(m_pages.value(rows.first()), int(rows.size()), m_info.pageCount, this);
    if (dialog.exec() != QDialog::Accepted)
        return;
    const engine::BoxEdit e = dialog.edit();
    if (e.isEmpty())
        return;
    engine::EditState s = m_edit;
    QList<int> pages = rows;
    if (dialog.allPages()) {
        pages.clear();
        for (int i = 0; i < s.pages.size(); ++i)
            pages.append(i);
    }
    for (int row : pages)
        s.pages[row].boxes.append(e);
    applyEdit(s, pages.size() == 1 ? tr("Changed the page boxes of page %1").arg(pages.first() + 1)
                                   : tr("Changed the page boxes of %1 pages").arg(pages.size()),
              m_page);
}

void MainWindow::onThumbnailsReordered()
{
    // Each item remembers which page it showed; their new order is the new page order.
    engine::EditState s = m_edit;
    s.pages.clear();
    int firstMoved = -1;
    for (int row = 0; row < m_thumbnails->count(); ++row) {
        const int from = m_thumbnails->item(row)->data(Qt::UserRole).toInt();
        if (from < 0 || from >= m_edit.pages.size())
            return; // not a list made for this document
        s.pages.append(m_edit.pages[from]);
        if (from != row && firstMoved < 0)
            firstMoved = row;
    }
    if (firstMoved < 0 || s.pages.size() != m_edit.pages.size())
        return;
    int target = 0;
    for (QListWidgetItem *item : m_thumbnails->selectedItems())
        target = m_thumbnails->row(item);
    applyEdit(s, tr("Moved pages"), target);
}

void MainWindow::showThumbnailMenu(const QPoint &pos)
{
    if (m_info.pageCount == 0)
        return;
    if (QListWidgetItem *item = m_thumbnails->itemAt(pos); item && !item->isSelected()) {
        m_thumbnails->clearSelection();
        item->setSelected(true);
    }
    QMenu menu(this);
    for (const char *id : { "pages.rotateLeft", "pages.rotateRight", "pages.rotate180", "-", "pages.delete", "-",
                            "pages.insertFile", "pages.insertBlank", "-", "pages.boxes" }) {
        if (QLatin1String(id) == QLatin1String("-"))
            menu.addSeparator();
        else
            menu.addAction(m_items.value(QLatin1String(id)));
    }
    menu.exec(m_thumbnails->viewport()->mapToGlobal(pos));
}

void MainWindow::save()
{
    if (m_info.pageCount == 0)
        return;
    // Only files this app wrote are overwritten without asking; anything else
    // is saved under a new name.
    if (m_savedThisSession.contains(m_info.path))
        saveTo(m_info.path);
    else
        saveAs();
}

void MainWindow::saveAs()
{
    if (m_info.pageCount == 0)
        return;
    const QFileInfo current(m_info.path);
    const QString suggestion =
        current.absolutePath() + QLatin1Char('/') + current.completeBaseName() + tr("-edited") + QStringLiteral(".pdf");
    QString path = QFileDialog::getSaveFileName(this, tr("Save as"), suggestion, tr("PDF files (*.pdf)"), nullptr,
                                                QFileDialog::DontConfirmOverwrite);
    if (path.isEmpty())
        return;
    if (!path.endsWith(QLatin1String(".pdf"), Qt::CaseInsensitive))
        path += QStringLiteral(".pdf");
    if (QFileInfo(path) == current) {
        if (QMessageBox::warning(this, tr("Replace the original?"),
                                 tr("This replaces the original file\n%1\n\nThe new file is checked before it "
                                    "replaces the original, but the original cannot be brought back afterwards.")
                                     .arg(QDir::toNativeSeparators(path)),
                                 QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel)
            != QMessageBox::Yes)
            return;
    } else if (QFile::exists(path)) {
        if (QMessageBox::question(this, tr("Save as"),
                                  tr("%1 already exists. Replace it?").arg(QDir::toNativeSeparators(path)))
            != QMessageBox::Yes)
            return;
    }
    saveTo(path);
}

void MainWindow::saveTo(const QString &path)
{
    statusBar()->showMessage(tr("Saving and checking %1…").arg(QDir::toNativeSeparators(path)));
    emit requestSave(QFileInfo(path).absoluteFilePath(), ++m_saveId);
}

void MainWindow::onSaveFinished(bool ok, const QString &path, const QString &message, int saveId)
{
    if (saveId != m_saveId)
        return;
    if (!ok) {
        statusBar()->clearMessage();
        QMessageBox::warning(this, tr("Not saved"), message);
        return;
    }
    m_savedThisSession.append(path);
    // The saved file becomes the document, so further changes start from it.
    m_dirty = false;
    m_keepView = { true, m_page, m_view->zoom(), m_fit };
    openFile(path);
    statusBar()->showMessage(tr("Saved and checked: %1").arg(QDir::toNativeSeparators(path)), 10000);
}

bool MainWindow::confirmDiscard()
{
    if (!m_dirty || !m_confirmDiscard)
        return true;
    const auto answer = QMessageBox::question(
        this, tr("Unsaved changes"),
        tr("%1 has page changes that are not saved. Save them first?").arg(QFileInfo(m_info.path).fileName()),
        QMessageBox::Save | QMessageBox::Discard | QMessageBox::Cancel, QMessageBox::Save);
    if (answer == QMessageBox::Discard)
        return true;
    if (answer == QMessageBox::Save)
        save(); // asynchronous: the open or close is not carried out now
    return false;
}

QSizeF MainWindow::viewSize(int page) const
{
    const QSizeF size = m_sizes.value(page);
    return m_rotation % 180 == 0 ? size : size.transposed();
}

engine::PageBoxes MainWindow::rotatedBoxes(int page) const
{
    engine::PageBoxes b = m_pages.value(page).boxes;
    for (QRectF *r : { &b.media, &b.crop, &b.bleed, &b.trim, &b.art })
        if (!r->isNull())
            *r = toCurrentRotation(*r, page);
    return b;
}

void MainWindow::layoutPages()
{
    QList<QSizeF> sizes;
    QList<engine::PageBoxes> boxes;
    for (int i = 0; i < m_pages.size(); ++i) {
        sizes.append(viewSize(i));
        boxes.append(rotatedBoxes(i));
    }
    m_view->setPages(sizes, boxes);
}

void MainWindow::rotateBy(int degrees)
{
    if (m_info.pageCount == 0)
        return;
    const int page = m_page;
    m_rotation = ((m_rotation + degrees) % 360 + 360) % 360;
    layoutPages();
    setZoom(m_fit ? fitZoom() : m_view->zoom());
    m_view->scrollToPage(page);
    restartThumbnails();
    if (!m_searchText.isEmpty())
        startSearch(); // result positions depend on the rotation
}

void MainWindow::restartThumbnails(bool rebuild)
{
    ++m_thumbGeneration;
    m_nextThumbnail = 0;
    QSignalBlocker block(m_thumbnails);
    if (rebuild || m_thumbnails->count() != m_info.pageCount) {
        m_thumbnails->clear();
        QPixmap blank(kThumbnailSize, kThumbnailSize);
        blank.fill(Qt::transparent);
        for (int i = 0; i < m_info.pageCount; ++i) {
            auto *item = new QListWidgetItem(QIcon(blank), QString::number(i + 1), m_thumbnails);
            item->setTextAlignment(Qt::AlignHCenter);
            item->setData(Qt::UserRole, i); // the page it shows, to work out a new order after dragging
        }
    }
    m_thumbnails->setCurrentRow(m_page);
    // One at a time, so thumbnails never hold up the page being viewed.
    requestNextThumbnail(0);
}

void MainWindow::requestNextThumbnail(int page)
{
    if (page >= m_info.pageCount)
        return;
    engine::CompositeOptions o = compositeOptions();
    o.visible.clear();
    o.hiddenInks.clear();
    o.showCoverage = false;
    const double dpr = m_thumbnails->devicePixelRatioF();
    emit requestThumbnail(page, qRound(kThumbnailSize * dpr), m_rotation, o, m_thumbGeneration);
}

void MainWindow::onThumbnail(int page, const QImage &image, int generation)
{
    if (generation != m_thumbGeneration)
        return;
    if (!image.isNull() && page < m_thumbnails->count()) {
        // Drawn at the screen's pixel density, so thumbnails are sharp on HiDPI screens too.
        const double dpr = m_thumbnails->devicePixelRatioF();
        QImage page_ = image;
        page_.setDevicePixelRatio(dpr);
        const QSizeF size = QSizeF(image.size()) / dpr;
        QPixmap framed(QSize(qRound(kThumbnailSize * dpr), qRound(kThumbnailSize * dpr)));
        framed.setDevicePixelRatio(dpr);
        framed.fill(Qt::transparent);
        QPainter p(&framed);
        const QPointF at((kThumbnailSize - size.width()) / 2, (kThumbnailSize - size.height()) / 2);
        p.drawImage(at, page_);
        p.setPen(QColor(120, 120, 120));
        p.drawRect(QRectF(at, size).adjusted(0, 0, -1, -1));
        p.end();
        QIcon icon(framed);
        icon.addPixmap(framed, QIcon::Selected); // no colour wash over the selected page
        m_thumbnails->item(page)->setIcon(icon);
    }
    m_nextThumbnail = page + 1;
    requestNextThumbnail(m_nextThumbnail);
}

void MainWindow::showSearchBar()
{
    m_searchBar->show();
    m_searchField->setFocus();
    m_searchField->selectAll();
}

void MainWindow::startSearch()
{
    m_searchText = m_searchField->text();
    m_hits.clear();
    m_currentHit = -1;
    m_view->setSearchHits({}, -1, {});
    if (m_searchText.isEmpty() || m_info.pageCount == 0) {
        m_searchStatus->clear();
        return;
    }
    m_searchStatus->setText(tr(" Searching…"));
    m_worker->setLatestSearch(++m_searchId);
    emit requestSearch(m_searchText, m_rotation, m_searchId);
}

void MainWindow::onSearchFinished(const QString &text, const QList<engine::SearchHit> &hits, int searchId)
{
    if (searchId != m_searchId)
        return;
    m_hits = hits;
    m_currentHit = -1;
    if (hits.isEmpty()) {
        m_searchStatus->setText(tr(" \"%1\" was not found").arg(text));
        m_view->setSearchHits({}, -1, {});
        return;
    }
    // Start with the first result on or after the page being viewed.
    m_currentHit = 0;
    for (int i = 0; i < hits.size(); ++i) {
        if (hits.at(i).page >= m_page) {
            m_currentHit = i;
            break;
        }
    }
    showCurrentHit();
}

void MainWindow::stepSearch(int direction)
{
    if (m_hits.isEmpty()) {
        if (!m_searchBar->isVisible())
            showSearchBar();
        else if (!m_searchField->text().isEmpty() && m_searchField->text() != m_searchText)
            startSearch();
        return;
    }
    m_currentHit = (m_currentHit + direction + m_hits.size()) % m_hits.size();
    showCurrentHit();
}

void MainWindow::showCurrentHit()
{
    if (m_currentHit < 0 || m_currentHit >= m_hits.size())
        return;
    m_searchStatus->setText(tr(" %1 of %2").arg(m_currentHit + 1).arg(m_hits.size()));
    const engine::SearchHit &current = m_hits.at(m_currentHit);
    QHash<int, QList<QRectF>> all;
    for (const engine::SearchHit &hit : m_hits)
        all[hit.page] += hit.rects;
    m_view->setSearchHits(all, current.page, current.rects);
    if (!current.rects.isEmpty())
        m_view->ensureVisible(current.page, current.rects.first());
}

void MainWindow::onObjectsFound(int page, const QList<engine::ObjectInfo> &objects)
{
    m_inspector->clear();
    m_view->setSelection(page, objects.isEmpty() ? QRectF() : objects.first().bounds);
    if (objects.isEmpty()) {
        new QTreeWidgetItem(m_inspector, { tr("Nothing here"), tr("only paper") });
        return;
    }
    auto row = [](QTreeWidgetItem *parent, const QString &name, const QString &value) {
        new QTreeWidgetItem(parent, { name, value });
    };
    for (int i = 0; i < objects.size(); ++i) {
        const engine::ObjectInfo &o = objects.at(i);
        auto *top = new QTreeWidgetItem(
            m_inspector, { o.kind, i == 0 ? tr("on top") : tr("underneath (%1)").arg(i) });
        row(top, tr("Colour space"), o.colorSpace);
        if (!o.values.isEmpty())
            row(top, tr("Colour"), o.values.join(QStringLiteral(", ")));
        row(top, tr("Overprint"), o.overprint ? tr("on (mode %1)").arg(o.overprintMode) : tr("off"));
        if (o.opacity < 1.0)
            row(top, tr("Opacity"), tr("%1 %").arg(qRound(o.opacity * 100)));
        if (!o.font.isEmpty()) {
            row(top, tr("Font"), o.fontSubstituted ? tr("%1 (substituted, not embedded)").arg(o.font) : o.font);
            row(top, tr("Font size"), tr("%1 pt").arg(o.fontSize, 0, 'f', 1));
        }
        if (o.imageWidth > 0) {
            row(top, tr("Pixels"), tr("%1 × %2, %3 bit").arg(o.imageWidth).arg(o.imageHeight).arg(o.bitsPerComponent));
            row(top, tr("Resolution"), qAbs(o.ppiX - o.ppiY) < 1.0
                                           ? tr("%1 ppi").arg(qRound(o.ppiX))
                                           : tr("%1 × %2 ppi").arg(qRound(o.ppiX)).arg(qRound(o.ppiY)));
        }
        row(top, tr("Size"), tr("%1 × %2 mm")
                                 .arg(o.bounds.width() * kMmPerPoint, 0, 'f', 1)
                                 .arg(o.bounds.height() * kMmPerPoint, 0, 'f', 1));
        top->setExpanded(i == 0);
    }
    m_inspector->resizeColumnToContents(0);
}

void MainWindow::startPreflight()
{
    if (m_info.pageCount == 0)
        return;
    m_worker->setLatestPreflight(++m_preflightId);
    m_preflight->setRunning(true);
    emit requestPreflight(int(m_preflight->standard()), m_preflightId);
}

QRectF MainWindow::toCurrentRotation(const QRectF &r, int page) const
{
    const QSizeF size = m_sizes.value(page); // unrotated
    switch (m_rotation) {
    case 90: return QRectF(size.height() - r.bottom(), r.left(), r.height(), r.width());
    case 180: return QRectF(size.width() - r.right(), size.height() - r.bottom(), r.width(), r.height());
    case 270: return QRectF(r.top(), size.width() - r.right(), r.height(), r.width());
    default: return r;
    }
}

void MainWindow::showFinding(const preflight::Finding &finding)
{
    if (finding.page < 0 || finding.page >= m_info.pageCount) {
        m_view->setSelection(-1, {});
        return; // concerns the whole document; nothing to point at
    }
    const QRectF bounds = finding.bounds.isValid() ? toCurrentRotation(finding.bounds, finding.page) : QRectF();
    m_view->setSelection(finding.page, bounds);
    m_view->scrollToPage(finding.page);
    if (bounds.isValid())
        m_view->ensureVisible(finding.page, bounds);
}

void MainWindow::goToPage(int page)
{
    if (m_info.pageCount == 0)
        return;
    m_view->scrollToPage(qBound(0, page, m_info.pageCount - 1));
}

void MainWindow::onCurrentPageChanged(int page)
{
    if (page < 0 || page >= m_info.pageCount)
        return;
    m_page = page;
    {
        QSignalBlocker block(m_pageSpin);
        m_pageSpin->setValue(page + 1);
    }
    {
        QSignalBlocker block(m_thumbnails);
        m_thumbnails->setCurrentRow(page);
    }
    const engine::PageBoxes &b = m_pages.value(page).boxes;
    const QRectF finished = b.hasTrim ? b.trim : (b.hasCrop ? b.crop : b.media);
    m_sizeLabel->setText(tr("%1: %2 × %3 mm")
                             .arg(b.hasTrim ? tr("Trim size") : tr("Page size"))
                             .arg(finished.width() * kMmPerPoint, 0, 'f', 1)
                             .arg(finished.height() * kMmPerPoint, 0, 'f', 1));
}

void MainWindow::zoomBy(int steps, QPoint anchor)
{
    if (m_info.pageCount == 0)
        return;
    m_fit = false;
    m_fitAction->setChecked(false);
    setZoom(m_view->zoom() * (steps > 0 ? 1.25 : 0.8), anchor);
}

void MainWindow::setZoom(double zoom, QPoint anchor)
{
    // The column of pages must stay within what a scroll bar can address.
    double total = 0;
    for (int i = 0; i < m_sizes.size(); ++i)
        total += viewSize(i).height() + 2 * PageView::margin;
    const double limit = total > 0 ? qMin(kMaxZoom, 2.0e9 / total) : kMaxZoom;
    zoom = qBound(kMinZoom, zoom, limit);
    m_view->setZoom(zoom, anchor);
    m_zoomLabel->setText(tr("%1 %").arg(qRound(zoom * 72.0 / logicalDpiX() * 100)));
}

void MainWindow::setFit(bool fit)
{
    m_fit = fit;
    m_fitAction->setChecked(fit);
    if (fit && m_info.pageCount > 0) {
        const int page = m_page;
        setZoom(fitZoom());
        m_view->scrollToPage(page);
    }
}

double MainWindow::fitZoom() const
{
    const QSizeF page = viewSize(m_page);
    if (page.isEmpty())
        return 1.0;
    QSize room = m_view->maximumViewportSize() - QSize(2 * PageView::margin + 4, 2 * PageView::margin + 4);
    // With more than one page the vertical scroll bar is always needed.
    if (m_info.pageCount > 1)
        room.rwidth() -= m_view->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, m_view);
    return qMin(room.width() / page.width(), room.height() / page.height());
}

void MainWindow::scheduleTiles()
{
    if (m_info.pageCount == 0)
        return;
    const int generation = m_view->generation();
    if (generation != m_storeGeneration) {
        m_store.clear(); // rendered for another zoom or rotation
        m_storeGeneration = generation;
    }
    // Everything on screen and just around it. Tiles already rendered only
    // need a picture if the view dropped theirs; the rest are rendered, in
    // one batch that replaces any batch still running.
    QList<TileKey> render;
    for (const TileKey &key : m_view->wantedTiles(true)) {
        if (m_store.contains(key)) {
            if (!m_view->hasTile(key))
                composeTile(key);
        } else {
            render.append(key);
        }
    }
    if (render.isEmpty())
        return;
    m_worker->setLatestBatch(++m_batchId);
    emit requestTiles(render, m_view->renderZoom(), m_rotation, generation, m_batchId);
}

void MainWindow::onTileRendered(const TileKey &key, const engine::PageRender &render, int generation)
{
    if (generation != m_view->generation() || generation != m_storeGeneration)
        return; // the zoom or rotation changed meanwhile
    if (!render.image) {
        statusBar()->showMessage(tr("Page %1 could not be drawn: %2").arg(key.page + 1).arg(render.error), 10000);
        return;
    }
    m_store.insert(key, { render.image, render.area });
    evictStore();
    composeTile(key);
    if (key.page == m_hoverPage)
        showInkValues(); // the cursor may be over the tile that just arrived
}

void MainWindow::composeTile(const TileKey &key)
{
    const auto it = m_store.constFind(key);
    if (it != m_store.constEnd())
        emit requestTileComposite(key, m_storeGeneration, m_optionsId, it->image, it->area, m_options);
}

void MainWindow::onTileComposed(const TileKey &key, int generation, int optionsId, const QImage &image,
                                const QRect &area, bool calibrated)
{
    if (optionsId != m_optionsId)
        return; // made with display settings that have changed since
    m_panel->setCalibrated(calibrated);
    m_view->setTile(key, generation, image, area);
    maybeTakeScreenshot();
}

void MainWindow::evictStore()
{
    if (m_store.size() <= kMaxStoredTiles)
        return;
    const QList<TileKey> keep = m_view->wantedTiles(true);
    const QSet<TileKey> wanted(keep.begin(), keep.end());
    for (auto it = m_store.begin(); it != m_store.end() && m_store.size() > kMaxStoredTiles * 3 / 4;) {
        if (wanted.contains(it.key()))
            ++it;
        else
            it = m_store.erase(it);
    }
}

void MainWindow::showInkValues()
{
    if (m_hoverPage < 0)
        return;
    // The device pixel under the cursor, and the tile that holds it.
    const QPoint px(int(std::floor(m_hoverPoint.x() * m_view->renderZoom())),
                    int(std::floor(m_hoverPoint.y() * m_view->renderZoom())));
    const TileKey key{ m_hoverPage, px.x() / TileKey::size, px.y() / TileKey::size };
    const auto it = m_store.constFind(key);
    if (it == m_store.constEnd() || !it->area.contains(px)) {
        m_panel->setInkValues({});
        return;
    }
    const engine::SeparatedImage &image = *it->image;
    const std::vector<double> values =
        engine::inkValues(image, px.x() - it->area.left(), px.y() - it->area.top(), m_panel->sampleSize());
    // In the order of the document-wide separations list; inks not on this page read 0.
    std::vector<double> ordered(size_t(m_allInks.size()), 0.0);
    for (int i = 0; i < image.inks.size() && size_t(i) < values.size(); ++i) {
        const int at = int(m_allInks.indexOf(image.inks.at(i)));
        if (at >= 0)
            ordered[size_t(at)] = values[size_t(i)];
    }
    m_panel->setInkValues(ordered);
}

void MainWindow::maybeTakeScreenshot()
{
    if (m_screenshot.isEmpty() || !m_view->isComplete())
        return;
    const QString file = m_screenshot;
    m_screenshot.clear();
    QTimer::singleShot(200, this, [this, file] {
        grab().save(file);
        // The Output Preview window is saved next to it as <name>-preview.png.
        QString preview = file;
        preview.insert(preview.lastIndexOf(QLatin1Char('.')), QStringLiteral("-preview"));
        m_previewWindow->grab().save(preview);
        qApp->quit();
    });
}

engine::CompositeOptions MainWindow::compositeOptions() const
{
    engine::CompositeOptions o;
    o.hiddenInks = m_panel->hiddenInks();
    const QString choice = m_panel->simulationChoice();
    if (choice == QLatin1String("intent"))
        o.simulationProfile = m_info.outputIntentProfile;
    else if (!choice.isEmpty()) {
        if (choice != m_simulationPath) {
            m_simulationPath = choice;
            m_simulationData = engine::ProfileLibrary::load(choice);
        }
        o.simulationProfile = m_simulationData;
    }
    // No choice saved means automatic: the screen's own profile if the
    // system reports one, sRGB otherwise.
    QString monitor = QSettings().value(QStringLiteral("monitorProfile")).toString();
    if (monitor.isEmpty())
        monitor = m_systemMonitorProfile;
    if (monitor != m_monitorPath) {
        m_monitorPath = monitor;
        m_monitorData = monitor.isEmpty() ? QByteArray() : engine::ProfileLibrary::load(monitor);
    }
    o.monitorProfile = m_monitorData;
    o.intent = m_panel->intent();
    o.showCoverage = m_panel->showCoverage();
    o.coverageLimit = m_panel->coverageLimit();
    return o;
}

void MainWindow::recomposite()
{
    // New display settings: every stored tile gets a new picture, the ones on
    // screen first. The old pictures stay up until the new ones arrive.
    m_options = compositeOptions();
    m_compositor->setLatestOptions(++m_optionsId);
    QSet<TileKey> done;
    for (const TileKey &key : m_view->wantedTiles(true)) {
        if (m_store.contains(key)) {
            composeTile(key);
            done.insert(key);
        }
    }
    for (auto it = m_store.constBegin(); it != m_store.constEnd(); ++it)
        if (!done.contains(it.key()))
            composeTile(it.key());
}

void MainWindow::refreshProfiles()
{
    QString intentName;
    if (!m_info.outputIntentProfile.isEmpty()) {
        for (const engine::OutputIntentInfo &oi : m_info.outputIntents) {
            if (oi.hasProfile && oi.profileComponents == 4) {
                intentName = oi.conditionIdentifier.isEmpty() ? tr("embedded profile")
                                                              : oi.conditionIdentifier;
                break;
            }
        }
    }
    m_panel->setProfiles(m_library.list(), intentName);
    recomposite();
}

void MainWindow::updateBanner()
{
    if (m_info.pageCount == 0) {
        m_banner->setText(tr("Open a PDF with File > Open, or drop one onto the window."));
        return;
    }
    QStringList parts;
    if (m_preflight->hasReport() && !m_preflight->report().cancelled) {
        const preflight::Report &r = m_preflight->report();
        const QString name = preflight::standardName(r.standard);
        parts << (r.errors() == 0 ? tr("%1 check: passed").arg(name)
                  : r.errors() == 1 ? tr("%1 check: 1 error").arg(name)
                                    : tr("%1 check: %2 errors").arg(name).arg(r.errors()));
    } else {
        parts << (m_info.pdfxVersion.isEmpty() ? tr("Not marked as PDF/X")
                                               : tr("Claims %1 (not verified)").arg(m_info.pdfxVersion));
    }
    if (m_info.outputIntents.isEmpty()) {
        parts << tr("No output intent");
    } else {
        const engine::OutputIntentInfo &oi = m_info.outputIntents.first();
        QString name = oi.conditionIdentifier.isEmpty() ? oi.info : oi.conditionIdentifier;
        if (name.isEmpty())
            name = tr("unnamed");
        parts << tr("Output intent: %1%2").arg(name, oi.hasProfile ? QString() : tr(" (no embedded profile)"));
    }
    m_banner->setText(parts.join(QStringLiteral("  ·  ")));
}

void MainWindow::updateRecentMenu()
{
    m_recent->clear();
    const QStringList recent = QSettings().value(QStringLiteral("recentFiles")).toStringList();
    for (const QString &path : recent)
        if (QFileInfo::exists(path))
            m_recent->addAction(QDir::toNativeSeparators(path), this, [this, path] { openFile(path); });
    m_recent->setEnabled(!m_recent->isEmpty());
}

void MainWindow::showProperties()
{
    if (m_info.pageCount == 0)
        return;
    QStringList lines;
    lines << tr("File: %1").arg(QDir::toNativeSeparators(m_info.path));
    if (!m_info.title.isEmpty())
        lines << tr("Title: %1").arg(m_info.title);
    lines << tr("Format: %1").arg(m_info.pdfVersion) << tr("Pages: %1").arg(m_info.pageCount)
          << tr("PDF/X: %1").arg(m_info.pdfxVersion.isEmpty() ? tr("not marked") : m_info.pdfxVersion);
    if (m_info.outputIntents.isEmpty())
        lines << tr("Output intents: none");
    for (const engine::OutputIntentInfo &oi : m_info.outputIntents) {
        lines << QString() << tr("Output intent (%1)").arg(oi.subtype)
              << tr("  Condition: %1").arg(oi.conditionIdentifier) << tr("  Info: %1").arg(oi.info)
              << tr("  Registry: %1").arg(oi.registry)
              << tr("  Embedded profile: %1")
                     .arg(oi.hasProfile ? tr("yes, %1 channels").arg(oi.profileComponents) : tr("no"));
    }
    QMessageBox::information(this, tr("Document properties"), lines.join(QLatin1Char('\n')));
}

void MainWindow::showProfiles()
{
    ProfileDialog dialog(&m_library, this);
    dialog.exec();
    refreshProfiles();
}

void MainWindow::showEvent(QShowEvent *event)
{
    QMainWindow::showEvent(event);
    if (m_previewPlaced)
        return;
    m_previewPlaced = true;
    QSettings settings;
    const QRect saved = settings.value(QStringLiteral("outputPreviewGeometry")).toRect();
    bool onScreen = false;
    for (QScreen *screen : QGuiApplication::screens())
        onScreen = onScreen || screen->availableGeometry().intersects(saved);
    if (saved.isValid() && onScreen) {
        m_previewWindow->setGeometry(saved);
    } else {
        // First start: over the right-hand side of the main window.
        m_previewWindow->resize(360, 560);
        m_previewWindow->move(geometry().topRight() + QPoint(-380, 90));
    }
    m_previewWindow->setVisible(settings.value(QStringLiteral("outputPreviewVisible"), true).toBool());
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    if (!confirmDiscard()) {
        event->ignore();
        return;
    }
    QSettings settings;
    settings.setValue(QStringLiteral("outputPreviewGeometry"), m_previewWindow->geometry());
    settings.setValue(QStringLiteral("outputPreviewVisible"), m_previewWindow->isVisible());
    QMainWindow::closeEvent(event);
}

void MainWindow::resizeEvent(QResizeEvent *event)
{
    QMainWindow::resizeEvent(event);
    if (m_fit && m_resizeTimer)
        m_resizeTimer->start();
}
