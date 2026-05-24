// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "gpu_texture_debugger.h"

#include "gpu.h"
#include "gpu_backend.h"
#include "gpu_helpers.h"
#include "gpu_hw.h"
#include "system.h"
#include "video_thread_commands.h"

#include "common/bitutils.h"
#include "common/error.h"
#include "common/log.h"
#include "common/file_system.h"
#include "common/hash_combine.h"
#include "common/path.h"
#include "common/string_util.h"

#include "fmt/format.h"

#if defined(_WIN32)
#include "common/windows_headers.h"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace GPUTextureDebugger {

// Screen-pick diagnostics: INFO_LOG (visible at default log level when a log sink exists). On Windows we also mirror
// to OutputDebugString so Visual Studio / DebugView show lines without enabling Log To Window / console / file.
LOG_CHANNEL(GPU);

ALWAYS_INLINE_RELEASE static void EmitTextureScreenPickTrace(const std::string& text)
{
  INFO_LOG("{}", text);
#if defined(_WIN32)
  const std::wstring w = StringUtil::UTF8StringToWideString(std::string("[TextureScreenPick] ").append(text).append("\n"));
  if (!w.empty())
    OutputDebugStringW(w.c_str());
#endif
}

struct TrackKey
{
  u8 page = 0;
  GPUTextureMode mode = GPUTextureMode::Direct16Bit;
  u16 palette_bits = 0;
  u16 uv_left = 0;
  u16 uv_top = 0;
  u16 uv_right = 0;
  u16 uv_bottom = 0;

  ALWAYS_INLINE bool operator==(const TrackKey& rhs) const
  {
    return (page == rhs.page && mode == rhs.mode && palette_bits == rhs.palette_bits && uv_left == rhs.uv_left &&
            uv_top == rhs.uv_top && uv_right == rhs.uv_right && uv_bottom == rhs.uv_bottom);
  }
};

struct TrackKeyHash
{
  size_t operator()(const TrackKey& key) const
  {
    size_t hash = 0;
    hash_combine(hash, key.page, static_cast<u8>(key.mode), key.palette_bits, key.uv_left, key.uv_top, key.uv_right,
                 key.uv_bottom);
    return hash;
  }
};

namespace {

constexpr size_t VRAM_WORD_COUNT = static_cast<size_t>(VRAM_WIDTH) * static_cast<size_t>(VRAM_HEIGHT);

#pragma pack(push, 1)
struct BmpFileHeader
{
  u16 bfType = 0x4D42;
  u32 bfSize = 0;
  u16 bfReserved1 = 0;
  u16 bfReserved2 = 0;
  u32 bfOffBits = 0;
};

struct BmpInfoHeader
{
  u32 biSize = 40;
  s32 biWidth = 0;
  s32 biHeight = 0;
  u16 biPlanes = 1;
  u16 biBitCount = 0;
  u32 biCompression = 0;
  u32 biSizeImage = 0;
  s32 biXPelsPerMeter = 2835;
  s32 biYPelsPerMeter = 2835;
  u32 biClrUsed = 0;
  u32 biClrImportant = 0;
};
#pragma pack(pop)

struct State
{
  std::mutex mutex;
  std::atomic<bool> capture_enabled = false;
  std::atomic<bool> capture_paused = false;
  std::atomic<bool> vram_viewer_enabled = false;

  u64 next_id = 1;
  std::vector<TextureRecord> records;
  std::unordered_map<TrackKey, size_t, TrackKeyHash> dedup;
  std::vector<size_t> pending_refresh_indices;
  bool refresh_all_records = false;

  u32 vram_snapshot_frame = 0;
  std::vector<u16> vram_words;
  std::vector<u8> read_heatmap;
  std::vector<u8> write_heatmap;
};

State s_state;

ALWAYS_INLINE TextureDepth ModeToDepth(const GPUTextureMode mode)
{
  switch (mode)
  {
    case GPUTextureMode::Palette4Bit:
      return TextureDepth::Bpp4;
    case GPUTextureMode::Palette8Bit:
      return TextureDepth::Bpp8;
    default:
      return TextureDepth::Bpp16;
  }
}

ALWAYS_INLINE u32 DepthPaletteSize(const TextureDepth depth)
{
  return (depth == TextureDepth::Bpp4) ? 16u : ((depth == TextureDepth::Bpp8) ? 256u : 0u);
}

ALWAYS_INLINE void IncrementHeatmapValue(std::vector<u8>& heatmap, const size_t index)
{
  u8& cell = heatmap[index];
  if (cell != std::numeric_limits<u8>::max())
    cell++;
}

void EnsureVRAMWordsInitializedLocked(State& state)
{
  if (state.vram_words.size() != VRAM_WORD_COUNT)
    state.vram_words.assign(g_vram, g_vram + VRAM_WORD_COUNT);
}

ALWAYS_INLINE u16 ReadVRAMWordLocked(State& state, const int x, const int y)
{
  if (x < 0 || y < 0 || x >= VRAM_WIDTH || y >= VRAM_HEIGHT)
    return 0;

  // Always sample the live host shadow VRAM. Cached state.vram_words is only refreshed on snapshot
  // (CopyVRAMToSnapshotLocked) and can lag behind g_vram after CPU uploads (WriteVRAM) or GPU readback.
  (void)state;
  return g_vram[(static_cast<size_t>(y) * VRAM_WIDTH) + static_cast<size_t>(x)];
}

void WriteRGBA(std::vector<u8>& out_rgba, const int x, const int y, const int width, const u16 color)
{
  const size_t offset = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
  const u32 rgba = VRAMRGBA5551ToRGBA8888(color);
  out_rgba[offset + 0] = static_cast<u8>(rgba & 0xFF);
  out_rgba[offset + 1] = static_cast<u8>((rgba >> 8) & 0xFF);
  out_rgba[offset + 2] = static_cast<u8>((rgba >> 16) & 0xFF);
  // Qt previews treat A=0 as fully transparent (invisible/black). PSX STP=0 maps to A=0 in VRAMRGBA5551ToRGBA8888;
  // force opaque previews like PCSX-Redux does for GL thumbnails.
  out_rgba[offset + 3] = 255;
}

GSVector4i GetRecordPaletteRect(const TextureRecord& record)
{
  const u32 palette_width = DepthPaletteSize(record.depth);
  if (palette_width == 0)
    return GPU_HW::INVALID_RECT;

  return GSVector4i::cxpr(record.clut_x, record.clut_y, record.clut_x + palette_width, record.clut_y + 1);
}

void ComputeRecordVRAMRect(TextureRecord* record)
{
  const u32 x_shift = (record->depth == TextureDepth::Bpp4) ? 2u : ((record->depth == TextureDepth::Bpp8) ? 1u : 0u);
  record->vram_left = static_cast<u16>(record->texture_base_x + (record->uv_left >> x_shift));
  record->vram_top = static_cast<u16>(record->texture_base_y + record->uv_top);
  record->vram_right = static_cast<u16>(record->texture_base_x + (record->uv_right >> x_shift));
  record->vram_bottom = static_cast<u16>(record->texture_base_y + record->uv_bottom);
}

void DecodeRecordPixelsLocked(State& state, TextureRecord* record)
{
  const int width = static_cast<int>(record->uv_right - record->uv_left + 1);
  const int height = static_cast<int>(record->uv_bottom - record->uv_top + 1);
  if (width <= 0 || height <= 0)
  {
    record->rgba.clear();
    return;
  }

  record->rgba.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);

  for (int py = 0; py < height; py++)
  {
    for (int px = 0; px < width; px++)
    {
      const int tex_u = static_cast<int>(record->uv_left) + px;
      const int tex_v = static_cast<int>(record->uv_top) + py;
      const int vram_y = static_cast<int>(record->texture_base_y) + tex_v;

      if (record->depth == TextureDepth::Bpp16)
      {
        const int vram_x = static_cast<int>(record->texture_base_x) + tex_u;
        WriteRGBA(record->rgba, px, py, width, ReadVRAMWordLocked(state, vram_x, vram_y));
      }
      else if (record->depth == TextureDepth::Bpp8)
      {
        const int vram_x = static_cast<int>(record->texture_base_x) + (tex_u >> 1);
        const u16 word = ReadVRAMWordLocked(state, vram_x, vram_y);
        const u8 index = (tex_u & 1) ? static_cast<u8>(word >> 8) : static_cast<u8>(word & 0xFF);
        WriteRGBA(record->rgba, px, py, width,
                  ReadVRAMWordLocked(state, static_cast<int>(record->clut_x) + index, record->clut_y));
      }
      else
      {
        const int vram_x = static_cast<int>(record->texture_base_x) + (tex_u >> 2);
        const u16 word = ReadVRAMWordLocked(state, vram_x, vram_y);
        const u8 shift = static_cast<u8>((tex_u & 3) * 4);
        const u8 index = static_cast<u8>((word >> shift) & 0x0F);
        WriteRGBA(record->rgba, px, py, width,
                  ReadVRAMWordLocked(state, static_cast<int>(record->clut_x) + index, record->clut_y));
      }
    }
  }
}

void CopyVRAMToSnapshotLocked(State& state)
{
  state.vram_words.assign(g_vram, g_vram + VRAM_WORD_COUNT);
  state.vram_snapshot_frame = System::GetFrameNumber();
}

void RefreshPendingRecordsLocked(State& state)
{
  if (state.records.empty())
  {
    state.pending_refresh_indices.clear();
    state.refresh_all_records = false;
    return;
  }

  if (state.refresh_all_records)
  {
    for (TextureRecord& record : state.records)
      DecodeRecordPixelsLocked(state, &record);

    state.refresh_all_records = false;
    state.pending_refresh_indices.clear();
    return;
  }

  if (state.pending_refresh_indices.empty())
    return;

  std::sort(state.pending_refresh_indices.begin(), state.pending_refresh_indices.end());
  state.pending_refresh_indices.erase(std::unique(state.pending_refresh_indices.begin(), state.pending_refresh_indices.end()),
                                      state.pending_refresh_indices.end());

  for (const size_t index : state.pending_refresh_indices)
  {
    if (index < state.records.size())
      DecodeRecordPixelsLocked(state, &state.records[index]);
  }

  state.pending_refresh_indices.clear();
}

ALWAYS_INLINE bool RectIntersects(const GSVector4i& a, const GSVector4i& b)
{
  return (!a.eq(GPU_HW::INVALID_RECT) && !b.eq(GPU_HW::INVALID_RECT) && a.rintersects(b));
}

void QueueOverlappingRecordRefreshLocked(State& state, const GSVector4i& rect)
{
  if (rect.eq(GPU_HW::INVALID_RECT))
    return;

  for (size_t i = 0; i < state.records.size(); i++)
  {
    const TextureRecord& record = state.records[i];
    const GSVector4i record_rect =
      GSVector4i::cxpr(record.vram_left, record.vram_top, record.vram_right + 1, record.vram_bottom + 1);
    const GSVector4i palette_rect = GetRecordPaletteRect(record);
    if (RectIntersects(record_rect, rect) || RectIntersects(palette_rect, rect))
      state.pending_refresh_indices.push_back(i);
  }
}

void RefreshOverlappingRecordsLocked(State& state, const GSVector4i& rect)
{
  if (rect.eq(GPU_HW::INVALID_RECT))
    return;

  for (TextureRecord& record : state.records)
  {
    const GSVector4i record_rect =
      GSVector4i::cxpr(record.vram_left, record.vram_top, record.vram_right + 1, record.vram_bottom + 1);
    const GSVector4i palette_rect = GetRecordPaletteRect(record);
    if (RectIntersects(record_rect, rect) || RectIntersects(palette_rect, rect))
      DecodeRecordPixelsLocked(state, &record);
  }
}

void IncrementHeatmapRect(std::vector<u8>& heatmap, const GSVector4i& rect)
{
  const GSVector4i clamped = rect.rintersect(GPU_HW::VRAM_SIZE_RECT);
  if (clamped.rempty())
    return;

  if (heatmap.empty())
    heatmap.resize(VRAM_WORD_COUNT);

  for (int y = clamped.top; y < clamped.bottom; y++)
  {
    const size_t row_offset = static_cast<size_t>(y) * VRAM_WIDTH;
    for (int x = clamped.left; x < clamped.right; x++)
      IncrementHeatmapValue(heatmap, row_offset + static_cast<size_t>(x));
  }
}

void IncrementReadHeatmapForRecordLocked(State& state, const TextureRecord& record)
{
  IncrementHeatmapRect(state.read_heatmap,
                       GSVector4i::cxpr(record.vram_left, record.vram_top, record.vram_right + 1, record.vram_bottom + 1));

  const GSVector4i palette_rect = GetRecordPaletteRect(record);
  if (!palette_rect.eq(GPU_HW::INVALID_RECT))
    IncrementHeatmapRect(state.read_heatmap, palette_rect);
}

std::optional<size_t> FindRecordIndexLocked(State& state, const u64 id)
{
  for (size_t i = 0; i < state.records.size(); i++)
  {
    if (state.records[i].id == id)
      return i;
  }

  return std::nullopt;
}

int NearestPaletteIndex(const u16 color, const std::vector<u16>& palette)
{
  const int cr = static_cast<int>(color & 31u);
  const int cg = static_cast<int>((color >> 5) & 31u);
  const int cb = static_cast<int>((color >> 10) & 31u);

  int best_index = 0;
  int best_distance = std::numeric_limits<int>::max();

  for (size_t i = 0; i < palette.size(); i++)
  {
    const u16 candidate = palette[i];
    const int dr = cr - static_cast<int>(candidate & 31u);
    const int dg = cg - static_cast<int>((candidate >> 5) & 31u);
    const int db = cb - static_cast<int>((candidate >> 10) & 31u);
    const int distance = (dr * dr) + (dg * dg) + (db * db);
    if (distance < best_distance)
    {
      best_distance = distance;
      best_index = static_cast<int>(i);
    }
  }

  return best_index;
}

u16 RGBABytesTo1555(const u8* rgba)
{
  // PSX "superblack": RGB 0,0,0 with STP=0 is fully transparent (VRAM word 0x0000). Match BMP import
  // (apply_rgb0_transparency) and common editor expectations — opaque black uses a non-zero RGB nibble (0x8000).
  if (rgba[0] == 0 && rgba[1] == 0 && rgba[2] == 0)
    return 0;

  const u32 packed = ZeroExtend32(rgba[0]) | (ZeroExtend32(rgba[1]) << 8) | (ZeroExtend32(rgba[2]) << 16) |
                     ((rgba[3] >= 128u) ? 0x01000000u : 0u);
  return VRAMRGBA8888ToRGBA5551(packed);
}

std::vector<u16> BuildQuantizedPalette(const std::span<const u8> rgba, const u32 palette_size)
{
  std::unordered_map<u16, int> frequency;
  for (size_t offset = 0; offset + 3 < rgba.size(); offset += 4)
    frequency[RGBABytesTo1555(&rgba[offset])]++;

  std::vector<std::pair<u16, int>> ordered_colors(frequency.begin(), frequency.end());
  std::sort(ordered_colors.begin(), ordered_colors.end(),
            [](const auto& lhs, const auto& rhs) { return lhs.second > rhs.second; });

  std::vector<u16> palette;
  palette.reserve(palette_size);
  for (size_t i = 0; i < ordered_colors.size() && i < palette_size; i++)
    palette.push_back(ordered_colors[i].first);

  while (palette.size() < palette_size)
    palette.push_back(0);

  return palette;
}

bool GetRecordLocked(State& state, const u64 id, TextureRecord* out_record, size_t* out_index = nullptr)
{
  const std::optional<size_t> record_index = FindRecordIndexLocked(state, id);
  if (!record_index.has_value())
    return false;

  if (out_index)
    *out_index = record_index.value();
  if (out_record)
    *out_record = state.records[record_index.value()];
  return true;
}

bool WriteTextureRawPackageLocked(State& state, const TextureRecord& record, const std::vector<u8>* rgba_override,
                                  const std::string& chosen_path, Error* error)
{
  namespace fs = std::filesystem;

  fs::path chosen(chosen_path);
  std::string stem = chosen.stem().string();
  if (stem.empty())
    stem = "texture_export";

  fs::path dir = chosen.has_parent_path() ? chosen.parent_path() : fs::current_path();
  const fs::path out_dir = dir / stem;

  std::error_code ec;
  fs::create_directories(out_dir, ec);
  if (ec)
  {
    Error::SetStringFmt(error, "Failed to create directory '{}': {}", out_dir.string(), ec.message());
    return false;
  }

  const fs::path tex_path = out_dir / "tex.bin";
  const fs::path clut_path = out_dir / "clut.bin";
  const fs::path info_path = out_dir / "info.txt";

  const int width = static_cast<int>(record.uv_right - record.uv_left + 1);
  const int height = static_cast<int>(record.uv_bottom - record.uv_top + 1);
  if (width <= 0 || height <= 0)
  {
    Error::SetStringView(error, "Tracked texture has invalid dimensions.");
    return false;
  }

  EnsureVRAMWordsInitializedLocked(state);
  const bool use_override = (rgba_override && rgba_override->size() == static_cast<size_t>(width * height * 4));
  const std::span<const u8> rgba_span = use_override ? std::span<const u8>(*rgba_override) : std::span<const u8>();

  std::vector<u16> tex_data;
  std::vector<u16> clut_data;

  int tex_rect_x = 0;
  int tex_rect_y = record.texture_base_y + record.uv_top;
  int tex_rect_w = 0;
  const int tex_rect_h = height;

  if (record.depth == TextureDepth::Bpp16)
  {
    tex_rect_x = record.texture_base_x + record.uv_left;
    tex_rect_w = width;
    tex_data.reserve(static_cast<size_t>(width) * static_cast<size_t>(height));

    for (int py = 0; py < height; py++)
    {
      for (int px = 0; px < width; px++)
      {
        if (use_override)
        {
          const size_t rgba_offset = (static_cast<size_t>(py) * static_cast<size_t>(width) + static_cast<size_t>(px)) * 4;
          tex_data.push_back(RGBABytesTo1555(&rgba_span[rgba_offset]));
        }
        else
        {
          tex_data.push_back(ReadVRAMWordLocked(state, record.texture_base_x + record.uv_left + px,
                                                record.texture_base_y + record.uv_top + py));
        }
      }
    }
  }
  else
  {
    const bool is_8bpp = (record.depth == TextureDepth::Bpp8);
    const int x_shift = is_8bpp ? 1 : 2;
    const int vram_left = record.texture_base_x + (record.uv_left >> x_shift);
    const int vram_right = record.texture_base_x + (record.uv_right >> x_shift);
    tex_rect_x = vram_left;
    tex_rect_w = vram_right - vram_left + 1;

    const u32 palette_size = DepthPaletteSize(record.depth);
    if (use_override)
    {
      clut_data = BuildQuantizedPalette(rgba_span, palette_size);

      for (int py = 0; py < height; py++)
      {
        std::vector<u16> row_words(static_cast<size_t>(tex_rect_w), 0);
        for (int px = 0; px < width; px++)
        {
          const size_t rgba_offset = (static_cast<size_t>(py) * static_cast<size_t>(width) + static_cast<size_t>(px)) * 4;
          const u16 color = RGBABytesTo1555(&rgba_span[rgba_offset]);
          const int palette_index = NearestPaletteIndex(color, clut_data);
          const int tex_u = record.uv_left + px;

          if (is_8bpp)
          {
            const int word_index = ((tex_u >> 1) - (record.uv_left >> 1));
            u16& word = row_words[static_cast<size_t>(word_index)];
            if (tex_u & 1)
              word = static_cast<u16>((word & 0x00FFu) | (static_cast<u16>(palette_index) << 8));
            else
              word = static_cast<u16>((word & 0xFF00u) | static_cast<u16>(palette_index));
          }
          else
          {
            const int word_index = ((tex_u >> 2) - (record.uv_left >> 2));
            u16& word = row_words[static_cast<size_t>(word_index)];
            const int shift = (tex_u & 3) * 4;
            word = static_cast<u16>((word & ~(0xFu << shift)) | ((palette_index & 0xFu) << shift));
          }
        }

        tex_data.insert(tex_data.end(), row_words.begin(), row_words.end());
      }
    }
    else
    {
      tex_data.reserve(static_cast<size_t>(tex_rect_w) * static_cast<size_t>(height));
      for (int py = 0; py < height; py++)
      {
        const int vram_y = record.texture_base_y + record.uv_top + py;
        for (int vx = vram_left; vx <= vram_right; vx++)
          tex_data.push_back(ReadVRAMWordLocked(state, vx, vram_y));
      }

      clut_data.reserve(palette_size);
      for (u32 i = 0; i < palette_size; i++)
        clut_data.push_back(ReadVRAMWordLocked(state, record.clut_x + static_cast<int>(i), record.clut_y));
    }
  }

  {
    std::ofstream tex_out(tex_path, std::ios::binary);
    if (!tex_out)
    {
      Error::SetStringFmt(error, "Failed to open '{}' for writing.", tex_path.string());
      return false;
    }

    tex_out.write(reinterpret_cast<const char*>(tex_data.data()),
                  static_cast<std::streamsize>(tex_data.size() * sizeof(u16)));
    if (!tex_out)
    {
      Error::SetStringFmt(error, "Failed to write '{}'.", tex_path.string());
      return false;
    }
  }

  if (!clut_data.empty())
  {
    std::ofstream clut_out(clut_path, std::ios::binary);
    if (!clut_out)
    {
      Error::SetStringFmt(error, "Failed to open '{}' for writing.", clut_path.string());
      return false;
    }

    clut_out.write(reinterpret_cast<const char*>(clut_data.data()),
                   static_cast<std::streamsize>(clut_data.size() * sizeof(u16)));
    if (!clut_out)
    {
      Error::SetStringFmt(error, "Failed to write '{}'.", clut_path.string());
      return false;
    }
  }

  {
    std::ofstream info_out(info_path, std::ios::binary);
    if (!info_out)
    {
      Error::SetStringFmt(error, "Failed to open '{}' for writing.", info_path.string());
      return false;
    }

    const char* const depth_str = (record.depth == TextureDepth::Bpp4)   ? "4bpp"
                                  : (record.depth == TextureDepth::Bpp8) ? "8bpp"
                                                                          : "16bpp";

    info_out << "Texture Export Package\n";
    info_out << "======================\n\n";
    info_out << "Files:\n";
    info_out << "- tex.bin  (" << (tex_data.size() * sizeof(u16)) << " bytes)\n";
    if (clut_data.empty())
      info_out << "- clut.bin (not generated for 16bpp)\n";
    else
      info_out << "- clut.bin (" << (clut_data.size() * sizeof(u16)) << " bytes)\n";
    info_out << "- info.txt\n\n";
    info_out << "Texture metadata:\n";
    info_out << "- id: " << record.id << "\n";
    info_out << "- depth: " << depth_str << "\n";
    info_out << "- pixel width,height: " << width << "," << height << "\n";
    info_out << "- uv min,max: " << record.uv_left << "," << record.uv_top << " -> " << record.uv_right << ","
             << record.uv_bottom << "\n";
    info_out << "- tpage base x,y: " << record.texture_base_x << "," << record.texture_base_y << "\n";
    info_out << "- clut x,y: " << record.clut_x << "," << record.clut_y << "\n\n";
    info_out << "LoadImage RECT suggestions:\n";
    info_out << "- tex RECT x,y,w,h: " << tex_rect_x << "," << tex_rect_y << "," << tex_rect_w << "," << tex_rect_h
             << "\n";
    if (!clut_data.empty())
      info_out << "- clut RECT x,y,w,h: " << record.clut_x << "," << record.clut_y << "," << clut_data.size()
               << ",1\n";
    info_out << "\nNotes:\n";
    info_out << "- Data is little-endian 16-bit words as laid out in VRAM.\n";
    info_out << "- tex RECT is in 16-bit VRAM words (PSX LoadImage units), not pixels.\n";
    info_out << "- For 4/8bpp textures, upload tex.bin then clut.bin.\n";
    if (!info_out)
    {
      Error::SetStringFmt(error, "Failed to write '{}'.", info_path.string());
      return false;
    }
  }

  return true;
}

bool WriteTextureBMPLocked(State& state, const TextureRecord& record, const std::vector<u8>* rgba_override,
                           const std::string& path, Error* error)
{
  const int width = static_cast<int>(record.uv_right - record.uv_left + 1);
  const int height = static_cast<int>(record.uv_bottom - record.uv_top + 1);
  if (width <= 0 || height <= 0)
  {
    Error::SetStringView(error, "Tracked texture has invalid dimensions.");
    return false;
  }

  const bool use_override = (rgba_override && rgba_override->size() == static_cast<size_t>(width * height * 4));
  if (!use_override && record.rgba.size() != static_cast<size_t>(width * height * 4))
  {
    Error::SetStringView(error, "Tracked texture preview buffer is invalid.");
    return false;
  }

  const std::span<const u8> rgba_span = use_override ? std::span<const u8>(*rgba_override) : std::span<const u8>(record.rgba);

  std::ofstream out(path, std::ios::binary);
  if (!out)
  {
    Error::SetStringFmt(error, "Failed to open '{}' for writing.", path);
    return false;
  }

  EnsureVRAMWordsInitializedLocked(state);

  if (record.depth == TextureDepth::Bpp16)
  {
    BmpFileHeader file_header;
    BmpInfoHeader info_header;
    info_header.biWidth = width;
    info_header.biHeight = height;
    info_header.biBitCount = 32;
    info_header.biSizeImage = static_cast<u32>(width * height * 4);
    file_header.bfOffBits = sizeof(BmpFileHeader) + sizeof(BmpInfoHeader);
    file_header.bfSize = file_header.bfOffBits + info_header.biSizeImage;

    out.write(reinterpret_cast<const char*>(&file_header), sizeof(file_header));
    out.write(reinterpret_cast<const char*>(&info_header), sizeof(info_header));

    std::vector<u8> row(static_cast<size_t>(width) * 4);
    for (int y = height - 1; y >= 0; y--)
    {
      const u8* const src = &rgba_span[static_cast<size_t>(y) * static_cast<size_t>(width) * 4];
      for (int x = 0; x < width; x++)
      {
        const size_t offset = static_cast<size_t>(x) * 4;
        row[offset + 0] = src[offset + 2];
        row[offset + 1] = src[offset + 1];
        row[offset + 2] = src[offset + 0];
        const bool transparent_black = (src[offset + 0] == 0 && src[offset + 1] == 0 && src[offset + 2] == 0 &&
                                        src[offset + 3] == 0);
        row[offset + 3] = transparent_black ? 0u : 255u;
      }

      out.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
    }

    if (!out)
    {
      Error::SetStringFmt(error, "Failed to write '{}'.", path);
      return false;
    }

    return true;
  }

  const u32 palette_size = DepthPaletteSize(record.depth);
  std::vector<u16> palette;
  if (use_override)
    palette = BuildQuantizedPalette(rgba_span, palette_size);
  else
  {
    palette.reserve(palette_size);
    for (u32 i = 0; i < palette_size; i++)
      palette.push_back(ReadVRAMWordLocked(state, record.clut_x + static_cast<int>(i), record.clut_y));
  }

  std::vector<u8> palette_quad(static_cast<size_t>(palette_size) * 4);
  for (u32 i = 0; i < palette_size; i++)
  {
    const u32 rgba = VRAMRGBA5551ToRGBA8888(palette[i]);
    palette_quad[(static_cast<size_t>(i) * 4) + 0] = static_cast<u8>((rgba >> 16) & 0xFF);
    palette_quad[(static_cast<size_t>(i) * 4) + 1] = static_cast<u8>((rgba >> 8) & 0xFF);
    palette_quad[(static_cast<size_t>(i) * 4) + 2] = static_cast<u8>(rgba & 0xFF);
    const bool transparent_black = ((rgba & 0xFFFFFFu) == 0u && ((rgba >> 24) & 0xFFu) == 0u);
    palette_quad[(static_cast<size_t>(i) * 4) + 3] = transparent_black ? 0u : 255u;
  }

  BmpFileHeader file_header;
  BmpInfoHeader info_header;
  info_header.biWidth = width;
  info_header.biHeight = height;
  info_header.biBitCount = (record.depth == TextureDepth::Bpp4) ? 4 : 8;
  info_header.biClrUsed = palette_size;

  const int bits_per_pixel = info_header.biBitCount;
  const int row_stride = ((width * bits_per_pixel + 31) / 32) * 4;
  info_header.biSizeImage = static_cast<u32>(row_stride * height);
  file_header.bfOffBits = sizeof(BmpFileHeader) + sizeof(BmpInfoHeader) + static_cast<u32>(palette_quad.size());
  file_header.bfSize = file_header.bfOffBits + info_header.biSizeImage;

  out.write(reinterpret_cast<const char*>(&file_header), sizeof(file_header));
  out.write(reinterpret_cast<const char*>(&info_header), sizeof(info_header));
  out.write(reinterpret_cast<const char*>(palette_quad.data()), static_cast<std::streamsize>(palette_quad.size()));

  std::vector<u8> packed_row(static_cast<size_t>(row_stride), 0);
  for (int y = height - 1; y >= 0; y--)
  {
    std::fill(packed_row.begin(), packed_row.end(), 0);
    for (int x = 0; x < width; x++)
    {
      const size_t rgba_offset = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
      const u16 color = RGBABytesTo1555(&rgba_span[rgba_offset]);
      const int palette_index = NearestPaletteIndex(color, palette);
      if (bits_per_pixel == 8)
      {
        packed_row[static_cast<size_t>(x)] = static_cast<u8>(palette_index);
      }
      else
      {
        const size_t byte_index = static_cast<size_t>(x >> 1);
        const u8 nibble = static_cast<u8>(palette_index & 0x0F);
        if ((x & 1) == 0)
          packed_row[byte_index] = static_cast<u8>(packed_row[byte_index] | (nibble << 4));
        else
          packed_row[byte_index] = static_cast<u8>(packed_row[byte_index] | nibble);
      }
    }

    out.write(reinterpret_cast<const char*>(packed_row.data()), row_stride);
  }

  if (!out)
  {
    Error::SetStringFmt(error, "Failed to write '{}'.", path);
    return false;
  }

  return true;
}

bool DecodeImportedBMP(const TextureRecord& record, const std::string& path, std::vector<u8>* out_rgba, Error* error)
{
  std::ifstream in(path, std::ios::binary);
  if (!in)
  {
    Error::SetStringFmt(error, "Failed to open '{}'.", path);
    return false;
  }

  std::vector<u8> data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  if (data.size() < 54)
  {
    Error::SetStringView(error, "BMP is too small.");
    return false;
  }

  const auto read_u16 = [&data](const size_t offset) -> u16 {
    return static_cast<u16>(data[offset]) | (static_cast<u16>(data[offset + 1]) << 8);
  };
  const auto read_u32 = [&data](const size_t offset) -> u32 {
    return static_cast<u32>(data[offset]) | (static_cast<u32>(data[offset + 1]) << 8) |
           (static_cast<u32>(data[offset + 2]) << 16) | (static_cast<u32>(data[offset + 3]) << 24);
  };

  if (read_u16(0) != 0x4D42)
  {
    Error::SetStringView(error, "File is not a BMP.");
    return false;
  }

  const u32 data_offset = read_u32(10);
  const u32 info_header_size = read_u32(14);
  if (info_header_size < 40 || data.size() < (14 + info_header_size))
  {
    Error::SetStringView(error, "Unsupported BMP header.");
    return false;
  }

  const s32 bmp_width = static_cast<s32>(read_u32(18));
  const s32 bmp_height_signed = static_cast<s32>(read_u32(22));
  const u16 bit_count = read_u16(28);
  const int width = static_cast<int>(record.uv_right - record.uv_left + 1);
  const int height = static_cast<int>(record.uv_bottom - record.uv_top + 1);
  const int bmp_height = (bmp_height_signed < 0) ? -bmp_height_signed : bmp_height_signed;
  const bool top_down = (bmp_height_signed < 0);

  if (bmp_width != width || bmp_height != height)
  {
    Error::SetStringFmt(error, "BMP dimensions do not match tracked texture (expected {}x{}, got {}x{}).", width,
                        height, bmp_width, bmp_height);
    return false;
  }

  if (record.depth == TextureDepth::Bpp16 && bit_count != 32 && bit_count != 24)
  {
    Error::SetStringFmt(
      error,
      "16-bit PSX textures require a 24-bit or 32-bit uncompressed BMP (this file is {}-bit). "
      "4-bit and 8-bit BMP are only valid for indexed textures.",
      bit_count);
    return false;
  }

  out_rgba->assign(static_cast<size_t>(width) * static_cast<size_t>(height) * 4, 0);

  const auto apply_rgb0_transparency = [](u8* rgba) {
    if (rgba[0] == 0 && rgba[1] == 0 && rgba[2] == 0)
      rgba[3] = 0;
  };

  if (bit_count == 32 && record.depth == TextureDepth::Bpp16)
  {
    if ((data_offset + (static_cast<size_t>(width) * 4 * static_cast<size_t>(height))) > data.size())
    {
      Error::SetStringView(error, "BMP pixel data is truncated.");
      return false;
    }

    bool any_alpha = false;
    for (int y = 0; y < height && !any_alpha; y++)
    {
      const int src_y = top_down ? y : (height - 1 - y);
      const u8* const row = &data[data_offset + (static_cast<size_t>(src_y) * static_cast<size_t>(width) * 4)];
      for (int x = 0; x < width; x++)
      {
        if (row[(static_cast<size_t>(x) * 4) + 3] != 0)
        {
          any_alpha = true;
          break;
        }
      }
    }

    for (int y = 0; y < height; y++)
    {
      const int src_y = top_down ? y : (height - 1 - y);
      const u8* const row = &data[data_offset + (static_cast<size_t>(src_y) * static_cast<size_t>(width) * 4)];
      for (int x = 0; x < width; x++)
      {
        const size_t src_offset = static_cast<size_t>(x) * 4;
        const size_t dst_offset = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
        (*out_rgba)[dst_offset + 0] = row[src_offset + 2];
        (*out_rgba)[dst_offset + 1] = row[src_offset + 1];
        (*out_rgba)[dst_offset + 2] = row[src_offset + 0];
        u8 alpha = row[src_offset + 3];
        if (!any_alpha)
          alpha = 255;
        else if (alpha == 0 && (row[src_offset + 0] != 0 || row[src_offset + 1] != 0 || row[src_offset + 2] != 0))
          alpha = 255;
        (*out_rgba)[dst_offset + 3] = alpha;
        apply_rgb0_transparency(&(*out_rgba)[dst_offset]);
      }
    }

    return true;
  }

  if (bit_count == 24 && record.depth == TextureDepth::Bpp16)
  {
    const int row_stride = ((width * 24 + 31) / 32) * 4;
    if ((data_offset + (static_cast<size_t>(row_stride) * static_cast<size_t>(height))) > data.size())
    {
      Error::SetStringView(error, "BMP pixel data is truncated.");
      return false;
    }

    for (int y = 0; y < height; y++)
    {
      const int src_y = top_down ? y : (height - 1 - y);
      const u8* const row = &data[data_offset + (static_cast<size_t>(src_y) * static_cast<size_t>(row_stride))];
      for (int x = 0; x < width; x++)
      {
        const size_t dst_offset = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
        (*out_rgba)[dst_offset + 0] = row[(static_cast<size_t>(x) * 3) + 2];
        (*out_rgba)[dst_offset + 1] = row[(static_cast<size_t>(x) * 3) + 1];
        (*out_rgba)[dst_offset + 2] = row[(static_cast<size_t>(x) * 3) + 0];
        (*out_rgba)[dst_offset + 3] = 255;
        apply_rgb0_transparency(&(*out_rgba)[dst_offset]);
      }
    }

    return true;
  }

  if (record.depth != TextureDepth::Bpp4 && record.depth != TextureDepth::Bpp8)
  {
    Error::SetStringView(error, "BMP import is not implemented for this texture depth.");
    return false;
  }

  const int expected_bpp = (record.depth == TextureDepth::Bpp4) ? 4 : 8;
  if (bit_count != static_cast<u16>(expected_bpp))
  {
    Error::SetStringFmt(error, "Incorrect BMP type: this indexed texture requires a {}-bit BMP (file is {}-bit).",
                        expected_bpp, bit_count);
    return false;
  }

  const int palette_entries = (bit_count == 8) ? 256 : 16;
  const size_t palette_offset = 14 + static_cast<size_t>(info_header_size);
  if ((palette_offset + (static_cast<size_t>(palette_entries) * 4)) > data.size())
  {
    Error::SetStringView(error, "BMP palette data is truncated.");
    return false;
  }

  std::vector<u8> palette_rgba(static_cast<size_t>(palette_entries) * 4);
  for (int i = 0; i < palette_entries; i++)
  {
    const size_t src_offset = palette_offset + (static_cast<size_t>(i) * 4);
    const size_t dst_offset = static_cast<size_t>(i) * 4;
    palette_rgba[dst_offset + 0] = data[src_offset + 2];
    palette_rgba[dst_offset + 1] = data[src_offset + 1];
    palette_rgba[dst_offset + 2] = data[src_offset + 0];
    palette_rgba[dst_offset + 3] = data[src_offset + 3] ? data[src_offset + 3] : 255;
  }

  const int row_stride = ((width * static_cast<int>(bit_count) + 31) / 32) * 4;
  if ((data_offset + (static_cast<size_t>(row_stride) * static_cast<size_t>(height))) > data.size())
  {
    Error::SetStringView(error, "BMP pixel data is truncated.");
    return false;
  }

  for (int y = 0; y < height; y++)
  {
    const int src_y = top_down ? y : (height - 1 - y);
    const u8* const row = &data[data_offset + (static_cast<size_t>(src_y) * static_cast<size_t>(row_stride))];
    for (int x = 0; x < width; x++)
    {
      int palette_index;
      if (bit_count == 8)
      {
        palette_index = row[x];
      }
      else
      {
        const u8 packed = row[x >> 1];
        palette_index = ((x & 1) == 0) ? static_cast<int>((packed >> 4) & 0x0F) : static_cast<int>(packed & 0x0F);
      }

      palette_index = std::clamp(palette_index, 0, palette_entries - 1);
      const size_t dst_offset = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
      const size_t src_offset = static_cast<size_t>(palette_index) * 4;
      (*out_rgba)[dst_offset + 0] = palette_rgba[src_offset + 0];
      (*out_rgba)[dst_offset + 1] = palette_rgba[src_offset + 1];
      (*out_rgba)[dst_offset + 2] = palette_rgba[src_offset + 2];
      (*out_rgba)[dst_offset + 3] = palette_rgba[src_offset + 3];
      apply_rgb0_transparency(&(*out_rgba)[dst_offset]);
    }
  }

  return true;
}

void UpdateVRAMSnapshotRectLocked(State& state, const GSVector4i& rect, const std::span<const u16> words)
{
  EnsureVRAMWordsInitializedLocked(state);
  if (rect.rempty())
    return;

  const u32 width = static_cast<u32>(rect.width());
  const u32 height = static_cast<u32>(rect.height());
  if (words.size() < (static_cast<size_t>(width) * static_cast<size_t>(height)))
    return;

  for (u32 y = 0; y < height; y++)
  {
    const size_t src_offset = static_cast<size_t>(y) * static_cast<size_t>(width);
    const size_t dst_offset = (static_cast<size_t>(rect.top + static_cast<int>(y)) * VRAM_WIDTH) + rect.left;
    std::memcpy(&state.vram_words[dst_offset], &words[src_offset], static_cast<size_t>(width) * sizeof(u16));
  }
}

// ---------------------------------------------------------------------------
// Screen pick (texture viewer): logs textured primitives while armed, resolves on click.
// ---------------------------------------------------------------------------

struct PickLoggedDraw
{
  TrackKey key{};
  u8 kind = 0; // 0=triangle, 1=quad, 2=rectangle
  u8 num_poly_verts = 3;
  u16 rect_w = 0;
  u16 rect_h = 0;
  s32 x0 = 0;
  s32 y0 = 0;
  s32 x1 = 0;
  s32 y1 = 0;
  s32 x2 = 0;
  s32 y2 = 0;
  s32 x3 = 0;
  s32 y3 = 0;
  s32 rx = 0;
  s32 ry = 0;
};

struct ScreenPickState
{
  std::mutex mutex;
  bool armed = false;
  std::vector<PickLoggedDraw> accumulating;
  std::vector<PickLoggedDraw> last_completed_frame;
  /// Recent textured primitive destinations while capture is enabled; used when pick runs with no per-arm draws
  /// (e.g. emulation paused, or a frame had no textured draws and would have wiped `last_completed_frame`).
  std::vector<PickLoggedDraw> geometry_history;
  std::vector<u64> pending_ui_results;
  bool pending_results_valid = false;
};

static ScreenPickState s_screen_pick;
static std::mutex s_screen_pick_diag_mutex;
static ScreenPickDiagnostics s_screen_pick_last_diagnostics;
static constexpr size_t MAX_SCREEN_PICK_DRAWS = 200000;

ALWAYS_INLINE static GPUTextureMode NormalizeTextureMode(const GPUDrawModeReg& mode_reg)
{
  return (mode_reg.texture_mode == GPUTextureMode::Reserved_Direct16Bit) ? GPUTextureMode::Direct16Bit :
                                                                            mode_reg.texture_mode;
}

static GSVector4i DebuggerUVRectFromTexcoords(const GPUTextureWindow& win, const u8* us, const u8* vs,
                                               const u32 count)
{
  s32 min_u = 255;
  s32 min_v = 255;
  s32 max_u = 0;
  s32 max_v = 0;
  for (u32 i = 0; i < count; i++)
  {
    min_u = std::min(min_u, static_cast<s32>(us[i]));
    max_u = std::max(max_u, static_cast<s32>(us[i]));
    min_v = std::min(min_v, static_cast<s32>(vs[i]));
    max_v = std::max(max_v, static_cast<s32>(vs[i]));
  }

  GSVector4i uv = GSVector4i(min_u, min_v, max_u + 1, max_v + 1);
  if (win.bits != 0)
  {
    const GSVector4i twin = GSVector4i(win.and_x, win.and_y, win.or_x, win.or_y);
    uv = ((uv & twin.xyxy()) | twin.zwzw());
    uv = uv.min_s32(uv.zwzw()).max_s32(uv.xyxy());
  }

  return uv.rintersect(GSVector4i::cxpr(0, 0, 256, 256));
}

static TrackKey MakePickTrackKey(const GPUDrawModeReg& mode_reg, const GPUTexturePaletteReg palette,
                                 const GSVector4i& debugger_uv_rect)
{
  TrackKey key{};
  const GSVector4i clamped = debugger_uv_rect.rintersect(GSVector4i::cxpr(0, 0, 256, 256));
  if (clamped.rempty())
    return key;

  key.page = mode_reg.texture_page;
  key.mode = NormalizeTextureMode(mode_reg);
  key.palette_bits = palette.bits;
  key.uv_left = static_cast<u16>(clamped.left);
  key.uv_top = static_cast<u16>(clamped.top);
  key.uv_right = static_cast<u16>(clamped.right - 1);
  key.uv_bottom = static_cast<u16>(clamped.bottom - 1);
  return key;
}

static bool PointInTriangle(float px, float py, float x0, float y0, float x1, float y1, float x2, float y2)
{
  const float denom = (y1 - y2) * (x0 - x2) + (x2 - x1) * (y0 - y2);
  if (std::abs(denom) < 1e-6f)
    return false;
  const float a = ((y1 - y2) * (px - x2) + (x2 - x1) * (py - y2)) / denom;
  const float b = ((y2 - y0) * (px - x2) + (x0 - x2) * (py - y2)) / denom;
  const float c = 1.0f - a - b;
  // Slightly loose edges so border pixels still hit after float/rounding differences between display pick and verts.
  constexpr float eps = -0.05f;
  return a >= eps && b >= eps && c >= eps;
}

static void AppendUniquePickTestPoint(std::vector<std::pair<float, float>>& pts, const float x, const float y)
{
  constexpr float eps = 1e-3f;
  for (const auto& p : pts)
  {
    if (std::abs(p.first - x) < eps && std::abs(p.second - y) < eps)
      return;
  }
  pts.emplace_back(x, y);
}

/// Display pick maps to the CRTC scan-out region in VRAM; textured draws may target another page (double buffering).
/// Try the primary texel center first, then small set of VRAM translations that match common PS1 layouts.
static std::vector<std::pair<float, float>> BuildScreenPickGeometryTestPoints(const GSVector2i& vram_px)
{
  std::vector<std::pair<float, float>> pts;
  pts.reserve(9);

  const float bx = static_cast<float>(vram_px.x) + 0.5f;
  const float by = static_cast<float>(vram_px.y) + 0.5f;
  AppendUniquePickTestPoint(pts, bx, by);

  const GSVector4i vr = g_gpu.GetCRTCVRAMSourceRect();
  const s32 vw = vr.width();
  const s32 vh = vr.height();
  if (vw > 0)
  {
    AppendUniquePickTestPoint(pts, bx + static_cast<float>(vw), by);
    AppendUniquePickTestPoint(pts, bx - static_cast<float>(vw), by);
  }
  if (vh > 0)
  {
    AppendUniquePickTestPoint(pts, bx, by + static_cast<float>(vh));
    AppendUniquePickTestPoint(pts, bx, by - static_cast<float>(vh));
  }

  // Fixed half-VRAM vertical stride (256 lines) is widely used for page-flip even when the scan-out height differs.
  static constexpr float half_vram_lines = static_cast<float>(VRAM_HEIGHT / 2);
  AppendUniquePickTestPoint(pts, bx, by + half_vram_lines);
  AppendUniquePickTestPoint(pts, bx, by - half_vram_lines);

  return pts;
}

static bool PixelHitsPickDraw(const PickLoggedDraw& d, const float px, const float py)
{
  switch (d.kind)
  {
    case 0:
      return PointInTriangle(px, py, static_cast<float>(d.x0), static_cast<float>(d.y0), static_cast<float>(d.x1),
                             static_cast<float>(d.y1), static_cast<float>(d.x2), static_cast<float>(d.y2));
    case 1:
      return PointInTriangle(px, py, static_cast<float>(d.x0), static_cast<float>(d.y0), static_cast<float>(d.x1),
                             static_cast<float>(d.y1), static_cast<float>(d.x2), static_cast<float>(d.y2)) ||
             PointInTriangle(px, py, static_cast<float>(d.x2), static_cast<float>(d.y2), static_cast<float>(d.x1),
                             static_cast<float>(d.y1), static_cast<float>(d.x3), static_cast<float>(d.y3));
    case 2:
    default:
      return px >= static_cast<float>(d.rx) && py >= static_cast<float>(d.ry) &&
             px < static_cast<float>(d.rx + d.rect_w) && py < static_cast<float>(d.ry + d.rect_h);
  }
}

static bool LookupRecordIdForPickKey(State& state, const TrackKey& key, u64* out_id)
{
  const auto it = state.dedup.find(key);
  if (it == state.dedup.end())
    return false;
  *out_id = state.records[it->second].id;
  return true;
}

static bool UvInclusiveOverlaps(const u16 al, const u16 at, const u16 ar, const u16 ab, const u16 bl, const u16 bt,
                                 const u16 br, const u16 bb)
{
  return !(static_cast<s32>(ar) < static_cast<s32>(bl) || static_cast<s32>(br) < static_cast<s32>(al) ||
           static_cast<s32>(ab) < static_cast<s32>(bt) || static_cast<s32>(bb) < static_cast<s32>(at));
}

/// `TrackTextureUsage` dedup keys can cover a larger UV union than a single primitive; resolve by containment, then
/// overlap (same page/palette/depth), then overlap ignoring depth.
static bool LookupRecordIdForPickKeyFlexible(State& state, const TrackKey& key, u64* out_id)
{
  if (LookupRecordIdForPickKey(state, key, out_id))
    return true;

  const TextureDepth want_depth = ModeToDepth(key.mode);

  const auto try_match = [&](const bool require_containment, const bool match_depth) -> bool {
    size_t best_index = std::numeric_limits<size_t>::max();
    u32 best_area = std::numeric_limits<u32>::max();
    for (size_t i = 0; i < state.records.size(); i++)
    {
      const TextureRecord& r = state.records[i];
      if (r.page != key.page || r.palette_bits != key.palette_bits)
        continue;
      if (match_depth && r.depth != want_depth)
        continue;

      bool geom_ok = false;
      if (require_containment)
      {
        geom_ok = (key.uv_left >= r.uv_left && key.uv_top >= r.uv_top && key.uv_right <= r.uv_right &&
                   key.uv_bottom <= r.uv_bottom);
      }
      else
      {
        geom_ok = UvInclusiveOverlaps(key.uv_left, key.uv_top, key.uv_right, key.uv_bottom, r.uv_left, r.uv_top,
                                       r.uv_right, r.uv_bottom);
      }
      if (!geom_ok)
        continue;

      const u32 area = static_cast<u32>(r.uv_right - r.uv_left + 1) * static_cast<u32>(r.uv_bottom - r.uv_top + 1);
      if (area < best_area)
      {
        best_area = area;
        best_index = i;
      }
    }

    if (best_index == std::numeric_limits<size_t>::max())
      return false;
    *out_id = state.records[best_index].id;
    return true;
  };

  if (try_match(true, true))
    return true;
  if (try_match(false, true))
    return true;
  if (try_match(false, false))
    return true;

  return false;
}

static void TrimPickDrawBuffer(std::vector<PickLoggedDraw>& v, const size_t max_n)
{
  if (v.size() <= max_n)
    return;
  const size_t excess = v.size() - max_n;
  v.erase(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(excess));
}

static void RecordPickGeometry(const PickLoggedDraw& d)
{
  std::unique_lock lock(s_screen_pick.mutex);
  if (s_screen_pick.armed)
  {
    if (s_screen_pick.accumulating.size() < MAX_SCREEN_PICK_DRAWS)
      s_screen_pick.accumulating.push_back(d);
  }
  // History is only for live capture; when paused (but checkbox still on) do not grow this on every draw.
  if (!IsCaptureActive())
    return;
  s_screen_pick.geometry_history.push_back(d);
  TrimPickDrawBuffer(s_screen_pick.geometry_history, MAX_SCREEN_PICK_DRAWS);
}

static void OnEmulatedFrameBoundaryForScreenPickLocked()
{
  if (!s_screen_pick.armed)
    return;
  // Do not replace `last_completed_frame` when this frame had no textured draws: that would erase all prior
  // geometry and made picks flaky (empty draws) whenever a frame had zero textured primitives.
  if (s_screen_pick.accumulating.empty())
    return;
  s_screen_pick.last_completed_frame.insert(
    s_screen_pick.last_completed_frame.end(), std::make_move_iterator(s_screen_pick.accumulating.begin()),
    std::make_move_iterator(s_screen_pick.accumulating.end()));
  s_screen_pick.accumulating.clear();
  TrimPickDrawBuffer(s_screen_pick.last_completed_frame, MAX_SCREEN_PICK_DRAWS);
}

static void LogScreenPickTexturedPolygonBody(const GPUBackendDrawPolygonCommand* cmd, const u32 num_vertices)
{
  if (!cmd->texture_enable || num_vertices < 3 || num_vertices > 4)
    return;

  if (!IsCaptureActive())
  {
    std::unique_lock pick_lock(s_screen_pick.mutex);
    if (!s_screen_pick.armed)
      return;
  }

  u8 us[4]{};
  u8 vs[4]{};
  s32 xs[4]{};
  s32 ys[4]{};
  for (u32 i = 0; i < num_vertices; i++)
  {
    us[i] = cmd->vertices[i].u;
    vs[i] = cmd->vertices[i].v;
    xs[i] = cmd->vertices[i].x;
    ys[i] = cmd->vertices[i].y;
  }

  const GSVector4i uv_rect = DebuggerUVRectFromTexcoords(cmd->window, us, vs, num_vertices);
  if (uv_rect.rempty())
    return;

  PickLoggedDraw d{};
  d.key = MakePickTrackKey(cmd->draw_mode, cmd->palette, uv_rect);
  d.num_poly_verts = static_cast<u8>(num_vertices);
  d.kind = (num_vertices == 4) ? static_cast<u8>(1) : static_cast<u8>(0);
  d.x0 = xs[0];
  d.y0 = ys[0];
  d.x1 = xs[1];
  d.y1 = ys[1];
  d.x2 = xs[2];
  d.y2 = ys[2];
  if (num_vertices == 4)
  {
    d.x3 = xs[3];
    d.y3 = ys[3];
  }

  RecordPickGeometry(d);
}

static void LogScreenPickTexturedPolygonPreciseBody(const GPUBackendDrawPrecisePolygonCommand* cmd,
                                                    const u32 num_vertices)
{
  if (!cmd->texture_enable || num_vertices < 3 || num_vertices > 4)
    return;

  if (!IsCaptureActive())
  {
    std::unique_lock pick_lock(s_screen_pick.mutex);
    if (!s_screen_pick.armed)
      return;
  }

  u8 us[4]{};
  u8 vs[4]{};
  s32 xs[4]{};
  s32 ys[4]{};
  for (u32 i = 0; i < num_vertices; i++)
  {
    us[i] = static_cast<u8>(cmd->vertices[i].texcoord & UINT16_C(0xFF));
    vs[i] = static_cast<u8>((cmd->vertices[i].texcoord >> 8) & UINT16_C(0xFF));
    xs[i] = cmd->vertices[i].native_x;
    ys[i] = cmd->vertices[i].native_y;
  }

  const GSVector4i uv_rect = DebuggerUVRectFromTexcoords(cmd->window, us, vs, num_vertices);
  if (uv_rect.rempty())
    return;

  PickLoggedDraw d{};
  d.key = MakePickTrackKey(cmd->draw_mode, cmd->palette, uv_rect);
  d.num_poly_verts = static_cast<u8>(num_vertices);
  d.kind = (num_vertices == 4) ? static_cast<u8>(1) : static_cast<u8>(0);
  d.x0 = xs[0];
  d.y0 = ys[0];
  d.x1 = xs[1];
  d.y1 = ys[1];
  d.x2 = xs[2];
  d.y2 = ys[2];
  if (num_vertices == 4)
  {
    d.x3 = xs[3];
    d.y3 = ys[3];
  }

  RecordPickGeometry(d);
}

static void LogScreenPickTexturedRectangleBody(const GPUBackendDrawRectangleCommand* cmd)
{
  if (!cmd->texture_enable)
    return;

  if (!IsCaptureActive())
  {
    std::unique_lock pick_lock(s_screen_pick.mutex);
    if (!s_screen_pick.armed)
      return;
  }

  const u32 tu = ZeroExtend32(Truncate8(cmd->texcoord));
  const u32 tv = ZeroExtend32(cmd->texcoord >> 8);
  u32 u_lo = tu;
  u32 u_hi = tu + ZeroExtend32(cmd->width) - 1;
  u32 v_lo = tv;
  u32 v_hi = tv + ZeroExtend32(cmd->height) - 1;
  if (cmd->draw_mode.texture_x_flip)
    std::swap(u_lo, u_hi);
  if (cmd->draw_mode.texture_y_flip)
    std::swap(v_lo, v_hi);

  const u8 us[4] = {static_cast<u8>(u_lo), static_cast<u8>(u_hi), static_cast<u8>(u_lo), static_cast<u8>(u_hi)};
  const u8 vs[4] = {static_cast<u8>(v_lo), static_cast<u8>(v_lo), static_cast<u8>(v_hi), static_cast<u8>(v_hi)};
  const GSVector4i uv_rect = DebuggerUVRectFromTexcoords(cmd->window, us, vs, 4);
  if (uv_rect.rempty())
    return;

  PickLoggedDraw d{};
  d.key = MakePickTrackKey(cmd->draw_mode, cmd->palette, uv_rect);
  d.kind = 2;
  d.rx = cmd->x;
  d.ry = cmd->y;
  d.rect_w = cmd->width;
  d.rect_h = cmd->height;

  RecordPickGeometry(d);
}

} // namespace

bool IsCaptureEnabled()
{
  return s_state.capture_enabled.load(std::memory_order_relaxed);
}

bool IsCapturePaused()
{
  return s_state.capture_paused.load(std::memory_order_relaxed);
}

bool IsCaptureActive()
{
  return (IsCaptureEnabled() && !IsCapturePaused());
}

bool IsVRAMViewerEnabled()
{
  return s_state.vram_viewer_enabled.load(std::memory_order_relaxed);
}

bool IsFrameSyncNeeded()
{
  return (IsVRAMViewerEnabled() || IsCaptureActive());
}

void SetCaptureEnabled(const bool enabled)
{
  s_state.capture_enabled.store(enabled, std::memory_order_relaxed);
  if (!enabled)
  {
    std::unique_lock lock(s_screen_pick.mutex);
    s_screen_pick.geometry_history.clear();
  }
}

void SetCapturePaused(const bool paused)
{
  s_state.capture_paused.store(paused, std::memory_order_relaxed);
}

void SetVRAMViewerEnabled(const bool enabled)
{
  s_state.vram_viewer_enabled.store(enabled, std::memory_order_relaxed);
}

void ClearTextures()
{
  {
    std::unique_lock lock(s_state.mutex);
    s_state.records.clear();
    s_state.dedup.clear();
    s_state.pending_refresh_indices.clear();
    s_state.refresh_all_records = false;
  }
  {
    std::unique_lock lock(s_screen_pick.mutex);
    s_screen_pick.geometry_history.clear();
  }
}

void PruneTextureRecordsByFrameAge(const u32 current_frame, const u32 frame_span_to_keep,
                                   const std::span<const u64> preserve_texture_ids)
{
  if (frame_span_to_keep == 0)
    return;

  std::unordered_set<u64> preserve;
  preserve.reserve(preserve_texture_ids.size() + 8u);
  for (const u64 id : preserve_texture_ids)
    preserve.insert(id);

  const u32 min_frame =
    (current_frame > frame_span_to_keep - 1) ? (current_frame - (frame_span_to_keep - 1)) : 0;

  std::unique_lock lock(s_state.mutex);

  std::vector<TextureRecord> kept;
  kept.reserve(s_state.records.size());
  for (TextureRecord& r : s_state.records)
  {
    if (r.last_seen_frame >= min_frame || preserve.find(r.id) != preserve.end())
      kept.push_back(std::move(r));
  }

  s_state.records = std::move(kept);
  s_state.dedup.clear();
  s_state.pending_refresh_indices.clear();

  for (size_t i = 0; i < s_state.records.size(); ++i)
  {
    const TextureRecord& r = s_state.records[i];
    const GPUTextureMode mode = [d = r.depth]() -> GPUTextureMode {
      switch (d)
      {
        case TextureDepth::Bpp4:
          return GPUTextureMode::Palette4Bit;
        case TextureDepth::Bpp8:
          return GPUTextureMode::Palette8Bit;
        default:
          return GPUTextureMode::Direct16Bit;
      }
    }();
    const TrackKey key{r.page, mode, r.palette_bits, r.uv_left, r.uv_top, r.uv_right, r.uv_bottom};
    s_state.dedup.emplace(key, i);
  }
}

void ClearHeatmaps()
{
  std::unique_lock lock(s_state.mutex);
  s_state.read_heatmap.assign(VRAM_WORD_COUNT, 0);
  s_state.write_heatmap.assign(VRAM_WORD_COUNT, 0);
}

Snapshot GetSnapshot()
{
  Snapshot snapshot;
  snapshot.capture_enabled = IsCaptureEnabled();
  snapshot.capture_paused = IsCapturePaused();
  snapshot.vram_viewer_enabled = IsVRAMViewerEnabled();
  snapshot.hardware_renderer_active = (System::IsValid() && GPUBackend::IsUsingHardwareBackend());

  std::unique_lock lock(s_state.mutex);
  snapshot.textures = s_state.records;
  return snapshot;
}

bool GetTextureRecord(const u64 id, TextureRecord* out_record)
{
  if (!out_record)
    return false;

  std::unique_lock lock(s_state.mutex);
  return GetRecordLocked(s_state, id, out_record);
}

VRAMSnapshot GetVRAMSnapshot()
{
  VRAMSnapshot snapshot;
  std::unique_lock lock(s_state.mutex);
  snapshot.frame_number = s_state.vram_snapshot_frame;
  snapshot.words = s_state.vram_words;
  snapshot.read_heatmap = s_state.read_heatmap;
  snapshot.write_heatmap = s_state.write_heatmap;
  return snapshot;
}

void RequestPreviewRefresh(const bool all_records)
{
  std::unique_lock lock(s_state.mutex);
  s_state.refresh_all_records |= all_records;
}

void SyncFromCurrentGPU(const bool refresh_all_records)
{
  if (!System::IsValid())
    return;

  g_gpu.DebuggerReadVRAM(0, 0, VRAM_WIDTH, VRAM_HEIGHT);

  std::unique_lock lock(s_state.mutex);
  if (refresh_all_records)
    s_state.refresh_all_records = true;
  CopyVRAMToSnapshotLocked(s_state);
  RefreshPendingRecordsLocked(s_state);
}

void OnFrameCompleted(GPUBackend* backend)
{
  if (!backend || !System::IsValid())
    return;

  bool do_sync = false;
  {
    std::unique_lock lock(s_state.mutex);
    do_sync = IsVRAMViewerEnabled() || s_state.refresh_all_records || !s_state.pending_refresh_indices.empty();
  }

  if (!do_sync)
    return;

  // Must not use GPU::ReadVRAM here: it queues PushCommandAndSync and deadlocks when we are already
  // on the video thread (HandleSubmitFrameCommand -> OnFrameCompleted).
  backend->DebuggerDownloadVRAMSync(0, 0, VRAM_WIDTH, VRAM_HEIGHT);

  std::unique_lock lock(s_state.mutex);
  CopyVRAMToSnapshotLocked(s_state);
  RefreshPendingRecordsLocked(s_state);
}

void TrackTextureUsage(const GPUDrawModeReg& mode_reg, const GPUTexturePaletteReg palette, const GPUTextureMode mode,
                       const GSVector4i& texel_rect, const bool has_semi_transparency)
{
  if (!IsCaptureActive())
    return;

  (void)mode;

  const GSVector4i clamped_texel_rect = texel_rect.rintersect(GSVector4i::cxpr(0, 0, 256, 256));
  if (clamped_texel_rect.rempty())
    return;

  const u8 page = mode_reg.texture_page;
  const GPUTextureMode normalized_mode = NormalizeTextureMode(mode_reg);
  // `texture_page` (bits 0-4) is the VRAM page index for 64x256 pages. The same bits are exposed as
  // texture_page_x_base * 64 and texture_page_y_base * 256 (GetTexturePageBaseX/Y), which equal VRAMPageStartX/Y —
  // do not add both or VRAM coordinates are doubled and previews read the wrong region.
  const u32 tex_base_x = VRAMPageStartX(page);
  const u32 tex_base_y = VRAMPageStartY(page);

  TextureRecord record;
  record.last_seen_frame = System::GetFrameNumber();
  record.depth = ModeToDepth(normalized_mode);
  record.page = page;
  record.palette_bits = palette.bits;
  record.texture_base_x = static_cast<u16>(tex_base_x);
  record.texture_base_y = static_cast<u16>(tex_base_y);
  record.clut_x = static_cast<u16>(palette.GetXBase());
  record.clut_y = static_cast<u16>(palette.GetYBase());
  record.uv_left = static_cast<u16>(clamped_texel_rect.left);
  record.uv_top = static_cast<u16>(clamped_texel_rect.top);
  record.uv_right = static_cast<u16>(clamped_texel_rect.right - 1);
  record.uv_bottom = static_cast<u16>(clamped_texel_rect.bottom - 1);
  record.draw_count = 1;
  record.has_semi_transparency = has_semi_transparency;
  ComputeRecordVRAMRect(&record);

  const TrackKey key = {page, normalized_mode, palette.bits, record.uv_left, record.uv_top, record.uv_right,
                        record.uv_bottom};

  std::unique_lock lock(s_state.mutex);
  const auto it = s_state.dedup.find(key);
  if (it != s_state.dedup.end())
  {
    TextureRecord& existing = s_state.records[it->second];
    existing.last_seen_frame = record.last_seen_frame;
    existing.draw_count++;
    existing.has_semi_transparency |= has_semi_transparency;
    IncrementReadHeatmapForRecordLocked(s_state, existing);
    return;
  }

  record.id = s_state.next_id++;
  // Do not decode here: g_vram can still lag the GPU mid-frame. Decode in OnFrameCompleted via
  // pending_refresh_indices after DebuggerDownloadVRAMSync.
  IncrementReadHeatmapForRecordLocked(s_state, record);

  const size_t index = s_state.records.size();
  s_state.dedup.emplace(key, index);
  s_state.records.push_back(std::move(record));
  s_state.pending_refresh_indices.push_back(index);
}

void TrackVRAMWriteRect(const GSVector4i& rect)
{
  // When capture is paused (checkbox on, Pause on), do not touch heatmaps or queue per-write GPU refreshes — that
  // was flooding `pending_refresh_indices` and forced full VRAM download + decode every frame in `OnFrameCompleted`.
  if (!IsVRAMViewerEnabled() && !IsCaptureActive())
    return;

  std::unique_lock lock(s_state.mutex);
  if (IsCaptureActive())
  {
    IncrementHeatmapRect(s_state.write_heatmap, rect);
    QueueOverlappingRecordRefreshLocked(s_state, rect);
  }
  else if (IsVRAMViewerEnabled())
  {
    IncrementHeatmapRect(s_state.write_heatmap, rect);
  }
}

bool ExportTextureRaw(const u64 id, const std::vector<u8>* rgba_override, const std::string& chosen_path, Error* error)
{
  std::unique_lock lock(s_state.mutex);
  TextureRecord record;
  if (!GetRecordLocked(s_state, id, &record))
  {
    Error::SetStringFmt(error, "Tracked texture {} was not found.", id);
    return false;
  }

  return WriteTextureRawPackageLocked(s_state, record, rgba_override, chosen_path, error);
}

bool ExportTextureBMP(const u64 id, const std::vector<u8>* rgba_override, const std::string& path, Error* error)
{
  std::unique_lock lock(s_state.mutex);
  TextureRecord record;
  if (!GetRecordLocked(s_state, id, &record))
  {
    Error::SetStringFmt(error, "Tracked texture {} was not found.", id);
    return false;
  }

  return WriteTextureBMPLocked(s_state, record, rgba_override, path, error);
}

bool ImportTextureBMP(const u64 id, const std::string& path, std::vector<u8>* out_rgba, Error* error)
{
  if (!out_rgba)
  {
    Error::SetStringView(error, "Output image buffer is null.");
    return false;
  }

  std::unique_lock lock(s_state.mutex);
  TextureRecord record;
  if (!GetRecordLocked(s_state, id, &record))
  {
    Error::SetStringFmt(error, "Tracked texture {} was not found.", id);
    return false;
  }

  return DecodeImportedBMP(record, path, out_rgba, error);
}

bool ApplyTexturePixels(const u64 id, const std::span<const u8> rgba, Error* error)
{
  if (!System::IsValid())
  {
    Error::SetStringView(error, "System is not running.");
    return false;
  }

  std::unique_lock lock(s_state.mutex);
  size_t record_index;
  TextureRecord record;
  if (!GetRecordLocked(s_state, id, &record, &record_index))
  {
    Error::SetStringFmt(error, "Tracked texture {} was not found.", id);
    return false;
  }

  const int width = static_cast<int>(record.uv_right - record.uv_left + 1);
  const int height = static_cast<int>(record.uv_bottom - record.uv_top + 1);
  if (rgba.size() != static_cast<size_t>(width * height * 4))
  {
    Error::SetStringFmt(error, "Edited texture buffer has incorrect size (expected {}, got {}).",
                        width * height * 4, rgba.size());
    return false;
  }

  EnsureVRAMWordsInitializedLocked(s_state);

  if (record.depth == TextureDepth::Bpp16)
  {
    std::vector<u16> texels(static_cast<size_t>(width) * static_cast<size_t>(height));
    for (int y = 0; y < height; y++)
    {
      for (int x = 0; x < width; x++)
      {
        const size_t rgba_offset = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4;
        texels[(static_cast<size_t>(y) * static_cast<size_t>(width)) + static_cast<size_t>(x)] =
          RGBABytesTo1555(&rgba[rgba_offset]);
      }
    }

    g_gpu.DebuggerUpdateVRAM(static_cast<u16>(record.texture_base_x + record.uv_left),
                             static_cast<u16>(record.texture_base_y + record.uv_top), static_cast<u16>(width),
                             static_cast<u16>(height), texels.data(), false, false);

    UpdateVRAMSnapshotRectLocked(s_state,
                                 GSVector4i::cxpr(record.texture_base_x + record.uv_left, record.texture_base_y + record.uv_top,
                                                  record.texture_base_x + record.uv_left + width,
                                                  record.texture_base_y + record.uv_top + height),
                                 texels);
  }
  else
  {
    const u32 palette_size = DepthPaletteSize(record.depth);
    const std::vector<u16> palette = BuildQuantizedPalette(rgba, palette_size);
    const bool is_8bpp = (record.depth == TextureDepth::Bpp8);
    const int x_shift = is_8bpp ? 1 : 2;
    const int row_word_count = record.vram_right - record.vram_left + 1;

    for (int py = 0; py < height; py++)
    {
      std::vector<u16> row_words(static_cast<size_t>(row_word_count), 0);
      for (int i = 0; i < row_word_count; i++)
      {
        row_words[static_cast<size_t>(i)] =
          ReadVRAMWordLocked(s_state, record.vram_left + i, record.texture_base_y + record.uv_top + py);
      }

      for (int px = 0; px < width; px++)
      {
        const size_t rgba_offset = (static_cast<size_t>(py) * static_cast<size_t>(width) + static_cast<size_t>(px)) * 4;
        const u16 color = RGBABytesTo1555(&rgba[rgba_offset]);
        const int palette_index = NearestPaletteIndex(color, palette);
        const int tex_u = record.uv_left + px;

        if (is_8bpp)
        {
          const int word_index = ((tex_u >> x_shift) - (record.uv_left >> x_shift));
          u16& word = row_words[static_cast<size_t>(word_index)];
          if (tex_u & 1)
            word = static_cast<u16>((word & 0x00FFu) | (static_cast<u16>(palette_index) << 8));
          else
            word = static_cast<u16>((word & 0xFF00u) | static_cast<u16>(palette_index));
        }
        else
        {
          const int word_index = ((tex_u >> x_shift) - (record.uv_left >> x_shift));
          u16& word = row_words[static_cast<size_t>(word_index)];
          const int shift = (tex_u & 3) * 4;
          word = static_cast<u16>((word & ~(0xFu << shift)) | ((palette_index & 0xFu) << shift));
        }
      }

      g_gpu.DebuggerUpdateVRAM(static_cast<u16>(record.vram_left),
                               static_cast<u16>(record.texture_base_y + record.uv_top + py),
                               static_cast<u16>(row_word_count), 1, row_words.data(), false, false);
      UpdateVRAMSnapshotRectLocked(
        s_state,
        GSVector4i::cxpr(record.vram_left, record.texture_base_y + record.uv_top + py, record.vram_left + row_word_count,
                         record.texture_base_y + record.uv_top + py + 1),
        row_words);
    }

    g_gpu.DebuggerUpdateVRAM(record.clut_x, record.clut_y, static_cast<u16>(palette_size), 1, palette.data(), false,
                             false);
    UpdateVRAMSnapshotRectLocked(s_state, GSVector4i::cxpr(record.clut_x, record.clut_y, record.clut_x + palette_size,
                                                          record.clut_y + 1),
                                 palette);
  }

  s_state.records[record_index].rgba.assign(rgba.begin(), rgba.end());
  RefreshOverlappingRecordsLocked(
    s_state, GSVector4i::cxpr(record.vram_left, record.vram_top, record.vram_right + 1, record.vram_bottom + 1));
  const GSVector4i palette_rect = GetRecordPaletteRect(record);
  if (!palette_rect.eq(GPU_HW::INVALID_RECT))
    RefreshOverlappingRecordsLocked(s_state, palette_rect);

  IncrementHeatmapRect(s_state.write_heatmap,
                       GSVector4i::cxpr(record.vram_left, record.vram_top, record.vram_right + 1, record.vram_bottom + 1));
  if (!palette_rect.eq(GPU_HW::INVALID_RECT))
    IncrementHeatmapRect(s_state.write_heatmap, palette_rect);

  return true;
}

bool ApplyTexturePixelsIndexedSharedClutGroup(const std::span<const IndexedTextureRGBAUpdate> updates, Error* error)
{
  if (!System::IsValid())
  {
    Error::SetStringView(error, "System is not running.");
    return false;
  }

  if (updates.empty())
  {
    Error::SetStringView(error, "No texture updates were provided.");
    return false;
  }

  std::unique_lock lock(s_state.mutex);
  EnsureVRAMWordsInitializedLocked(s_state);

  std::vector<TextureRecord> records;
  std::vector<size_t> record_indices;
  records.reserve(updates.size());
  record_indices.reserve(updates.size());

  for (const IndexedTextureRGBAUpdate& u : updates)
  {
    size_t record_index = 0;
    TextureRecord record;
    if (!GetRecordLocked(s_state, u.texture_id, &record, &record_index))
    {
      Error::SetStringFmt(error, "Tracked texture {} was not found.", u.texture_id);
      return false;
    }

    if (record.depth == TextureDepth::Bpp16)
    {
      Error::SetStringFmt(error, "Texture {} is 16-bit direct; shared CLUT batch applies only to indexed textures.",
                          u.texture_id);
      return false;
    }

    const int width = static_cast<int>(record.uv_right - record.uv_left + 1);
    const int height = static_cast<int>(record.uv_bottom - record.uv_top + 1);
    if (u.rgba.size() != static_cast<size_t>(width * height * 4))
    {
      Error::SetStringFmt(error, "RGBA buffer for texture {} has incorrect size (expected {}, got {}).", u.texture_id,
                          width * height * 4, u.rgba.size());
      return false;
    }

    records.push_back(record);
    record_indices.push_back(record_index);
  }

  const TextureRecord& first = records.front();
  const u32 palette_size = DepthPaletteSize(first.depth);
  for (size_t i = 1; i < records.size(); i++)
  {
    const TextureRecord& r = records[i];
    if (r.depth != first.depth || r.clut_x != first.clut_x || r.clut_y != first.clut_y)
    {
      Error::SetStringView(error, "All textures in a shared CLUT batch must use the same CLUT coordinates and depth.");
      return false;
    }
  }

  std::vector<u8> combined_rgba;
  size_t total = 0;
  for (const IndexedTextureRGBAUpdate& u : updates)
    total += u.rgba.size();
  combined_rgba.reserve(total);
  for (const IndexedTextureRGBAUpdate& u : updates)
    combined_rgba.insert(combined_rgba.end(), u.rgba.begin(), u.rgba.end());

  const std::vector<u16> unified_palette = BuildQuantizedPalette(combined_rgba, palette_size);
  const bool is_8bpp = (first.depth == TextureDepth::Bpp8);
  const int x_shift = is_8bpp ? 1 : 2;

  for (size_t ti = 0; ti < records.size(); ti++)
  {
    const TextureRecord& record = records[ti];
    const std::span<const u8> rgba = updates[ti].rgba;
    const int width = static_cast<int>(record.uv_right - record.uv_left + 1);
    const int height = static_cast<int>(record.uv_bottom - record.uv_top + 1);
    const int row_word_count = record.vram_right - record.vram_left + 1;

    for (int py = 0; py < height; py++)
    {
      std::vector<u16> row_words(static_cast<size_t>(row_word_count), 0);
      for (int i = 0; i < row_word_count; i++)
      {
        row_words[static_cast<size_t>(i)] =
          ReadVRAMWordLocked(s_state, record.vram_left + i, record.texture_base_y + record.uv_top + py);
      }

      for (int px = 0; px < width; px++)
      {
        const size_t rgba_offset = (static_cast<size_t>(py) * static_cast<size_t>(width) + static_cast<size_t>(px)) * 4;
        const u16 color = RGBABytesTo1555(&rgba[rgba_offset]);
        const int palette_index = NearestPaletteIndex(color, unified_palette);
        const int tex_u = record.uv_left + px;

        if (is_8bpp)
        {
          const int word_index = ((tex_u >> x_shift) - (record.uv_left >> x_shift));
          u16& word = row_words[static_cast<size_t>(word_index)];
          if (tex_u & 1)
            word = static_cast<u16>((word & 0x00FFu) | (static_cast<u16>(palette_index) << 8));
          else
            word = static_cast<u16>((word & 0xFF00u) | static_cast<u16>(palette_index));
        }
        else
        {
          const int word_index = ((tex_u >> x_shift) - (record.uv_left >> x_shift));
          u16& word = row_words[static_cast<size_t>(word_index)];
          const int shift = (tex_u & 3) * 4;
          word = static_cast<u16>((word & ~(0xFu << shift)) | ((palette_index & 0xFu) << shift));
        }
      }

      g_gpu.DebuggerUpdateVRAM(static_cast<u16>(record.vram_left),
                               static_cast<u16>(record.texture_base_y + record.uv_top + py),
                               static_cast<u16>(row_word_count), 1, row_words.data(), false, false);
      UpdateVRAMSnapshotRectLocked(
        s_state,
        GSVector4i::cxpr(record.vram_left, record.texture_base_y + record.uv_top + py, record.vram_left + row_word_count,
                         record.texture_base_y + record.uv_top + py + 1),
        row_words);
    }

    s_state.records[record_indices[ti]].rgba.assign(rgba.begin(), rgba.end());
    RefreshOverlappingRecordsLocked(
      s_state, GSVector4i::cxpr(record.vram_left, record.vram_top, record.vram_right + 1, record.vram_bottom + 1));
    IncrementHeatmapRect(s_state.write_heatmap,
                         GSVector4i::cxpr(record.vram_left, record.vram_top, record.vram_right + 1, record.vram_bottom + 1));
  }

  g_gpu.DebuggerUpdateVRAM(first.clut_x, first.clut_y, static_cast<u16>(palette_size), 1, unified_palette.data(), false,
                           false);
  UpdateVRAMSnapshotRectLocked(s_state, GSVector4i::cxpr(first.clut_x, first.clut_y, first.clut_x + palette_size,
                                                        first.clut_y + 1),
                               unified_palette);

  const GSVector4i palette_rect = GetRecordPaletteRect(first);
  if (!palette_rect.eq(GPU_HW::INVALID_RECT))
  {
    RefreshOverlappingRecordsLocked(s_state, palette_rect);
    IncrementHeatmapRect(s_state.write_heatmap, palette_rect);
  }

  return true;
}

bool ApplyVRAMColorRect(const u32 x0, const u32 y0, const u32 x1, const u32 y1, const u16 color, Error* error)
{
  if (!System::IsValid())
  {
    Error::SetStringView(error, "System is not running.");
    return false;
  }

  const u32 left = std::min(x0, x1);
  const u32 top = std::min(y0, y1);
  const u32 right = std::max(x0, x1);
  const u32 bottom = std::max(y0, y1);
  if (left >= VRAM_WIDTH || top >= VRAM_HEIGHT)
  {
    Error::SetStringView(error, "VRAM selection is out of bounds.");
    return false;
  }

  const u32 clamped_right = std::min<u32>(right, VRAM_WIDTH - 1);
  const u32 clamped_bottom = std::min<u32>(bottom, VRAM_HEIGHT - 1);
  const u32 width = clamped_right - left + 1;
  const u32 height = clamped_bottom - top + 1;

  std::vector<u16> row(width, color);

  std::unique_lock lock(s_state.mutex);
  EnsureVRAMWordsInitializedLocked(s_state);

  for (u32 y = 0; y < height; y++)
  {
    g_gpu.DebuggerUpdateVRAM(static_cast<u16>(left), static_cast<u16>(top + y), static_cast<u16>(width), 1,
                             row.data(), false, false);
    UpdateVRAMSnapshotRectLocked(s_state, GSVector4i::cxpr(static_cast<int>(left), static_cast<int>(top + y),
                                                           static_cast<int>(left + width),
                                                           static_cast<int>(top + y + 1)),
                                 row);
  }

  const GSVector4i written_rect =
    GSVector4i::cxpr(static_cast<int>(left), static_cast<int>(top), static_cast<int>(left + width),
                     static_cast<int>(top + height));
  RefreshOverlappingRecordsLocked(s_state, written_rect);
  IncrementHeatmapRect(s_state.write_heatmap, written_rect);
  return true;
}

bool ApplyVRAMWords(const u32 x, const u32 y, const u32 width, const u32 height, const std::span<const u16> words,
                    Error* error)
{
  if (!System::IsValid())
  {
    Error::SetStringView(error, "System is not running.");
    return false;
  }

  if (x >= VRAM_WIDTH || y >= VRAM_HEIGHT || width == 0 || height == 0)
  {
    Error::SetStringView(error, "VRAM write rectangle is out of bounds.");
    return false;
  }

  if ((x + width) > VRAM_WIDTH || (y + height) > VRAM_HEIGHT)
  {
    Error::SetStringView(error, "VRAM write rectangle exceeds VRAM bounds.");
    return false;
  }

  const size_t expected_words = static_cast<size_t>(width) * static_cast<size_t>(height);
  if (words.size() != expected_words)
  {
    Error::SetStringFmt(error, "VRAM word payload has incorrect size (expected {}, got {}).", expected_words,
                        words.size());
    return false;
  }

  std::unique_lock lock(s_state.mutex);
  EnsureVRAMWordsInitializedLocked(s_state);

  for (u32 row = 0; row < height; row++)
  {
    const std::span<const u16> row_words =
      words.subspan(static_cast<size_t>(row) * static_cast<size_t>(width), static_cast<size_t>(width));
    g_gpu.DebuggerUpdateVRAM(static_cast<u16>(x), static_cast<u16>(y + row), static_cast<u16>(width), 1,
                             row_words.data(), false, false);
    UpdateVRAMSnapshotRectLocked(
      s_state,
      GSVector4i::cxpr(static_cast<int>(x), static_cast<int>(y + row), static_cast<int>(x + width),
                       static_cast<int>(y + row + 1)),
      row_words);
  }

  const GSVector4i written_rect =
    GSVector4i::cxpr(static_cast<int>(x), static_cast<int>(y), static_cast<int>(x + width), static_cast<int>(y + height));
  RefreshOverlappingRecordsLocked(s_state, written_rect);
  IncrementHeatmapRect(s_state.write_heatmap, written_rect);
  return true;
}

void SetScreenPickArmed(const bool armed)
{
  std::unique_lock lock(s_screen_pick.mutex);
  s_screen_pick.armed = armed;
  if (!armed)
  {
    s_screen_pick.accumulating.clear();
    s_screen_pick.last_completed_frame.clear();
    s_screen_pick.pending_ui_results.clear();
    s_screen_pick.pending_results_valid = false;
  }
}

bool IsScreenPickArmed()
{
  std::unique_lock lock(s_screen_pick.mutex);
  return s_screen_pick.armed;
}

void OnEmulatedFrameBoundaryForScreenPick()
{
  std::unique_lock lock(s_screen_pick.mutex);
  OnEmulatedFrameBoundaryForScreenPickLocked();
}

void LogScreenPickTexturedPolygon(const GPUBackendDrawPolygonCommand* cmd, const u32 num_vertices)
{
  LogScreenPickTexturedPolygonBody(cmd, num_vertices);
}

void LogScreenPickTexturedPolygonPrecise(const GPUBackendDrawPrecisePolygonCommand* cmd, const u32 num_vertices)
{
  LogScreenPickTexturedPolygonPreciseBody(cmd, num_vertices);
}

void LogScreenPickTexturedRectangle(const GPUBackendDrawRectangleCommand* cmd)
{
  LogScreenPickTexturedRectangleBody(cmd);
}

static void RunScreenPickWithVRAMPixel(const std::optional<GSVector2i>& vram_px, const bool invalid_surface_mapping)
{
  ScreenPickDiagnostics diag{};
  diag.pick_ran = true;
  diag.invalid_surface_mapping = invalid_surface_mapping;

  std::vector<PickLoggedDraw> draws_copy;
  {
    std::unique_lock lock(s_screen_pick.mutex);
    diag.armed_at_start = s_screen_pick.armed;
    if (!s_screen_pick.armed)
    {
      std::unique_lock dlock(s_screen_pick_diag_mutex);
      s_screen_pick_last_diagnostics = diag;
      EmitTextureScreenPickTrace("aborted: pick ran while not armed");
      return;
    }

    // Use the last completed frame plus any draws already issued in the current frame (swap can leave
    // `last_completed` empty if the user clicks before the first boundary after arming).
    const size_t n_last = s_screen_pick.last_completed_frame.size();
    const size_t n_acc = s_screen_pick.accumulating.size();
    draws_copy.reserve(n_last + n_acc);
    draws_copy.insert(draws_copy.end(), s_screen_pick.last_completed_frame.begin(),
                      s_screen_pick.last_completed_frame.end());
    draws_copy.insert(draws_copy.end(), s_screen_pick.accumulating.begin(), s_screen_pick.accumulating.end());
    s_screen_pick.last_completed_frame.clear();
    s_screen_pick.accumulating.clear();
    s_screen_pick.armed = false;

    if (draws_copy.empty() && IsCaptureEnabled() && !s_screen_pick.geometry_history.empty())
    {
      draws_copy = s_screen_pick.geometry_history;
      diag.used_geometry_history_fallback = true;
    }
  }

  diag.draws_considered = static_cast<u32>(std::min<size_t>(draws_copy.size(), std::numeric_limits<u32>::max()));
  if (vram_px.has_value())
  {
    diag.had_vram_texel = true;
    diag.vram_texel_x = vram_px->x;
    diag.vram_texel_y = vram_px->y;
  }

  std::vector<u64> out_ids;
  if (vram_px.has_value() && !draws_copy.empty())
  {
    const std::vector<std::pair<float, float>> test_points = BuildScreenPickGeometryTestPoints(*vram_px);
    bool first_test_point = true;
    for (const auto& [pcx, pcy] : test_points)
    {
      std::vector<u64> attempt;
      u32 geom = 0;
      u32 lookup_miss = 0;

      for (auto it = draws_copy.rbegin(); it != draws_copy.rend(); ++it)
      {
        if (!PixelHitsPickDraw(*it, pcx, pcy))
          continue;

        geom++;

        u64 id = 0;
        {
          std::unique_lock slock(s_state.mutex);
          if (!LookupRecordIdForPickKeyFlexible(s_state, it->key, &id))
          {
            lookup_miss++;
            continue;
          }
        }

        attempt.push_back(id);
      }

      if (!attempt.empty())
      {
        out_ids = std::move(attempt);
        diag.geometric_hits = geom;
        diag.lookup_failures_after_geometry = lookup_miss;
        diag.used_alternate_geometry = !first_test_point;
        break;
      }

      first_test_point = false;
    }
  }

  std::vector<u64> unique_out;
  unique_out.reserve(out_ids.size());
  std::unordered_set<u64> seen;
  for (const u64 id : out_ids)
  {
    if (seen.insert(id).second)
      unique_out.push_back(id);
  }

  const u32 unique_out_count = static_cast<u32>(unique_out.size());

  {
    std::unique_lock lock(s_screen_pick.mutex);
    s_screen_pick.pending_ui_results = std::move(unique_out);
    s_screen_pick.pending_results_valid = true;
  }

  {
    std::unique_lock dlock(s_screen_pick_diag_mutex);
    s_screen_pick_last_diagnostics = diag;
  }

  EmitTextureScreenPickTrace(fmt::format(
    "armed_start={} invalid_surface_map={} draws={} vram=({},{}) has_vram={} geom_hits={} lookup_miss={} "
    "alt_geom={} hist_fb={} out_ids={}",
    diag.armed_at_start ? 1 : 0, diag.invalid_surface_mapping ? 1 : 0, diag.draws_considered,
    diag.had_vram_texel ? diag.vram_texel_x : -1, diag.had_vram_texel ? diag.vram_texel_y : -1,
    diag.had_vram_texel ? 1 : 0, diag.geometric_hits, diag.lookup_failures_after_geometry,
    diag.used_alternate_geometry ? 1 : 0, diag.used_geometry_history_fallback ? 1 : 0, unique_out_count));
}

void RunScreenPickAtHostSurfaceCoordinates(const float surface_x, const float surface_y)
{
  if (!System::IsValid())
    return;

  const GSVector2 disp = g_gpu.ConvertScreenCoordinatesToDisplayCoordinates(GSVector2(surface_x, surface_y));
  const bool invalid_surface_mapping = (disp.x < 0.0f || disp.y < 0.0f);
  EmitTextureScreenPickTrace(fmt::format("surface=({},{}) display=({},{}) invalid_surface_map={}", surface_x, surface_y,
                                         disp.x, disp.y, invalid_surface_mapping ? 1 : 0));
  if (invalid_surface_mapping)
  {
    RunScreenPickWithVRAMPixel(std::nullopt, true);
    return;
  }

  const std::optional<GSVector2i> vram_px = g_gpu.MapDisplayCoordinatesToVRAMTexel(disp);
  if (vram_px.has_value())
  {
    EmitTextureScreenPickTrace(fmt::format("vram_texel=({},{})", vram_px->x, vram_px->y));
  }
  else
  {
    EmitTextureScreenPickTrace(
      "MapDisplayCoordinatesToVRAMTexel -> no texel (outside display VRAM window?)");
  }
  RunScreenPickWithVRAMPixel(vram_px, false);
}

void RunScreenPickAtDisplayCoordinates(const float display_x, const float display_y)
{
  if (!System::IsValid())
    return;

  const std::optional<GSVector2i> vram_px =
    g_gpu.MapDisplayCoordinatesToVRAMTexel(GSVector2(display_x, display_y));
  RunScreenPickWithVRAMPixel(vram_px, false);
}

ScreenPickDiagnostics GetLastScreenPickDiagnostics()
{
  std::unique_lock lock(s_screen_pick_diag_mutex);
  return s_screen_pick_last_diagnostics;
}

bool TakeScreenPickResults(std::vector<u64>* out_ordered_texture_ids)
{
  if (!out_ordered_texture_ids)
    return false;

  std::unique_lock lock(s_screen_pick.mutex);
  if (!s_screen_pick.pending_results_valid)
    return false;

  *out_ordered_texture_ids = std::move(s_screen_pick.pending_ui_results);
  s_screen_pick.pending_ui_results.clear();
  s_screen_pick.pending_results_valid = false;
  return true;
}

void DisarmScreenPick()
{
  std::unique_lock lock(s_screen_pick.mutex);
  s_screen_pick.armed = false;
  s_screen_pick.accumulating.clear();
  s_screen_pick.last_completed_frame.clear();
  s_screen_pick.pending_ui_results.clear();
  s_screen_pick.pending_results_valid = false;
}

} // namespace GPUTextureDebugger
