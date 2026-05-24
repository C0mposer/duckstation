// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "gpu_types.h"

#include "common/gsvector.h"

#include <span>
#include <string>
#include <vector>

class Error;
class GPUBackend;

struct GPUBackendDrawPolygonCommand;
struct GPUBackendDrawPrecisePolygonCommand;
struct GPUBackendDrawRectangleCommand;

namespace GPUTextureDebugger {

enum class TextureDepth : u8
{
  Bpp4,
  Bpp8,
  Bpp16,
};

struct TextureRecord
{
  u64 id = 0;
  u32 last_seen_frame = 0;
  TextureDepth depth = TextureDepth::Bpp16;
  u8 page = 0;
  u16 palette_bits = 0;
  u16 texture_base_x = 0;
  u16 texture_base_y = 0;
  u16 clut_x = 0;
  u16 clut_y = 0;
  u16 uv_left = 0;
  u16 uv_top = 0;
  u16 uv_right = 0;
  u16 uv_bottom = 0;
  u16 vram_left = 0;
  u16 vram_top = 0;
  u16 vram_right = 0;
  u16 vram_bottom = 0;
  u32 draw_count = 0;
  bool has_semi_transparency = false;
  std::vector<u8> rgba;
};

struct Snapshot
{
  bool capture_enabled = false;
  bool capture_paused = false;
  bool vram_viewer_enabled = false;
  bool hardware_renderer_active = false;
  std::vector<TextureRecord> textures;
};

struct VRAMSnapshot
{
  u32 frame_number = 0;
  std::vector<u16> words;
  std::vector<u8> read_heatmap;
  std::vector<u8> write_heatmap;
};

bool IsCaptureEnabled();
bool IsCapturePaused();
bool IsCaptureActive();
bool IsVRAMViewerEnabled();
bool IsFrameSyncNeeded();

void SetCaptureEnabled(bool enabled);
void SetCapturePaused(bool paused);
void SetVRAMViewerEnabled(bool enabled);

void ClearTextures();
void ClearHeatmaps();

/// Drops tracked textures not seen since `current_frame - (frame_span_to_keep - 1)`, except ids in
/// `preserve_texture_ids` (e.g. pinned favorites and recent screen-pick hits). `frame_span_to_keep` 6 keeps the
/// current frame plus five prior. Intended for the texture viewer while capture is live.
void PruneTextureRecordsByFrameAge(u32 current_frame, u32 frame_span_to_keep,
                                   std::span<const u64> preserve_texture_ids);

Snapshot GetSnapshot();
bool GetTextureRecord(u64 id, TextureRecord* out_record);
VRAMSnapshot GetVRAMSnapshot();

void RequestPreviewRefresh(bool all_records);
void SyncFromCurrentGPU(bool refresh_all_records);
void OnFrameCompleted(GPUBackend* backend);

void TrackTextureUsage(const GPUDrawModeReg& mode_reg, GPUTexturePaletteReg palette, GPUTextureMode mode,
                       const GSVector4i& texel_rect, bool has_semi_transparency);
void TrackVRAMWriteRect(const GSVector4i& rect);

bool ExportTextureRaw(u64 id, const std::vector<u8>* rgba_override, const std::string& chosen_path, Error* error);
bool ExportTextureBMP(u64 id, const std::vector<u8>* rgba_override, const std::string& path, Error* error);
bool ImportTextureBMP(u64 id, const std::string& path, std::vector<u8>* out_rgba, Error* error);
bool ApplyTexturePixels(u64 id, std::span<const u8> rgba, Error* error);

/// Several indexed textures that share the same CLUT VRAM coordinates and depth. Builds one palette from the
/// concatenated RGBA of all updates, encodes every texture against that palette, writes texels, then writes CLUT
/// once (texture viewer group-atlas re-import).
struct IndexedTextureRGBAUpdate
{
  u64 texture_id = 0;
  std::span<const u8> rgba;
};

bool ApplyTexturePixelsIndexedSharedClutGroup(std::span<const IndexedTextureRGBAUpdate> updates, Error* error);
bool ApplyVRAMWords(u32 x, u32 y, u32 width, u32 height, std::span<const u16> words, Error* error);
bool ApplyVRAMColorRect(u32 x0, u32 y0, u32 x1, u32 y1, u16 color, Error* error);

// --- Screen pick (texture viewer): logs draws only while armed; resolves on click then disarms. ---

struct ScreenPickDiagnostics
{
  bool pick_ran = false;
  bool armed_at_start = false;
  bool invalid_surface_mapping = false;
  u32 draws_considered = 0;
  bool had_vram_texel = false;
  s32 vram_texel_x = 0;
  s32 vram_texel_y = 0;
  u32 geometric_hits = 0;
  u32 lookup_failures_after_geometry = 0;
  /// True when the winning hit used a translated test point (e.g. vertical page-flip vs. scan-out).
  bool used_alternate_geometry = false;
  /// True when armed-frame buffers were empty and pick used the rolling capture-time geometry history (e.g. paused).
  bool used_geometry_history_fallback = false;
};

void SetScreenPickArmed(bool armed);
bool IsScreenPickArmed();

/// Last completed screen pick (including empty results); for status / troubleshooting.
ScreenPickDiagnostics GetLastScreenPickDiagnostics();

/// Called at the start of each emulated frame (System::FrameDone) while armed: swaps draw buffers.
void OnEmulatedFrameBoundaryForScreenPick();

/// Logs a textured primitive while screen pick is armed and/or texture capture is on (history for paused pick).
void LogScreenPickTexturedPolygon(const GPUBackendDrawPolygonCommand* cmd, u32 num_vertices);
void LogScreenPickTexturedPolygonPrecise(const GPUBackendDrawPrecisePolygonCommand* cmd, u32 num_vertices);
void LogScreenPickTexturedRectangle(const GPUBackendDrawRectangleCommand* cmd);

/// Host surface coordinates (same space as ConvertScreenCoordinatesToDisplayCoordinates input). Runs on core thread.
void RunScreenPickAtHostSurfaceCoordinates(float surface_x, float surface_y);

/// Emulated display pixel coordinates (output of GPU::ConvertScreenCoordinatesToDisplayCoordinates). Runs on core
/// thread; use when the UI thread has already mapped host surface → display space.
void RunScreenPickAtDisplayCoordinates(float display_x, float display_y);

/// UI thread: if a pick completed since last call, fills ordered texture ids (most recent draw first) and returns true.
bool TakeScreenPickResults(std::vector<u64>* out_ordered_texture_ids);

/// Clears armed state, pending buffers, and in-flight results (e.g. when closing the texture viewer).
void DisarmScreenPick();

} // namespace GPUTextureDebugger
