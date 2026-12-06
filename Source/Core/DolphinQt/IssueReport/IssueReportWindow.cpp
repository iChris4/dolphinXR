// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef ENABLE_VR

#include "DolphinQt/IssueReport/IssueReportWindow.h"

#include <utility>

#include <QComboBox>
#include <QDesktopServices>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QSplitter>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include "Common/FileUtil.h"
#include "Core/Core.h"
#include "Core/IssueReport/ReportCapture.h"
#include "Core/System.h"
#include "DolphinQt/IssueReport/ReportImageView.h"
#include "DolphinQt/QtUtils/QueueOnObject.h"

namespace
{
QString ToQString(const std::string& text)
{
  return QString::fromStdString(text);
}

QImage ToQImage(const IssueReport::Image& image)
{
  return QImage(image.rgb.data(), static_cast<int>(image.width), static_cast<int>(image.height),
                static_cast<qsizetype>(image.width) * 3, QImage::Format_RGB888)
      .copy();
}

enum PinColumn
{
  PIN_NUMBER,
  PIN_DRAW,
  PIN_NOTE,
  PIN_COLUMNS,
};

enum ReportColumn
{
  REPORT_MADE,
  REPORT_STATUS,
  REPORT_GAME,
  REPORT_WHERE,
  REPORT_TITLE,
  REPORT_BUILD,
  REPORT_COLUMNS,
};
}  // namespace

IssueReportWindow::IssueReportWindow(QWidget* parent) : QWidget(parent)
{
  setWindowTitle(tr("Issue Report"));
  setWindowFlags(Qt::Window);
  CreateWidgets();
  ConnectWidgets();
  IssueReport::CleanPendingFolders();
  RefreshReports();
  UpdateButtons();
  resize(1280, 760);
}

IssueReportWindow::~IssueReportWindow()
{
  if (m_thread.joinable())
    m_thread.join();
  if (m_capture)
    IssueReport::DiscardCapture(*m_capture);
  IssueReport::CancelRecording();
  if (m_unused_recording)
    IssueReport::DeletePendingFolder(m_unused_recording->folder);
}

void IssueReportWindow::CreateWidgets()
{
  m_tabs = new QTabWidget;

  // ---- The report being made ----
  auto* const report_tab = new QWidget;
  auto* const report_layout = new QVBoxLayout(report_tab);

  auto* const top = new QHBoxLayout;
  m_capture_button = new QPushButton(tr("New Capture"));
  m_capture_button->setToolTip(
      tr("Pauses the game and captures the frame shown: the picture, a savestate, the next "
         "frame's draws and what frame interpolation did, the settings and the log. The hotkey "
         "\"Issue Report\" (Hotkeys > VR) does the same while you play."));
  m_record_button = new QPushButton(tr("Record"));
  m_record_button->setToolTip(
      tr("Saves a savestate and records your inputs (and the VR head and controllers) while you "
         "play, up to %1 seconds. Press it again, or the hotkey \"Record Issue\" (Hotkeys > VR), "
         "to stop: the game pauses and the report is captured with the recording, which the "
         "agent can play back to see the issue happen.")
          .arg(static_cast<int>(IssueReport::MAX_RECORDING_SECONDS)));
  m_record_timer = new QTimer(this);
  m_record_timer->setInterval(500);
  m_status = new QLabel(tr("Start a game, then press New Capture (or the Issue Report hotkey) "
                           "when you see the issue, or Record to show how it happens."));
  m_status->setWordWrap(true);
  m_status->setTextInteractionFlags(Qt::TextSelectableByMouse);
  top->addWidget(m_capture_button);
  top->addWidget(m_record_button);
  top->addWidget(m_status, 1);
  report_layout->addLayout(top);

  auto* const splitter = new QSplitter(Qt::Horizontal);

  auto* const picture_side = new QWidget;
  auto* const picture_layout = new QVBoxLayout(picture_side);
  picture_layout->setContentsMargins(0, 0, 0, 0);
  auto* const picture_row = new QHBoxLayout;
  m_picture = new QComboBox;
  m_picture->setToolTip(
      tr("The screenshot, and how frame interpolation draws the frames around it: the frame "
         "before, in-between pictures, and the next frame drawn again. Pins find their draw in "
         "the next frame (its draw-ID map), one frame after the screenshot."));
  picture_row->addWidget(new QLabel(tr("Picture:")));
  picture_row->addWidget(m_picture, 1);
  picture_layout->addLayout(picture_row);
  m_view = new ReportImageView;
  picture_layout->addWidget(m_view, 1);
  auto* const hint = new QLabel(tr("Click to pin a point, drag to pin a box. Click a pin to "
                                   "select it (its draw turns pink), right click to remove it."));
  hint->setWordWrap(true);
  picture_layout->addWidget(hint);
  splitter->addWidget(picture_side);

  auto* const notes_side = new QWidget;
  auto* const notes_layout = new QVBoxLayout(notes_side);
  notes_layout->setContentsMargins(0, 0, 0, 0);
  auto* const form = new QFormLayout;
  m_title = new QLineEdit;
  m_title->setPlaceholderText(tr("A short title (the folder's name)"));
  m_where = new QLineEdit;
  m_where->setPlaceholderText(tr("Level, area, menu..."));
  m_what_wrong = new QPlainTextEdit;
  m_what_wrong->setPlaceholderText(tr("What is wrong, and when (moving, turning, in a menu...)"));
  m_expected = new QPlainTextEdit;
  m_expected->setPlaceholderText(tr("What it should look like"));
  m_what_wrong->setTabChangesFocus(true);
  m_expected->setTabChangesFocus(true);
  form->addRow(tr("Title:"), m_title);
  form->addRow(tr("Where:"), m_where);
  form->addRow(tr("What is wrong:"), m_what_wrong);
  form->addRow(tr("What I expected:"), m_expected);
  notes_layout->addLayout(form, 2);
  notes_layout->addWidget(new QLabel(tr("Pins (double-click a note to edit it):")));
  m_pin_table = new QTableWidget(0, PIN_COLUMNS);
  m_pin_table->setHorizontalHeaderLabels({tr("#"), tr("Draw"), tr("Note")});
  m_pin_table->verticalHeader()->hide();
  m_pin_table->setSelectionBehavior(QAbstractItemView::SelectRows);
  m_pin_table->setSelectionMode(QAbstractItemView::SingleSelection);
  m_pin_table->horizontalHeader()->setSectionResizeMode(PIN_NUMBER, QHeaderView::ResizeToContents);
  m_pin_table->horizontalHeader()->setSectionResizeMode(PIN_DRAW, QHeaderView::Interactive);
  m_pin_table->horizontalHeader()->setSectionResizeMode(PIN_NOTE, QHeaderView::Stretch);
  m_pin_table->setColumnWidth(PIN_DRAW, 140);
  notes_layout->addWidget(m_pin_table, 1);
  splitter->addWidget(notes_side);
  splitter->setStretchFactor(0, 3);
  splitter->setStretchFactor(1, 2);
  report_layout->addWidget(splitter, 1);

  auto* const buttons = new QHBoxLayout;
  m_save = new QPushButton(tr("Save"));
  m_save_resume = new QPushButton(tr("Save and Resume"));
  m_discard = new QPushButton(tr("Discard"));
  m_open_folder = new QPushButton(tr("Open Folder"));
  buttons->addWidget(m_save);
  buttons->addWidget(m_save_resume);
  buttons->addWidget(m_discard);
  buttons->addStretch();
  buttons->addWidget(m_open_folder);
  report_layout->addLayout(buttons);

  m_tabs->addTab(report_tab, tr("Report"));

  // ---- The saved reports ----
  auto* const list_tab = new QWidget;
  auto* const list_layout = new QVBoxLayout(list_tab);
  m_report_table = new QTableWidget(0, REPORT_COLUMNS);
  m_report_table->setHorizontalHeaderLabels(
      {tr("Made"), tr("Status"), tr("Game"), tr("Where"), tr("Title"), tr("Build")});
  m_report_table->verticalHeader()->hide();
  m_report_table->setSelectionBehavior(QAbstractItemView::SelectRows);
  m_report_table->setSelectionMode(QAbstractItemView::SingleSelection);
  m_report_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  m_report_table->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
  m_report_table->horizontalHeader()->setSectionResizeMode(REPORT_TITLE, QHeaderView::Stretch);
  list_layout->addWidget(m_report_table, 1);
  auto* const list_buttons = new QHBoxLayout;
  auto* const refresh = new QPushButton(tr("Refresh"));
  auto* const open_report = new QPushButton(tr("Open report.md"));
  auto* const open_report_folder = new QPushButton(tr("Open Folder"));
  auto* const open_all = new QPushButton(tr("Open Reports Folder"));
  list_buttons->addWidget(refresh);
  list_buttons->addStretch();
  list_buttons->addWidget(open_report);
  list_buttons->addWidget(open_report_folder);
  list_buttons->addWidget(open_all);
  list_layout->addLayout(list_buttons);
  m_tabs->addTab(list_tab, tr("Saved Reports"));

  const auto selected_report = [this]() -> const IssueReport::Report* {
    const int row = m_report_table->currentRow();
    return row >= 0 && row < static_cast<int>(m_reports.size()) ? &m_reports[row] : nullptr;
  };
  connect(refresh, &QPushButton::clicked, this, &IssueReportWindow::RefreshReports);
  connect(open_report, &QPushButton::clicked, this, [selected_report] {
    if (const IssueReport::Report* report = selected_report())
      QDesktopServices::openUrl(QUrl::fromLocalFile(ToQString(report->folder + "/report.md")));
  });
  connect(m_report_table, &QTableWidget::cellDoubleClicked, this, [selected_report] {
    if (const IssueReport::Report* report = selected_report())
      QDesktopServices::openUrl(QUrl::fromLocalFile(ToQString(report->folder + "/report.md")));
  });
  connect(open_report_folder, &QPushButton::clicked, this, [this, selected_report] {
    if (const IssueReport::Report* report = selected_report())
      OpenFolder(report->folder);
  });
  connect(open_all, &QPushButton::clicked, this, [this] {
    File::CreateDirs(IssueReport::GetReportsDirectory());
    OpenFolder(IssueReport::GetReportsDirectory());
  });

  auto* const layout = new QVBoxLayout(this);
  layout->addWidget(m_tabs);
}

void IssueReportWindow::ConnectWidgets()
{
  connect(m_capture_button, &QPushButton::clicked, this, &IssueReportWindow::StartCapture);
  connect(m_record_button, &QPushButton::clicked, this, &IssueReportWindow::ToggleRecording);
  connect(m_record_timer, &QTimer::timeout, this, &IssueReportWindow::UpdateRecordingStatus);
  connect(m_picture, &QComboBox::currentIndexChanged, this, &IssueReportWindow::ShowImage);
  connect(m_view, &ReportImageView::PointPinned, this,
          [this](QPointF point) { AddPin(point, std::nullopt); });
  connect(m_view, &ReportImageView::BoxPinned, this,
          [this](QPointF from, QPointF to) { AddPin(from, to); });
  connect(m_view, &ReportImageView::PinSelected, this, &IssueReportWindow::SelectPin);
  connect(m_view, &ReportImageView::PinRemoveRequested, this, &IssueReportWindow::RemovePin);
  connect(m_pin_table, &QTableWidget::itemSelectionChanged, this, [this] {
    if (m_updating_pins)
      return;
    const int row = m_pin_table->currentRow();
    if (row >= 0 && row < static_cast<int>(m_pins.size()))
      SelectPin(static_cast<int>(m_pins[row].number));
  });
  connect(m_pin_table, &QTableWidget::itemChanged, this, [this](QTableWidgetItem* item) {
    if (m_updating_pins || item->column() != PIN_NOTE)
      return;
    const int row = item->row();
    if (row >= 0 && row < static_cast<int>(m_pins.size()))
      m_pins[row].note = item->text().toStdString();
  });
  connect(m_save, &QPushButton::clicked, this, [this] { Save(false); });
  connect(m_save_resume, &QPushButton::clicked, this, [this] { Save(true); });
  connect(m_discard, &QPushButton::clicked, this, &IssueReportWindow::Discard);
  connect(m_open_folder, &QPushButton::clicked, this, [this] {
    if (m_capture)
      OpenFolder(m_capture->folder);
  });
}

void IssueReportWindow::StartCapture()
{
  if (m_capturing)
    return;
  m_tabs->setCurrentIndex(0);
  if (!Core::IsRunning(Core::System::GetInstance()))
  {
    m_status->setText(tr("No game is running: start one, then press New Capture."));
    return;
  }
  if (HasUnsavedWork() &&
      QMessageBox::question(this, tr("Issue Report"),
                            tr("The current report is not saved. Discard it and capture "
                               "again?")) != QMessageBox::Yes)
  {
    return;
  }
  if (m_capture)
    IssueReport::DiscardCapture(*m_capture);
  SetCapture(nullptr);
  RunCapture(std::exchange(m_unused_recording, std::nullopt));
}

void IssueReportWindow::RunCapture(std::optional<IssueReport::RecordingSummary> recording)
{
  m_capturing = true;
  UpdateButtons();
  m_status->setText(tr("Capturing: pausing, saving a savestate, taking the picture and the "
                       "next frame (the first capture of a session can take a few seconds)..."));
  if (m_thread.joinable())
    m_thread.join();
  m_thread = std::thread([this, recording = std::move(recording)] {
    std::string error;
    IssueReport::CaptureOptions options;
    options.recording = recording;
    std::shared_ptr<IssueReport::Capture> capture = IssueReport::CaptureReport(options, &error);
    QueueOnObject(this, [this, capture = std::move(capture), error = std::move(error),
                         recording = std::move(recording)] {
      if (!capture && recording)
        m_unused_recording = recording;
      OnCaptureDone(capture, error);
    });
  });
}

void IssueReportWindow::ToggleRecording()
{
  if (m_capturing)
    return;
  if (IssueReport::IsRecording())
    StopRecordingAndCapture();
  else
    StartRecording();
}

void IssueReportWindow::StartRecording()
{
  if (!Core::IsRunning(Core::System::GetInstance()))
  {
    show();
    m_status->setText(tr("No game is running: start one, then press Record."));
    return;
  }
  if (HasUnsavedWork())
  {
    show();
    raise();
    if (QMessageBox::question(this, tr("Issue Report"),
                              tr("The current report is not saved. Discard it and record a new "
                                 "one?")) != QMessageBox::Yes)
    {
      return;
    }
  }
  if (m_capture)
    IssueReport::DiscardCapture(*m_capture);
  SetCapture(nullptr);
  if (m_unused_recording)
    IssueReport::DeletePendingFolder(std::exchange(m_unused_recording, std::nullopt)->folder);

  m_capturing = true;
  UpdateButtons();
  m_status->setText(tr("Saving the savestate the recording starts from..."));
  if (m_thread.joinable())
    m_thread.join();
  // On the 60 s limit (or a savestate loaded meanwhile) the recording stops by itself; the host
  // thread is the UI thread, where the window may be gone.
  auto on_limit = [window = QPointer<IssueReportWindow>(this)] {
    if (window)
      window->StopRecordingAndCapture();
  };
  m_thread = std::thread([this, on_limit = std::move(on_limit)] {
    std::string error;
    const bool started = IssueReport::StartRecording(on_limit, &error);
    QueueOnObject(this, [this, started, error = std::move(error)] {
      m_capturing = false;
      if (started)
      {
        m_record_timer->start();
        UpdateRecordingStatus();
      }
      else
      {
        m_status->setText(tr("The recording could not start: %1").arg(ToQString(error)));
      }
      UpdateButtons();
    });
  });
}

void IssueReportWindow::StopRecordingAndCapture()
{
  if (m_capturing || !IssueReport::IsRecording())
    return;
  m_record_timer->stop();
  show();
  raise();
  activateWindow();
  m_tabs->setCurrentIndex(0);
  m_capturing = true;
  UpdateButtons();
  m_status->setText(tr("Stopping the recording..."));
  if (m_thread.joinable())
    m_thread.join();
  m_thread = std::thread([this] {
    std::string error;
    std::optional<IssueReport::RecordingSummary> recording = IssueReport::StopRecording(&error);
    QueueOnObject(this, [this, recording = std::move(recording), error = std::move(error)] {
      m_capturing = false;
      if (!recording)
      {
        m_status->setText(tr("The recording could not be saved: %1").arg(ToQString(error)));
        UpdateButtons();
        return;
      }
      RunCapture(recording);
    });
  });
}

void IssueReportWindow::UpdateRecordingStatus()
{
  if (!IssueReport::IsRecording())
  {
    m_record_timer->stop();
    UpdateButtons();
    return;
  }
  const int seconds = static_cast<int>(IssueReport::GetRecordingSeconds());
  m_status->setText(tr("Recording: %1 s (up to %2 s). Play to the issue, then press Stop "
                       "Recording or the Record Issue hotkey: the game pauses and the report is "
                       "captured.")
                        .arg(seconds)
                        .arg(static_cast<int>(IssueReport::MAX_RECORDING_SECONDS)));
  m_record_button->setText(tr("Stop Recording (%1 s)").arg(seconds));
}

void IssueReportWindow::OnCaptureDone(std::shared_ptr<IssueReport::Capture> capture,
                                      std::string error)
{
  m_capturing = false;
  if (!capture)
  {
    QString text = tr("Nothing was captured: %1").arg(ToQString(error));
    if (m_unused_recording)
      text += QStringLiteral("\n") + tr("The recording is kept: New Capture takes it.");
    m_status->setText(text);
    UpdateButtons();
    return;
  }
  SetCapture(std::move(capture));
  QString text = tr("Captured at %1; the game is paused. Click the picture where the issue is, "
                    "and describe it.")
                     .arg(ToQString(m_capture->created));
  if (m_capture->recording)
  {
    text += QStringLiteral("\n") +
            tr("With a recording of %1 s before it.").arg(m_capture->recording->seconds, 0, 'f', 1);
  }
  for (const std::string& warning : m_capture->warnings)
    text += QStringLiteral("\n") + tr("Not captured: %1").arg(ToQString(warning));
  m_status->setText(text);
  m_title->setFocus();
}

void IssueReportWindow::SetCapture(std::shared_ptr<IssueReport::Capture> capture)
{
  m_capture = std::move(capture);
  m_pins.clear();
  m_selected_pin = 0;
  m_saved.reset();
  m_title->clear();
  m_where->clear();
  m_what_wrong->clear();
  m_expected->clear();

  m_picture->blockSignals(true);
  m_picture->clear();
  if (m_capture)
  {
    for (size_t i = 0; i < m_capture->images.size(); ++i)
    {
      const IssueReport::Image& image = m_capture->images[i];
      QString label = ToQString(image.label);
      if (m_capture->stereo)
        label += image.eye == 0 ? tr(" - left eye") : tr(" - right eye");
      m_picture->addItem(label, static_cast<int>(i));
    }
  }
  m_picture->blockSignals(false);
  ShowImage(m_picture->currentIndex());
  UpdatePins();
  UpdateButtons();
}

bool IssueReportWindow::HasUnsavedWork() const
{
  if (!m_capture || m_saved)
    return false;
  return !m_pins.empty() || !m_title->text().isEmpty() || !m_where->text().isEmpty() ||
         !m_what_wrong->toPlainText().isEmpty() || !m_expected->toPlainText().isEmpty();
}

void IssueReportWindow::ShowImage(int index)
{
  if (!m_capture || index < 0)
  {
    m_view->SetImage({});
    m_view->SetHighlight({});
    m_view->SetPins({}, 0);
    return;
  }
  const int image_index = m_picture->itemData(index).toInt();
  m_view->SetImage(ToQImage(m_capture->images[image_index]));
  UpdatePins();
}

void IssueReportWindow::AddPin(QPointF point, std::optional<QPointF> box_end)
{
  if (!m_capture || m_picture->currentIndex() < 0)
    return;
  const IssueReport::Image& image =
      m_capture->images[m_picture->itemData(m_picture->currentIndex()).toInt()];
  IssueReport::Pin pin;
  pin.number = static_cast<u32>(m_pins.size() + 1);
  pin.eye = image.eye;
  pin.u = static_cast<float>(point.x());
  pin.v = static_cast<float>(point.y());
  if (box_end)
  {
    pin.box = true;
    pin.u2 = static_cast<float>(box_end->x());
    pin.v2 = static_cast<float>(box_end->y());
  }
  IssueReport::ResolvePin(*m_capture, pin);
  m_pins.push_back(std::move(pin));
  m_selected_pin = static_cast<int>(m_pins.back().number);
  UpdatePins();
  // Ready for its note.
  const int row = static_cast<int>(m_pins.size()) - 1;
  m_pin_table->setCurrentCell(row, PIN_NOTE);
  m_pin_table->editItem(m_pin_table->item(row, PIN_NOTE));
}

void IssueReportWindow::RemovePin(int number)
{
  std::erase_if(m_pins, [number](const IssueReport::Pin& pin) {
    return static_cast<int>(pin.number) == number;
  });
  // Numbered 1 to n again.
  for (size_t i = 0; i < m_pins.size(); ++i)
    m_pins[i].number = static_cast<u32>(i + 1);
  m_selected_pin = 0;
  UpdatePins();
}

void IssueReportWindow::SelectPin(int number)
{
  m_selected_pin = number;
  UpdatePins();
}

void IssueReportWindow::UpdatePins()
{
  m_updating_pins = true;
  m_pin_table->setRowCount(static_cast<int>(m_pins.size()));
  for (size_t i = 0; i < m_pins.size(); ++i)
  {
    const IssueReport::Pin& pin = m_pins[i];
    const int row = static_cast<int>(i);
    auto* const number = new QTableWidgetItem(QString::number(pin.number));
    number->setFlags(number->flags() & ~Qt::ItemIsEditable);
    QString draw_text = pin.draw >= 0 ? tr("#%1").arg(pin.draw) : tr("none");
    if (m_capture && m_capture->stereo)
      draw_text += pin.eye == 0 ? tr(" (left)") : tr(" (right)");
    auto* const draw = new QTableWidgetItem(draw_text);
    draw->setFlags(draw->flags() & ~Qt::ItemIsEditable);
    draw->setToolTip(pin.draw >= 0 ? ToQString(pin.draw_row) :
                                     tr("No draw there in the draw-ID map (nothing drawn, or no "
                                        "map in this mode): the pin keeps its place only."));
    m_pin_table->setItem(row, PIN_NUMBER, number);
    m_pin_table->setItem(row, PIN_DRAW, draw);
    m_pin_table->setItem(row, PIN_NOTE, new QTableWidgetItem(ToQString(pin.note)));
    if (static_cast<int>(pin.number) == m_selected_pin)
      m_pin_table->selectRow(row);
  }
  if (m_selected_pin == 0)
    m_pin_table->clearSelection();
  m_updating_pins = false;

  std::vector<ReportImageView::ViewPin> view_pins;
  const int index = m_picture->currentIndex();
  const u32 eye =
      m_capture && index >= 0 ? m_capture->images[m_picture->itemData(index).toInt()].eye : 0;
  for (const IssueReport::Pin& pin : m_pins)
  {
    if (pin.eye != eye)
      continue;
    ReportImageView::ViewPin view_pin{.number = static_cast<int>(pin.number),
                                      .point = QPointF(pin.u, pin.v)};
    if (pin.box)
      view_pin.box_end = QPointF(pin.u2, pin.v2);
    view_pins.push_back(view_pin);
  }
  m_view->SetPins(std::move(view_pins), m_selected_pin);
  UpdateHighlight();
  UpdateButtons();
}

void IssueReportWindow::UpdateHighlight()
{
  const auto it = std::ranges::find_if(m_pins, [this](const IssueReport::Pin& pin) {
    return static_cast<int>(pin.number) == m_selected_pin;
  });
  const int index = m_picture->currentIndex();
  if (!m_capture || it == m_pins.end() || it->draw < 0 || index < 0)
  {
    m_view->SetHighlight({});
    return;
  }
  const u32 eye = m_capture->images[m_picture->itemData(index).toInt()].eye;
  const IssueReport::DrawMask mask = IssueReport::GetDrawMask(*m_capture, eye, it->draw);
  if (mask.cells.empty())
  {
    m_view->SetHighlight({});
    return;
  }
  QImage highlight(static_cast<int>(mask.width), static_cast<int>(mask.height),
                   QImage::Format_ARGB32);
  highlight.fill(Qt::transparent);
  for (u32 y = 0; y < mask.height; ++y)
  {
    auto* const line = reinterpret_cast<QRgb*>(highlight.scanLine(static_cast<int>(y)));
    for (u32 x = 0; x < mask.width; ++x)
    {
      if (mask.cells[size_t{y} * mask.width + x])
        line[x] = qRgba(255, 0, 255, 130);
    }
  }
  m_view->SetHighlight(std::move(highlight));
}

void IssueReportWindow::UpdateButtons()
{
  const bool has_capture = m_capture != nullptr && !m_capturing;
  const bool recording = IssueReport::IsRecording();
  m_capture_button->setEnabled(!m_capturing && !recording);
  m_record_button->setEnabled(!m_capturing);
  if (!recording)
    m_record_button->setText(tr("Record"));
  else if (!m_record_timer->isActive())
    m_record_button->setText(tr("Stop Recording"));
  m_save->setEnabled(has_capture);
  m_save_resume->setEnabled(has_capture);
  m_discard->setEnabled(has_capture && !m_saved);
  m_open_folder->setEnabled(has_capture && m_saved.has_value());
  m_save->setText(m_saved ? tr("Save Changes") : tr("Save"));
}

void IssueReportWindow::Save(bool resume)
{
  if (!m_capture)
    return;
  IssueReport::Report report = m_saved ? *m_saved : IssueReport::Report{};
  report.title = m_title->text().trimmed().toStdString();
  report.where = m_where->text().trimmed().toStdString();
  report.what_wrong = m_what_wrong->toPlainText().toStdString();
  report.expected = m_expected->toPlainText().toStdString();
  report.pins = m_pins;
  std::string error;
  if (!IssueReport::SaveReport(*m_capture, report, &error))
  {
    QMessageBox::critical(this, tr("Issue Report"),
                          tr("The report could not be saved: %1").arg(ToQString(error)));
    return;
  }
  m_pins = report.pins;
  m_saved = std::move(report);
  m_status->setText(tr("Saved in %1").arg(ToQString(m_saved->folder)));
  UpdatePins();
  RefreshReports();
  if (resume)
  {
    auto& system = Core::System::GetInstance();
    if (Core::GetState(system) == Core::State::Paused)
      Core::SetState(system, Core::State::Running);
  }
}

void IssueReportWindow::Discard()
{
  if (!m_capture || m_saved)
    return;
  IssueReport::DiscardCapture(*m_capture);
  SetCapture(nullptr);
  m_status->setText(tr("Discarded. The game is still paused."));
}

void IssueReportWindow::OpenFolder(const std::string& folder)
{
  QDesktopServices::openUrl(QUrl::fromLocalFile(ToQString(folder)));
}

void IssueReportWindow::RefreshReports()
{
  m_reports = IssueReport::ListReports();
  m_report_table->setRowCount(static_cast<int>(m_reports.size()));
  for (size_t i = 0; i < m_reports.size(); ++i)
  {
    const IssueReport::Report& report = m_reports[i];
    const int row = static_cast<int>(i);
    m_report_table->setItem(row, REPORT_MADE,
                            new QTableWidgetItem(ToQString(report.created.substr(0, 16))));
    m_report_table->setItem(
        row, REPORT_STATUS,
        new QTableWidgetItem(QString::fromUtf8(IssueReport::GetStatusName(report.status))));
    m_report_table->setItem(
        row, REPORT_GAME,
        new QTableWidgetItem(ToQString(report.game_id + " " + report.game_title)));
    m_report_table->setItem(row, REPORT_WHERE, new QTableWidgetItem(ToQString(report.where)));
    m_report_table->setItem(row, REPORT_TITLE, new QTableWidgetItem(ToQString(report.title)));
    m_report_table->setItem(row, REPORT_BUILD, new QTableWidgetItem(ToQString(report.build)));
  }
}

#endif
