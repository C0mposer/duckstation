// SPDX-FileCopyrightText: 2019-2026 DuckStation contributors
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

namespace TasDeterminism {

/// True while TAS strict settings are applied (snapshot of user settings is held).
bool IsActive();

/// Call from the core thread. Saves current settings and applies deterministic overrides.
void Enter();

/// Call from the core thread. Restores settings saved in Enter().
void Exit();

} // namespace TasDeterminism
