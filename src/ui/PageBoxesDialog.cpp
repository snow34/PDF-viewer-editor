#include "PageBoxesDialog.h"

#include <QComboBox>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QLabel>
#include <QRadioButton>
#include <QVBoxLayout>

namespace {
const double kMmPerPoint = 25.4 / 72.0;

QDoubleSpinBox *millimetres(const char *name, double value)
{
    auto *box = new QDoubleSpinBox;
    box->setObjectName(QLatin1String(name));
    box->setRange(0, 5000);
    box->setDecimals(2);
    box->setSuffix(QStringLiteral(" mm"));
    box->setValue(value);
    return box;
}

QWidget *row(std::initializer_list<std::pair<QString, QWidget *>> parts)
{
    auto *w = new QWidget;
    auto *l = new QHBoxLayout(w);
    l->setContentsMargins(0, 0, 0, 0);
    for (const auto &[label, widget] : parts) {
        if (!label.isEmpty())
            l->addWidget(new QLabel(label));
        l->addWidget(widget);
    }
    l->addStretch();
    return w;
}
} // namespace

PageBoxesDialog::PageBoxesDialog(const engine::PageInfo &current, int selected, int total, QWidget *parent)
    : QDialog(parent)
{
    setWindowTitle(tr("Page boxes"));
    auto *layout = new QVBoxLayout(this);

    auto *scope = new QGroupBox(tr("Change"));
    auto *scopeLayout = new QVBoxLayout(scope);
    m_selected = new QRadioButton(selected == 1 ? tr("The selected page") : tr("The %1 selected pages").arg(selected));
    m_selected->setObjectName(QStringLiteral("boxesSelected"));
    m_all = new QRadioButton(tr("All %1 pages").arg(total));
    m_all->setObjectName(QStringLiteral("boxesAll"));
    m_selected->setChecked(true);
    scopeLayout->addWidget(m_selected);
    scopeLayout->addWidget(m_all);
    layout->addWidget(scope);

    // Starting values: the page's TrimBox if it has one, otherwise its MediaBox.
    const QRectF start = current.boxes.hasTrim ? current.boxes.trim : current.boxes.media;
    const QRectF media = current.boxes.media;

    auto *form = new QFormLayout;
    m_trim = new QComboBox;
    m_trim->setObjectName(QStringLiteral("trimMode"));
    m_trim->addItem(tr("Keep as it is"), int(engine::BoxEdit::Trim::Keep));
    m_trim->addItem(tr("Set the finished size, centred on the sheet"), int(engine::BoxEdit::Trim::Size));
    m_trim->addItem(tr("Set by distance from the sheet edges"), int(engine::BoxEdit::Trim::Margins));
    m_trim->addItem(tr("Remove"), int(engine::BoxEdit::Trim::Remove));
    form->addRow(tr("TrimBox (finished size):"), m_trim);
    m_width = millimetres("trimWidth", start.width() * kMmPerPoint);
    m_height = millimetres("trimHeight", start.height() * kMmPerPoint);
    m_sizeRow = row({ { tr("Width"), m_width }, { tr("Height"), m_height } });
    form->addRow(QString(), m_sizeRow);
    m_left = millimetres("trimLeft", (start.left() - media.left()) * kMmPerPoint);
    m_top = millimetres("trimTop", (start.top() - media.top()) * kMmPerPoint);
    m_right = millimetres("trimRight", (media.right() - start.right()) * kMmPerPoint);
    m_bottom = millimetres("trimBottom", (media.bottom() - start.bottom()) * kMmPerPoint);
    m_marginRow = row({ { tr("Left"), m_left }, { tr("Top"), m_top }, { tr("Right"), m_right }, { tr("Bottom"), m_bottom } });
    form->addRow(QString(), m_marginRow);

    m_bleed = new QComboBox;
    m_bleed->setObjectName(QStringLiteral("bleedMode"));
    m_bleed->addItem(tr("Keep as it is"), int(engine::BoxEdit::Bleed::Keep));
    m_bleed->addItem(tr("TrimBox plus bleed on every side"), int(engine::BoxEdit::Bleed::AroundTrim));
    m_bleed->addItem(tr("The whole sheet (MediaBox)"), int(engine::BoxEdit::Bleed::Media));
    m_bleed->addItem(tr("Remove"), int(engine::BoxEdit::Bleed::Remove));
    form->addRow(tr("BleedBox:"), m_bleed);
    m_bleedAmount = millimetres("bleedAmount", 3.0);
    m_bleedRow = row({ { tr("Bleed"), m_bleedAmount } });
    form->addRow(QString(), m_bleedRow);

    m_crop = new QComboBox;
    m_crop->setObjectName(QStringLiteral("cropMode"));
    m_crop->addItem(tr("Keep as it is"), int(engine::BoxEdit::Crop::Keep));
    m_crop->addItem(tr("The whole sheet (MediaBox)"), int(engine::BoxEdit::Crop::Media));
    m_crop->addItem(tr("Same as the BleedBox"), int(engine::BoxEdit::Crop::Bleed));
    m_crop->addItem(tr("Same as the TrimBox"), int(engine::BoxEdit::Crop::Trim));
    m_crop->addItem(tr("Remove"), int(engine::BoxEdit::Crop::Remove));
    form->addRow(tr("CropBox (what viewers show):"), m_crop);

    m_art = new QComboBox;
    m_art->setObjectName(QStringLiteral("artMode"));
    m_art->addItem(tr("Keep as it is"), int(engine::BoxEdit::Art::Keep));
    m_art->addItem(tr("Remove"), int(engine::BoxEdit::Art::Remove));
    form->addRow(tr("ArtBox:"), m_art);
    layout->addLayout(form);

    auto *note = new QLabel(tr("Sizes are measured on the sheet as it is stored, before the page's own "
                               "rotation. PDF/X allows a TrimBox or an ArtBox, not both. "
                               "Every change can be undone with Edit > Undo."));
    note->setWordWrap(true);
    layout->addWidget(note);

    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, this, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, this, &QDialog::reject);
    connect(m_trim, &QComboBox::currentIndexChanged, this, &PageBoxesDialog::updateVisibility);
    connect(m_bleed, &QComboBox::currentIndexChanged, this, &PageBoxesDialog::updateVisibility);
    updateVisibility();
}

void PageBoxesDialog::updateVisibility()
{
    const auto trim = engine::BoxEdit::Trim(m_trim->currentData().toInt());
    m_sizeRow->setVisible(trim == engine::BoxEdit::Trim::Size);
    m_marginRow->setVisible(trim == engine::BoxEdit::Trim::Margins);
    m_bleedRow->setVisible(engine::BoxEdit::Bleed(m_bleed->currentData().toInt()) == engine::BoxEdit::Bleed::AroundTrim);
    adjustSize();
}

engine::BoxEdit PageBoxesDialog::edit() const
{
    const double pt = 1.0 / kMmPerPoint;
    engine::BoxEdit e;
    e.trim = engine::BoxEdit::Trim(m_trim->currentData().toInt());
    e.trimSize = QSizeF(m_width->value() * pt, m_height->value() * pt);
    e.trimMargins = QMarginsF(m_left->value() * pt, m_top->value() * pt, m_right->value() * pt, m_bottom->value() * pt);
    e.bleed = engine::BoxEdit::Bleed(m_bleed->currentData().toInt());
    e.bleedAmount = m_bleedAmount->value() * pt;
    e.crop = engine::BoxEdit::Crop(m_crop->currentData().toInt());
    e.art = engine::BoxEdit::Art(m_art->currentData().toInt());
    return e;
}

bool PageBoxesDialog::allPages() const
{
    return m_all->isChecked();
}
