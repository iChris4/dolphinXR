// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <memory>
#include <string>

#include <QDialog>
#include <QString>

class QCloseEvent;
class QComboBox;
class QLabel;
class QPlainTextEdit;
class QProcess;
class QProgressBar;
class QPushButton;

namespace UICommon
{
class GameFile;
}

// Builds a game's recompiled module (StaticRecomp) from its disc image with
// Tools/StaticRecomp/build-module.ps1, for this PC or for a connected Quest, and installs it where
// Dolphin finds it. Windows only. The window can stay open while Dolphin is used.
class ModuleBuildDialog final : public QDialog
{
  Q_OBJECT

public:
  explicit ModuleBuildDialog(const UICommon::GameFile& game, QWidget* parent = nullptr);
  ~ModuleBuildDialog() override;

  // The build script: the source checkout's when Dolphin runs from one, else the one in the
  // StaticRecompKit folder next to Dolphin. Empty when there is none.
  static QString FindBuildScript();

protected:
  void closeEvent(QCloseEvent* event) override;
  void reject() override;

private:
  enum class Target
  {
    PC,
    Quest,
  };

  void CreateWidgets();
  void ConnectWidgets();
  void Update();

  Target GetTarget() const;
  bool IsRunning() const;
  // Whether the running game uses the module a build for this PC would replace.
  bool IsModuleInUse() const;

  void Build();
  void Remove();
  void RunScript(const QStringList& arguments);
  // Ends the script and the compilers it started.
  void Cancel();
  // Asks before a running build is given up. True when the window can close.
  bool ConfirmClose();

  void OnOutput();
  void OnLine(const QString& line);
  void OnFinished(int exit_code, bool crashed);

  std::string m_game_id;
  QString m_game_name;
  QString m_image_path;

  QComboBox* m_target;
  QLabel* m_state;
  QLabel* m_step;
  QProgressBar* m_progress;
  QPlainTextEdit* m_output;
  QPushButton* m_build_button;
  QPushButton* m_remove_button;
  QPushButton* m_cancel_button;
  QPushButton* m_close_button;

  QProcess* m_process;
  QByteArray m_partial_line;
  bool m_canceled = false;

  // A Windows job object: the script and every process it starts.
  struct Job;
  std::unique_ptr<Job> m_job;
};
