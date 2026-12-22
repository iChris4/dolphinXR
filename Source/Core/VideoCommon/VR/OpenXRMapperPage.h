// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#ifdef ENABLE_VR

#include <functional>
#include <memory>

#include "VideoCommon/VR/OpenXRUtilityPage.h"
#include "VideoCommon/VR/OpenXRUtilitySession.h"

namespace VR
{
// The controller mapper: binds the inputs of the VR controllers to an emulated controller or to
// the hotkeys. The bindings are staged; `publish` receives them before the page's result becomes
// ApplyPending.
std::unique_ptr<OpenXRUtilityPage>
CreateOpenXRMapperPage(OpenXRUtilitySessionTarget target,
                       std::function<void(OpenXRPendingBindings)> publish);
}  // namespace VR

#endif  // ENABLE_VR
