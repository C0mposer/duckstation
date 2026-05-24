// SPDX-FileCopyrightText: 2019-2026 DuckStation contributors
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "tas_types.h"

#include <vector>

class Error;
class ProgressCallback;

namespace TasSession {

/// Inactive: no TAS session. Editing: TAStudio-style — one mode for authoring and playback.
enum class Mode : u8
{
  Inactive,
  Editing,
};

Mode GetMode();
bool IsActive();

/// When true: host controllers overwrite the movie at the current frame (TAStudio "record").
/// When false: movie drives inputs; edit the piano roll freely.
void SetRecordEnabled(bool enabled);
bool IsRecordEnabled();

/// Invoked from System::DestroySystem before subsystems are torn down.
void OnSystemDestroying();

/// Invoked from System::LoadMemoryState after a rewind/runahead slot is restored. Memory states do not
/// serialize TAS movie cursor; without this, the next input phase replays the wrong movie rows.
void OnMemoryStateLoaded();

void Stop();

/// Core thread: begin a new TAS session (optionally embed a savestate blob taken now).
void StartRecording(bool capture_anchor_savestate);

/// Core thread: load a movie; if anchor is non-empty, loads it first (same session semantics as StartRecording).
void StartPlayback(std::vector<TasFrame> frames, std::vector<u8> anchor_state, u32 anchor_version);

/// After InputManager::PollSources() in System::FrameDone.
void OnEndOfFrameInputPhase();

/// Core thread: copy current movie inputs for UI / file export.
void CopyFrames(std::vector<TasFrame>* out);
void CopyFramesFrom(u32 start_index, std::vector<TasFrame>* out);

/// Core thread: snapshot for the editor.
void CopyFramesForUi(std::vector<TasFrame>* out, Mode* out_mode, size_t* playback_index);

/// Core thread: lightweight editor metadata for incremental UI refresh.
void GetEditorState(Mode* out_mode, size_t* playback_index, bool* out_record_enabled, u32* out_movie_size,
                    u64* out_movie_revision);

/// Core thread: last embedded anchor from StartRecording (or empty).
void CopyAnchor(std::vector<u8>* out_bytes, u32* out_version);

/// Core thread: true if a savestate anchor is embedded (required to seek past frame 0).
bool HasAnchor();

/// Core thread: overwrite or extend a row (gaps filled with neutral frames).
void SetMovieFrame(u32 index, const TasFrame& frame);

/// Core thread: BizHawk-style seek setup. Loads the nearest prior TAS state, then normal emulation runs forward
/// until the requested frame is reached. `pause_when_complete` controls whether the system pauses at the target.
/// `out_needs_run` is set when additional emulation must run after the load to reach the target frame.
bool BeginSeekPlaybackToFrame(u32 frame_index, bool pause_when_complete, bool* out_needs_run, Error* error);

/// Core thread: load anchor, then emulate until `frame_index` is reached (requires anchor if frame_index > 0).
/// When `progress` is non-null, updates/cancel apply during the replay loop (may be called from the core thread).
bool SeekPlaybackToFrame(u32 frame_index, Error* error, ProgressCallback* progress = nullptr);

} // namespace TasSession
