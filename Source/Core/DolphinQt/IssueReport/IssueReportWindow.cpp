// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#ifdef ENABLE_VR

#include "DolphinQt/IssueReport/IssueReportWindow.h"

#include <algorithm>
#include <array>
#include <functional>
#include <utility>

#include <fmt/format.h>

#include <QAbstractItemView>
#include <QAction>
#include <QComboBox>
#include <QCompleter>
#include <QDesktopServices>
#include <QFile>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QImageReader>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPointer>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSlider>
#include <QSplitter>
#include <QStringListModel>
#include <QStyle>
#include <QStyledItemDelegate>
#include <QTabWidget>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

#include "Common/FileUtil.h"
#include "Common/Version.h"
#include "Core/Boot/Boot.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/IssueReport/ReportCapture.h"
#include "Core/State.h"
#include "Core/System.h"
#include "DolphinQt/GameList/GameListModel.h"
#include "DolphinQt/IssueReport/ReportImageView.h"
#include "DolphinQt/QtUtils/QueueOnObject.h"
#include "DolphinQt/Settings.h"
#include "UICommon/GameFile.h"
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
  REPORT_PICTURE,
  REPORT_MADE,
  REPORT_STATUS,
  REPORT_GAME,
  REPORT_WHERE,
  REPORT_TITLE,
  REPORT_BUILD,
  REPORT_COLUMNS,
};

// The filter's entries: every report, or one status.
constexpr int FILTER_ALL = -1;

// The list's small pictures (the screenshot, scaled into this box).
constexpr QSize THUMBNAIL_SIZE(96, 54);
// Threads reading them (a screenshot is a PNG of the eye's resolution: a few MB).
constexpr size_t THUMBNAIL_THREADS = 3;

// The report's picture for the list: the screenshot with its pins, or without, and its identity
// (path, size, time: a new one when it changes). Empty: none.
std::pair<std::string, std::string> FindThumbnailSource(const IssueReport::Report& report)
{
  for (const char* name : {"screenshot-marked.png", "screenshot.png"})
  {
    const std::string path = report.folder + "/" + name;
    const QFileInfo info(QString::fromStdString(path));
    if (info.isFile())
    {
      return {path,
              fmt::format("{}|{}|{}", path, info.size(), info.lastModified().toMSecsSinceEpoch())};
    }
  }
  return {};
}

// The picture of the list (on a thread of its own): from the cache, or read and scaled, then
// cached. Null: unreadable.
QImage LoadThumbnail(const std::string& path, const std::string& key)
{
  const QString cached = QString::fromStdString(fmt::format("{}IssueReportThumbnails/{:016x}.png",
                                                            File::GetUserPath(D_CACHE_IDX),
                                                            std::hash<std::string>{}(key)));
  QImage image;
  if (image.load(cached))
    return image;
  QImageReader reader(QString::fromStdString(path));
  image = reader.read();
  if (image.isNull())
    return {};
  image = image.scaled(THUMBNAIL_SIZE, Qt::KeepAspectRatio, Qt::SmoothTransformation);
  if (File::CreateFullPath(cached.toStdString()))
    image.save(cached);
  return image;
}

// The Status cell's editor: the statuses in a list, a choice is the edit.
class StatusDelegate final : public QStyledItemDelegate
{
public:
  using QStyledItemDelegate::QStyledItemDelegate;

  QWidget* createEditor(QWidget* parent, const QStyleOptionViewItem&,
                        const QModelIndex&) const override
  {
    auto* const combo = new QComboBox(parent);
    for (const IssueReport::Status status :
         {IssueReport::Status::Open, IssueReport::Status::FixReady, IssueReport::Status::Confirmed,
          IssueReport::Status::StillThere})
    {
      combo->addItem(QString::fromUtf8(IssueReport::GetStatusName(status)));
    }
    auto* const self = const_cast<StatusDelegate*>(this);
    connect(combo, &QComboBox::activated, self, [self, combo] {
      emit self->commitData(combo);
      emit self->closeEditor(combo);
    });
    combo->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    QTimer::singleShot(0, combo, &QComboBox::showPopup);
    return combo;
  }

  void setEditorData(QWidget* editor, const QModelIndex& index) const override
  {
    static_cast<QComboBox*>(editor)->setCurrentText(index.data().toString());
  }

  // As wide as the longest status (it may cover the next column while it is open), in the
  // middle of the row (as tall as a picture).
  void updateEditorGeometry(QWidget* editor, const QStyleOptionViewItem& option,
                            const QModelIndex&) const override
  {
    const QSize size = editor->sizeHint();
    QRect rect = option.rect;
    rect.setWidth(std::max(rect.width(), size.width()));
    rect.setHeight(std::min(option.rect.height(), size.height()));
    rect.moveTop(option.rect.top() + (option.rect.height() - rect.height()) / 2);
    editor->setGeometry(rect);
  }

  void setModelData(QWidget* editor, QAbstractItemModel* model,
                    const QModelIndex& index) const override
  {
    model->setData(index, static_cast<QComboBox*>(editor)->currentText());
  }
};

// The Where fields' suggestions: anywhere in the text, whatever the case, in a list under it.
void SetUpWhereCompleter(QCompleter* completer)
{
  completer->setCaseSensitivity(Qt::CaseInsensitive);
  completer->setFilterMode(Qt::MatchContains);
  completer->setCompletionMode(QCompleter::PopupCompletion);
  completer->setMaxVisibleItems(12);
}

void SetWhereSuggestions(QCompleter* completer, const QStringList& suggestions)
{
  if (auto* const model = qobject_cast<QStringListModel*>(completer->model()))
    model->setStringList(suggestions);
  // The list is as wide as the field, and a Where cell is narrower than most places: make it as
  // wide as the longest one (its frame, the item margins and a scroll bar besides).
  QAbstractItemView* const popup = completer->popup();
  const QFontMetrics metrics = popup->fontMetrics();
  int width = 0;
  for (const QString& suggestion : suggestions)
    width = std::max(width, metrics.horizontalAdvance(suggestion));
  width += popup->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, popup) +
           2 * popup->frameWidth() + 2 * metrics.averageCharWidth() + 8;
  popup->setMinimumWidth(std::min(width, 600));
}

// The Where cell's editor: a line edit with the suggestions of the row's game.
class WhereDelegate final : public QStyledItemDelegate
{
public:
  using SuggestionsFunction = std::function<QStringList(const QModelIndex&)>;

  WhereDelegate(SuggestionsFunction suggestions, QObject* parent)
      : QStyledItemDelegate(parent), m_suggestions(std::move(suggestions))
  {
  }

  QWidget* createEditor(QWidget* parent, const QStyleOptionViewItem&,
                        const QModelIndex& index) const override
  {
    auto* const editor = new QLineEdit(parent);
    auto* const completer = new QCompleter(QStringList(), editor);
    SetUpWhereCompleter(completer);
    SetWhereSuggestions(completer, m_suggestions(index));
    editor->setCompleter(completer);
    return editor;
  }

private:
  SuggestionsFunction m_suggestions;
};

// Where a deleted report's folder goes.
QString GetTrashName()
{
#ifdef _WIN32
  return QObject::tr("the Recycle Bin");
#else
  return QObject::tr("the trash");
#endif
}

// A report's fact (report.json "facts"), or empty.
std::string GetFact(const IssueReport::Report& report, std::string_view name)
{
  for (const auto& [key, value] : report.facts)
  {
    if (key == name)
      return value;
  }
  return {};
}
}  // namespace

IssueReportWindow::IssueReportWindow(const GameListModel& game_list, BootFunction boot,
                                     QWidget* parent)
    : QWidget(parent), m_game_list(game_list), m_boot(std::move(boot))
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
  StopThumbnails();
  StopRenderingFrames();
  if (m_thread.joinable())
    m_thread.join();
  if (m_playback_thread.joinable())
    m_playback_thread.join();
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
                                   "frames). Wheel: zoom (the zoom stays from picture to "
                                   "picture), right or middle drag: move the zoomed picture, 0: "
                                   "the whole picture."));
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
  m_where_completer = new QCompleter(QStringList(), m_where);
  SetUpWhereCompleter(m_where_completer);
  m_where->setCompleter(m_where_completer);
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
  auto* const filter_row = new QHBoxLayout;
  m_report_filter = new QComboBox;
  m_report_filter->setToolTip(
      tr("To confirm: the reports with a fix ready, for you to try with this build (Load State "
         "or Play Recording, then Fixed or Still There)."));
  auto* const refresh = new QPushButton(tr("Refresh"));
  refresh->setToolTip(tr("Reads the reports again (the agent changes their status as it fixes "
                         "them)."));
  filter_row->addWidget(new QLabel(tr("Show:")));
  filter_row->addWidget(m_report_filter);
  filter_row->addStretch();
  filter_row->addWidget(refresh);
  list_layout->addLayout(filter_row);

  auto* const list_splitter = new QSplitter(Qt::Vertical);
  m_report_table = new QTableWidget(0, REPORT_COLUMNS);
  m_report_table->setHorizontalHeaderLabels(
      {tr("Picture"), tr("Made"), tr("Status"), tr("Game"), tr("Where"), tr("Title"), tr("Build")});
  m_report_table->horizontalHeaderItem(REPORT_PICTURE)
      ->setToolTip(tr("The screenshot with its pins. Double-click: the picture itself."));
  for (const int column : {REPORT_STATUS, REPORT_WHERE, REPORT_TITLE})
  {
    m_report_table->horizontalHeaderItem(column)->setToolTip(
        tr("Click the selected report's cell (or double-click, or F2) to change it."));
  }
  m_report_table->verticalHeader()->hide();
  m_report_table->verticalHeader()->setDefaultSectionSize(THUMBNAIL_SIZE.height() + 6);
  m_report_table->setIconSize(THUMBNAIL_SIZE);
  m_report_table->setSelectionBehavior(QAbstractItemView::SelectRows);
  m_report_table->setSelectionMode(QAbstractItemView::SingleSelection);
  // Title, Where and Status (FillReportTable makes only those editable).
  m_report_table->setEditTriggers(QAbstractItemView::DoubleClicked |
                                  QAbstractItemView::SelectedClicked |
                                  QAbstractItemView::EditKeyPressed);
  m_report_table->setItemDelegateForColumn(REPORT_STATUS, new StatusDelegate(m_report_table));
  m_report_table->setItemDelegateForColumn(
      REPORT_WHERE, new WhereDelegate(
                        [this](const QModelIndex& index) {
                          const int row = index.row();
                          if (row < 0 || row >= static_cast<int>(m_shown_reports.size()))
                            return QStringList();
                          return GetWhereSuggestions(m_reports[m_shown_reports[row]].game_id);
                        },
                        m_report_table));
  // Not ResizeToContents: such a column measures all its rows again at every change of a cell,
  // and a fill changes every cell (2 s for 50 reports). ResizeReportColumns measures them once.
  m_report_table->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
  m_report_table->horizontalHeader()->setSectionResizeMode(REPORT_PICTURE, QHeaderView::Fixed);
  m_report_table->setColumnWidth(REPORT_PICTURE, THUMBNAIL_SIZE.width() + 10);
  m_report_table->horizontalHeader()->setSectionResizeMode(REPORT_TITLE, QHeaderView::Stretch);
  // A column without text (no "Where" in the filtered rows) fits its header, which the theme's
  // header padding would otherwise cut ("Wher").
  m_report_table->horizontalHeader()->setMinimumSectionSize(
      m_report_table->horizontalHeader()->fontMetrics().horizontalAdvance(tr("Where")) + 24);
  list_splitter->addWidget(m_report_table);
  // Delete: the list's context menu, or the Del key while the list has the focus.
  m_delete_report = new QAction(tr("Delete..."), m_report_table);
  m_delete_report->setShortcut(QKeySequence::Delete);
  m_delete_report->setShortcutContext(Qt::WidgetShortcut);
  m_report_table->addAction(m_delete_report);
  m_report_table->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(m_report_table, &QWidget::customContextMenuRequested, this,
          &IssueReportWindow::ShowReportMenu);
  connect(m_delete_report, &QAction::triggered, this, &IssueReportWindow::DeleteSelectedReport);
  connect(m_report_table, &QTableWidget::itemChanged, this, &IssueReportWindow::OnReportCellEdited);
  m_report_details = new QPlainTextEdit;
  m_report_details->setReadOnly(true);
  m_report_details->setPlaceholderText(tr("Select a report: what is wrong, its history (the "
                                          "fix's commit and note), and how to retest it."));
  list_splitter->addWidget(m_report_details);
  list_splitter->setStretchFactor(0, 3);
  list_splitter->setStretchFactor(1, 2);
  list_layout->addWidget(list_splitter, 1);

  m_list_status = new QLabel;
  m_list_status->setWordWrap(true);
  m_list_status->setTextInteractionFlags(Qt::TextSelectableByMouse);
  list_layout->addWidget(m_list_status);

  auto* const retest_buttons = new QHBoxLayout;
  m_load_state = new QPushButton(tr("Load State"));
  m_load_state->setToolTip(
      tr("Loads the report's savestate, at the place of the issue, and plays on: start its game "
         "first, or it is started from the game list."));
  m_play_recording = new QPushButton(tr("Play Recording"));
  m_play_recording->setToolTip(
      tr("Plays the inputs recorded before the report from their savestate, as you played them: "
         "watch whether the issue happens again. The controllers are yours again when it ends."));
  m_fixed = new QPushButton(tr("Fixed"));
  m_fixed->setToolTip(tr("You tried the fix: the issue is gone (the status becomes confirmed)."));
  m_still_there = new QPushButton(tr("Still There..."));
  m_still_there->setToolTip(
      tr("You tried the fix: the issue is still there. Say what you saw; a new capture (the "
         "Issue Report hotkey) shows it best."));
  retest_buttons->addWidget(m_load_state);
  retest_buttons->addWidget(m_play_recording);
  retest_buttons->addSpacing(16);
  retest_buttons->addWidget(m_fixed);
  retest_buttons->addWidget(m_still_there);
  retest_buttons->addStretch();
  m_open_report = new QPushButton(tr("Open report.md"));
  m_open_report_folder = new QPushButton(tr("Open Folder"));
  auto* const open_all = new QPushButton(tr("Open Reports Folder"));
  retest_buttons->addWidget(m_open_report);
  retest_buttons->addWidget(m_open_report_folder);
  retest_buttons->addWidget(open_all);
  list_layout->addLayout(retest_buttons);
  m_tabs->addTab(list_tab, tr("Saved Reports"));

  m_playback_timer = new QTimer(this);
  m_playback_timer->setInterval(250);

  connect(refresh, &QPushButton::clicked, this, &IssueReportWindow::RefreshReports);
  connect(m_report_filter, &QComboBox::currentIndexChanged, this, [this] { FillReportTable(); });
  connect(m_report_table, &QTableWidget::itemSelectionChanged, this, [this] {
    const IssueReport::Report* report = GetSelectedReport();
    m_selected_folder = report ? report->folder : std::string();
    ShowReportDetails();
    UpdateReportButtons();
  });
  connect(m_open_report, &QPushButton::clicked, this, [this] {
    if (const IssueReport::Report* report = GetSelectedReport())
      QDesktopServices::openUrl(QUrl::fromLocalFile(ToQString(report->folder + "/report.md")));
  });
  // A double-click on a cell that can be changed edits it; on the picture it opens the picture,
  // elsewhere report.md.
  connect(m_report_table, &QTableWidget::cellDoubleClicked, this, [this](int, int column) {
    const IssueReport::Report* report = GetSelectedReport();
    if (!report || column == REPORT_TITLE || column == REPORT_WHERE || column == REPORT_STATUS)
      return;
    if (column == REPORT_PICTURE)
    {
      const std::string picture = FindThumbnailSource(*report).first;
      if (!picture.empty())
      {
        QDesktopServices::openUrl(QUrl::fromLocalFile(ToQString(picture)));
        return;
      }
    }
    QDesktopServices::openUrl(QUrl::fromLocalFile(ToQString(report->folder + "/report.md")));
  });
  connect(m_open_report_folder, &QPushButton::clicked, this, [this] {
    if (const IssueReport::Report* report = GetSelectedReport())
      OpenFolder(report->folder);
  });
  connect(open_all, &QPushButton::clicked, this, [this] {
    File::CreateDirs(IssueReport::GetReportsDirectory());
    OpenFolder(IssueReport::GetReportsDirectory());
  });
  connect(m_load_state, &QPushButton::clicked, this, &IssueReportWindow::LoadReportState);
  connect(m_play_recording, &QPushButton::clicked, this, &IssueReportWindow::PlayReportRecording);
  connect(m_fixed, &QPushButton::clicked, this,
          [this] { SetSelectedStatus(IssueReport::Status::Confirmed, {}); });
  connect(m_still_there, &QPushButton::clicked, this, [this] {
    const IssueReport::Report* report = GetSelectedReport();
    if (!report)
      return;
    bool ok = false;
    const QString note = QInputDialog::getMultiLineText(
        this, tr("Still There"),
        tr("\"%1\": what did you see? (Optional; the agent reads it. To show it, capture a new "
           "report with New Capture or the Issue Report hotkey.)")
            .arg(ToQString(report->title)),
        {}, &ok);
    if (ok)
      SetSelectedStatus(IssueReport::Status::StillThere, note.trimmed().toStdString());
  });
  connect(m_playback_timer, &QTimer::timeout, this, &IssueReportWindow::UpdatePlaybackStatus);
  connect(m_tabs, &QTabWidget::currentChanged, this, [this, list_tab](int index) {
    if (m_tabs->widget(index) == list_tab)
      RefreshReports();
  });
  // A recording to play once its game has booted; the retest buttons follow the game.
  connect(&Settings::Instance(), &Settings::EmulationStateChanged, this, [this](Core::State state) {
    if (state == Core::State::Running && m_pending_playback)
    {
      const PendingPlayback pending = *std::exchange(m_pending_playback, std::nullopt);
      if (SConfig::GetInstance().GetGameID() == pending.game_id)
      {
        // Once the boot has settled.
        QTimer::singleShot(1000, this, [this, pending] {
          if (Core::IsRunning(Core::System::GetInstance()) &&
              SConfig::GetInstance().GetGameID() == pending.game_id)
          {
            PlayRecordingFrom(pending.folder, pending.title);
          }
        });
      }
      else
      {
        m_list_status->setText(tr("%1 runs, not the report's game: the recording of %2 was not "
                                  "played.")
                                   .arg(ToQString(SConfig::GetInstance().GetGameID()))
                                   .arg(pending.title));
      }
    }
    UpdateReportButtons();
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
  m_view->ResetZoom();
  UpdateWhereSuggestions();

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
  UpdateReportButtons();
}

void IssueReportWindow::Save(bool resume)
{
  if (!m_capture)
    return;
  IssueReport::Report report = m_saved ? *m_saved : IssueReport::Report{};
  // As saved now: its status may have changed in the Saved Reports tab since.
  if (m_saved)
  {
    if (std::optional<IssueReport::Report> current =
            IssueReport::LoadReport(m_saved->folder, nullptr))
      report = std::move(*current);
  }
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

  // The filter's entries with their counts; the one chosen stays.
  const QVariant filter = m_report_filter->currentData();
  std::array<size_t, 4> counts{};
  for (const IssueReport::Report& report : m_reports)
    ++counts[static_cast<size_t>(report.status)];
  const auto count = [&counts](IssueReport::Status status) {
    return static_cast<qulonglong>(counts[static_cast<size_t>(status)]);
  };
  {
    const QSignalBlocker blocker(m_report_filter);
    m_report_filter->clear();
    m_report_filter->addItem(tr("All reports (%1)").arg(m_reports.size()), FILTER_ALL);
    m_report_filter->addItem(
        tr("To confirm: a fix is ready (%1)").arg(count(IssueReport::Status::FixReady)),
        static_cast<int>(IssueReport::Status::FixReady));
    m_report_filter->addItem(tr("Open (%1)").arg(count(IssueReport::Status::Open)),
                             static_cast<int>(IssueReport::Status::Open));
    m_report_filter->addItem(tr("Still there (%1)").arg(count(IssueReport::Status::StillThere)),
                             static_cast<int>(IssueReport::Status::StillThere));
    m_report_filter->addItem(tr("Confirmed (%1)").arg(count(IssueReport::Status::Confirmed)),
                             static_cast<int>(IssueReport::Status::Confirmed));
    const int index = filter.isValid() ? m_report_filter->findData(filter) : 0;
    m_report_filter->setCurrentIndex(std::max(index, 0));
  }
  const qulonglong to_confirm = count(IssueReport::Status::FixReady);
  m_tabs->setTabText(1, to_confirm != 0 ? tr("Saved Reports (%1 to confirm)").arg(to_confirm) :
                                          tr("Saved Reports"));
  FillReportTable();
  UpdateWhereSuggestions();
}

void IssueReportWindow::FillReportTable()
{
  const QVariant filter_data = m_report_filter->currentData();
  const int filter = filter_data.isValid() ? filter_data.toInt() : FILTER_ALL;
  m_shown_reports.clear();
  for (size_t i = 0; i < m_reports.size(); ++i)
  {
    if (filter == FILTER_ALL || static_cast<int>(m_reports[i].status) == filter)
      m_shown_reports.push_back(i);
  }

  int selected_row = -1;
  {
    const QSignalBlocker blocker(m_report_table);
    m_report_table->clearSelection();
    m_report_table->setRowCount(static_cast<int>(m_shown_reports.size()));
    for (size_t i = 0; i < m_shown_reports.size(); ++i)
    {
      const IssueReport::Report& report = m_reports[m_shown_reports[i]];
      const int row = static_cast<int>(i);
      // Ready before it is in the table (a change after that is one more update of the view).
      const auto set_item = [this, row](int column, QTableWidgetItem* item) {
        const bool editable =
            column == REPORT_TITLE || column == REPORT_WHERE || column == REPORT_STATUS;
        item->setFlags(editable ? item->flags() | Qt::ItemIsEditable :
                                  item->flags() & ~Qt::ItemIsEditable);
        m_report_table->setItem(row, column, item);
      };
      auto* const picture = new QTableWidgetItem;
      const auto thumbnail = m_thumbnails.find(report.folder);
      if (thumbnail != m_thumbnails.end() && !thumbnail->second.pixmap.isNull())
        picture->setData(Qt::DecorationRole, thumbnail->second.pixmap);
      set_item(REPORT_PICTURE, picture);
      set_item(REPORT_MADE, new QTableWidgetItem(ToQString(report.created.substr(0, 16))));
      auto* const status =
          new QTableWidgetItem(QString::fromUtf8(IssueReport::GetStatusName(report.status)));
      if (!report.history.empty())
      {
        const IssueReport::StatusChange& last = report.history.back();
        status->setToolTip(
            ToQString(fmt::format("{}: {}{}", last.date, IssueReport::GetStatusName(last.status),
                                  last.note.empty() ? std::string() : " - " + last.note)));
      }
      if (report.status == IssueReport::Status::FixReady)
      {
        QFont font = status->font();
        font.setBold(true);
        status->setFont(font);
      }
      set_item(REPORT_STATUS, status);
      set_item(REPORT_GAME,
               new QTableWidgetItem(ToQString(report.game_id + " " + report.game_title)));
      set_item(REPORT_WHERE, new QTableWidgetItem(ToQString(report.where)));
      set_item(REPORT_TITLE, new QTableWidgetItem(ToQString(report.title)));
      set_item(REPORT_BUILD, new QTableWidgetItem(ToQString(report.build)));
      if (!m_selected_folder.empty() && report.folder == m_selected_folder)
        selected_row = row;
    }
    if (selected_row >= 0)
      m_report_table->selectRow(selected_row);
  }
  if (selected_row < 0)
    m_selected_folder.clear();
  ResizeReportColumns();
  ShowReportDetails();
  UpdateReportButtons();
  LoadThumbnails();
}

void IssueReportWindow::ResizeReportColumns(std::optional<int> column)
{
  // The picture's width is fixed, the title takes the rest.
  for (const int text_column :
       {REPORT_MADE, REPORT_STATUS, REPORT_GAME, REPORT_WHERE, REPORT_BUILD})
  {
    if (!column || *column == text_column)
      m_report_table->resizeColumnToContents(text_column);
  }
}

const IssueReport::Report* IssueReportWindow::GetSelectedReport() const
{
  const QModelIndexList rows = m_report_table->selectionModel()->selectedRows();
  if (rows.isEmpty())
    return nullptr;
  const int row = rows.front().row();
  if (row < 0 || row >= static_cast<int>(m_shown_reports.size()))
    return nullptr;
  return &m_reports[m_shown_reports[row]];
}

void IssueReportWindow::ShowReportDetails()
{
  const IssueReport::Report* report = GetSelectedReport();
  if (!report)
  {
    m_report_details->clear();
    return;
  }
  std::string text =
      fmt::format("{} - {} {}\n", report->title, report->game_id, report->game_title);
  if (!report->where.empty())
    text += fmt::format("Where: {}\n", report->where);
  text += fmt::format("Made {} with {}\n", report->created, report->build);
  if (!report->what_wrong.empty())
    text += fmt::format("\nWhat is wrong:\n{}\n", report->what_wrong);
  if (!report->expected.empty())
    text += fmt::format("\nWhat I expected:\n{}\n", report->expected);
  text += fmt::format("\nStatus: {}\n", IssueReport::GetStatusName(report->status));
  for (const IssueReport::StatusChange& change : report->history)
  {
    text += fmt::format("- {}: {}{} ({})\n", change.date, IssueReport::GetStatusName(change.status),
                        change.note.empty() ? std::string() : " - " + change.note, change.build);
  }

  text += fmt::format("\nRetest with this build ({}):\n", Common::GetScmDescStr());
  if (File::Exists(report->folder + "/state.sav"))
    text += "- Load State: the game at the place of the issue (the report's savestate).\n";
  if (report->has_recording)
  {
    // "4.9 s (296 fields) from recording/start.sav: 591 GameCube pad polls...": its length.
    std::string recording = GetFact(*report, "Recording");
    recording = recording.substr(0, recording.find(" from "));
    text += fmt::format("- Play Recording: your inputs before the report, played again{}.\n",
                        recording.empty() ? std::string() : " (" + recording + ")");
  }
  QString reason;
  if (!IsReportGameRunning(*report, &reason) && FindGamePath(*report).empty())
  {
    text +=
        fmt::format("- {} is not in the game list: start it yourself first.\n", report->game_id);
  }
  const std::string differences = IssueReport::DescribeSettingDifferences(*report);
  if (!differences.empty())
  {
    text += "Settings that differ from the report's (set them back to see it as reported):\n" +
            differences;
  }
  for (const char* name : {"Video backend", "Mode", "Frame interpolation"})
  {
    const std::string value = GetFact(*report, name);
    if (!value.empty())
      text += fmt::format("The report's {}: {}\n", name, value);
  }
  m_report_details->setPlainText(ToQString(text));
}

void IssueReportWindow::UpdateReportButtons()
{
  if (!m_load_state)
    return;
  const IssueReport::Report* report = GetSelectedReport();
  const IssueReport::PlaybackStatus playback = IssueReport::GetPlaybackStatus();
  const bool playing = playback.playing && !playback.finished;
  const bool busy = m_capturing || m_rendering_frames || IssueReport::IsRecording() ||
                    m_starting_playback || playing || m_pending_playback.has_value();
  m_load_state->setEnabled(report && !busy && File::Exists(report->folder + "/state.sav"));
  if (playing)
  {
    m_play_recording->setText(tr("Stop Playback"));
    m_play_recording->setEnabled(true);
  }
  else if (m_pending_playback)
  {
    m_play_recording->setText(tr("Cancel Playback"));
    m_play_recording->setEnabled(true);
  }
  else
  {
    m_play_recording->setText(tr("Play Recording"));
    m_play_recording->setEnabled(report && report->has_recording && !busy &&
                                 File::Exists(report->folder + "/recording/start.sav"));
  }
  m_fixed->setEnabled(report && report->status != IssueReport::Status::Confirmed);
  m_still_there->setEnabled(report != nullptr);
  m_open_report->setEnabled(report != nullptr);
  m_open_report_folder->setEnabled(report != nullptr);
}

std::string IssueReportWindow::FindGamePath(const IssueReport::Report& report) const
{
  std::string found;
  bool same_revision = false;
  for (int i = 0; i < m_game_list.rowCount(QModelIndex()); ++i)
  {
    const std::shared_ptr<const UICommon::GameFile> game = m_game_list.GetGameFile(i);
    if (!game || game->GetGameID() != report.game_id)
      continue;
    // The report's revision, its first disc, first.
    const bool revision = game->GetRevision() == report.revision;
    if (revision && game->GetDiscNumber() == 0)
      return game->GetFilePath();
    if (found.empty() || (revision && !same_revision))
    {
      found = game->GetFilePath();
      same_revision = revision;
    }
  }
  return found;
}

bool IssueReportWindow::IsReportGameRunning(const IssueReport::Report& report,
                                            QString* reason) const
{
  if (!Core::IsRunning(Core::System::GetInstance()))
  {
    if (reason)
      *reason = tr("no game runs");
    return false;
  }
  const std::string running = SConfig::GetInstance().GetGameID();
  if (running != report.game_id)
  {
    if (reason)
      *reason = tr("%1 runs").arg(ToQString(running));
    return false;
  }
  return true;
}

void IssueReportWindow::LoadReportState()
{
  const IssueReport::Report* report = GetSelectedReport();
  if (!report)
    return;
  const std::string state = report->folder + "/state.sav";
  if (!File::Exists(state))
  {
    m_list_status->setText(tr("The report has no savestate."));
    return;
  }
  const QString title = ToQString(report->title);
  const std::string differences = IssueReport::DescribeSettingDifferences(*report);
  const QString settings =
      differences.empty() ? QString() :
                            QStringLiteral("\n") + tr("Settings that differ from the report's:\n%1")
                                                       .arg(ToQString(differences).trimmed());
  auto& system = Core::System::GetInstance();
  if (IsReportGameRunning(*report, nullptr))
  {
    State::LoadAs(system, state);
    if (Core::GetState(system) == Core::State::Paused)
      Core::SetState(system, Core::State::Running);
    m_list_status->setText(tr("Loaded the savestate of \"%1\": the game plays on from the place "
                              "of the issue.")
                               .arg(title) +
                           settings);
    return;
  }
  const std::string path = FindGamePath(*report);
  if (path.empty())
  {
    m_list_status->setText(tr("%1 (%2) is not in the game list: start it, then press Load State "
                              "again.")
                               .arg(ToQString(report->game_title))
                               .arg(ToQString(report->game_id)));
    return;
  }
  m_list_status->setText(
      tr("Starting %1 at the place of \"%2\"...").arg(ToQString(report->game_title)).arg(title) +
      settings);
  m_boot(path, std::make_unique<BootSessionData>(state, DeleteSavestateAfterBoot::No));
}

void IssueReportWindow::PlayReportRecording()
{
  const IssueReport::PlaybackStatus playback = IssueReport::GetPlaybackStatus();
  if (playback.playing && !playback.finished)
  {
    IssueReport::StopPlayback();
    m_playback_timer->stop();
    m_list_status->setText(tr("Stopped the recording: the controllers are yours again."));
    UpdateReportButtons();
    return;
  }
  if (m_pending_playback)
  {
    m_pending_playback.reset();
    m_list_status->setText(tr("The recording will not be played."));
    UpdateReportButtons();
    return;
  }
  const IssueReport::Report* report = GetSelectedReport();
  if (!report || !report->has_recording)
    return;
  const QString title = ToQString(report->title);
  const QString playback_title = tr("\"%1\" (%2)").arg(title).arg(ToQString(report->game_title));
  if (IsReportGameRunning(*report, nullptr))
  {
    PlayRecordingFrom(report->folder, playback_title);
    return;
  }
  const std::string path = FindGamePath(*report);
  if (path.empty())
  {
    m_list_status->setText(tr("%1 (%2) is not in the game list: start it, then press Play "
                              "Recording again.")
                               .arg(ToQString(report->game_title))
                               .arg(ToQString(report->game_id)));
    return;
  }
  m_pending_playback = PendingPlayback{report->folder, report->game_id, playback_title};
  m_list_status->setText(tr("Starting %1: the recording of \"%2\" plays once it runs.")
                             .arg(ToQString(report->game_title))
                             .arg(title));
  UpdateReportButtons();
  m_boot(path, nullptr);
}

void IssueReportWindow::PlayRecordingFrom(const std::string& folder, const QString& title)
{
  if (m_starting_playback)
    return;
  if (m_playback_thread.joinable())
    m_playback_thread.join();
  m_starting_playback = true;
  m_playback_title = title;
  m_list_status->setText(tr("Loading the start of the recording of %1...").arg(title));
  UpdateReportButtons();
  m_playback_thread = std::thread([this, folder] {
    std::string error;
    const bool started = IssueReport::StartPlayback(folder, false, &error);
    QueueOnObject(this, [this, started, error = std::move(error)] {
      m_starting_playback = false;
      if (!started)
      {
        m_list_status->setText(tr("The recording could not be played: %1").arg(ToQString(error)));
        UpdateReportButtons();
        return;
      }
      auto& system = Core::System::GetInstance();
      if (Core::GetState(system) == Core::State::Paused)
        Core::SetState(system, Core::State::Running);
      m_playback_timer->start();
      UpdatePlaybackStatus();
    });
  });
}

void IssueReportWindow::UpdatePlaybackStatus()
{
  const IssueReport::PlaybackStatus status = IssueReport::GetPlaybackStatus();
  if (!status.playing || status.finished)
  {
    m_playback_timer->stop();
    QString text = tr("The recording of %1 played to its end: the controllers are yours "
                      "again. Did the issue happen? Fixed or Still There.")
                       .arg(m_playback_title);
    if (status.max_drift_ms > 0.5)
    {
      text += QStringLiteral(" ") +
              tr("The game read its controllers at other times than in the recording (up to "
                 "%1 ms): it may not have followed it exactly (dual core?).")
                  .arg(status.max_drift_ms, 0, 'f', 1);
    }
    m_list_status->setText(text);
    UpdateReportButtons();
    return;
  }
  m_list_status->setText(tr("Playing the recording of %1: %2 of %3 s. Watch for the issue.")
                             .arg(m_playback_title)
                             .arg(status.seconds, 0, 'f', 1)
                             .arg(status.recorded_seconds, 0, 'f', 1));
  UpdateReportButtons();
}

void IssueReportWindow::SetSelectedStatus(IssueReport::Status status, const std::string& note)
{
  const IssueReport::Report* selected = GetSelectedReport();
  if (!selected)
    return;
  IssueReport::Report report = *selected;
  std::string error;
  if (!IssueReport::SetStatus(report, status, note, &error))
  {
    QMessageBox::critical(this, tr("Issue Report"),
                          tr("The status could not be saved: %1").arg(ToQString(error)));
    return;
  }
  m_list_status->setText(tr("\"%1\" is now %2.")
                             .arg(ToQString(report.title))
                             .arg(QString::fromUtf8(IssueReport::GetStatusName(status))));
  RefreshReports();
}

void IssueReportWindow::DeleteSelectedReport()
{
  const QModelIndexList rows = m_report_table->selectionModel()->selectedRows();
  const IssueReport::Report* selected = GetSelectedReport();
  if (!selected || rows.isEmpty())
    return;
  // A copy: the list is read again below.
  const IssueReport::Report report = *selected;
  if (IssueReport::GetReportGameFolder(report.folder, IssueReport::GetReportsDirectory()).empty())
    return;
  const IssueReport::PlaybackStatus playback = IssueReport::GetPlaybackStatus();
  if (m_starting_playback || m_pending_playback || (playback.playing && !playback.finished))
  {
    m_list_status->setText(tr("A recording is playing: stop it before deleting a report."));
    return;
  }

  const QString title = ToQString(report.title);
  const QString made = tr("made %1").arg(ToQString(report.created.substr(0, 16)));
  QMessageBox confirm(QMessageBox::Question, tr("Delete Report"),
                      tr("Delete the report \"%1\" (%2)?")
                          .arg(title)
                          .arg(report.game_id.empty() ?
                                   made :
                                   QStringLiteral("%1, %2").arg(ToQString(report.game_id), made)),
                      QMessageBox::Cancel, this);
  confirm.setInformativeText(tr("Its folder, with its savestate, pictures and recording, goes to "
                                "%1.")
                                 .arg(GetTrashName()));
  QPushButton* const delete_button = confirm.addButton(tr("Delete"), QMessageBox::DestructiveRole);
  confirm.setDefaultButton(delete_button);
  confirm.exec();
  if (confirm.clickedButton() != delete_button)
    return;

  // The report next to it takes its place in the list (Del again deletes that one).
  std::string next;
  const int row = rows.front().row();
  for (const int r : {row + 1, row - 1})
  {
    if (r >= 0 && r < static_cast<int>(m_shown_reports.size()))
    {
      next = m_reports[m_shown_reports[r]].folder;
      break;
    }
  }

  // The report open in the first tab: it closes there (its frames stop being drawn into it).
  if (m_saved && m_saved->folder == report.folder)
  {
    StopRenderingFrames();
    SetCapture(nullptr);
    m_status->setText(tr("The report \"%1\" was deleted.").arg(title));
  }

  bool permanently = false;
  bool removed = QFile::moveToTrash(ToQString(report.folder));
  if (!removed)
  {
    if (QMessageBox::warning(
            this, tr("Delete Report"),
            tr("The folder of \"%1\" could not be moved to %2: a file of it may be open in "
               "another program (close it and try again), or its drive has no %2.\n\n"
               "Delete it permanently?")
                .arg(title)
                .arg(GetTrashName()),
            QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) != QMessageBox::Yes)
    {
      return;
    }
    removed = File::DeleteDirRecursively(report.folder);
    permanently = true;
  }

  std::string error;
  const bool indexed = IssueReport::ForgetReport(report.folder, &error);
  m_selected_folder = removed ? next : report.folder;
  RefreshReports();
  if (!removed)
  {
    m_list_status->setText(tr("The folder of \"%1\" could not be deleted (a file of it may be "
                              "open in another program): %2")
                               .arg(title)
                               .arg(ToQString(report.folder)));
  }
  else if (!indexed)
  {
    m_list_status->setText(tr("Deleted \"%1\", but the index could not be written: %2")
                               .arg(title)
                               .arg(ToQString(error)));
  }
  else if (permanently)
  {
    m_list_status->setText(tr("Deleted \"%1\" permanently.").arg(title));
  }
  else
  {
    m_list_status->setText(
        tr("Deleted \"%1\": its folder is in %2.").arg(title).arg(GetTrashName()));
  }
}

void IssueReportWindow::ShowReportMenu(const QPoint& position)
{
  const QModelIndex index = m_report_table->indexAt(position);
  if (!index.isValid())
    return;
  const int row = index.row();
  m_report_table->selectRow(row);
  QMenu menu(this);
  // The buttons under the list, as they are for this report.
  const auto add_button = [&menu](QPushButton* button) {
    QAction* const action = menu.addAction(button->text(), button, &QPushButton::click);
    action->setEnabled(button->isEnabled());
  };
  add_button(m_load_state);
  add_button(m_play_recording);
  menu.addSeparator();
  add_button(m_fixed);
  add_button(m_still_there);
  menu.addSeparator();
  const std::array<std::pair<int, QString>, 3> edits{{{REPORT_TITLE, tr("Edit Title")},
                                                      {REPORT_WHERE, tr("Edit Where")},
                                                      {REPORT_STATUS, tr("Change Status")}}};
  for (const auto& edit : edits)
  {
    const int column = edit.first;
    menu.addAction(edit.second, this, [this, row, column] {
      if (QTableWidgetItem* const item = m_report_table->item(row, column))
        m_report_table->editItem(item);
    });
  }
  menu.addSeparator();
  add_button(m_open_report);
  add_button(m_open_report_folder);
  menu.addSeparator();
  menu.addAction(m_delete_report);
  menu.exec(m_report_table->viewport()->mapToGlobal(position));
}

void IssueReportWindow::OnReportCellEdited(QTableWidgetItem* item)
{
  const int row = item->row();
  const int column = item->column();
  if (row < 0 || row >= static_cast<int>(m_shown_reports.size()))
    return;
  IssueReport::Report report = m_reports[m_shown_reports[row]];
  const std::string text = item->text().trimmed().toStdString();
  const auto show = [this, item](const std::string& value) {
    const QSignalBlocker blocker(m_report_table);
    item->setText(ToQString(value));
  };
  const QString title = ToQString(report.title);
  std::string error;

  if (column == REPORT_STATUS)
  {
    const std::optional<IssueReport::Status> status = IssueReport::ParseStatus(text);
    if (!status || *status == report.status)
    {
      show(IssueReport::GetStatusName(report.status));
      return;
    }
    if (!IssueReport::SetStatus(report, *status, {}, &error))
    {
      show(IssueReport::GetStatusName(report.status));
      QMessageBox::critical(this, tr("Issue Report"),
                            tr("The status could not be saved: %1").arg(ToQString(error)));
      return;
    }
    m_list_status->setText(tr("\"%1\" is now %2.")
                               .arg(title)
                               .arg(QString::fromUtf8(IssueReport::GetStatusName(*status))));
    // The counts, the filter and the row's style follow, once the editor has closed.
    QTimer::singleShot(0, this, &IssueReportWindow::RefreshReports);
    return;
  }

  if (column != REPORT_TITLE && column != REPORT_WHERE)
    return;
  std::string& field = column == REPORT_TITLE ? report.title : report.where;
  // A report keeps a title (its folder keeps the first one).
  if (text == field || (column == REPORT_TITLE && text.empty()))
  {
    show(field);
    return;
  }
  const std::string before = field;
  field = text;
  if (!IssueReport::WriteReport(report, &error))
  {
    show(before);
    QMessageBox::critical(this, tr("Issue Report"),
                          tr("The report could not be saved: %1").arg(ToQString(error)));
    return;
  }
  show(text);
  m_reports[m_shown_reports[row]] = report;
  // The report open in the Report tab: its fields follow (its Save Changes writes them).
  if (m_saved && m_saved->folder == report.folder)
  {
    m_saved->title = report.title;
    m_saved->where = report.where;
    const QSignalBlocker title_blocker(m_title);
    const QSignalBlocker where_blocker(m_where);
    m_title->setText(ToQString(report.title));
    m_where->setText(ToQString(report.where));
  }
  if (column == REPORT_WHERE)
  {
    ResizeReportColumns(REPORT_WHERE);
    UpdateWhereSuggestions();
  }
  ShowReportDetails();
  m_list_status->setText(column == REPORT_TITLE ?
                             tr("Renamed \"%1\" to \"%2\" (its folder keeps its name).")
                                 .arg(title)
                                 .arg(ToQString(report.title)) :
                             tr("Saved where \"%1\" happens.").arg(ToQString(report.title)));
}

void IssueReportWindow::LoadThumbnails()
{
  if (!m_thumbnail_threads.empty())
  {
    m_thumbnails_wanted = true;
    return;
  }
  struct Job
  {
    std::string folder;
    std::string path;
    std::string key;
  };
  auto jobs = std::make_shared<std::vector<Job>>();
  for (const size_t index : m_shown_reports)
  {
    const IssueReport::Report& report = m_reports[index];
    auto [path, key] = FindThumbnailSource(report);
    const auto known = m_thumbnails.find(report.folder);
    if (known != m_thumbnails.end() && known->second.key == key)
      continue;
    if (path.empty())
    {
      m_thumbnails[report.folder] = {};
      continue;
    }
    jobs->push_back({report.folder, std::move(path), std::move(key)});
  }
  if (jobs->empty())
    return;
  m_stop_thumbnails = false;
  const size_t thread_count = std::min(THUMBNAIL_THREADS, jobs->size());
  auto next = std::make_shared<std::atomic<size_t>>(0);
  auto running = std::make_shared<std::atomic<size_t>>(thread_count);
  for (size_t t = 0; t < thread_count; ++t)
  {
    m_thumbnail_threads.emplace_back([this, jobs, next, running] {
      for (size_t i = (*next)++; i < jobs->size() && !m_stop_thumbnails; i = (*next)++)
      {
        const Job& job = (*jobs)[i];
        QImage image = LoadThumbnail(job.path, job.key);
        QueueOnObject(this, [this, folder = job.folder, key = job.key, image = std::move(image)] {
          OnThumbnailLoaded(folder, key, image);
        });
      }
      if (--*running == 0)
        QueueOnObject(this, [this] { OnThumbnailsDone(); });
    });
  }
}

void IssueReportWindow::OnThumbnailLoaded(const std::string& folder, const std::string& key,
                                          const QImage& image)
{
  Thumbnail& thumbnail = m_thumbnails[folder];
  thumbnail.key = key;
  thumbnail.pixmap = image.isNull() ? QPixmap() : QPixmap::fromImage(image);
  if (thumbnail.pixmap.isNull())
    return;
  const QSignalBlocker blocker(m_report_table);
  for (size_t row = 0; row < m_shown_reports.size(); ++row)
  {
    if (m_reports[m_shown_reports[row]].folder != folder)
      continue;
    if (QTableWidgetItem* const item = m_report_table->item(static_cast<int>(row), REPORT_PICTURE))
      item->setData(Qt::DecorationRole, thumbnail.pixmap);
  }
}

void IssueReportWindow::OnThumbnailsDone()
{
  StopThumbnails();
  if (std::exchange(m_thumbnails_wanted, false))
    LoadThumbnails();
}

void IssueReportWindow::StopThumbnails()
{
  m_stop_thumbnails = true;
  for (std::thread& thread : m_thumbnail_threads)
  {
    if (thread.joinable())
      thread.join();
  }
  m_thumbnail_threads.clear();
}

QStringList IssueReportWindow::GetWhereSuggestions(const std::string& game_id) const
{
  QStringList suggestions;
  for (const bool same_game : {true, false})
  {
    for (const IssueReport::Report& report : m_reports)
    {
      if (same_game && report.game_id != game_id)
        continue;
      const QString where = ToQString(report.where).trimmed();
      if (!where.isEmpty() && !suggestions.contains(where, Qt::CaseInsensitive))
        suggestions.push_back(where);
    }
    // Another game's places only when this one has none.
    if (!suggestions.isEmpty())
      break;
  }
  return suggestions;
}

void IssueReportWindow::UpdateWhereSuggestions()
{
  if (!m_where_completer)
    return;
  const std::string game_id = m_capture ? m_capture->game_id : SConfig::GetInstance().GetGameID();
  SetWhereSuggestions(m_where_completer, GetWhereSuggestions(game_id));
}

#endif
