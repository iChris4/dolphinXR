// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

// Helpers shared between the agent server's tool groups (Tools/*.cpp).

#include <array>
#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <picojson.h>

#include "Common/CommonTypes.h"

namespace Common
{
struct Symbol;
}

namespace Core
{
class CPUThreadGuard;
}

namespace VR::AgentCapture
{
struct CapturedFrame;
struct DrawRecord;
}  // namespace VR::AgentCapture

namespace VR::FrameInterpolation
{
struct DiagnosticsRequest;
struct FrameDiagnostics;
}  // namespace VR::FrameInterpolation

namespace AgentServer
{
class ToolArgs;
struct ToolResult;

// ---- EmulationTools.cpp ----

// Turbo/mute runtime overrides for experiments.
void SetAgentSpeed(bool turbo, bool mute);
void RequireSavestatesAllowed();
// User/StateSaves/agent/<GameID>-<label>.sav
std::string AgentStatePath(const std::string& label);
// Loads a savestate file and waits until the load is done (the pause state is kept).
void LoadStateAndWait(const std::string& path, std::chrono::milliseconds timeout);

// ---- DrawTools.cpp ----

// A one-frame capture with a draw-ID map (and the frame interpolation's diagnostics of it when
// asked), as capture_frame ids=true. `setup` runs on the video thread at the present before the
// capture starts. Paused: steps frames until it is complete. Throws ToolError.
std::shared_ptr<const VR::AgentCapture::CapturedFrame>
CaptureFrameForReport(std::chrono::milliseconds timeout, std::function<void()> setup,
                      std::optional<VR::FrameInterpolation::DiagnosticsRequest> interpolation);
// capture_frame's summary of a capture.
std::string SummarizeCapturedFrame(const VR::AgentCapture::CapturedFrame& capture);
// get_draw's description of a captured draw: its details, the copies that made its textures,
// what frame interpolation did with it (diagnostics of the capture, or nullptr) and the override
// entries to start from.
std::string DescribeCapturedDraw(const VR::AgentCapture::CapturedFrame& capture,
                                 const VR::AgentCapture::DrawRecord& draw,
                                 const VR::FrameInterpolation::FrameDiagnostics* diagnostics);

// ---- ScreenshotTools.cpp ----

// Captures the current frame (both eyes in stereo) and appends the PNGs to `result`. Returns a
// one-line description. Throws ToolError.
std::string AppendScreenshots(ToolResult& result, u32 max_width, bool left, bool right,
                              bool alpha = false);
// The size of the last screenshot of an eye layer (0 left or mono, 1 right): what draw_at_pixel's
// x and y refer to.
std::optional<std::array<u32, 2>> GetLastScreenshotSize(u32 layer);

// ---- CodeTools.cpp ----

// Adds (or with `replace`, replaces) an Action Replay code of the running game in
// User/GameSettings/<GameID>.ini and applies the game's codes at once. `lines` are
// "XXXXXXXX YYYYYYYY" lines (encrypted lines are decrypted). Returns a status line. Throws
// ToolError.
std::string AddActionReplayCode(const std::string& name, const std::vector<std::string>& lines,
                                bool enabled, bool replace);

// ---- MemoryTools.cpp ----

// Breakpoints, tracepoints, watchpoints and JIT profiling need Dolphin's debugging mode. It is
// turned on for this session when needed (the JIT then recompiles, and runs slower), and back
// off once nothing the agent set needs it.
void EnsureDebugging();
void ReleaseDebuggingIfUnused();
// Runs the CPU thread's config callbacks now (the JIT recompiles when a debug setting changed)
// and waits for them.
void ApplyCPUThreadConfig();
// An "address" (hex) or "symbol" (function name) argument.
u32 ResolveCodeAddress(const ToolArgs& args);
// "0x80123456 (FunctionName+0x10)".
std::string DescribeAddress(u32 address);
// The symbol and offset of an address ("zz_8000b04c_+0x48"), or "" when no symbol covers it.
std::string SymbolAt(u32 address);
// An address in a structured result: {"address": number, "symbol": "..."} (no symbol: omitted).
picojson::object AddressJson(u32 address);
// "_Main.plf (REL 1)" when the address is inside a REL module the game loaded, else "".
std::string ModuleOfAddress(u32 address);
// The symbol's name without what the signature database appends after a tab (library and object
// file names).
std::string_view SymbolName(const Common::Symbol& symbol);
// Builds the symbol map from the signature database when it is empty. Returns a note or "".
std::string EnsureSymbols();

// ---- PointerTools.cpp ----

// An "address" (hex) or "path" argument: [[8067DC18]+C54]+9C or mem.chain(0x8067DC18, 0xC54,
// 0x9C), followed now. `how` gets "[[8067DC18]+C54]+9C = 8097281C" for a path. Throws ToolError
// when neither is given or the path breaks.
u32 ResolveAddressOrPath(const Core::CPUThreadGuard& guard, const ToolArgs& args, std::string* how);

// ---- ExperimentTools.cpp ----

struct ExperimentOptions
{
  // Agent savestate label to start from; empty = from the current state.
  std::string reference;
  u32 settle_frames = 10;
  u32 measure_frames = 30;
  bool turbo = true;
  bool screenshot = true;
  u32 max_width = 480;
  std::chrono::milliseconds hang_timeout{3000};
  bool reload_after = true;
  std::optional<std::array<float, 2>> look_offset;
};

struct ExperimentResult
{
  bool hung = false;
  // The call was cancelled during the run (cancel_tool): the measure is partial.
  bool cancelled = false;
  u32 xfb_copies = 0;
  double draw_calls_avg = 0;
  u32 draw_calls_min = 0;
  u32 draw_calls_max = 0;
  double prims_avg = 0;
  // Unique presented frames per VI field in the measure window: ~0.5 at 30 fps, ~1.0 at 60.
  double frames_per_field = 0;
  double seconds = 0;
  std::string screenshot_text;
  // Alerts the run raised (answered automatically), e.g. an invalid read or a failed assert.
  std::vector<std::string> alerts;
  ToolResult* images = nullptr;
};

// Loads the reference state, applies `apply` under a CPUThreadGuard, runs settle + measure
// frames (with `per_field` called on the CPU thread at each VI field when set), measures, takes a
// screenshot into `images`, then `revert`s and reloads the reference.
ExperimentResult RunExperiment(const ExperimentOptions& options,
                               const std::function<void(const Core::CPUThreadGuard&)>& apply,
                               const std::function<void(const Core::CPUThreadGuard&)>& revert,
                               const std::function<void()>& per_field, ToolResult* images);
ExperimentOptions ParseExperimentOptions(const ToolArgs& args);
std::string FormatExperimentResult(const ExperimentResult& result);
}  // namespace AgentServer
