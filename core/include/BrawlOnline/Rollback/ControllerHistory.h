// Copyright 2026 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "BrawlOnline/Rollback/GameplayRollback.h"

namespace Gprb::ControllerHistory
{
// CPU thread only. Frame tags refer to the end of a simulated frame.
struct Correction
{
  const PadSlots* predicted;
  PadSlots actual;
};

void Reset();
void Capture(Core::System& system, s64 frame);
// Reapply the repairs belonging to the loaded snapshot. Discard the superseded future.
bool Restore(Core::System& system, s64 frame);
// Either accept the entire correction and update the live controller state, or change nothing.
bool TryCorrect(Core::System& system, s64 first, const PadSlots& previous,
                std::span<const Correction> frames);
}  // namespace Gprb::ControllerHistory
