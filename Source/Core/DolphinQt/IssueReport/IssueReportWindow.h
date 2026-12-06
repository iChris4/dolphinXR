// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <QWidget>

#include "Core/IssueReport/InputRecorder.h"
#include "Core/IssueReport/Report.h"

class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QTabWidget;
class QTableWidget;
class QTimer;
class ReportImageView;

namespace IssueReport
{
struct Capture;
}

// Tools > Issue Report: reports an issue of the running game in one folder (picture, pins,
// savestate, the frame's draws, what frame interpolation did, settings, log) that the agent reads
// with its report tools. The hotkey "Issue Report" opens it on the frame shown. See
// docs/VR/Issue-Report.md.
class IssueReportWindow final : public QWidget
{
  Q_OBJECT

public:
  explicit IssueReportWindow(QWidget* parent);
  ~IssueReportWindow() override;

  // Pauses the game and captures the frame shown (on a thread of its own).
  void StartCapture();
  // Record: starts recording the inputs from a new savestate, or stops and captures the report
  // with the recording (the hotkey "Record Issue"). The window shows itself when it stops.
  void ToggleRecording();

private:
  void CreateWidgets();
  void ConnectWidgets();

  void StartRecording();
  void StopRecordingAndCapture();
  void UpdateRecordingStatus();
  void RunCapture(std::optional<IssueReport::RecordingSummary> recording);
  void OnCaptureDone(std::shared_ptr<IssueReport::Capture> capture, std::string error);
  void SetCapture(std::shared_ptr<IssueReport::Capture> capture);
  bool HasUnsavedWork() const;
  void ShowImage(int index);
  void AddPin(QPointF point, std::optional<QPointF> box_end);
  void RemovePin(int number);
  void SelectPin(int number);
  void UpdatePins();
  void UpdateHighlight();
  void UpdateButtons();
  void Save(bool resume);
  void Discard();
  void OpenFolder(const std::string& folder);
  void RefreshReports();

  QTabWidget* m_tabs = nullptr;

  QLabel* m_status = nullptr;
  QPushButton* m_capture_button = nullptr;
  QPushButton* m_record_button = nullptr;
  QTimer* m_record_timer = nullptr;
  QComboBox* m_picture = nullptr;
  ReportImageView* m_view = nullptr;
  QLineEdit* m_title = nullptr;
  QLineEdit* m_where = nullptr;
  QPlainTextEdit* m_what_wrong = nullptr;
  QPlainTextEdit* m_expected = nullptr;
  QTableWidget* m_pin_table = nullptr;
  QPushButton* m_save = nullptr;
  QPushButton* m_save_resume = nullptr;
  QPushButton* m_discard = nullptr;
  QPushButton* m_open_folder = nullptr;

  QTableWidget* m_report_table = nullptr;
  std::vector<IssueReport::Report> m_reports;

  std::shared_ptr<IssueReport::Capture> m_capture;
  std::vector<IssueReport::Pin> m_pins;
  int m_selected_pin = 0;
  // Set once the capture is saved: later saves rewrite the same report.
  std::optional<IssueReport::Report> m_saved;
  // A stopped recording whose capture failed: the next capture takes it.
  std::optional<IssueReport::RecordingSummary> m_unused_recording;

  std::thread m_thread;
  std::atomic<bool> m_capturing{false};
  bool m_updating_pins = false;
};

#endif
