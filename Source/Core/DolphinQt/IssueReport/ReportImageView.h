// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <vector>

#include <QImage>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <QWidget>

// A picture of an issue report, scaled to fit, with numbered pins. A click pins a point, a drag a
// box; a click on a pin selects it, a right click removes it. A highlight (the selected pin's
// draw) can be drawn over the picture. The arrow keys ask for the previous or next picture.
// The wheel (or + and -) zooms in about the cursor, a right or middle drag moves the zoomed
// picture, 0 (or a click on the zoom's label) fits it again; the zoom stays from one picture to
// the next, so a place can be compared across frames.
class ReportImageView final : public QWidget
{
  Q_OBJECT

public:
  struct ViewPin
  {
    int number = 0;
    // Fractions of the picture, 0,0 at the top left.
    QPointF point;
    std::optional<QPointF> box_end;
  };

  explicit ReportImageView(QWidget* parent = nullptr);

  void SetImage(QImage image);
  // Shown when there is no picture.
  void SetPlaceholder(QString text);
  void SetPins(std::vector<ViewPin> pins, int selected_number);
  // Drawn over the whole picture, scaled (a null image: none).
  void SetHighlight(QImage highlight);
  // The whole picture again (a new capture).
  void ResetZoom();

  QSize sizeHint() const override;

signals:
  void PointPinned(QPointF point);
  void BoxPinned(QPointF from, QPointF to);
  void PinSelected(int number);
  void PinRemoveRequested(int number);
  // Left/Right: one picture (delta -1, 1); with Shift, one game frame (frames_only). Home/End:
  // the first or last picture (delta -2, 2).
  void StepRequested(int delta, bool frames_only);

protected:
  void paintEvent(QPaintEvent* event) override;
  void mousePressEvent(QMouseEvent* event) override;
  void mouseMoveEvent(QMouseEvent* event) override;
  void mouseReleaseEvent(QMouseEvent* event) override;
  void wheelEvent(QWheelEvent* event) override;
  void keyPressEvent(QKeyEvent* event) override;
  void resizeEvent(QResizeEvent* event) override;

private:
  // The picture scaled to fit the widget (zoom 1).
  QRectF GetFitRect() const;
  // The picture as drawn: the fit rectangle zoomed, m_centre at the widget's centre.
  QRectF GetImageRect() const;
  double GetMaxZoom() const;
  // Zooms by factor, the picture's point under widget_point staying there.
  void ZoomAt(QPointF widget_point, double factor);
  // Keeps the zoomed picture over the whole widget.
  void ClampCentre();
  QPointF ToImage(QPointF widget_point) const;
  QPointF ToWidget(QPointF image_point) const;
  // The pin under a widget point, or 0.
  int FindPinAt(QPointF widget_point) const;

  QImage m_image;
  QString m_placeholder;
  QImage m_highlight;
  std::vector<ViewPin> m_pins;
  int m_selected = 0;
  std::optional<QPointF> m_drag_start;
  QPointF m_drag_now;
  // 1: the whole picture. The picture's point (fractions) at the widget's centre.
  double m_zoom = 1.0;
  QPointF m_centre{0.5, 0.5};
  // A right or middle drag moving the zoomed picture: where it started, and the centre then.
  std::optional<QPointF> m_pan_start;
  QPointF m_pan_centre;
  Qt::MouseButton m_pan_button = Qt::NoButton;
  // Where the zoom's label was drawn (a click there shows the whole picture).
  QRectF m_zoom_label_rect;
};
