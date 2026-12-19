#pragma once

#include "qcustomplot.h"
#include <QHBoxLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QStyleOptionSlider>
#include <algorithm>
#include <cmath>

// Qt delivers single-finger input as mouse events. The entire track accepts
// a drag, including presses just above or below the visible handle.
class TunnelZoomSlider final : public QSlider {
public:
  explicit TunnelZoomSlider(QWidget* parent) : QSlider(Qt::Horizontal, parent) {}

protected:
  void mousePressEvent(QMouseEvent* event) override
  {
    if (event->button() != Qt::LeftButton) return QSlider::mousePressEvent(event);
    QStyleOptionSlider option;
    initStyleOption(&option);
    const auto handle = style()->subControlRect(QStyle::CC_Slider, &option, QStyle::SC_SliderHandle, this);
    handleWidth_ = handle.width();
    const int distance = event->pos().x() - handle.center().x();
    offset_ = std::abs(distance) <= std::max(18, handleWidth_/2) ? distance : 0;
    setSliderDown(true);
    if (!offset_) moveTo(event->pos().x());
    event->accept();
  }

  void mouseMoveEvent(QMouseEvent* event) override
  {
    if (isSliderDown()) moveTo(event->pos().x());
  }

  void mouseReleaseEvent(QMouseEvent* event) override
  {
    if (event->button() == Qt::LeftButton) setSliderDown(false);
    else QSlider::mouseReleaseEvent(event);
  }

private:
  void moveTo(int x)
  {
    setSliderPosition(QStyle::sliderValueFromPosition(minimum(), maximum(),
        x - offset_ - handleWidth_/2, width() - handleWidth_));
  }
  int handleWidth_ = 0;
  int offset_ = 0;
};

class TunnelMapZoom final : public QWidget {
public:
  TunnelMapZoom(QCustomPlot* plot, QWidget* parent) : QWidget(parent), plot_(plot)
  {
    auto* row = new QHBoxLayout(this);
    row->setContentsMargins(4, 0, 4, 0);
    row->setSpacing(10);
    auto* minus = new QPushButton(tr("−"), this);
    auto* plus = new QPushButton(tr("+"), this);
    minus->setAccessibleName(tr("缩小"));
    plus->setAccessibleName(tr("放大"));
    for (auto* button : {minus, plus}) {
      button->setFixedSize(48, 44);
      button->setAutoRepeat(true);
    }
    slider_->setObjectName("tunnelMapZoomSlider");
    slider_->setAccessibleName(tr("定位图缩放"));
    slider_->setMinimumHeight(44);
    slider_->setRange(-300, 600);
    slider_->setPageStep(25);
    slider_->setStyleSheet(QStringLiteral(
        "QSlider::groove:horizontal { height: 6px; background: #bac8d5; border-radius: 3px; }"
        "QSlider::sub-page:horizontal { background: #2563ba; border-radius: 3px; }"
        "QSlider::handle:horizontal { width: 26px; margin: -11px 0; border: 1px solid #185197;"
        " border-radius: 14px; background: #2563ba; }"));
    percent_->setMinimumWidth(fontMetrics().horizontalAdvance("6400%") + 8);
    percent_->setAlignment(Qt::AlignCenter);
    auto* reset = new QPushButton(tr("适应全图"), this);
    reset->setMinimumSize(104, 44);
    row->addWidget(minus);
    row->addWidget(slider_, 1);
    row->addWidget(plus);
    row->addWidget(percent_);
    row->addWidget(reset);
    connect(minus, &QPushButton::clicked, this, [this] { slider_->triggerAction(QSlider::SliderPageStepSub); });
    connect(plus, &QPushButton::clicked, this, [this] { slider_->triggerAction(QSlider::SliderPageStepAdd); });
    connect(reset, &QPushButton::clicked, this, [this] { fit(); plot_->replot(); });
    connect(slider_, &QSlider::valueChanged, this, [this](int value) {
      zoom_ = std::exp2(value / 100.0);
      plot_->replot(QCustomPlot::rpQueuedReplot);
    });
    connect(plot_, &QCustomPlot::afterLayout, this, &TunnelMapZoom::applyScale);
  }

  void fit()
  {
    // Use a deterministic span even when all points share a coordinate.
    for (auto* axis : {plot_->xAxis, plot_->yAxis}) {
      axis->setRange(0, 5, Qt::AlignCenter);
      axis->rescale(true);
      axis->setRange(axis->range().center(), std::max(2.0, axis->range().size()) * 1.25, Qt::AlignCenter);
    }
    full_ = QSizeF(plot_->xAxis->range().size(), plot_->yAxis->range().size());
    zoom_ = 1.0;
    lastWidth_ = 0;
  }

private:
  void applyScale()
  {
    const QSize pixels = plot_->axisRect()->rect().size();
    if (pixels.isEmpty()) return;
    auto* x = plot_->xAxis;
    auto* y = plot_->yAxis;
    // A wheel event changes the actual span before layout. Pan changes only
    // the center. Recompute padding from the full extents on every resize.
    if (lastWidth_ > 0 && !qFuzzyCompare(lastWidth_, x->range().size()))
      zoom_ = std::clamp(zoom_ * lastWidth_ / x->range().size(), 0.125, 64.0);
    const double scale = std::max(full_.width() / pixels.width(), full_.height() / pixels.height()) / zoom_;
    const QSizeF target(pixels.width() * scale, pixels.height() * scale);
    if (!qFuzzyCompare(x->range().size(), target.width()) ||
        !qFuzzyCompare(y->range().size(), target.height())) {
      x->setRange(x->range().center(), target.width(), Qt::AlignCenter);
      y->setRange(y->range().center(), target.height(), Qt::AlignCenter);
      plot_->axisRect()->update(QCPLayoutElement::upPreparation);
    }
    lastWidth_ = x->range().size();
    const QSignalBlocker block(slider_);
    slider_->setValue(qRound(100 * std::log2(zoom_)));
    percent_->setText(QString::number(qRound(zoom_ * 100)) + '%');
  }

  QCustomPlot* plot_;
  TunnelZoomSlider* slider_ = new TunnelZoomSlider(this);
  QLabel* percent_ = new QLabel(this);
  QSizeF full_{5, 5};
  double zoom_ = 1;
  double lastWidth_ = 0;
};
