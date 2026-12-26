// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/StaticRecomp/ModuleBuildDialog.h"

#ifdef _WIN32
#include <Windows.h>
#endif

#include <QCloseEvent>
#include <QComboBox>
#include <QCoreApplication>
#include <QDateTime>
#include <QDir>
#include <QFileInfo>
#include <QFontDatabase>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLocale>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QRegularExpression>
#include <QVBoxLayout>

#include "Common/FileUtil.h"

#include "Core/Config/MainSettings.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/PowerPC/PowerPC.h"
#include "Core/PowerPC/StaticRecomp/StaticRecompModuleSource.h"
#include "Core/System.h"

#include "DolphinQt/QtUtils/ModalMessageBox.h"
#include "DolphinQt/QtUtils/NonDefaultQPushButton.h"
#include "DolphinQt/Settings.h"

#include "UICommon/GameFile.h"

struct ModuleBuildDialog::Job
{
#ifdef _WIN32
  Job()
  {
    handle = CreateJobObjectW(nullptr, nullptr);
    // Dolphin closing or crashing ends the build too.
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    SetInformationJobObject(handle, JobObjectExtendedLimitInformation, &limits, sizeof(limits));
  }

  ~Job()
  {
    if (handle)
      CloseHandle(handle);
  }

  void Add(qint64 process_id) const
  {
    if (const HANDLE process = OpenProcess(PROCESS_SET_QUOTA | PROCESS_TERMINATE, FALSE,
                                           static_cast<DWORD>(process_id)))
    {
      AssignProcessToJobObject(handle, process);
      CloseHandle(process);
    }
  }

  void Terminate() const { TerminateJobObject(handle, 1); }

  HANDLE handle = nullptr;
#else
  void Add(qint64) const {}
  void Terminate() const {}
#endif
};

ModuleBuildDialog::ModuleBuildDialog(const UICommon::GameFile& game, QWidget* parent)
    : QDialog(parent), m_game_id(game.GetGameID()),
      m_game_name(QString::fromStdString(game.GetLongName())),
      m_image_path(QString::fromStdString(game.GetFilePath())), m_process(new QProcess(this))
{
  if (m_game_name.isEmpty())
    m_game_name = QString::fromStdString(game.GetInternalName());

  setWindowTitle(tr("Recompiled Module - %1").arg(m_game_name));
  setAttribute(Qt::WA_DeleteOnClose);

  CreateWidgets();
  ConnectWidgets();
  Update();
}

ModuleBuildDialog::~ModuleBuildDialog()
{
  m_process->disconnect(this);
  Cancel();
}

QString ModuleBuildDialog::FindBuildScript()
{
  const QDir exe_dir(QCoreApplication::applicationDirPath());
  for (const QString& root : {QStringLiteral("../.."), QStringLiteral("StaticRecompKit")})
  {
    const QDir dir(exe_dir.filePath(root));
    const QFileInfo script(dir.filePath(QStringLiteral("Tools/StaticRecomp/build-module.ps1")));
    if (script.isFile() && QFileInfo(dir.filePath(QStringLiteral("Externals/GXRuntime"))).isDir())
      return QDir::toNativeSeparators(script.canonicalFilePath());
  }
  return {};
}

void ModuleBuildDialog::CreateWidgets()
{
  auto* const description = new QLabel(tr(
      "A recompiled module is this game's own code compiled ahead of time from your disc. "
      "Dolphin then runs the game on it instead of recompiling the code while you play."
      "<br><br>On this PC, a module takes about as much processor time as the JIT, but 3 times "
      "as much for the games that load movable .rel files. On the Quest it is 3 times as much for "
      "every game: on a Quest 3, Super Mario Sunshine drops from 57 to 37 FPS. Remove the module "
      "to go back to the JIT."
      "<br><br>The build takes several minutes. It needs Visual Studio 2022 (or its Build Tools) "
      "with Clang and CMake, Python 3 and Git, and for the Quest the Android NDK. The module "
      "contains code of the game: do not share it."));
  description->setWordWrap(true);

  m_target = new QComboBox;
  m_target->addItem(tr("This PC"));
  m_target->addItem(tr("Meta Quest (connected by USB)"));
  m_state = new QLabel;
  m_state->setWordWrap(true);

  auto* const form = new QFormLayout;
  form->addRow(tr("Game:"), new QLabel(QStringLiteral("%1 (%2)").arg(
                                m_game_name.toHtmlEscaped(), QString::fromStdString(m_game_id))));
  form->addRow(tr("Build for:"), m_target);
  form->addRow(tr("Module:"), m_state);

  m_step = new QLabel;
  m_step->setWordWrap(true);
  m_progress = new QProgressBar;
  m_progress->setTextVisible(false);

  m_output = new QPlainTextEdit;
  m_output->setReadOnly(true);
  m_output->setMaximumBlockCount(5000);
  m_output->setLineWrapMode(QPlainTextEdit::NoWrap);
  m_output->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));

  m_build_button = new NonDefaultQPushButton(tr("Build"));
  m_remove_button = new NonDefaultQPushButton(tr("Remove"));
  m_cancel_button = new NonDefaultQPushButton(tr("Cancel"));
  m_close_button = new NonDefaultQPushButton(tr("Close"));
  auto* const buttons = new QHBoxLayout;
  buttons->addWidget(m_build_button);
  buttons->addWidget(m_remove_button);
  buttons->addStretch();
  buttons->addWidget(m_cancel_button);
  buttons->addWidget(m_close_button);

  auto* const layout = new QVBoxLayout;
  layout->addWidget(description);
  layout->addLayout(form);
  layout->addWidget(m_step);
  layout->addWidget(m_progress);
  layout->addWidget(m_output, 1);
  layout->addLayout(buttons);
  setLayout(layout);
  resize(720, 520);
}

void ModuleBuildDialog::ConnectWidgets()
{
  connect(m_target, &QComboBox::currentIndexChanged, this, &ModuleBuildDialog::Update);
  connect(m_build_button, &QPushButton::clicked, this, &ModuleBuildDialog::Build);
  connect(m_remove_button, &QPushButton::clicked, this, &ModuleBuildDialog::Remove);
  connect(m_cancel_button, &QPushButton::clicked, this, &ModuleBuildDialog::Cancel);
  connect(m_close_button, &QPushButton::clicked, this, &ModuleBuildDialog::close);
  connect(&Settings::Instance(), &Settings::EmulationStateChanged, this,
          &ModuleBuildDialog::Update);

  connect(m_process, &QProcess::readyRead, this, &ModuleBuildDialog::OnOutput);
  connect(m_process, &QProcess::finished, this,
          [this](int exit_code, QProcess::ExitStatus exit_status) {
            OnFinished(exit_code, exit_status == QProcess::CrashExit);
          });
  connect(m_process, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
    if (error == QProcess::FailedToStart)
      OnFinished(-1, true);
  });
}

ModuleBuildDialog::Target ModuleBuildDialog::GetTarget() const
{
  return m_target->currentIndex() == 0 ? Target::PC : Target::Quest;
}

bool ModuleBuildDialog::IsRunning() const
{
  return m_process->state() != QProcess::NotRunning;
}

bool ModuleBuildDialog::IsModuleInUse() const
{
  return !Core::IsUninitialized(Core::System::GetInstance()) &&
         SConfig::GetInstance().GetGameID() == m_game_id &&
         Config::Get(Config::MAIN_CPU_CORE) == PowerPC::CPUCore::StaticRecomp;
}

void ModuleBuildDialog::Update()
{
  const bool running = IsRunning();
  const bool pc = GetTarget() == Target::PC;
  const bool in_use = pc && IsModuleInUse();
  bool installed = !pc;

  if (pc)
  {
    const std::string module = FindStaticRecompModule(m_game_id);
    installed = !module.empty();
    if (!installed)
    {
      m_state->setText(tr("None: the game runs on the JIT."));
    }
    else if (in_use)
    {
      m_state->setText(tr("In use. Stop the game to build or remove it."));
    }
    else if (const std::string problem = CheckStaticRecompModule(module, m_game_id);
             !problem.empty())
    {
      m_state->setText(tr("Installed, but this Dolphin cannot use it (%1). Build it again.")
                           .arg(QString::fromStdString(problem)));
    }
    else
    {
      const QDateTime date = QFileInfo(QString::fromStdString(module)).lastModified();
      m_state->setText(
          tr("Installed, built on %1.").arg(QLocale().toString(date, QLocale::ShortFormat)));
    }
  }
  else
  {
    m_state->setText(tr("Installed in every DolphinXR app of the connected headset."));
  }

  m_target->setEnabled(!running);
  m_build_button->setEnabled(!running && !in_use);
  m_build_button->setText(pc && installed ? tr("Build Again") : tr("Build"));
  m_remove_button->setEnabled(!running && installed && !in_use);
  m_cancel_button->setEnabled(running);
  m_step->setVisible(!m_step->text().isEmpty());
  m_progress->setVisible(running);
}

void ModuleBuildDialog::Build()
{
  // Clean: the C code and object files take hundreds of megabytes and only save time when the same
  // module is built again.
  RunScript({QStringLiteral("-Image"), QDir::toNativeSeparators(m_image_path),
             QStringLiteral("-GameId"), QString::fromStdString(m_game_id),
             QStringLiteral("-Install"), QStringLiteral("-Clean")});
}

void ModuleBuildDialog::Remove()
{
  RunScript(
      {QStringLiteral("-Remove"), QStringLiteral("-GameId"), QString::fromStdString(m_game_id)});
}

void ModuleBuildDialog::RunScript(const QStringList& arguments)
{
  const QString script = FindBuildScript();
  if (script.isEmpty())
  {
    ModalMessageBox::critical(
        this, tr("Error"),
        tr("The build script is missing: the StaticRecompKit folder should be next to Dolphin."));
    return;
  }

  QStringList all = {QStringLiteral("-NoProfile"),
                     QStringLiteral("-NonInteractive"),
                     QStringLiteral("-ExecutionPolicy"),
                     QStringLiteral("Bypass"),
                     QStringLiteral("-File"),
                     script};
  all += arguments;
  if (GetTarget() == Target::PC)
  {
    // Without its last separator, which would escape the quote after it.
    QString user_dir = QDir::toNativeSeparators(
        QDir(QString::fromStdString(File::GetUserPath(D_USER_IDX))).absolutePath());
    all += {QStringLiteral("-Platform"), QStringLiteral("windows"), QStringLiteral("-UserDir"),
            user_dir};
  }
  else
  {
    all += {QStringLiteral("-Platform"), QStringLiteral("quest")};
  }

  m_canceled = false;
  m_partial_line.clear();
  m_output->clear();
  m_step->setText(tr("Starting..."));
  m_progress->setRange(0, 0);
  m_job = std::make_unique<Job>();
  m_process->setProcessChannelMode(QProcess::MergedChannels);
  m_process->start(QStringLiteral("powershell.exe"), all);
  if (m_process->waitForStarted())
    m_job->Add(m_process->processId());
  Update();
}

void ModuleBuildDialog::Cancel()
{
  if (!IsRunning())
    return;
  m_canceled = true;
  if (m_job)
    m_job->Terminate();
  m_process->kill();
}

bool ModuleBuildDialog::ConfirmClose()
{
  if (!IsRunning())
    return true;
  return ModalMessageBox::question(this, tr("Recompiled Module"),
                                   tr("The module is still being built. Stop the build?")) ==
         QMessageBox::Yes;
}

void ModuleBuildDialog::closeEvent(QCloseEvent* event)
{
  if (!ConfirmClose())
  {
    event->ignore();
    return;
  }
  QDialog::closeEvent(event);
}

void ModuleBuildDialog::reject()
{
  // Escape closes the window as its close button does.
  close();
}

void ModuleBuildDialog::OnOutput()
{
  m_partial_line += m_process->readAll();
  qsizetype end;
  while ((end = m_partial_line.indexOf('\n')) >= 0)
  {
    const QString line = QString::fromLocal8Bit(m_partial_line.first(end)).trimmed();
    m_partial_line.remove(0, end + 1);
    if (!line.isEmpty())
      OnLine(line);
  }
}

void ModuleBuildDialog::OnLine(const QString& line)
{
  // Ninja's "[12/249] Building ...". Its last step links, and optimizes the whole module: long, and
  // without steps of its own.
  static const QRegularExpression ninja(QStringLiteral("^\\[(\\d+)/(\\d+)\\]"));
  if (const QRegularExpressionMatch match = ninja.match(line); match.hasMatch())
  {
    const int done = match.captured(1).toInt();
    const int total = match.captured(2).toInt();
    if (done + 1 >= total)
    {
      m_progress->setRange(0, 0);
    }
    else
    {
      m_progress->setRange(0, total);
      m_progress->setValue(done);
    }
  }
  else if (line.startsWith(QStringLiteral("== ")))
  {
    m_step->setText(line.mid(3));
    m_progress->setRange(0, 0);
  }
  m_output->appendPlainText(line);
}

void ModuleBuildDialog::OnFinished(int exit_code, bool crashed)
{
  OnOutput();
  m_job.reset();
  if (m_canceled)
    m_step->setText(tr("Canceled."));
  else if (crashed || exit_code != 0)
    m_step->setText(tr("Failed: the reason is at the end of the text below."));
  Update();
}
