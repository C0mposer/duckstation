// SPDX-FileCopyrightText: 2019-2026 DuckStation contributors
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "tas_determinism.h"
#include "settings.h"
#include "system.h"
#include "types.h"

#include "common/log.h"

LOG_CHANNEL(System);

namespace TasDeterminism {
namespace {

bool s_active = false;
Settings s_saved_settings{};
bool s_saved_fast_forward = false;
bool s_saved_turbo = false;

void ApplyStrictSettings(Settings& s)
{
  // CPU: interpreter only, no overclock, predictable fastmem.
  s.cpu_execution_mode = CPUExecutionMode::Interpreter;
  s.cpu_fastmem_mode = CPUFastmemMode::LUT;
  s.cpu_overclock_enable = false;
  s.cpu_overclock_active = false;
  s.cpu_overclock_numerator = 1;
  s.cpu_overclock_denominator = 1;
  s.cpu_recompiler_memory_exceptions = false;
  s.cpu_enable_8mb_ram = false;

  // CD-ROM: no read/seek speedups; keep MDEC path from re-enabling read speedup.
  s.cdrom_read_speedup = 1;
  s.cdrom_seek_speedup = 1;
  s.mdec_disable_cdrom_speedup = true;
  s.cdrom_readahead_sectors = 1;
  s.cdrom_load_image_to_ram = false;

  // No runahead, rewind, or runahead-specific input smoothing.
  s.runahead_frames = 0;
  s.runahead_for_analog_input = false;
  s.rewind_enable = false;

  // Host timing: flat 1x speed, no sync to host refresh, no turbo/fast-forward paths.
  s.emulation_speed = 1.0f;
  s.sync_to_host_refresh_rate = false;
  s.bios_fast_forward_boot = false;
  s.bios_patch_fast_boot = false;
  s.memory_card_fast_forward_access = false;

  // PGXP / GPU hacks that change math or behavior.
  s.gpu_pgxp_enable = false;
  s.gpu_pgxp_culling = false;
  s.gpu_pgxp_texture_correction = false;
  s.gpu_pgxp_color_correction = false;
  s.gpu_pgxp_vertex_cache = false;
  s.gpu_pgxp_cpu = false;
  s.gpu_pgxp_preserve_proj_fp = false;
  s.gpu_pgxp_depth_buffer = false;
  s.gpu_pgxp_disable_2d = false;
  s.gpu_pgxp_transparent_depth = false;
  s.gpu_widescreen_hack = false;
  s.gpu_widescreen_rendering = false;
  s.gpu_texture_cache = false;
  s.disable_all_enhancements = true;

  // GPU renderer / threading / resolution are left at the user's settings so TAS can run with hardware
  // rendering; core determinism is driven by interpreter + CD/input policy below.

  // Reduce DMA/GPU slice variance where settings expose it.
  s.dma_max_slice_ticks = Settings::DEFAULT_DMA_MAX_SLICE_TICKS;
  s.dma_halt_ticks = Settings::DEFAULT_DMA_HALT_TICKS;
  s.gpu_fifo_size = Settings::DEFAULT_GPU_FIFO_SIZE;
  s.gpu_max_run_ahead = Settings::DEFAULT_GPU_MAX_RUN_AHEAD;

  // Achievements / side channels.
  s.achievements_enabled = false;
  s.achievements_hardcore_mode = false;

  // Expansion devices that can add timing or I/O variance.
  s.pcdrv_enable = false;
  s.pcdrv_enable_writes = false;
  s.export_shared_memory = false;

  // Texture replacement / dumping changes hashes and GPU work.
  s.texture_replacements.enable_texture_replacements = false;
  s.texture_replacements.enable_vram_write_replacements = false;
  s.texture_replacements.preload_textures = false;
  s.texture_replacements.dump_textures = false;
  s.texture_replacements.dump_vram_writes = false;

  // GDB can halt or single-step externally.
#ifndef __ANDROID__
  s.enable_gdb_server = false;
#endif
}

} // namespace

bool IsActive()
{
  return s_active;
}

void Enter()
{
  if (s_active || !System::IsValid())
    return;

  s_saved_settings = g_settings;
  s_saved_fast_forward = System::IsFastForwardEnabled();
  s_saved_turbo = System::IsTurboEnabled();
  System::SetFastForwardEnabled(false);
  System::SetTurboEnabled(false);

  ApplyStrictSettings(g_settings);
  System::ApplySettings(false);

  s_active = true;
  INFO_LOG("TAS determinism engaged (interpreter, no CD speedups, no runahead/rewind/PGXP; GPU left as configured).");
}

void Exit()
{
  if (!s_active)
    return;

  g_settings = std::move(s_saved_settings);
  System::ApplySettings(false);
  System::SetFastForwardEnabled(s_saved_fast_forward);
  System::SetTurboEnabled(s_saved_turbo);

  s_active = false;
  INFO_LOG("TAS determinism released; restored user settings.");
}

} // namespace TasDeterminism
