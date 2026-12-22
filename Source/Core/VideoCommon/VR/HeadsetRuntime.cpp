// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "VideoCommon/VR/HeadsetRuntime.h"

#ifdef ENABLE_VR

#include <string>

#ifdef _WIN32
#include <windows.h>

#include <TlHelp32.h>

#include "Common/ScopeGuard.h"
#include "Common/WindowsRegistry.h"
#endif

#include "Common/StringUtil.h"

namespace VR
{
bool IsSteamVRManifest(std::string_view path)
{
  // steamxr_win64.json, in SteamVR's folder.
  return Common::CaseInsensitiveContains(path, "steamxr");
}

#ifdef _WIN32
// As the OpenXR loader finds it.
static std::string GetActiveRuntimeManifest()
{
  std::wstring path(32768, L'\0');
  const DWORD length =
      GetEnvironmentVariableW(L"XR_RUNTIME_JSON", path.data(), static_cast<DWORD>(path.size()));
  if (length > 0 && length < path.size())
  {
    path.resize(length);
    return WStringToUTF8(path);
  }
  std::string manifest;
  WindowsRegistry::ReadValue(&manifest, "SOFTWARE\\Khronos\\OpenXR\\1", "ActiveRuntime");
  return manifest;
}

static bool IsProcessRunning(const wchar_t* name)
{
  const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snapshot == INVALID_HANDLE_VALUE)
    return false;
  Common::ScopeGuard guard{[&] { CloseHandle(snapshot); }};
  PROCESSENTRY32W entry{.dwSize = sizeof(entry)};
  for (BOOL found = Process32FirstW(snapshot, &entry); found;
       found = Process32NextW(snapshot, &entry))
  {
    if (_wcsicmp(entry.szExeFile, name) == 0)
      return true;
  }
  return false;
}
#endif

bool WouldOpenXRStartSteamVR()
{
#ifdef _WIN32
  return IsSteamVRManifest(GetActiveRuntimeManifest()) && !IsProcessRunning(L"vrserver.exe");
#else
  return true;
#endif
}
}  // namespace VR

#endif  // ENABLE_VR
