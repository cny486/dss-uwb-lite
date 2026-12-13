#pragma once

#include <QPushButton>

inline void styleCompactMapButton(QPushButton* button) {
    const int controlHeight = button->fontMetrics().height() + 8;
    button->setAutoDefault(false);
    button->setStyleSheet(QStringLiteral(R"(
        QPushButton {
            min-height: %1px; max-height: %1px; padding: 0 6px; margin: 0;
            border: 1px solid #d7dce2; border-radius: 4px;
            background: #fbfcfd; color: #18232e;
        }
        QPushButton:focus { border-color: #2675bc; }
        QPushButton:hover { background: #edf4fa; }
        QPushButton:pressed, QPushButton:open { background: #dceaf6; }
        QPushButton:has-menu { padding-right: 18px; }
        QPushButton::menu-indicator {
            image: url(:/assets/constraint-chevron.svg); width: 10px; height: 6px;
            subcontrol-origin: border; subcontrol-position: center right; right: 5px;
        }
    )").arg(controlHeight - 2));
    button->setFixedHeight(controlHeight);
    button->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
}
