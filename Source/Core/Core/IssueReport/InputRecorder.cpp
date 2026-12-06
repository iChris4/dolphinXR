// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "Core/IssueReport/InputRecorder.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <exception>
#include <mutex>
#include <sstream>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <picojson.h>

#include "Common/FileUtil.h"
#include "Common/StringUtil.h"
#include "Common/VR/OpenXRInputState.h"
#include "Common/Version.h"
#include "Core/AgentServer/ToolHelpers.h"
#include "Core/AgentServer/ToolRegistry.h"
#include "Core/AgentServer/Tools/Tools.h"
#include "Core/ConfigManager.h"
#include "Core/Core.h"
#include "Core/CoreTiming.h"
#include "Core/HW/SystemTimers.h"
#include "Core/HW/WiimoteEmu/DesiredWiimoteState.h"
#include "Core/IssueReport/Report.h"
#include "Core/IssueReport/ReportCapture.h"
#include "Core/Movie.h"
#include "Core/NetPlayProto.h"
#include "Core/State.h"
#include "Core/System.h"
#include "InputCommon/GCPadStatus.h"
#include "VideoCommon/OnScreenDisplay.h"

namespace IssueReport
{
namespace
{
using namespace std::chrono_literals;

constexpr int SCHEMA = 1;
constexpr int MAX_PORTS = 4;
constexpr const char* RECORDING_DIR = "/recording/";

enum class Mode
{
  Idle,
  Recording,
  Playing,
};

std::atomic<Mode> s_mode{Mode::Idle};
// Guards s_recorder and s_player: the CPU thread's polls, and the thread that starts or stops.
std::mutex s_mutex;

using Poll = RecordedPoll;

struct VRSample
{
  u64 ticks = 0;
  u32 field = 0;
  Common::VR::OpenXRInputSnapshot snapshot;
};

struct Recorder
{
  std::string folder;
  std::string created;
  u64 start_ticks = 0;
  u64 start_field = 0;
  u64 last_ticks = 0;
  u32 last_field = 0;
  u32 last_vr_field = UINT32_MAX;
  u32 shown_second = 0;
  bool limit_reached = false;
  std::string interrupted;
  std::function<void()> on_limit;
  std::vector<Poll> polls;
  std::vector<VRSample> vr;
};
std::optional<Recorder> s_recorder;

struct Player
{
  u64 start_ticks = 0;
  std::array<std::vector<Poll>, MAX_PORTS> pads;
  std::array<std::vector<Poll>, MAX_PORTS> wiimotes;
  std::array<size_t, MAX_PORTS> pad_next{};
  std::array<size_t, MAX_PORTS> wiimote_next{};
  u64 total = 0;
  u64 played = 0;
  u64 last_ticks = 0;
  double recorded_seconds = 0.0;
  double max_drift_ms = 0.0;
  bool finished = false;
  bool pause_at_end = false;
};
// Kept after the playback ends, for its status.
std::optional<Player> s_player;

u64 GetTicksPerSecond(Core::System& system)
{
  return std::max<u64>(1, system.GetSystemTimers().GetTicksPerSecond());
}

double ToSeconds(Core::System& system, u64 ticks)
{
  return static_cast<double>(ticks) / static_cast<double>(GetTicksPerSecond(system));
}

// s_mutex held. Stops recording at the CPU thread's poll and lets the UI finish the report.
void EndRecordingEarly(Recorder& recorder, std::string message)
{
  s_mode = Mode::Idle;
  OSD::AddTypedMessage(OSD::MessageType::IssueReportRecording, std::move(message),
                       OSD::Duration::NORMAL, OSD::Color::RED);
  if (recorder.on_limit)
  {
    Core::QueueHostJob([on_limit = recorder.on_limit](Core::System&) { on_limit(); });
  }
}

// s_mutex held, recording.
void Record(Core::System& system, Poll poll)
{
  Recorder& recorder = *s_recorder;
  const u64 now = system.GetCoreTiming().GetTicks();
  // A savestate loaded while recording (or a new boot) turns the clock back: the recording
  // cannot be played from its start any more after that point.
  if (now < recorder.start_ticks + recorder.last_ticks)
  {
    recorder.interrupted = "a savestate was loaded";
    EndRecordingEarly(recorder, "Issue recording stopped: a savestate was loaded.");
    return;
  }
  const u64 elapsed = now - recorder.start_ticks;
  const u64 per_second = GetTicksPerSecond(system);
  if (static_cast<double>(elapsed) >= MAX_RECORDING_SECONDS * static_cast<double>(per_second))
  {
    recorder.limit_reached = true;
    EndRecordingEarly(recorder, fmt::format("Issue recording stopped: {:.0f} s is the most.",
                                            MAX_RECORDING_SECONDS));
    return;
  }
  const u32 field = static_cast<u32>(system.GetMovie().GetCurrentFrame() - recorder.start_field);
  recorder.last_ticks = elapsed;
  recorder.last_field = field;

  if (field != recorder.last_vr_field)
  {
    recorder.last_vr_field = field;
    Common::VR::OpenXRInputSnapshot snapshot = Common::VR::OpenXRInputState::GetGameSnapshot();
    if (snapshot.runtime_active)
      recorder.vr.push_back({.ticks = elapsed, .field = field, .snapshot = std::move(snapshot)});
  }

  const u32 second = static_cast<u32>(elapsed / per_second);
  if (second != recorder.shown_second)
  {
    recorder.shown_second = second;
    OSD::AddTypedMessage(
        OSD::MessageType::IssueReportRecording,
        fmt::format("Recording an issue: {} s (up to {:.0f} s)", second, MAX_RECORDING_SECONDS),
        1500, OSD::Color::RED);
  }

  poll.ticks = elapsed;
  poll.field = field;
  recorder.polls.push_back(poll);
}

// s_mutex held, playing.
void FinishPlayback(Player& player)
{
  player.finished = true;
  s_mode = Mode::Idle;
  OSD::AddTypedMessage(
      OSD::MessageType::IssueReportRecording,
      player.max_drift_ms < 1.0 ?
          std::string("Issue recording played to its end.") :
          fmt::format("Issue recording played to its end (the polls drifted up to {:.0f} ms).",
                      player.max_drift_ms),
      OSD::Duration::NORMAL, OSD::Color::CYAN);
  if (player.pause_at_end)
  {
    Core::QueueHostJob([](Core::System& system) {
      if (Core::GetState(system) == Core::State::Running)
        Core::SetState(system, Core::State::Paused);
    });
  }
}

// s_mutex held, playing. The recorded poll for this poll of the port, or nullptr once its polls
// are used up (the live input is kept then).
const Poll* NextPoll(Core::System& system, bool wiimote, int port)
{
  Player& player = *s_player;
  const std::vector<Poll>& polls = wiimote ? player.wiimotes[port] : player.pads[port];
  size_t& next = wiimote ? player.wiimote_next[port] : player.pad_next[port];
  if (next >= polls.size())
    return nullptr;
  const Poll& poll = polls[next++];
  const u64 now = system.GetCoreTiming().GetTicks();
  const u64 elapsed = now > player.start_ticks ? now - player.start_ticks : 0;
  player.last_ticks = elapsed;
  const double drift_ms = std::abs(static_cast<double>(elapsed) - static_cast<double>(poll.ticks)) *
                          1000.0 / static_cast<double>(GetTicksPerSecond(system));
  player.max_drift_ms = std::max(player.max_drift_ms, drift_ms);
  if (++player.played >= player.total)
    FinishPlayback(player);
  return &poll;
}

// ---- Files ----

std::string ToHex(const u8* data, size_t size)
{
  std::string text;
  text.reserve(size * 2);
  for (size_t i = 0; i < size; ++i)
    text += fmt::format("{:02x}", data[i]);
  return text;
}

std::optional<std::vector<u8>> FromHex(std::string_view text)
{
  if (text.size() % 2 != 0)
    return std::nullopt;
  std::vector<u8> data(text.size() / 2);
  for (size_t i = 0; i < data.size(); ++i)
  {
    u32 value = 0;
    if (!TryParse(std::string(text.substr(i * 2, 2)), &value, 16))
      return std::nullopt;
    data[i] = static_cast<u8>(value);
  }
  return data;
}

std::array<u8, 12> PackPad(const GCPadStatus& pad)
{
  return {static_cast<u8>(pad.button & 0xff),
          static_cast<u8>(pad.button >> 8),
          pad.stickX,
          pad.stickY,
          pad.substickX,
          pad.substickY,
          pad.triggerLeft,
          pad.triggerRight,
          pad.analogA,
          pad.analogB,
          pad.switches,
          static_cast<u8>(pad.isConnected ? 1 : 0)};
}

std::optional<GCPadStatus> UnpackPad(const std::vector<u8>& data)
{
  if (data.size() != 12)
    return std::nullopt;
  GCPadStatus pad;
  pad.button = static_cast<u16>(data[0] | (data[1] << 8));
  pad.stickX = data[2];
  pad.stickY = data[3];
  pad.substickX = data[4];
  pad.substickY = data[5];
  pad.triggerLeft = data[6];
  pad.triggerRight = data[7];
  pad.analogA = data[8];
  pad.analogB = data[9];
  pad.switches = data[10];
  pad.isConnected = data[11] != 0;
  return pad;
}

std::string PadButtons(u16 button)
{
  static constexpr std::array<std::pair<u16, const char*>, 12> NAMES = {{
      {PAD_BUTTON_A, "A"},
      {PAD_BUTTON_B, "B"},
      {PAD_BUTTON_X, "X"},
      {PAD_BUTTON_Y, "Y"},
      {PAD_BUTTON_START, "START"},
      {PAD_TRIGGER_Z, "Z"},
      {PAD_TRIGGER_L, "L"},
      {PAD_TRIGGER_R, "R"},
      {PAD_BUTTON_UP, "UP"},
      {PAD_BUTTON_DOWN, "DOWN"},
      {PAD_BUTTON_LEFT, "LEFT"},
      {PAD_BUTTON_RIGHT, "RIGHT"},
  }};
  std::string text;
  for (const auto& [bit, name] : NAMES)
  {
    if (button & bit)
      text += (text.empty() ? "" : " ") + std::string(name);
  }
  return text;
}

std::string WiimoteButtons(const WiimoteCommon::ButtonData& buttons)
{
  std::string text;
  const auto add = [&text](bool pressed, const char* name) {
    if (pressed)
      text += (text.empty() ? "" : " ") + std::string(name);
  };
  add(buttons.a, "A");
  add(buttons.b, "B");
  add(buttons.one, "1");
  add(buttons.two, "2");
  add(buttons.plus, "+");
  add(buttons.minus, "-");
  add(buttons.home, "HOME");
  add(buttons.up, "UP");
  add(buttons.down, "DOWN");
  add(buttons.left, "LEFT");
  add(buttons.right, "RIGHT");
  return text;
}

std::string FormatPoll(const Poll& poll, u64 ticks_per_second)
{
  const std::string head = fmt::format(R"({{"t":{:.4f},"ticks":{},"field":{},)",
                                       static_cast<double>(poll.ticks) /
                                           static_cast<double>(std::max<u64>(1, ticks_per_second)),
                                       poll.ticks, poll.field);
  if (!poll.wiimote)
  {
    const GCPadStatus& pad = poll.pad;
    const std::array<u8, 12> data = PackPad(pad);
    return head + fmt::format(R"("pad":{},"buttons":"{}","stick":[{},{}],"c_stick":[{},{}],)"
                              R"("triggers":[{},{}],"connected":{},"data":"{}"}})",
                              poll.port + 1, PadButtons(pad.button), pad.stickX, pad.stickY,
                              pad.substickX, pad.substickY, pad.triggerLeft, pad.triggerRight,
                              pad.isConnected, ToHex(data.data(), data.size()));
  }
  WiimoteEmu::DesiredWiimoteState state;
  const bool decoded = WiimoteEmu::DeserializeDesiredState(&state, poll.wiimote_state);
  std::string readable;
  if (decoded)
  {
    const auto& accel = state.acceleration.value;
    const auto& ir = state.camera_points[0];
    readable =
        fmt::format(R"("buttons":"{}","accel":[{},{},{}],"ir":{},"motion_plus":{},"extension":{},)",
                    WiimoteButtons(state.buttons), accel.x, accel.y, accel.z,
                    ir.position.x == 0xffff ? std::string("null") :
                                              fmt::format("[{},{}]", ir.position.x, ir.position.y),
                    state.motion_plus.has_value(), state.extension.data.index());
  }
  const size_t length = std::min<size_t>(poll.wiimote_state.length, poll.wiimote_state.data.size());
  return head + fmt::format(R"("wiimote":{},{}"data":"{}"}})", poll.port + 1, readable,
                            ToHex(poll.wiimote_state.data.data(), length));
}

std::optional<Poll> ParsePoll(std::string_view line, std::string* error)
{
  const auto fail = [error](std::string message) -> std::optional<Poll> {
    if (error)
      *error = std::move(message);
    return std::nullopt;
  };
  picojson::value value;
  const std::string parse_error = picojson::parse(value, std::string(line));
  if (!parse_error.empty() || !value.is<picojson::object>())
    return fail(parse_error.empty() ? "not a JSON object" : parse_error);
  const AgentServer::ToolArgs args(value.get<picojson::object>());
  Poll poll;
  poll.ticks = static_cast<u64>(std::max<s64>(0, args.GetInt("ticks", 0)));
  poll.field = static_cast<u32>(std::max<s64>(0, args.GetInt("field", 0)));
  poll.wiimote = args.Has("wiimote");
  poll.port = static_cast<int>(args.GetInt(poll.wiimote ? "wiimote" : "pad", 0)) - 1;
  if (poll.port < 0 || poll.port >= MAX_PORTS)
    return fail("no pad or wiimote from 1 to 4");
  const std::optional<std::vector<u8>> data = FromHex(args.GetString("data"));
  if (!data)
    return fail("no hexadecimal data");
  if (poll.wiimote)
  {
    if (data->size() > poll.wiimote_state.data.size())
      return fail("the Wii Remote data is too long");
    poll.wiimote_state.length = static_cast<u8>(data->size());
    std::ranges::copy(*data, poll.wiimote_state.data.begin());
  }
  else
  {
    const std::optional<GCPadStatus> pad = UnpackPad(*data);
    if (!pad)
      return fail("the pad data is not 12 bytes");
    poll.pad = *pad;
  }
  return poll;
}

std::string FormatPose(const Common::VR::OpenXRPoseState& pose)
{
  if (!pose.valid)
    return "null";
  return fmt::format(R"({{"p":[{:.4f},{:.4f},{:.4f}],"q":[{:.5f},{:.5f},{:.5f},{:.5f}]}})",
                     pose.position[0], pose.position[1], pose.position[2], pose.orientation[0],
                     pose.orientation[1], pose.orientation[2], pose.orientation[3]);
}

std::string FormatController(const Common::VR::OpenXRControllerState& controller)
{
  if (!controller.connected)
    return "null";
  std::string buttons;
  const auto add = [&buttons](bool pressed, const char* name) {
    if (pressed)
      buttons += (buttons.empty() ? "" : " ") + std::string(name);
  };
  add(controller.primary_button, "primary");
  add(controller.secondary_button, "secondary");
  add(controller.trigger_button, "trigger");
  add(controller.squeeze_button, "grip");
  add(controller.thumbstick_button, "stick");
  add(controller.menu_button, "menu");
  const auto& hit = controller.screen_hit;
  return fmt::format(
      R"({{"buttons":"{}","trigger":{:.2f},"grip":{:.2f},"stick":[{:.2f},{:.2f}],"aim":{},)"
      R"("screen":{}}})",
      buttons, controller.trigger_value, controller.squeeze_value, controller.thumbstick_x,
      controller.thumbstick_y, FormatPose(controller.aim_pose),
      hit.valid ? fmt::format("[{:.3f},{:.3f}]", hit.u, hit.v) : std::string("null"));
}

std::string FormatVRSample(Core::System& system, const VRSample& sample)
{
  const Common::VR::OpenXRInputSnapshot& s = sample.snapshot;
  return fmt::format(
      R"({{"t":{:.4f},"field":{},"menu":{},"head":{},"head_view":{},"left":{},"right":{}}})",
      ToSeconds(system, sample.ticks), sample.field, s.menu.input_withheld, FormatPose(s.head_pose),
      FormatPose(s.head_view_pose), FormatController(s.controllers[0]),
      FormatController(s.controllers[1]));
}

bool WriteRecordingFiles(Core::System& system, const Recorder& recorder,
                         const RecordingSummary& summary, std::string* error)
{
  const std::string dir = recorder.folder + RECORDING_DIR;
  std::string inputs;
  for (const Poll& poll : recorder.polls)
    inputs += FormatPoll(poll, GetTicksPerSecond(system)) + "\n";
  std::string vr;
  for (const VRSample& sample : recorder.vr)
    vr += FormatVRSample(system, sample) + "\n";

  picojson::object info;
  info["schema"] = picojson::value(static_cast<double>(SCHEMA));
  info["created"] = picojson::value(recorder.created);
  info["game_id"] = picojson::value(SConfig::GetInstance().GetGameID());
  info["revision"] = picojson::value(static_cast<double>(SConfig::GetInstance().GetRevision()));
  info["build"] = picojson::value(Common::GetScmDescStr());
  info["start_ticks"] = picojson::value(std::to_string(recorder.start_ticks));
  info["ticks_per_second"] = picojson::value(static_cast<double>(GetTicksPerSecond(system)));
  info["seconds"] = picojson::value(summary.seconds);
  info["fields"] = picojson::value(static_cast<double>(summary.fields));
  info["pad_polls"] = picojson::value(static_cast<double>(summary.pad_polls));
  info["wiimote_polls"] = picojson::value(static_cast<double>(summary.wiimote_polls));
  info["vr_samples"] = picojson::value(static_cast<double>(summary.vr_samples));
  info["limit_reached"] = picojson::value(summary.limit_reached);
  if (!recorder.interrupted.empty())
    info["interrupted"] = picojson::value(recorder.interrupted);
  info["dual_core"] = picojson::value(Core::System::GetInstance().IsDualCoreMode());

  const bool ok = File::WriteStringToFile(dir + "inputs.jsonl", inputs) &&
                  File::WriteStringToFile(dir + "vr-input.jsonl", vr) &&
                  File::WriteStringToFile(dir + "info.json", picojson::value(info).serialize(true));
  if (!ok && error)
    *error = fmt::format("Cannot write the recording's files in {}.", dir);
  return ok;
}

void RequireRecordableGame(Core::System& system)
{
  AgentServer::RequireGame();
  if (NetPlay::IsNetPlayRunning())
    throw AgentServer::ToolError("Issue recordings are not available during NetPlay.");
  if (system.GetMovie().IsMovieActive())
    throw AgentServer::ToolError("A movie is recording or playing: stop it first.");
  AgentServer::RequireSavestatesAllowed();
}
}  // namespace

void ProcessPadInput(int port, GCPadStatus* status)
{
  const Mode mode = s_mode.load(std::memory_order_acquire);
  if (mode == Mode::Idle || port < 0 || port >= MAX_PORTS)
    return;
  Core::System& system = Core::System::GetInstance();
  std::lock_guard lock(s_mutex);
  if (s_mode == Mode::Recording && s_recorder)
  {
    Record(system, {.port = port, .wiimote = false, .pad = *status});
  }
  else if (s_mode == Mode::Playing && s_player)
  {
    if (const Poll* poll = NextPoll(system, false, port))
      *status = poll->pad;
  }
}

void ProcessWiimoteInput(int index, WiimoteEmu::DesiredWiimoteState* state)
{
  const Mode mode = s_mode.load(std::memory_order_acquire);
  if (mode == Mode::Idle || index < 0 || index >= MAX_PORTS)
    return;
  Core::System& system = Core::System::GetInstance();
  std::lock_guard lock(s_mutex);
  if (s_mode == Mode::Recording && s_recorder)
  {
    Record(system, {.port = index,
                    .wiimote = true,
                    .wiimote_state = WiimoteEmu::SerializeDesiredState(*state)});
  }
  else if (s_mode == Mode::Playing && s_player)
  {
    if (const Poll* poll = NextPoll(system, true, index))
    {
      // The state cannot be assigned: check the data on a copy, then decode it in place.
      WiimoteEmu::DesiredWiimoteState check;
      if (WiimoteEmu::DeserializeDesiredState(&check, poll->wiimote_state))
        WiimoteEmu::DeserializeDesiredState(state, poll->wiimote_state);
    }
  }
}

std::string FormatRecordedPoll(const RecordedPoll& poll, u64 ticks_per_second)
{
  return FormatPoll(poll, ticks_per_second);
}

std::optional<RecordedPoll> ParseRecordedPoll(std::string_view line, std::string* error)
{
  return ParsePoll(line, error);
}

std::string DescribeRecording(const RecordingSummary& summary)
{
  std::string text = fmt::format("{:.1f} s ({} fields) from recording/start.sav: {} GameCube pad "
                                 "polls, {} Wii Remote polls, {} VR samples",
                                 summary.seconds, summary.fields, summary.pad_polls,
                                 summary.wiimote_polls, summary.vr_samples);
  if (summary.limit_reached)
    text += fmt::format(" (stopped at the {:.0f} s limit)", MAX_RECORDING_SECONDS);
  return text;
}

bool StartRecording(std::function<void()> on_limit, std::string* error)
{
  std::string folder;
  try
  {
    Core::System& system = AgentServer::GetSystem();
    RequireRecordableGame(system);
    if (s_mode != Mode::Idle || s_recorder)
      throw AgentServer::ToolError("An issue recording or its playback is already running.");

    const std::string created = GetLocalTimeString();
    folder = CreatePendingFolder(created);
    if (!File::CreateDirs(folder + RECORDING_DIR))
      throw AgentServer::ToolError(fmt::format("Cannot create {}{}.", folder, RECORDING_DIR));

    AgentServer::PauseEmulation();
    State::SaveOptions options;
    options.wait_for_completion = true;
    State::SaveAs(system, folder + RECORDING_DIR + "start.sav", options);
    if (!File::Exists(folder + RECORDING_DIR + "start.sav"))
      throw AgentServer::ToolError("The start savestate was not written (see the log).");

    {
      std::lock_guard lock(s_mutex);
      s_player.reset();
      s_recorder = Recorder{.folder = folder,
                            .created = created,
                            .start_ticks = system.GetCoreTiming().GetTicks(),
                            .start_field = system.GetMovie().GetCurrentFrame(),
                            .on_limit = std::move(on_limit)};
      s_mode = Mode::Recording;
    }
    OSD::AddTypedMessage(
        OSD::MessageType::IssueReportRecording,
        fmt::format("Recording an issue: 0 s (up to {:.0f} s)", MAX_RECORDING_SECONDS), 1500,
        OSD::Color::RED);
    AgentServer::ResumeEmulation();
    return true;
  }
  catch (const std::exception& e)
  {
    if (!folder.empty())
      DeletePendingFolder(folder);
    if (error)
      *error = e.what();
    return false;
  }
}

bool IsRecording()
{
  std::lock_guard lock(s_mutex);
  return s_recorder.has_value();
}

double GetRecordingSeconds()
{
  std::lock_guard lock(s_mutex);
  if (!s_recorder)
    return 0.0;
  return ToSeconds(Core::System::GetInstance(), s_recorder->last_ticks);
}

std::optional<RecordingSummary> StopRecording(std::string* error)
{
  std::optional<Recorder> recorder;
  {
    std::lock_guard lock(s_mutex);
    if (!s_recorder)
    {
      if (error)
        *error = "Nothing is being recorded.";
      return std::nullopt;
    }
    if (s_mode == Mode::Recording)
      s_mode = Mode::Idle;
    recorder = std::move(s_recorder);
    s_recorder.reset();
  }

  Core::System& system = Core::System::GetInstance();
  RecordingSummary summary{.folder = recorder->folder,
                           .created = recorder->created,
                           .seconds = ToSeconds(system, recorder->last_ticks),
                           .fields = recorder->last_field,
                           .vr_samples = recorder->vr.size(),
                           .limit_reached = recorder->limit_reached};
  for (const Poll& poll : recorder->polls)
    ++(poll.wiimote ? summary.wiimote_polls : summary.pad_polls);
  if (!WriteRecordingFiles(system, *recorder, summary, error))
    return std::nullopt;
  OSD::AddTypedMessage(OSD::MessageType::IssueReportRecording,
                       fmt::format("Issue recording stopped ({:.1f} s).", summary.seconds),
                       OSD::Duration::SHORT, OSD::Color::CYAN);
  return summary;
}

void CancelRecording()
{
  std::optional<Recorder> recorder;
  {
    std::lock_guard lock(s_mutex);
    if (!s_recorder)
      return;
    if (s_mode == Mode::Recording)
      s_mode = Mode::Idle;
    recorder = std::move(s_recorder);
    s_recorder.reset();
  }
  DeletePendingFolder(recorder->folder);
  OSD::AddTypedMessage(OSD::MessageType::IssueReportRecording, "Issue recording cancelled.",
                       OSD::Duration::SHORT, OSD::Color::CYAN);
}

bool StartPlayback(const std::string& report_folder, bool pause_at_end, std::string* error)
{
  try
  {
    Core::System& system = AgentServer::GetSystem();
    RequireRecordableGame(system);
    if (s_mode == Mode::Recording || IsRecording())
      throw AgentServer::ToolError("An issue recording is running: stop it first.");

    const std::string dir = report_folder + RECORDING_DIR;
    std::string info_text;
    if (!File::ReadFileToString(dir + "info.json", info_text))
      throw AgentServer::ToolError("The report has no recording (recording/info.json).");
    picojson::value info_value;
    const std::string parse_error = picojson::parse(info_value, info_text);
    if (!parse_error.empty() || !info_value.is<picojson::object>())
      throw AgentServer::ToolError("recording/info.json cannot be read.");
    const picojson::object& info = info_value.get<picojson::object>();
    const auto game = info.find("game_id");
    const std::string game_id =
        game != info.end() && game->second.is<std::string>() ? game->second.get<std::string>() : "";
    if (game_id != SConfig::GetInstance().GetGameID())
    {
      throw AgentServer::ToolError(fmt::format("The recording is of {}, and {} runs.", game_id,
                                               SConfig::GetInstance().GetGameID()));
    }

    Player player;
    player.pause_at_end = pause_at_end;
    std::string inputs;
    if (!File::ReadFileToString(dir + "inputs.jsonl", inputs))
      throw AgentServer::ToolError("recording/inputs.jsonl cannot be read.");
    std::istringstream lines(inputs);
    std::string line;
    size_t line_number = 0;
    while (std::getline(lines, line))
    {
      ++line_number;
      if (StripWhitespace(line).empty())
        continue;
      std::string line_error;
      const std::optional<Poll> poll = ParsePoll(line, &line_error);
      if (!poll)
      {
        throw AgentServer::ToolError(
            fmt::format("recording/inputs.jsonl line {}: {}", line_number, line_error));
      }
      (poll->wiimote ? player.wiimotes : player.pads)[poll->port].push_back(*poll);
      ++player.total;
      player.recorded_seconds = std::max(player.recorded_seconds, ToSeconds(system, poll->ticks));
    }
    if (player.total == 0)
      throw AgentServer::ToolError("The recording has no input (the game polled no controller).");

    // Paused from the load to the first poll: the n-th poll after the load gets the n-th one.
    {
      std::lock_guard lock(s_mutex);
      s_mode = Mode::Idle;
      s_player.reset();
    }
    AgentServer::PauseEmulation();
    AgentServer::LoadStateAndWait(dir + "start.sav", 30s);
    AgentServer::PauseEmulation();
    {
      std::lock_guard lock(s_mutex);
      player.start_ticks = system.GetCoreTiming().GetTicks();
      s_player = std::move(player);
      s_mode = Mode::Playing;
    }
    OSD::AddTypedMessage(OSD::MessageType::IssueReportRecording, "Playing an issue recording.",
                         OSD::Duration::SHORT, OSD::Color::CYAN);
    return true;
  }
  catch (const std::exception& e)
  {
    if (error)
      *error = e.what();
    return false;
  }
}

PlaybackStatus GetPlaybackStatus()
{
  std::lock_guard lock(s_mutex);
  PlaybackStatus status;
  if (!s_player)
    return status;
  Core::System& system = Core::System::GetInstance();
  status.playing = s_mode == Mode::Playing;
  status.finished = s_player->finished;
  status.played = s_player->played;
  status.total = s_player->total;
  status.seconds = ToSeconds(system, s_player->last_ticks);
  status.recorded_seconds = s_player->recorded_seconds;
  status.max_drift_ms = s_player->max_drift_ms;
  return status;
}

void StopPlayback()
{
  std::lock_guard lock(s_mutex);
  if (s_mode == Mode::Playing)
    s_mode = Mode::Idle;
  if (s_player)
    s_player->finished = true;
}
}  // namespace IssueReport
