// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/IssueReport/ReportImageView.h"

#include <algorithm>
#include <cmath>

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>

namespace
{
constexpr double PIN_RADIUS = 11.0;
// A press that moves less than this is a click, not a box.
constexpr double DRAG_THRESHOLD = 6.0;
const QColor PIN_COLOR(255, 230, 0);
const QColor SELECTED_COLOR(255, 80, 255);
}  // namespace

ReportImageView::ReportImageView(QWidget* parent) : QWidget(parent)
{
  setMouseTracking(true);
  setMinimumSize(320, 240);
  setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
  setCursor(Qt::CrossCursor);
  // The arrow keys step through the pictures once the picture has been clicked.
  setFocusPolicy(Qt::StrongFocus);
}

void ReportImageView::SetImage(QImage image)
{
  m_image = std::move(image);
  update();
}

void ReportImageView::SetPlaceholder(QString text)
{
  m_placeholder = std::move(text);
  update();
}

void ReportImageView::SetPins(std::vector<ViewPin> pins, int selected_number)
{
  m_pins = std::move(pins);
  m_selected = selected_number;
  update();
}

void ReportImageView::SetHighlight(QImage highlight)
{
  m_highlight = std::move(highlight);
  update();
}

QSize ReportImageView::sizeHint() const
{
  return QSize(800, 600);
}

QRectF ReportImageView::GetImageRect() const
{
  if (m_image.isNull())
    return QRectF(rect());
  const double scale = std::min(static_cast<double>(width()) / m_image.width(),
                                static_cast<double>(height()) / m_image.height());
  const double w = m_image.width() * scale;
  const double h = m_image.height() * scale;
  return QRectF((width() - w) / 2.0, (height() - h) / 2.0, w, h);
}

QPointF ReportImageView::ToImage(QPointF widget_point) const
{
  const QRectF r = GetImageRect();
  return QPointF(std::clamp((widget_point.x() - r.left()) / r.width(), 0.0, 1.0),
                 std::clamp((widget_point.y() - r.top()) / r.height(), 0.0, 1.0));
}

QPointF ReportImageView::ToWidget(QPointF image_point) const
{
  const QRectF r = GetImageRect();
  return QPointF(r.left() + image_point.x() * r.width(), r.top() + image_point.y() * r.height());
}

int ReportImageView::FindPinAt(QPointF widget_point) const
{
  for (auto it = m_pins.rbegin(); it != m_pins.rend(); ++it)
  {
    const QPointF centre = ToWidget(it->point);
    if (QLineF(centre, widget_point).length() <= PIN_RADIUS + 3.0)
      return it->number;
    if (it->box_end)
    {
      const QRectF box = QRectF(centre, ToWidget(*it->box_end)).normalized();
      // The box's frame, not its inside: a pin can go inside a box.
      if (box.adjusted(-4, -4, 4, 4).contains(widget_point) &&
          !box.adjusted(4, 4, -4, -4).contains(widget_point))
      {
        return it->number;
      }
    }
  }
  return 0;
}

void ReportImageView::paintEvent(QPaintEvent*)
{
  QPainter painter(this);
  painter.fillRect(rect(), QColor(32, 32, 32));
  if (m_image.isNull())
  {
    painter.setPen(Qt::gray);
    painter.drawText(rect().adjusted(20, 20, -20, -20), Qt::AlignCenter | Qt::TextWordWrap,
                     m_placeholder.isEmpty() ? tr("No picture") : m_placeholder);
    return;
  }
  const QRectF image_rect = GetImageRect();
  painter.setRenderHint(QPainter::SmoothPixmapTransform, true);
  painter.drawImage(image_rect, m_image);
  if (!m_highlight.isNull())
    painter.drawImage(image_rect, m_highlight);

  painter.setRenderHint(QPainter::Antialiasing, true);
  QFont font = painter.font();
  font.setBold(true);
  painter.setFont(font);
  for (const ViewPin& pin : m_pins)
  {
    const QColor color = pin.number == m_selected ? SELECTED_COLOR : PIN_COLOR;
    const QPointF centre = ToWidget(pin.point);
    QPointF label_at = centre + QPointF(PIN_RADIUS, -PIN_RADIUS);
    if (pin.box_end)
    {
      const QRectF box = QRectF(centre, ToWidget(*pin.box_end)).normalized();
      painter.setBrush(Qt::NoBrush);
      painter.setPen(QPen(Qt::black, 4));
      painter.drawRect(box);
      painter.setPen(QPen(color, 2));
      painter.drawRect(box);
      label_at = box.topLeft() + QPointF(0, -4);
    }
    else
    {
      painter.setBrush(Qt::NoBrush);
      painter.setPen(QPen(Qt::black, 5));
      painter.drawEllipse(centre, PIN_RADIUS, PIN_RADIUS);
      painter.setPen(QPen(color, 2.5));
      painter.drawEllipse(centre, PIN_RADIUS, PIN_RADIUS);
      painter.setBrush(color);
      painter.drawEllipse(centre, 1.5, 1.5);
    }
    const QString text = QString::number(pin.number);
    const QRectF text_rect = QRectF(painter.fontMetrics().boundingRect(text).adjusted(-4, -2, 4, 2))
                                 .translated(label_at);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(0, 0, 0, 200));
    painter.drawRoundedRect(text_rect, 3, 3);
    painter.setPen(color);
    painter.drawText(text_rect, Qt::AlignCenter, text);
  }

  if (m_drag_start && QLineF(*m_drag_start, m_drag_now).length() >= DRAG_THRESHOLD)
  {
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(PIN_COLOR, 1.5, Qt::DashLine));
    painter.drawRect(QRectF(*m_drag_start, m_drag_now).normalized());
  }
}

void ReportImageView::keyPressEvent(QKeyEvent* event)
{
  const bool frames_only = event->modifiers() & Qt::ShiftModifier;
  switch (event->key())
  {
  case Qt::Key_Left:
    emit StepRequested(-1, frames_only);
    return;
  case Qt::Key_Right:
    emit StepRequested(1, frames_only);
    return;
  case Qt::Key_Home:
    emit StepRequested(-2, false);
    return;
  case Qt::Key_End:
    emit StepRequested(2, false);
    return;
  default:
    QWidget::keyPressEvent(event);
  }
}

void ReportImageView::mousePressEvent(QMouseEvent* event)
{
  setFocus(Qt::MouseFocusReason);
  if (m_image.isNull())
    return;
  const QPointF position = event->position();
  if (event->button() == Qt::RightButton)
  {
    if (const int number = FindPinAt(position))
      emit PinRemoveRequested(number);
    return;
  }
  if (event->button() != Qt::LeftButton)
    return;
  if (const int number = FindPinAt(position))
  {
    emit PinSelected(number);
    return;
  }
  if (!GetImageRect().contains(position))
    return;
  m_drag_start = position;
  m_drag_now = position;
}

void ReportImageView::mouseMoveEvent(QMouseEvent* event)
{
  if (!m_drag_start)
    return;
  m_drag_now = event->position();
  update();
}

void ReportImageView::mouseReleaseEvent(QMouseEvent* event)
{
  if (!m_drag_start || event->button() != Qt::LeftButton)
    return;
  const QPointF start = *m_drag_start;
  m_drag_start.reset();
  const QPointF end = event->position();
  if (QLineF(start, end).length() < DRAG_THRESHOLD)
  {
    emit PointPinned(ToImage(start));
  }
  else
  {
    const QPointF a = ToImage(start);
    const QPointF b = ToImage(end);
    emit BoxPinned(QPointF(std::min(a.x(), b.x()), std::min(a.y(), b.y())),
                   QPointF(std::max(a.x(), b.x()), std::max(a.y(), b.y())));
  }
  update();
}
