// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "types.h"

namespace CPU {

void LogExceptionReport(u32 cause_bits, u32 epc, u32 vector);

} // namespace CPU
