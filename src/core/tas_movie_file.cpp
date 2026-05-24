// SPDX-FileCopyrightText: 2019-2026 DuckStation contributors
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "tas_movie_file.h"

#include "save_state_version.h"

#include "common/binary_reader_writer.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/log.h"

#include <cstring>

LOG_CHANNEL(System);

namespace TasMovieFile {
namespace {

#pragma pack(push, 1)
struct FileHeader
{
  char magic[8];
  u32 format_version;
  u32 game_serial_length;
  u32 frame_count;
  u32 anchor_state_version;
  u32 anchor_size;
};
#pragma pack(pop)

#pragma pack(push, 1)
struct TasFrameV1
{
  u16 pad0_buttons;
  u16 pad1_buttons;
};
#pragma pack(pop)

static constexpr const char MAGIC[8] = {'D', 'U', 'C', 'K', 'T', 'A', 'S', '1'};

static void AppendBytes(std::vector<u8>* w, const void* p, size_t n)
{
  const auto* const b = static_cast<const u8*>(p);
  w->insert(w->end(), b, b + n);
}

} // namespace

bool LoadFromFile(const char* path, LoadedMovie* out, Error* error)
{
  if (!out)
    return false;

  auto file = FileSystem::ReadBinaryFile(path, error);
  if (!file.has_value())
    return false;

  BinarySpanReader r(std::span<const u8>(file->data(), file->size()));

  FileHeader hdr{};
  if (!r.Read(hdr.magic, sizeof(hdr.magic)))
  {
    Error::SetStringView(error, "DuckTAS file read failed.");
    return false;
  }

  if (!r.ReadU32(&hdr.format_version) || !r.ReadU32(&hdr.game_serial_length) || !r.ReadU32(&hdr.frame_count) ||
      !r.ReadU32(&hdr.anchor_state_version) || !r.ReadU32(&hdr.anchor_size))
  {
    Error::SetStringView(error, "DuckTAS file read failed.");
    return false;
  }

  if (std::memcmp(hdr.magic, MAGIC, sizeof(MAGIC)) != 0)
  {
    Error::SetStringView(error, "Not a DuckStation TAS file (bad magic).");
    return false;
  }

  if (hdr.format_version != 1 && hdr.format_version != 2)
  {
    Error::SetStringFmt(error, "Unsupported DuckTAS format version {}.", hdr.format_version);
    return false;
  }

  if (hdr.game_serial_length > 256)
  {
    Error::SetStringView(error, "Invalid game serial length in DuckTAS file.");
    return false;
  }

  const u32 bytes_per_frame = (hdr.format_version >= 2) ? static_cast<u32>(sizeof(TasFrame)) :
                                                          static_cast<u32>(sizeof(TasFrameV1));
  const u64 need = static_cast<u64>(hdr.game_serial_length) + hdr.anchor_size +
                   (static_cast<u64>(hdr.frame_count) * bytes_per_frame);
  if (!r.CheckRemaining(static_cast<size_t>(need)))
  {
    Error::SetStringView(error, "DuckTAS file is truncated.");
    return false;
  }

  out->game_serial.resize(hdr.game_serial_length);
  if (hdr.game_serial_length && !r.Read(out->game_serial.data(), hdr.game_serial_length))
  {
    Error::SetStringView(error, "DuckTAS file read failed.");
    return false;
  }

  out->anchor_version = hdr.anchor_state_version;
  out->anchor_state.resize(hdr.anchor_size);
  if (hdr.anchor_size && !r.Read(out->anchor_state.data(), hdr.anchor_size))
  {
    Error::SetStringView(error, "DuckTAS file read failed.");
    return false;
  }

  out->frames.resize(hdr.frame_count);
  if (hdr.frame_count == 0)
  {
    // ok
  }
  else if (hdr.format_version >= 2)
  {
    if (!r.Read(out->frames.data(), hdr.frame_count * sizeof(TasFrame)))
    {
      Error::SetStringView(error, "DuckTAS file read failed.");
      return false;
    }
  }
  else
  {
    std::vector<TasFrameV1> v1(static_cast<size_t>(hdr.frame_count));
    if (!r.Read(v1.data(), hdr.frame_count * sizeof(TasFrameV1)))
    {
      Error::SetStringView(error, "DuckTAS file read failed.");
      return false;
    }
    for (u32 i = 0; i < hdr.frame_count; i++)
    {
      out->frames[static_cast<size_t>(i)].pad0_buttons = v1[static_cast<size_t>(i)].pad0_buttons;
      out->frames[static_cast<size_t>(i)].pad1_buttons = v1[static_cast<size_t>(i)].pad1_buttons;
      out->frames[static_cast<size_t>(i)].pad0_analog = TasFrame::ANALOG_NEUTRAL_PACK;
      out->frames[static_cast<size_t>(i)].pad1_analog = TasFrame::ANALOG_NEUTRAL_PACK;
    }
  }

  if (!out->anchor_state.empty() &&
      (out->anchor_version < SAVE_STATE_MINIMUM_VERSION || out->anchor_version > SAVE_STATE_VERSION))
  {
    Error::SetStringFmt(error, "DuckTAS anchor savestate version {} is not supported ({}-{}).",
                        out->anchor_version, SAVE_STATE_MINIMUM_VERSION, SAVE_STATE_VERSION);
    return false;
  }

  return true;
}

bool SaveToFile(const char* path, const LoadedMovie& in, Error* error)
{
  constexpr u32 kSaveFormatVersion = 2;

  std::vector<u8> w;
  w.reserve(sizeof(FileHeader) + in.game_serial.size() + in.anchor_state.size() +
            in.frames.size() * sizeof(TasFrame));

  FileHeader hdr{};
  std::memcpy(hdr.magic, MAGIC, sizeof(MAGIC));
  hdr.format_version = kSaveFormatVersion;
  hdr.game_serial_length = static_cast<u32>(in.game_serial.size());
  hdr.frame_count = static_cast<u32>(in.frames.size());
  hdr.anchor_state_version = in.anchor_state.empty() ? 0u : in.anchor_version;
  hdr.anchor_size = static_cast<u32>(in.anchor_state.size());

  AppendBytes(&w, &hdr, sizeof(hdr));
  if (!in.game_serial.empty())
    AppendBytes(&w, in.game_serial.data(), in.game_serial.size());
  if (!in.anchor_state.empty())
    AppendBytes(&w, in.anchor_state.data(), in.anchor_state.size());
  if (!in.frames.empty())
    AppendBytes(&w, in.frames.data(), in.frames.size() * sizeof(TasFrame));

  return FileSystem::WriteBinaryFile(path, w.data(), w.size(), error);
}

} // namespace TasMovieFile
