// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef ENABLE_VR

#include "DolphinQt/IssueReport/IssueReportWindow.h"

#include <algorithm>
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
#include <QSlider>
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
#include "VideoCommon/VR/AgentCapture.h"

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

// A recording frame's JPEG (Qt may have no JPEG plugin: stb reads it, as it wrote it).
QImage LoadFramePicture(const std::string& path)
{
  std::string data;
  if (!File::ReadFileToString(path, data))
    return {};
  std::vector<u8> rgb;
  u32 width = 0;
  u32 height = 0;
  if (!VR::AgentCapture::DecodeImage(std::vector<u8>(data.begin(), data.end()), &rgb, &width,
                                     &height))
  {
    return {};
  }
  return QImage(rgb.data(), static_cast<int>(width), static_cast<int>(height),
                static_cast<qsizetype>(width) * 3, QImage::Format_RGB888)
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

bool IssueReportWindow::TimelineItem::operator==(const TimelineItem& other) const
{
  return image == other.image && (image >= 0 || (frame == other.frame && percent == other.percent));
}

IssueReportWindow::~IssueReportWindow()
{
  StopRenderingFrames();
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
         "the next frame (its draw-ID map), one frame after the screenshot. With a recording, "
         "its frames come first: every game frame and frame interpolation's pictures between "
         "them."));
  picture_row->addWidget(new QLabel(tr("Picture:")));
  picture_row->addWidget(m_picture, 1);
  picture_layout->addLayout(picture_row);
  m_view = new ReportImageView;
  picture_layout->addWidget(m_view, 1);

  auto* const navigation = new QHBoxLayout;
  const auto make_step_button = [this](const QString& text, const QString& tooltip, bool repeat) {
    auto* const button = new QPushButton(text);
    button->setToolTip(tooltip);
    button->setFixedWidth(fontMetrics().horizontalAdvance(QStringLiteral(">>|")) + 24);
    // Held down, it plays the pictures.
    button->setAutoRepeat(repeat);
    button->setAutoRepeatInterval(60);
    return button;
  };
  m_first = make_step_button(QStringLiteral("|<"), tr("The first picture (Home)."), false);
  m_previous_frame = make_step_button(
      QStringLiteral("<<"),
      tr("The previous game frame, without frame interpolation's pictures (Shift+Left)."), true);
  m_previous = make_step_button(
      QStringLiteral("<"),
      tr("The previous picture, frame interpolation's included (Left, once the picture is "
         "clicked). Hold it to play backwards."),
      true);
  m_next = make_step_button(QStringLiteral(">"),
                            tr("The next picture, frame interpolation's included (Right). Hold "
                               "it to play."),
                            true);
  m_next_frame = make_step_button(
      QStringLiteral(">>"),
      tr("The next game frame, without frame interpolation's pictures (Shift+Right)."), true);
  m_last = make_step_button(QStringLiteral(">|"), tr("The last picture (End)."), false);
  m_slider = new QSlider(Qt::Horizontal);
  m_slider->setToolTip(tr("Every picture: the recording's frames, then the capture's."));
  navigation->addWidget(m_first);
  navigation->addWidget(m_previous_frame);
  navigation->addWidget(m_previous);
  navigation->addWidget(m_slider, 1);
  navigation->addWidget(m_next);
  navigation->addWidget(m_next_frame);
  navigation->addWidget(m_last);
  picture_layout->addLayout(navigation);
  m_position_label = new QLabel;
  m_position_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
  picture_layout->addWidget(m_position_label);
  auto* const frames_row = new QHBoxLayout;
  m_frames_status = new QLabel;
  m_frames_status->setWordWrap(true);
  m_stop_frames = new QPushButton(tr("Stop"));
  m_stop_frames->setToolTip(tr("Stops drawing the recording's frames (the ones drawn are kept) "
                               "and goes back to the capture."));
  frames_row->addWidget(m_frames_status, 1);
  frames_row->addWidget(m_stop_frames);
  picture_layout->addLayout(frames_row);

  auto* const hint = new QLabel(tr("Click to pin a point, drag to pin a box. Click a pin to "
                                   "select it (its draw turns pink), right click to remove it. "
                                   "Left/Right: the previous or next picture (Shift: game "
                                   "frames)."));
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
  connect(m_picture, &QComboBox::currentIndexChanged, this, &IssueReportWindow::OnPictureChosen);
  connect(m_first, &QPushButton::clicked, this, [this] { Step(-2, false); });
  connect(m_previous_frame, &QPushButton::clicked, this, [this] { Step(-1, true); });
  connect(m_previous, &QPushButton::clicked, this, [this] { Step(-1, false); });
  connect(m_next, &QPushButton::clicked, this, [this] { Step(1, false); });
  connect(m_next_frame, &QPushButton::clicked, this, [this] { Step(1, true); });
  connect(m_last, &QPushButton::clicked, this, [this] { Step(2, false); });
  connect(m_slider, &QSlider::valueChanged, this, [this](int value) {
    if (!m_updating_position)
      ShowPosition(value);
  });
  connect(m_view, &ReportImageView::StepRequested, this, &IssueReportWindow::Step);
  connect(m_stop_frames, &QPushButton::clicked, this, [this] {
    m_stop_frames_flag = true;
    m_stop_frames->setEnabled(false);
    m_frames_status->setText(tr("Stopping: going back to the capture..."));
  });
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
  if (m_rendering_frames)
  {
    m_status->setText(tr("The recording's frames are being drawn: Stop them first."));
    return;
  }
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
  if (m_rendering_frames)
  {
    show();
    m_status->setText(tr("The recording's frames are being drawn: Stop them first."));
    return;
  }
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
            tr("With a recording of %1 s before it: its frames are drawn again below, one by one "
               "(the game replays the recording, then comes back here).")
                .arg(m_capture->recording->seconds, 0, 'f', 1);
  }
  for (const std::string& warning : m_capture->warnings)
    text += QStringLiteral("\n") + tr("Not captured: %1").arg(ToQString(warning));
  m_status->setText(text);
  m_title->setFocus();
  if (m_capture->recording)
    StartRenderingFrames();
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
  m_frames.clear();
  m_frames_summary.reset();
  m_frames_status->clear();
  m_last_recording_item.reset();
  m_eye = 0;
  m_position = -1;

  RebuildTimeline();
  // The screenshot first.
  const auto screenshot =
      std::ranges::find_if(m_timeline, [](const TimelineItem& item) { return item.image >= 0; });
  ShowPosition(screenshot != m_timeline.end() ? static_cast<int>(screenshot - m_timeline.begin()) :
                                                0);
  UpdateButtons();
}
bool IssueReportWindow::HasUnsavedWork() const
{
  if (!m_capture || m_saved)
    return false;
  return !m_pins.empty() || !m_title->text().isEmpty() || !m_where->text().isEmpty() ||
         !m_what_wrong->toPlainText().isEmpty() || !m_expected->toPlainText().isEmpty();
}

void IssueReportWindow::RebuildTimeline()
{
  const std::optional<TimelineItem> shown =
      GetShownItem() ? std::optional<TimelineItem>(*GetShownItem()) : std::nullopt;
  m_timeline.clear();
  for (size_t f = 0; f < m_frames.size(); ++f)
  {
    m_timeline.push_back({.frame = f});
    for (const auto& between : m_frames[f].between)
      m_timeline.push_back({.frame = f, .percent = between.first});
  }
  if (m_capture)
  {
    for (size_t i = 0; i < m_capture->images.size(); ++i)
    {
      if (m_capture->images[i].eye == m_eye)
        m_timeline.push_back({.image = static_cast<int>(i)});
    }
  }

  m_updating_position = true;
  m_picture->clear();
  if (!m_frames.empty() || m_rendering_frames)
  {
    m_picture->addItem(
        tr("Recording, frame by frame (%1 frames)").arg(static_cast<qulonglong>(m_frames.size())),
        -1);
  }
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
  m_slider->setRange(0, std::max(0, static_cast<int>(m_timeline.size()) - 1));
  m_updating_position = false;

  int position = m_position;
  if (shown)
  {
    const auto it = std::ranges::find(m_timeline, *shown);
    position = it != m_timeline.end() ? static_cast<int>(it - m_timeline.begin()) : -1;
  }
  ShowPosition(position);
}

const IssueReportWindow::TimelineItem* IssueReportWindow::GetShownItem() const
{
  if (m_position < 0 || m_position >= static_cast<int>(m_timeline.size()))
    return nullptr;
  return &m_timeline[m_position];
}

void IssueReportWindow::ShowPosition(int position)
{
  if (!m_capture || m_timeline.empty())
  {
    m_position = -1;
    m_view->SetImage({});
    m_view->SetPlaceholder({});
    m_view->SetHighlight({});
    m_view->SetPins({}, 0);
    m_position_label->clear();
    m_slider->setEnabled(false);
    for (QPushButton* button :
         {m_first, m_previous_frame, m_previous, m_next, m_next_frame, m_last})
    {
      button->setEnabled(false);
    }
    return;
  }
  m_position = std::clamp(position, 0, static_cast<int>(m_timeline.size()) - 1);
  const TimelineItem& item = m_timeline[m_position];
  if (item.image >= 0)
  {
    m_view->SetPlaceholder({});
    m_view->SetImage(ToQImage(m_capture->images[item.image]));
  }
  else
  {
    m_last_recording_item = item;
    const IssueReport::RecordedFrame& frame = m_frames[item.frame];
    std::string file = frame.file;
    if (item.percent != 0)
    {
      const auto it = std::ranges::find_if(
          frame.between, [&item](const auto& between) { return between.first == item.percent; });
      file = it != frame.between.end() ? it->second : std::string();
    }
    QImage image;
    if (!file.empty())
      image = LoadFramePicture(m_capture->folder + "/recording/frames/" + file);
    m_view->SetPlaceholder(
        tr("No picture for frame %1: %2")
            .arg(frame.number)
            .arg(frame.error.empty() ? tr("the file cannot be read") : ToQString(frame.error)));
    m_view->SetImage(std::move(image));
  }

  m_updating_position = true;
  m_slider->setEnabled(m_timeline.size() > 1);
  m_slider->setValue(m_position);
  const int combo = m_picture->findData(item.image >= 0 ? item.image : -1);
  if (combo >= 0)
    m_picture->setCurrentIndex(combo);
  m_updating_position = false;
  const bool at_start = m_position == 0;
  const bool at_end = m_position + 1 >= static_cast<int>(m_timeline.size());
  m_first->setEnabled(!at_start);
  m_previous_frame->setEnabled(!at_start);
  m_previous->setEnabled(!at_start);
  m_next->setEnabled(!at_end);
  m_next_frame->setEnabled(!at_end);
  m_last->setEnabled(!at_end);
  m_position_label->setText(DescribePosition());
  UpdatePins();
}

void IssueReportWindow::Step(int delta, bool frames_only)
{
  if (m_timeline.empty())
    return;
  if (delta <= -2 || delta >= 2)
  {
    ShowPosition(delta < 0 ? 0 : static_cast<int>(m_timeline.size()) - 1);
    return;
  }
  int position = m_position + delta;
  while (frames_only && position >= 0 && position < static_cast<int>(m_timeline.size()) &&
         m_timeline[position].percent != 0)
  {
    position += delta;
  }
  if (position >= 0 && position < static_cast<int>(m_timeline.size()))
    ShowPosition(position);
}

void IssueReportWindow::OnPictureChosen(int combo_index)
{
  if (m_updating_position || !m_capture || combo_index < 0)
    return;
  const int image = m_picture->itemData(combo_index).toInt();
  TimelineItem target;
  if (image < 0)
  {
    if (m_frames.empty())
      return;
    target = m_last_recording_item.value_or(TimelineItem{.frame = m_frames.size() - 1});
  }
  else
  {
    target.image = image;
    if (m_capture->images[image].eye != m_eye)
    {
      m_eye = m_capture->images[image].eye;
      RebuildTimeline();
    }
  }
  const auto it = std::ranges::find(m_timeline, target);
  if (it != m_timeline.end())
    ShowPosition(static_cast<int>(it - m_timeline.begin()));
}

bool IssueReportWindow::IsPinShown(const IssueReport::Pin& pin) const
{
  const TimelineItem* item = GetShownItem();
  if (!m_capture || !item)
    return false;
  if (item->image >= 0)
    return pin.frame < 0 && pin.eye == m_capture->images[item->image].eye;
  return pin.frame == static_cast<s64>(m_frames[item->frame].number) &&
         pin.percent == item->percent;
}

QString IssueReportWindow::DescribePosition() const
{
  const TimelineItem* item = GetShownItem();
  if (!m_capture || !item)
    return {};
  const QString count = QStringLiteral("%1 / %2").arg(m_position + 1).arg(m_timeline.size());
  if (item->image >= 0)
  {
    QString text =
        tr("%1 - the capture: %2").arg(count).arg(ToQString(m_capture->images[item->image].label));
    if (!m_frames.empty())
      text += tr(" (after the recording)");
    return text;
  }
  const IssueReport::RecordedFrame& frame = m_frames[item->frame];
  const QString of =
      m_rendering_frames ? tr("%1 so far").arg(m_frames.size()) : QString::number(m_frames.size());
  if (item->percent != 0)
  {
    return tr("%1 - recording frame %2 + %3 %: drawn by frame interpolation towards frame %4 "
              "(%5 s)")
        .arg(count)
        .arg(frame.number)
        .arg(item->percent)
        .arg(frame.number + 1)
        .arg(frame.seconds, 0, 'f', 2);
  }
  QString text = tr("%1 - recording frame %2 of %3 (%4 s)")
                     .arg(count)
                     .arg(frame.number)
                     .arg(of)
                     .arg(frame.seconds, 0, 'f', 2);
  if (!frame.interpolation.empty() && !frame.blended)
  {
    text += tr(" - not blended with the frame before: %1")
                .arg(ToQString(IssueReport::GetBlendNote(frame)));
  }
  return text;
}

void IssueReportWindow::StartRenderingFrames()
{
  if (!m_capture || !m_capture->recording || m_rendering_frames)
    return;
  if (m_frames_thread.joinable())
    m_frames_thread.join();
  m_frames.clear();
  m_frames_summary.reset();
  m_rendering_frames = true;
  m_stop_frames_flag = false;
  const u64 generation = ++m_frames_generation;
  m_stop_frames->setEnabled(true);
  m_frames_status->setText(tr("Drawing the recording's frames: the game replays it from its "
                              "start..."));
  RebuildTimeline();
  UpdateButtons();
  const std::string folder = m_capture->folder;
  m_frames_thread = std::thread([this, folder, generation] {
    IssueReport::FramesOptions options;
    options.restore_state = folder + "/state.sav";
    std::string error;
    std::optional<IssueReport::FramesSummary> summary = IssueReport::RenderRecordingFrames(
        folder, options,
        [this, generation](const IssueReport::RecordedFrame& frame) {
          QueueOnObject(this, [this, generation, frame] { OnFrameRendered(generation, frame); });
        },
        [this, generation](double seconds, double total) {
          QueueOnObject(this, [this, generation, seconds, total] {
            OnFramesProgress(generation, seconds, total);
          });
        },
        &m_stop_frames_flag, &error);
    QueueOnObject(this, [this, generation, summary = std::move(summary), error = std::move(error)] {
      OnFramesDone(generation, summary, error);
    });
  });
}

void IssueReportWindow::StopRenderingFrames()
{
  m_stop_frames_flag = true;
  if (m_frames_thread.joinable())
    m_frames_thread.join();
  if (m_rendering_frames)
  {
    m_rendering_frames = false;
    ++m_frames_generation;
  }
}

void IssueReportWindow::OnFrameRendered(u64 generation, IssueReport::RecordedFrame frame)
{
  if (generation != m_frames_generation)
    return;
  m_frames.push_back(std::move(frame));
  // Many frames a second: the list is rebuilt a few times a second.
  if (m_rebuild_pending)
    return;
  m_rebuild_pending = true;
  QTimer::singleShot(250, this, [this] {
    m_rebuild_pending = false;
    RebuildTimeline();
  });
}

void IssueReportWindow::OnFramesProgress(u64 generation, double seconds, double total)
{
  if (generation != m_frames_generation || m_stop_frames_flag)
    return;
  m_frames_status->setText(tr("Drawing the recording's frames: %1 of %2 s, %3 frames so far. "
                              "Save and New Capture wait for it (or Stop).")
                               .arg(seconds, 0, 'f', 1)
                               .arg(total, 0, 'f', 1)
                               .arg(m_frames.size()));
}

void IssueReportWindow::OnFramesDone(u64 generation,
                                     std::optional<IssueReport::FramesSummary> summary,
                                     std::string error)
{
  if (generation != m_frames_generation)
    return;
  if (m_frames_thread.joinable())
    m_frames_thread.join();
  m_rendering_frames = false;
  if (summary)
  {
    m_frames_summary = summary;
    m_frames_status->setText(tr("The recording's frames: %1. The game is back at the capture, "
                                "paused.")
                                 .arg(ToQString(IssueReport::DescribeFrames(*summary))));
  }
  else
  {
    m_frames_status->setText(
        tr("The recording's frames could not be drawn: %1").arg(ToQString(error)));
  }
  RebuildTimeline();
  UpdateButtons();
}
void IssueReportWindow::AddPin(QPointF point, std::optional<QPointF> box_end)
{
  const TimelineItem* item = GetShownItem();
  if (!m_capture || !item)
    return;
  IssueReport::Pin pin;
  pin.number = static_cast<u32>(m_pins.size() + 1);
  if (item->image >= 0)
  {
    pin.eye = m_capture->images[item->image].eye;
  }
  else
  {
    // A recording frame: no draw-ID map, the pin keeps its place and its frame.
    pin.frame = m_frames[item->frame].number;
    pin.percent = item->percent;
  }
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
  const auto pin = std::ranges::find_if(
      m_pins, [number](const IssueReport::Pin& p) { return static_cast<int>(p.number) == number; });
  // A pin on another picture: that picture is shown.
  if (pin != m_pins.end() && !IsPinShown(*pin))
  {
    if (pin->frame < 0 && pin->eye != m_eye)
    {
      m_eye = pin->eye;
      RebuildTimeline();
    }
    const auto it = std::ranges::find_if(m_timeline, [this, &pin](const TimelineItem& item) {
      if (pin->frame < 0)
        return item.image >= 0;
      return item.image < 0 && static_cast<s64>(m_frames[item.frame].number) == pin->frame &&
             item.percent == pin->percent;
    });
    if (it != m_timeline.end())
    {
      ShowPosition(static_cast<int>(it - m_timeline.begin()));
      return;
    }
  }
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
    if (pin.frame >= 0)
    {
      draw_text = pin.percent != 0 ? tr("frame %1 + %2 %").arg(pin.frame).arg(pin.percent) :
                                     tr("frame %1").arg(pin.frame);
    }
    else if (m_capture && m_capture->stereo)
    {
      draw_text += pin.eye == 0 ? tr(" (left)") : tr(" (right)");
    }
    auto* const draw = new QTableWidgetItem(draw_text);
    draw->setFlags(draw->flags() & ~Qt::ItemIsEditable);
    draw->setToolTip(pin.frame >= 0 ? tr("On a frame of the recording: those have no draw-ID "
                                         "map, the pin keeps its place and its frame.") :
                     pin.draw >= 0  ? ToQString(pin.draw_row) :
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
  for (const IssueReport::Pin& pin : m_pins)
  {
    if (!IsPinShown(pin))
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
  const TimelineItem* item = GetShownItem();
  if (!m_capture || it == m_pins.end() || it->draw < 0 || !item || item->image < 0 ||
      !IsPinShown(*it))
  {
    m_view->SetHighlight({});
    return;
  }
  const u32 eye = m_capture->images[item->image].eye;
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
  m_capture_button->setEnabled(!m_capturing && !recording && !m_rendering_frames);
  m_record_button->setEnabled(!m_capturing && !m_rendering_frames);
  m_stop_frames->setVisible(m_rendering_frames);
  m_frames_status->setVisible(m_rendering_frames || !m_frames_status->text().isEmpty());
  if (!recording)
    m_record_button->setText(tr("Record"));
  else if (!m_record_timer->isActive())
    m_record_button->setText(tr("Stop Recording"));
  m_save->setEnabled(has_capture && !m_rendering_frames);
  m_save_resume->setEnabled(has_capture && !m_rendering_frames);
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
  StopRenderingFrames();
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
