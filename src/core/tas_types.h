// SPDX-FileCopyrightText: 2019-2026 DuckStation contributors
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "types.h"

/// One row of the TAS movie (per emulated frame at input poll time).
/// Analog packs match `AnalogController::GetAnalogInputBytes()` layout:
/// `(LeftY << 24) | (LeftX << 16) | (RightY << 8) | RightX` with each byte 0–255 (neutral 0x80).
struct TasFrame
{
  static constexpr u32 ANALOG_NEUTRAL_PACK = 0x80808080u;

  u16 pad0_buttons = 0;
  u16 pad1_buttons = 0;
  u32 pad0_analog = ANALOG_NEUTRAL_PACK;
  u32 pad1_analog = ANALOG_NEUTRAL_PACK;
};
