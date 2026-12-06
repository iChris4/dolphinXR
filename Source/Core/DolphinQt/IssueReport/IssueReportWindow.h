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

#include "Core/IssueReport/Report.h"

class QComboBox;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QTabWidget;
class QTableWidget;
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

private:
  void CreateWidgets();
  void ConnectWidgets();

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

  std::thread m_thread;
  std::atomic<bool> m_capturing{false};
  bool m_updating_pins = false;
};

#endif
