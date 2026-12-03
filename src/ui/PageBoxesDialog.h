// Sets the page boxes (TrimBox, BleedBox, CropBox, ArtBox) of some or all pages.
#pragma once

#include "engine/Edit.h"
#include "engine/Types.h"

#include <QDialog>

class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QRadioButton;
class QWidget;

class PageBoxesDialog : public QDialog {
    Q_OBJECT
public:
    // `current` gives the starting values (its TrimBox, else its MediaBox).
    // `selected` is how many pages are selected in the Pages panel.
    PageBoxesDialog(const engine::PageInfo &current, int selected, int total, QWidget *parent = nullptr);

    engine::BoxEdit edit() const; // in points
    bool allPages() const;

private:
    void updateVisibility();

    QRadioButton *m_selected;
    QRadioButton *m_all;
    QComboBox *m_trim;
    QWidget *m_sizeRow;
    QDoubleSpinBox *m_width, *m_height;
    QWidget *m_marginRow;
    QDoubleSpinBox *m_left, *m_top, *m_right, *m_bottom;
    QComboBox *m_bleed;
    QWidget *m_bleedRow;
    QDoubleSpinBox *m_bleedAmount;
    QComboBox *m_crop;
    QComboBox *m_art;
};
