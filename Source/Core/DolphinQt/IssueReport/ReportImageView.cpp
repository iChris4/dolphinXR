// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/IssueReport/ReportImageView.h"

#include <algorithm>
#include <cmath>

#include <QKeyEvent>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QWheelEvent>

namespace
{
constexpr double PIN_RADIUS = 11.0;
// A press that moves less than this is a click, not a box.
constexpr double DRAG_THRESHOLD = 6.0;
const QColor PIN_COLOR(255, 230, 0);
const QColor SELECTED_COLOR(255, 80, 255);
// One wheel notch (or + / -).
constexpr double ZOOM_STEP = 1.25;
// The most a picture's pixel is magnified (screen pixels), and the least the zoom goes to.
constexpr double MAX_PIXEL_SIZE = 16.0;
constexpr double MIN_MAX_ZOOM = 4.0;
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

void ReportImageView::ResetZoom()
{
  m_zoom = 1.0;
  m_centre = QPointF(0.5, 0.5);
  m_pan_start.reset();
  update();
}

QSize ReportImageView::sizeHint() const
{
  return QSize(800, 600);
}

QRectF ReportImageView::GetFitRect() const
{
  if (m_image.isNull())
    return QRectF(rect());
  const double scale = std::min(static_cast<double>(width()) / m_image.width(),
                                static_cast<double>(height()) / m_image.height());
  const double w = m_image.width() * scale;
  const double h = m_image.height() * scale;
  return QRectF((width() - w) / 2.0, (height() - h) / 2.0, w, h);
}

QRectF ReportImageView::GetImageRect() const
{
  const QRectF fit = GetFitRect();
  if (m_image.isNull() || m_zoom <= 1.0)
    return fit;
  const double w = fit.width() * m_zoom;
  const double h = fit.height() * m_zoom;
  return QRectF(width() / 2.0 - m_centre.x() * w, height() / 2.0 - m_centre.y() * h, w, h);
}

double ReportImageView::GetMaxZoom() const
{
  const QRectF fit = GetFitRect();
  if (m_image.isNull() || fit.width() <= 0.0)
    return 1.0;
  // fit.width() / m_image.width(): the screen pixels of a picture's pixel at zoom 1.
  return std::max(MIN_MAX_ZOOM, MAX_PIXEL_SIZE * m_image.width() / fit.width());
}

void ReportImageView::ClampCentre()
{
  const QRectF fit = GetFitRect();
  if (m_zoom <= 1.0 || fit.width() <= 0.0 || fit.height() <= 0.0)
  {
    m_centre = QPointF(0.5, 0.5);
    return;
  }
  // Half the widget, in fractions of the zoomed picture.
  const double half_x = width() / 2.0 / (fit.width() * m_zoom);
  const double half_y = height() / 2.0 / (fit.height() * m_zoom);
  m_centre.setX(half_x >= 0.5 ? 0.5 : std::clamp(m_centre.x(), half_x, 1.0 - half_x));
  m_centre.setY(half_y >= 0.5 ? 0.5 : std::clamp(m_centre.y(), half_y, 1.0 - half_y));
}

void ReportImageView::ZoomAt(QPointF widget_point, double factor)
{
  if (m_image.isNull())
    return;
  const QRectF before = GetImageRect();
  const QPointF point((widget_point.x() - before.left()) / before.width(),
                      (widget_point.y() - before.top()) / before.height());
  const double zoom = std::clamp(m_zoom * factor, 1.0, GetMaxZoom());
  if (zoom == m_zoom)
    return;
  m_zoom = zoom;
  const QRectF fit = GetFitRect();
  m_centre = QPointF(point.x() - (widget_point.x() - width() / 2.0) / (fit.width() * m_zoom),
                     point.y() - (widget_point.y() - height() / 2.0) / (fit.height() * m_zoom));
  ClampCentre();
  update();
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
  // Only the part in the widget (a zoomed picture is far larger), each pixel sharp once it is
  // two screen pixels or more.
  const QRectF visible = image_rect.intersected(QRectF(rect()));
  const auto source_of = [&image_rect, &visible](const QImage& image) {
    const double sx = image.width() / image_rect.width();
    const double sy = image.height() / image_rect.height();
    return QRectF((visible.left() - image_rect.left()) * sx,
                  (visible.top() - image_rect.top()) * sy, visible.width() * sx,
                  visible.height() * sy);
  };
  painter.setRenderHint(QPainter::SmoothPixmapTransform,
                        image_rect.width() < 2.0 * m_image.width());
  painter.drawImage(visible, m_image, source_of(m_image));
  if (!m_highlight.isNull())
    painter.drawImage(visible, m_highlight, source_of(m_highlight));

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

  if (m_zoom > 1.0)
  {
    // The zoom (in picture pixels per screen pixel), and how to get back.
    const double pixel = image_rect.width() / m_image.width();
    const QString text = tr("Zoom %1% - click here or 0: the whole picture")
                             .arg(static_cast<int>(std::lround(pixel * 100.0)));
    QFont label_font = painter.font();
    label_font.setBold(false);
    painter.setFont(label_font);
    const QRectF text_rect =
        QRectF(painter.fontMetrics().boundingRect(text).adjusted(-6, -3, 6, 3)).translated(10, 22);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor(0, 0, 0, 180));
    painter.drawRoundedRect(text_rect, 3, 3);
    painter.setPen(Qt::white);
    painter.drawText(text_rect, Qt::AlignCenter, text);
    m_zoom_label_rect = text_rect;
  }
  else
  {
    m_zoom_label_rect = {};
  }
}

void ReportImageView::wheelEvent(QWheelEvent* event)
{
  const double notches = event->angleDelta().y() / 120.0;
  if (m_image.isNull() || notches == 0.0)
  {
    event->ignore();
    return;
  }
  ZoomAt(event->position(), std::pow(ZOOM_STEP, notches));
  event->accept();
}

void ReportImageView::resizeEvent(QResizeEvent* event)
{
  ClampCentre();
  QWidget::resizeEvent(event);
}

void ReportImageView::keyPressEvent(QKeyEvent* event)
{
  // The 0 key whatever it types (on an AZERTY keyboard, "a" with a grave accent), or the keypad's.
  const quint32 native_key = event->nativeVirtualKey();
#ifdef _WIN32
  const bool zero_key = native_key == 0x30 || native_key == 0x60;
#else
  const bool zero_key = native_key == 0x30 || native_key == 0xffb0;
#endif
  if (event->key() == Qt::Key_0 || zero_key)
  {
    ResetZoom();
    return;
  }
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
  case Qt::Key_Plus:
  case Qt::Key_Equal:
    ZoomAt(QPointF(width() / 2.0, height() / 2.0), ZOOM_STEP);
    return;
  case Qt::Key_Minus:
    ZoomAt(QPointF(width() / 2.0, height() / 2.0), 1.0 / ZOOM_STEP);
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
    {
      emit PinRemoveRequested(number);
      return;
    }
  }
  // Moving the zoomed picture.
  if (event->button() == Qt::RightButton || event->button() == Qt::MiddleButton)
  {
    if (m_zoom > 1.0)
    {
      m_pan_start = position;
      m_pan_centre = m_centre;
      m_pan_button = event->button();
      setCursor(Qt::ClosedHandCursor);
    }
    return;
  }
  if (event->button() != Qt::LeftButton)
    return;
  if (m_zoom > 1.0 && m_zoom_label_rect.contains(position))
  {
    ResetZoom();
    return;
  }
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
  if (m_pan_start)
  {
    const QRectF fit = GetFitRect();
    const QPointF moved = event->position() - *m_pan_start;
    m_centre = QPointF(m_pan_centre.x() - moved.x() / (fit.width() * m_zoom),
                       m_pan_centre.y() - moved.y() / (fit.height() * m_zoom));
    ClampCentre();
    update();
    return;
  }
  if (!m_drag_start)
    return;
  m_drag_now = event->position();
  update();
}

void ReportImageView::mouseReleaseEvent(QMouseEvent* event)
{
  if (m_pan_start && event->button() == m_pan_button)
  {
    m_pan_start.reset();
    setCursor(Qt::CrossCursor);
    return;
  }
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
