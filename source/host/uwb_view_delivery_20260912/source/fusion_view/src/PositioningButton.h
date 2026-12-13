#pragma once

#include "CompactMapButton.h"

#include <QApplication>
#include <QMouseEvent>
#include <QSettings>
#include <algorithm>

class PositioningButton final : public QPushButton {
public:
    explicit PositioningButton(QWidget* map) : QPushButton(tr("定位操作"), map) {
        setObjectName(QStringLiteral("openPositioningControls"));
        setToolTip(tr("单击打开定位操作，拖动调整位置"));
        styleCompactMapButton(this);
        ensurePolished();
        adjustSize();
        // The 3D canvas is a native child window. Use a native sibling above it.
        setAttribute(Qt::WA_NativeWindow);
        preferred_ = QSettings("dss","split_ui").value("uwb/operationsButtonPosition", QPoint(12,12)).toPoint();
        map->installEventFilter(this);
        place();
    }

protected:
    bool eventFilter(QObject* object, QEvent* event) override {
        if (object == parentWidget() && (event->type() == QEvent::Resize || event->type() == QEvent::Show))
            place();
        return QPushButton::eventFilter(object, event);
    }

    void mousePressEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton) {
            press_ = event->globalPosition().toPoint();
            offset_ = event->position().toPoint();
            dragging_ = false;
        }
        QPushButton::mousePressEvent(event);
    }

    void mouseMoveEvent(QMouseEvent* event) override {
        const QPoint cursor = event->globalPosition().toPoint();
        if ((event->buttons() & Qt::LeftButton) &&
            (dragging_ || (cursor - press_).manhattanLength() >= QApplication::startDragDistance())) {
            dragging_ = true;
            setDown(false);
            preferred_ = parentWidget()->mapFromGlobal(cursor) - offset_;
            place();
            event->accept();
            return;
        }
        QPushButton::mouseMoveEvent(event);
    }

    void mouseReleaseEvent(QMouseEvent* event) override {
        if (event->button() == Qt::LeftButton && dragging_) {
            dragging_ = false;
            preferred_ = pos();
            QSettings("dss","split_ui").setValue("uwb/operationsButtonPosition", preferred_);
            event->accept();
            return;
        }
        QPushButton::mouseReleaseEvent(event);
    }

private:
    void place() {
        move(qBound(0, preferred_.x(), std::max(0, parentWidget()->width()-width())),
             qBound(0, preferred_.y(), std::max(0, parentWidget()->height()-height())));
        raise();
    }

    QPoint preferred_, press_, offset_;
    bool dragging_ = false;
};
