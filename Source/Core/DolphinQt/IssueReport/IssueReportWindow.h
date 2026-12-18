// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <QImage>
#include <QPixmap>
#include <QStringList>
#include <QWidget>

#include "Core/IssueReport/InputRecorder.h"
#include "Core/IssueReport/RecordingFrames.h"
#include "Core/IssueReport/Report.h"

class BootSessionData;
class GameListModel;
class QAction;
class QComboBox;
class QCompleter;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QSlider;
class QTabWidget;
class QTableWidget;
class QTableWidgetItem;
class QTimer;
class ReportImageView;

namespace IssueReport
{
struct Capture;
}

// Tools > Issue Report: reports an issue of the running game in one folder (picture, pins,
// savestate, the frame's draws, what frame interpolation did, settings, log) that the agent reads
// with its report tools. The hotkey "Issue Report" opens it on the frame shown. The Saved Reports
// tab follows them up: a fix ready is retested from the report's savestate or recording, then
// marked fixed or still there. See docs/VR/Issue-Report.md.
class IssueReportWindow final : public QWidget
{
  Q_OBJECT

public:
  // Starts a game from the game list (MainWindow::StartGame), with a savestate to load.
  using BootFunction =
      std::function<void(const std::string& path, std::unique_ptr<BootSessionData> session)>;

  IssueReportWindow(const GameListModel& game_list, BootFunction boot, QWidget* parent);
  ~IssueReportWindow() override;

  // Pauses the game and captures the frame shown (on a thread of its own).
  void StartCapture();
  // Record: starts recording the inputs from a new savestate, or stops and captures the report
  // with the recording (the hotkey "Record Issue"). The window shows itself when it stops.
  void ToggleRecording();

private:
  // One picture the < > buttons go through: a recording frame (or a picture frame interpolation
  // draws after it), or one of the capture's pictures.
  struct TimelineItem
  {
    // The capture's image, or -1: a recording frame.
    int image = -1;
    // The recording frame (index in m_frames), and the in-between picture's percent (0: the frame
    // itself).
    size_t frame = 0;
    u32 percent = 0;

    bool operator==(const TimelineItem& other) const;
  };

  void CreateWidgets();
  void ConnectWidgets();

  void StartRecording();
  void StopRecordingAndCapture();
  void UpdateRecordingStatus();
  void RunCapture(std::optional<IssueReport::RecordingSummary> recording);
  void OnCaptureDone(std::shared_ptr<IssueReport::Capture> capture, std::string error);
  void SetCapture(std::shared_ptr<IssueReport::Capture> capture);
  bool HasUnsavedWork() const;
  // The recording's frames, then the capture's pictures of the eye shown (m_eye); the picture
  // list too. The picture shown stays.
  void RebuildTimeline();
  void ShowPosition(int position);
  // delta -1 or 1: one picture (with frames_only, one game frame); -2 or 2: the first or the last.
  void Step(int delta, bool frames_only);
  void OnPictureChosen(int combo_index);
  const TimelineItem* GetShownItem() const;
  // Whether a pin belongs on the picture shown.
  bool IsPinShown(const IssueReport::Pin& pin) const;
  QString DescribePosition() const;
  // The recording's frames, drawn again on a thread of their own after a capture with a recording.
  void StartRenderingFrames();
  void StopRenderingFrames();
  void OnFrameRendered(u64 generation, IssueReport::RecordedFrame frame);
  void OnFramesProgress(u64 generation, double seconds, double total);
  void OnFramesDone(u64 generation, std::optional<IssueReport::FramesSummary> summary,
                    std::string error);
  void AddPin(QPointF point, std::optional<QPointF> box_end);
  void RemovePin(int number);
  void SelectPin(int number);
  void UpdatePins();
  void UpdateHighlight();
  void UpdateButtons();
  void Save(bool resume);
  void Discard();
  void OpenFolder(const std::string& folder);
  // Reads the reports again; the report selected stays selected.
  void RefreshReports();
  void FillReportTable();
  // The text columns as wide as their longest cell (all of them, or one).
  void ResizeReportColumns(std::optional<int> column = std::nullopt);
  const IssueReport::Report* GetSelectedReport() const;
  void ShowReportDetails();
  void UpdateReportButtons();
  // The report's game in the game list (its revision first), or empty.
  std::string FindGamePath(const IssueReport::Report& report) const;
  // Whether the report's game runs (and why not, in *reason).
  bool IsReportGameRunning(const IssueReport::Report& report, QString* reason) const;
  // Retest: the report's savestate (booting its game when another or none runs), or its recording
  // played from its start savestate.
  void LoadReportState();
  void PlayReportRecording();
  void PlayRecordingFrom(const std::string& folder, const QString& title);
  void UpdatePlaybackStatus();
  void SetSelectedStatus(IssueReport::Status status, const std::string& note);
  // Delete (the list's context menu, the Del key): moves the selected report's folder to the
  // trash, after a confirmation; the next report is selected.
  void DeleteSelectedReport();
  // The list's context menu: the buttons' actions on the row under position, Edit, Delete.
  void ShowReportMenu(const QPoint& position);
  // A cell edited in the list (Title, Where, Status): written to the report.
  void OnReportCellEdited(QTableWidgetItem* item);
  // The list's small pictures: read on threads of their own for the rows without one (or with an
  // older one), cached in User/Cache/IssueReportThumbnails.
  void LoadThumbnails();
  void OnThumbnailLoaded(const std::string& folder, const std::string& key, const QImage& image);
  void OnThumbnailsDone();
  void StopThumbnails();
  // What the saved reports of a game say in Where (every game's when it has none), newest first,
  // once each: the Where fields suggest them as they are typed.
  QStringList GetWhereSuggestions(const std::string& game_id) const;
  // The Report tab's Where suggestions: the capture's game (or the running one).
  void UpdateWhereSuggestions();

  QTabWidget* m_tabs = nullptr;

  QLabel* m_status = nullptr;
  QPushButton* m_capture_button = nullptr;
  QPushButton* m_record_button = nullptr;
  QTimer* m_record_timer = nullptr;
  QComboBox* m_picture = nullptr;
  ReportImageView* m_view = nullptr;
  QPushButton* m_first = nullptr;
  QPushButton* m_previous_frame = nullptr;
  QPushButton* m_previous = nullptr;
  QPushButton* m_next = nullptr;
  QPushButton* m_next_frame = nullptr;
  QPushButton* m_last = nullptr;
  QSlider* m_slider = nullptr;
  QLabel* m_position_label = nullptr;
  QLabel* m_frames_status = nullptr;
  QPushButton* m_stop_frames = nullptr;
  QLineEdit* m_title = nullptr;
  QLineEdit* m_where = nullptr;
  QCompleter* m_where_completer = nullptr;
  QPlainTextEdit* m_what_wrong = nullptr;
  QPlainTextEdit* m_expected = nullptr;
  QTableWidget* m_pin_table = nullptr;
  QPushButton* m_save = nullptr;
  QPushButton* m_save_resume = nullptr;
  QPushButton* m_discard = nullptr;
  QPushButton* m_open_folder = nullptr;

  const GameListModel& m_game_list;
  BootFunction m_boot;

  QComboBox* m_report_filter = nullptr;
  QTableWidget* m_report_table = nullptr;
  QPlainTextEdit* m_report_details = nullptr;
  QLabel* m_list_status = nullptr;
  QPushButton* m_load_state = nullptr;
  QPushButton* m_play_recording = nullptr;
  QPushButton* m_fixed = nullptr;
  QPushButton* m_still_there = nullptr;
  QPushButton* m_open_report = nullptr;
  QPushButton* m_open_report_folder = nullptr;
  QTimer* m_playback_timer = nullptr;
  std::vector<IssueReport::Report> m_reports;
  QAction* m_delete_report = nullptr;
  // The list's small pictures by report folder: the picture file's identity (path, size, time)
  // and the picture (null: none).
  struct Thumbnail
  {
    std::string key;
    QPixmap pixmap;
  };
  std::map<std::string, Thumbnail> m_thumbnails;
  std::vector<std::thread> m_thumbnail_threads;
  std::atomic<bool> m_stop_thumbnails = false;
  // More rows want a picture than the threads running were given: they start again after them.
  bool m_thumbnails_wanted = false;
  // The selected report's folder: selected again after a refresh.
  std::string m_selected_folder;
  // The rows of the table: indices in m_reports that pass the filter.
  std::vector<size_t> m_shown_reports;
  // A recording to play once its game has booted (Play Recording without the game running).
  struct PendingPlayback
  {
    std::string folder;
    std::string game_id;
    QString title;
  };
  std::optional<PendingPlayback> m_pending_playback;
  // The recording being played (its title), for the status line.
  QString m_playback_title;
  std::thread m_playback_thread;
  bool m_starting_playback = false;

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

  // The recording's frames (recording/frames/), as they are drawn.
  std::vector<IssueReport::RecordedFrame> m_frames;
  std::optional<IssueReport::FramesSummary> m_frames_summary;
  std::vector<TimelineItem> m_timeline;
  int m_position = -1;
  // The recording frame shown last (the picture list's "Recording" entry goes back to it).
  std::optional<TimelineItem> m_last_recording_item;
  // The eye of the capture's pictures in the timeline.
  u32 m_eye = 0;
  bool m_updating_position = false;
  bool m_rebuild_pending = false;
  std::thread m_frames_thread;
  std::atomic<bool> m_stop_frames_flag{false};
  bool m_rendering_frames = false;
  // Callbacks of an earlier rendering (stopped) are dropped.
  u64 m_frames_generation = 0;
};

#endif
