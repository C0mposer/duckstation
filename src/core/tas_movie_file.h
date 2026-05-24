// SPDX-FileCopyrightText: 2019-2026 DuckStation contributors
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "tas_types.h"

#include <string>
#include <vector>

class Error;

namespace TasMovieFile {

struct LoadedMovie
{
  std::string game_serial;
  std::vector<TasFrame> frames;
  std::vector<u8> anchor_state;
  u32 anchor_version = 0;
};

bool LoadFromFile(const char* path, LoadedMovie* out, Error* error);
bool SaveToFile(const char* path, const LoadedMovie& in, Error* error);

} // namespace TasMovieFile
