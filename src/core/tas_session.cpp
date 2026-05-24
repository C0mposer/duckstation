// SPDX-FileCopyrightText: 2019-2026 DuckStation contributors
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "tas_session.h"
#include "analog_controller.h"
#include "bus.h"
#include "cpu_core.h"
#include "digital_controller.h"
#include "pad.h"
#include "save_state_version.h"
#include "settings.h"
#include "system.h"
#include "tas_determinism.h"
#include "video_thread.h"

#include "common/error.h"
#include "common/log.h"
#include "common/progress_callback.h"

#include "controller.h"

#include <algorithm>
#include <limits>
#include <map>

LOG_CHANNEL(System);

namespace TasSession {
namespace {

Mode s_mode = Mode::Inactive;
std::vector<TasFrame> s_movie;
size_t s_playback_index = 0;
u64 s_movie_revision = 0;

bool s_record_enabled = false;
bool s_restore_record_after_seek = false;
bool s_seek_active = false;
bool s_seek_pause_when_complete = false;
u32 s_seek_target_frame = 0;

std::vector<u8> s_anchor_state;
u32 s_anchor_version = 0;

struct CachedState
{
  u32 frame_index = 0;
  u32 playback_index = 0;
  bool record_enabled = false;
  u32 version = 0;
  std::vector<u8> data;
};

/// Keyed by `playback_index` (movie row / TAS playback cursor after each input phase).
std::map<u32, CachedState> s_state_cache;
size_t s_state_cache_bytes = 0;
/// Highest playback index verified this session (BizHawk-style greenzone "frontier" for tiering).
size_t s_verified_frontier = 0;

static TasFrame NeutralTasFrame()
{
  return TasFrame{};
}

static u16 ReadPadButtons(u32 slot)
{
  Controller* const c = Pad::GetController(slot);
  if (!c)
    return 0;

  switch (c->GetType())
  {
    case ControllerType::DigitalController:
      return static_cast<DigitalController*>(c)->GetButtonStateBits() & 0xFFFFu;

    case ControllerType::AnalogController:
      return static_cast<u16>(static_cast<AnalogController*>(c)->GetButtonStateBits() & 0xFFFFu);

    default:
      return 0;
  }
}

static u32 ReadPadAnalogPack(u32 slot)
{
  Controller* const c = Pad::GetController(slot);
  if (!c || c->GetType() != ControllerType::AnalogController)
    return TasFrame::ANALOG_NEUTRAL_PACK;

  const auto bytes = static_cast<AnalogController*>(c)->GetAnalogInputBytes();
  return bytes.has_value() ? bytes.value() : TasFrame::ANALOG_NEUTRAL_PACK;
}

static TasFrame CaptureFrameFromPads()
{
  TasFrame f{};
  f.pad0_buttons = ReadPadButtons(0);
  f.pad1_buttons = ReadPadButtons(1);
  f.pad0_analog = ReadPadAnalogPack(0);
  f.pad1_analog = ReadPadAnalogPack(1);
  return f;
}

static void ApplyPadButtons(u32 slot, u16 bits)
{
  Controller* const c = Pad::GetController(slot);
  if (!c)
    return;

  const auto apply_digital = [c, bits](u32 max_button) {
    for (u32 i = 0; i < max_button; i++)
      c->SetBindState(i, ((bits >> i) & 1u) ? 1.0f : 0.0f);
  };

  switch (c->GetType())
  {
    case ControllerType::DigitalController:
      apply_digital(static_cast<u32>(DigitalController::Button::Count));
      break;

    case ControllerType::AnalogController:
      apply_digital(16u);
      break;

    default:
      break;
  }
}

static void UnpackAnalog(u32 pack, u8* lx, u8* ly, u8* rx, u8* ry)
{
  *ry = static_cast<u8>((pack >> 8) & 0xFFu);
  *rx = static_cast<u8>(pack & 0xFFu);
  *lx = static_cast<u8>((pack >> 16) & 0xFFu);
  *ly = static_cast<u8>((pack >> 24) & 0xFFu);
}

static void ApplyPadAnalog(u32 slot, u32 analog_pack)
{
  Controller* const c = Pad::GetController(slot);
  if (!c || c->GetType() != ControllerType::AnalogController)
    return;

  u8 lx{}, ly{}, rx{}, ry{};
  UnpackAnalog(analog_pack, &lx, &ly, &rx, &ry);
  static_cast<AnalogController*>(c)->ApplyTasAxes(lx, ly, rx, ry);
}

static void ApplyTasFrame(const TasFrame& f)
{
  ApplyPadButtons(0, f.pad0_buttons);
  ApplyPadButtons(1, f.pad1_buttons);
  ApplyPadAnalog(0, f.pad0_analog);
  ApplyPadAnalog(1, f.pad1_analog);
}

static void AdvanceOneVideoFrameFromCpu()
{
  const u32 start = System::GetFrameNumber();
  u32 guard = 0;
  while (System::IsValid() && System::GetFrameNumber() == start && guard++ < 500000000u)
    CPU::Execute();
}

static size_t GreenzoneMaxBytes()
{
  const u32 mb = std::clamp<u32>(g_settings.tas_greenzone_max_mb, 32u, 4096u);
  return static_cast<size_t>(mb) * 1024u * 1024u;
}

static u32 MaxMergeGapForDistanceFromFrontier(u64 distance_frames)
{
  const u32 tail_w = std::max(1u, g_settings.tas_greenzone_tail_window_frames);
  const u32 mid_w = std::max(1u, g_settings.tas_greenzone_mid_window_frames);
  const u32 mid_i = std::max(1u, g_settings.tas_greenzone_mid_interval);
  const u32 anc_i = std::max(1u, g_settings.tas_greenzone_ancient_interval);
  if (distance_frames <= tail_w)
    return std::numeric_limits<u32>::max();
  if (distance_frames <= static_cast<u64>(tail_w) + static_cast<u64>(mid_w))
    return std::max(mid_i * 4u, 64u);
  return std::max(anc_i * 4u, 5000u);
}

static bool ShouldCaptureGreenzoneState(u32 playback_index)
{
  const u32 tail_i = std::max(1u, g_settings.tas_greenzone_tail_interval);
  const u32 mid_i = std::max(1u, g_settings.tas_greenzone_mid_interval);
  const u32 anc_i = std::max(1u, g_settings.tas_greenzone_ancient_interval);
  const u32 tail_w = std::max(1u, g_settings.tas_greenzone_tail_window_frames);
  const u32 mid_w = std::max(1u, g_settings.tas_greenzone_mid_window_frames);
  const u32 seek_iv = std::max(mid_i, g_settings.tas_greenzone_seek_capture_interval);

  if (s_seek_active)
    return (playback_index % seek_iv) == 0;

  const u64 frontier = s_verified_frontier;
  if (playback_index > frontier)
    return (playback_index % anc_i) == 0;

  const u64 dist = frontier - static_cast<u64>(playback_index);
  if (dist <= tail_w)
    return (playback_index % tail_i) == 0;
  if (dist <= static_cast<u64>(tail_w) + static_cast<u64>(mid_w))
    return (playback_index % mid_i) == 0;
  return (playback_index % anc_i) == 0;
}

static void EvictGreenzoneToBudget()
{
  const size_t cap = GreenzoneMaxBytes();
  u32 safety = 0;
  while (s_state_cache_bytes > cap && s_state_cache.size() > 1 && safety++ < 50000)
  {
    bool removed = false;
    const u64 frontier = s_verified_frontier;
    const u32 tail_w = std::max(1u, g_settings.tas_greenzone_tail_window_frames);

    for (auto it = s_state_cache.begin(); it != s_state_cache.end();)
    {
      const u32 k = it->first;
      const u64 dist = (k <= frontier) ? (frontier - static_cast<u64>(k)) : (frontier + 1000000ull);
      if (dist <= tail_w)
      {
        ++it;
        continue;
      }

      auto next_it = std::next(it);
      if (next_it == s_state_cache.end())
      {
        ++it;
        continue;
      }

      const u32 prev_key = (it == s_state_cache.begin()) ? 0u : std::prev(it)->first;
      const u32 gap_if_remove = next_it->first - prev_key;
      if (gap_if_remove <= MaxMergeGapForDistanceFromFrontier(dist))
      {
        s_state_cache_bytes -= it->second.data.size();
        it = s_state_cache.erase(it);
        removed = true;
        break;
      }

      ++it;
    }

    if (!removed)
    {
      bool forced = false;
      for (auto it = s_state_cache.begin(); it != s_state_cache.end(); ++it)
      {
        const u32 k = it->first;
        const u64 dist = (k <= frontier) ? (frontier - static_cast<u64>(k)) : (frontier + 1000000ull);
        if (dist <= tail_w)
          continue;
        s_state_cache_bytes -= it->second.data.size();
        s_state_cache.erase(it);
        forced = true;
        break;
      }
      if (!forced)
        break;
    }
  }
}

static void ClearCachedStates()
{
  s_state_cache.clear();
  s_state_cache_bytes = 0;
  s_verified_frontier = 0;
}

/// Remove cached states strictly after `frame_index` (movie edit invalidates future timeline).
static void InvalidateCachedStatesAfterFrame(u32 frame_index)
{
  for (auto it = s_state_cache.upper_bound(frame_index); it != s_state_cache.end();)
  {
    s_state_cache_bytes -= it->second.data.size();
    it = s_state_cache.erase(it);
  }
}

/// Rewind/runahead memory slots are captured in System::FrameDone before OnEndOfFrameInputPhase, so the
/// movie row for the current display frame is `GetFrameNumber() - 1` (not the post-phase equality used by greenzone).
static void OnMemoryStateLoadedInternal()
{
  if (s_mode != Mode::Editing)
    return;

  if (s_seek_active)
  {
    s_seek_active = false;
    s_seek_pause_when_complete = false;
    s_seek_target_frame = 0;
    s_record_enabled = s_restore_record_after_seek;
    s_restore_record_after_seek = false;
  }

  const u32 fn = System::GetFrameNumber();
  s_playback_index = (fn > 0u) ? (static_cast<size_t>(fn) - 1u) : 0u;
  const u32 invalidate_after = (fn > 0u) ? (fn - 1u) : 0u;
  InvalidateCachedStatesAfterFrame(invalidate_after);
  s_verified_frontier = std::min(s_verified_frontier, static_cast<size_t>(fn));
}

static bool CaptureStateForFrame(u32 frame_index)
{
  if (!System::IsValid())
    return false;

  if (s_state_cache.find(frame_index) != s_state_cache.end())
    return true;

  std::vector<u8> buf(System::GetMaxSaveStateSize(Bus::g_ram_size > Bus::RAM_2MB_SIZE));
  size_t sz = 0;
  Error error;
  if (!System::SaveStateDataToBuffer(buf, &sz, &error))
    return false;

  buf.resize(sz);

  for (auto it = s_state_cache.lower_bound(frame_index); it != s_state_cache.end();)
  {
    s_state_cache_bytes -= it->second.data.size();
    it = s_state_cache.erase(it);
  }

  s_state_cache_bytes += buf.size();
  s_state_cache.emplace(
    frame_index, CachedState{System::GetFrameNumber(), frame_index, s_record_enabled, SAVE_STATE_VERSION, std::move(buf)});

  s_verified_frontier = std::max(s_verified_frontier, static_cast<size_t>(frame_index));
  EvictGreenzoneToBudget();
  return true;
}

static const CachedState* FindBestCachedState(u32 frame_index)
{
  auto it = s_state_cache.upper_bound(frame_index);
  if (it == s_state_cache.begin())
    return nullptr;
  --it;
  return &it->second;
}

static void ClearPendingSeek()
{
  s_seek_active = false;
  s_seek_pause_when_complete = false;
  s_seek_target_frame = 0;
  s_restore_record_after_seek = false;
}

static bool LoadClosestStateForFrame(u32 frame_index, Error* error, u32* out_start_playback_index)
{
  const CachedState* const cached_start = FindBestCachedState(frame_index);
  if (frame_index > 0 && s_anchor_state.empty() && cached_start == nullptr)
  {
    Error::SetStringView(error, "Seeking past frame 0 requires an embedded anchor savestate in the movie.");
    return false;
  }

  u32 start_frame = 0;
  if (cached_start)
  {
    Error load_err;
    if (!System::LoadStateDataFromBuffer(cached_start->data, cached_start->version, &load_err, true))
    {
      Error::SetString(error, load_err.GetDescription());
      return false;
    }
    start_frame = cached_start->playback_index;
  }
  else if (!s_anchor_state.empty())
  {
    Error load_err;
    if (!System::LoadStateDataFromBuffer(s_anchor_state, s_anchor_version, &load_err, true))
    {
      Error::SetString(error, load_err.GetDescription());
      return false;
    }
  }

  s_playback_index = static_cast<size_t>(start_frame);
  if (out_start_playback_index)
    *out_start_playback_index = start_frame;
  return true;
}

} // namespace

Mode GetMode()
{
  return s_mode;
}

bool IsActive()
{
  return s_mode != Mode::Inactive;
}

void SetRecordEnabled(bool enabled)
{
  s_record_enabled = enabled;
}

bool IsRecordEnabled()
{
  return s_record_enabled;
}

void OnSystemDestroying()
{
  Stop();
}

void OnMemoryStateLoaded()
{
  OnMemoryStateLoadedInternal();
}

void Stop()
{
  s_mode = Mode::Inactive;
  s_movie.clear();
  s_playback_index = 0;
  s_movie_revision++;
  s_record_enabled = false;
  s_anchor_state.clear();
  s_anchor_version = 0;
  ClearPendingSeek();
  ClearCachedStates();

  if (TasDeterminism::IsActive())
    TasDeterminism::Exit();
}

void StartRecording(bool capture_anchor_savestate)
{
  if (!System::IsValid())
    return;

  s_mode = Mode::Inactive;
  s_movie.clear();
  s_playback_index = 0;
  s_record_enabled = false;
  s_anchor_state.clear();
  s_anchor_version = 0;
  ClearPendingSeek();
  ClearCachedStates();

  if (!TasDeterminism::IsActive())
    TasDeterminism::Enter();

  if (capture_anchor_savestate)
  {
    std::vector<u8> buf(System::GetMaxSaveStateSize(Bus::g_ram_size > Bus::RAM_2MB_SIZE));
    size_t sz = 0;
    Error error;
    if (System::SaveStateDataToBuffer(buf, &sz, &error))
    {
      s_anchor_state.assign(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(sz));
      s_anchor_version = SAVE_STATE_VERSION;
    }
    else
    {
      WARNING_LOG("Failed to capture TAS anchor savestate: {}", error.GetDescription());
    }
  }

  s_mode = Mode::Editing;
  s_movie_revision++;
  ClearPendingSeek();
}

void StartPlayback(std::vector<TasFrame> frames, std::vector<u8> anchor_state, u32 anchor_version)
{
  if (!System::IsValid())
    return;

  Stop();
  TasDeterminism::Enter();

  if (!anchor_state.empty())
  {
    Error error;
    if (!System::LoadStateDataFromBuffer(anchor_state, anchor_version, &error, true))
      WARNING_LOG("Failed to load TAS anchor savestate: {}", error.GetDescription());
  }

  s_movie = std::move(frames);
  s_playback_index = 0;
  s_record_enabled = false;
  s_mode = Mode::Editing;
  s_movie_revision++;
  ClearPendingSeek();
  ClearCachedStates();
}

void OnEndOfFrameInputPhase()
{
  if (!System::IsValid() || s_mode != Mode::Editing)
    return;

  const size_t idx = s_playback_index;
  if (s_record_enabled)
  {
    TasFrame cap = CaptureFrameFromPads();
    if (idx >= s_movie.size())
      s_movie.resize(idx + 1, NeutralTasFrame());
    if (s_movie[idx].pad0_buttons != cap.pad0_buttons || s_movie[idx].pad1_buttons != cap.pad1_buttons ||
        s_movie[idx].pad0_analog != cap.pad0_analog || s_movie[idx].pad1_analog != cap.pad1_analog)
    {
      s_movie[idx] = cap;
      s_movie_revision++;
    }
    else
    {
      s_movie[idx] = cap;
    }
    ApplyTasFrame(cap);
  }
  else
  {
    TasFrame f;
    if (idx < s_movie.size())
    {
      f = s_movie[idx];
    }
    else
    {
      // Past the authored movie: keep the reel aligned with playback by extending rows. Do not
      // use CaptureFrameFromPads() here — it reads emulated pads already driven by ApplyTasFrame,
      // so the last movie inputs (e.g. held square) would feed back forever and flood the table.
      f = NeutralTasFrame();
      s_movie.resize(idx + 1, NeutralTasFrame());
      s_movie[idx] = f;
      s_movie_revision++;
    }
    ApplyTasFrame(f);
  }

  s_playback_index++;
  s_verified_frontier = std::max(s_verified_frontier, s_playback_index);
  if (ShouldCaptureGreenzoneState(static_cast<u32>(s_playback_index)))
    CaptureStateForFrame(static_cast<u32>(s_playback_index));

  if (s_seek_active && System::GetFrameNumber() >= s_seek_target_frame)
  {
    s_seek_active = false;
    s_record_enabled = s_restore_record_after_seek;
    s_restore_record_after_seek = false;
    CaptureStateForFrame(static_cast<u32>(s_playback_index));
    if (s_seek_pause_when_complete && System::CanPauseSystem(false))
      System::PauseSystem(true);
    s_seek_pause_when_complete = false;
  }
}

void CopyFrames(std::vector<TasFrame>* out)
{
  if (!out)
    return;
  *out = s_movie;
}

void CopyFramesFrom(u32 start_index, std::vector<TasFrame>* out)
{
  if (!out)
    return;

  const size_t start = static_cast<size_t>(start_index);
  if (start >= s_movie.size())
  {
    out->clear();
    return;
  }

  out->assign(s_movie.begin() + static_cast<std::ptrdiff_t>(start), s_movie.end());
}

void CopyFramesForUi(std::vector<TasFrame>* out, Mode* out_mode, size_t* playback_index)
{
  if (out_mode)
    *out_mode = s_mode;
  if (playback_index)
    *playback_index = (s_mode == Mode::Editing) ? s_playback_index : 0;

  if (!out)
    return;

  *out = s_movie;
}

void GetEditorState(Mode* out_mode, size_t* playback_index, bool* out_record_enabled, u32* out_movie_size,
                    u64* out_movie_revision)
{
  if (out_mode)
    *out_mode = s_mode;
  if (playback_index)
    *playback_index = (s_mode == Mode::Editing) ? s_playback_index : 0;
  if (out_record_enabled)
    *out_record_enabled = s_record_enabled;
  if (out_movie_size)
    *out_movie_size = static_cast<u32>(s_movie.size());
  if (out_movie_revision)
    *out_movie_revision = s_movie_revision;
}

void CopyAnchor(std::vector<u8>* out_bytes, u32* out_version)
{
  if (out_bytes)
    *out_bytes = s_anchor_state;
  if (out_version)
    *out_version = s_anchor_version;
}

bool HasAnchor()
{
  return !s_anchor_state.empty();
}

void SetMovieFrame(u32 index, const TasFrame& frame)
{
  if (index >= s_movie.size())
    s_movie.resize(static_cast<size_t>(index) + 1, NeutralTasFrame());
  TasFrame& dst = s_movie[static_cast<size_t>(index)];
  if (dst.pad0_buttons == frame.pad0_buttons && dst.pad1_buttons == frame.pad1_buttons &&
      dst.pad0_analog == frame.pad0_analog && dst.pad1_analog == frame.pad1_analog)
  {
    return;
  }
  dst = frame;
  s_movie_revision++;
  InvalidateCachedStatesAfterFrame(index);
  s_verified_frontier = std::min(s_verified_frontier, static_cast<size_t>(index) + 1u);
  if (s_seek_active && index <= s_seek_target_frame)
    ClearPendingSeek();
}

bool BeginSeekPlaybackToFrame(u32 frame_index, bool pause_when_complete, bool* out_needs_run, Error* error)
{
  if (!System::IsValid())
  {
    Error::SetStringView(error, "System is not valid.");
    return false;
  }

  const u32 framebuffer_frame = (frame_index > 0) ? (frame_index - 1u) : 0u;
  u32 start_frame = 0;
  if (!LoadClosestStateForFrame(framebuffer_frame, error, &start_frame))
    return false;

  VideoThread::SyncThread(false);
  VideoThread::PresentCurrentFrame();
  VideoThread::SyncThread(false);

  const bool needs_run = (System::GetFrameNumber() < frame_index);
  if (out_needs_run)
    *out_needs_run = needs_run;

  const bool restore_record = s_record_enabled;
  s_record_enabled = false;

  if (!needs_run)
  {
    ClearPendingSeek();
    s_record_enabled = restore_record;
    if (pause_when_complete && System::CanPauseSystem(false))
      System::PauseSystem(true);
    return true;
  }

  s_seek_active = true;
  s_seek_pause_when_complete = pause_when_complete;
  s_seek_target_frame = frame_index;
  s_restore_record_after_seek = restore_record;
  return true;
}

bool SeekPlaybackToFrame(u32 frame_index, Error* error, ProgressCallback* progress)
{
  if (!System::IsValid())
  {
    Error::SetStringView(error, "System is not valid.");
    return false;
  }

  u32 start_frame = 0;
  if (!LoadClosestStateForFrame(frame_index, error, &start_frame))
    return false;

  if (progress)
  {
    progress->SetCancellable(true);
    const u32 range = (frame_index > start_frame) ? (frame_index - start_frame) : 1u;
    progress->SetProgressRange(range);
    progress->SetProgressValue(0);
  }

  for (u32 i = start_frame; i < frame_index; i++)
  {
    if (progress && progress->IsCancelled())
    {
      s_playback_index = static_cast<size_t>(i);
      Error::SetStringView(error, "Replay cancelled.");
      return false;
    }

    const TasFrame f = (i < s_movie.size()) ? s_movie[i] : NeutralTasFrame();
    ApplyTasFrame(f);
    AdvanceOneVideoFrameFromCpu();
    if (!System::IsValid())
    {
      Error::SetStringView(error, "System became invalid during seek.");
      return false;
    }

    if (progress)
    {
      if ((i & 31u) == 31u || (i + 1u) == frame_index)
        progress->SetProgressValue((i + 1u) - start_frame);
    }
  }

  if (progress)
  {
    const u32 range = (frame_index > start_frame) ? (frame_index - start_frame) : 1u;
    progress->SetProgressValue(range);
  }

  s_playback_index = static_cast<size_t>(frame_index);
  // Synchronous seek jumps without stepping OnEndOfFrameInputPhase; align the greenzone frontier to the new head.
  s_verified_frontier = static_cast<size_t>(frame_index);
  ApplyTasFrame((frame_index < s_movie.size()) ? s_movie[static_cast<size_t>(frame_index)] : NeutralTasFrame());
  CaptureStateForFrame(frame_index);
  VideoThread::SyncThread(false);
  VideoThread::PresentCurrentFrame();
  VideoThread::SyncThread(false);
  return true;
}

} // namespace TasSession
