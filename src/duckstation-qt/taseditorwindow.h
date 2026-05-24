// SPDX-FileCopyrightText: 2019-2026 DuckStation contributors
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "core/tas_session.h"
#include "core/tas_types.h"

#include <QtWidgets/QMainWindow>

#include <limits>
#include <memory>
#include <QtCore/QString>
#include <utility>
#include <vector>

class QCheckBox;
class QCloseEvent;
class QLabel;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QTableWidgetItem;
class QTimer;
class QToolBar;

class QtAsyncTaskWithProgressDialog;
class TasMovieTableWidget;

class TasEditorWindow final : public QMainWindow
{
  friend class TasMovieTableWidget;

public:
  explicit TasEditorWindow(QWidget* parent);
  ~TasEditorWindow() override;

protected:
  void closeEvent(QCloseEvent* event) override;
  bool eventFilter(QObject* watched, QEvent* event) override;

private:
  struct RowEdit
  {
    u32 row = 0;
    TasFrame before{};
    TasFrame after{};
  };

  struct EditCommand
  {
    QString label;
    std::vector<RowEdit> rows;
  };

  void togglePlayPause();
  void setBookmarkFromCurrentFrame();
  void seekEmulationStart();
  void seekPreviousFrame();
  void frameAdvance();
  void onTableCellDoubleClicked(int row, int column);
  void editAnalogCell(int row, int column);
  void undoLastEdit();
  void redoLastEdit();

  static TasFrame ReadFrameFromTableRow(const QTableWidget* table, int row);
  static void WriteFrameToTableRow(QTableWidget* table, int row, const TasFrame& f, bool lock_manual_movie_edits);

  void refreshTable();
  void applyTableRefresh(std::vector<TasFrame> frames, bool have_frames, bool frames_are_tail, u32 frame_start_index,
                         TasSession::Mode mode, size_t playback_index, bool rec, u32 sys_frame, bool paused,
                         u32 movie_size, u64 movie_revision, u64 refresh_generation);
  void finishStartReplayFromEditsSnapshot(bool tas_active, bool has_anchor, u32 em_frame, u32 edit_range_min,
                                          u32 edit_range_max);
  void applyPlayheadHighlight(int playhead_row, int row_count);
  void applyCachedFramesToTable(bool lock_manual_movie_edits, bool force_full_rewrite, u32 start_row);
  void updateRefreshInterval(bool paused, u32 rows);
  void updateUndoRedoActions();
  void pushEditCommand(EditCommand cmd);
  void applyHistoryCommand(const EditCommand& cmd, bool use_after_frames);
  void updateCachedFrame(u32 row, const TasFrame& frame);
  void applyFrameUpdatesToCore(const std::vector<std::pair<u32, TasFrame>>& updates);
  void ensureEditableTailRows(int inclusive_row);
  void saveMovie();
  void loadMovie();
  void stopTas();
  void onTableItemChanged(QTableWidgetItem* item);
  /// Clears all inputs on selected table rows to neutral (Delete / Backspace). Returns true if handled.
  bool clearSelectedRowsToNeutral();
  void seekToFrame(bool resume_after_seek = false);
  void flushPaintedRowsToCore(std::vector<std::pair<u32, TasFrame>> updates);
  void noteInputEdits(u32 min_row, u32 max_row);
  void clearEditTracking();
  void startReplayFromEditsInternal();
  bool movieManualInputsAllowed() const;

  QToolBar* m_toolbar = nullptr;
  TasMovieTableWidget* m_table = nullptr;
  QLabel* m_status = nullptr;
  QLabel* m_playback_cursor_label = nullptr;
  QSpinBox* m_seek_spin = nullptr;
  QSpinBox* m_bookmark_frame_spin = nullptr;
  QCheckBox* m_bookmark_seek_on_resume_checkbox = nullptr;
  QPushButton* m_bookmark_from_here_button = nullptr;
  QCheckBox* m_record_checkbox = nullptr;
  QCheckBox* m_follow_playhead_checkbox = nullptr;
  QPushButton* m_btn_seek_start = nullptr;
  QPushButton* m_btn_frame_back = nullptr;
  QPushButton* m_btn_play_pause = nullptr;
  QPushButton* m_btn_frame_advance = nullptr;
  QPushButton* m_btn_seek_go = nullptr;
  QPushButton* m_rebuild_button = nullptr;
  QCheckBox* m_auto_rebuild_checkbox = nullptr;
  QTimer* m_auto_rebuild_debounce = nullptr;
  QAction* m_undo_action = nullptr;
  QAction* m_redo_action = nullptr;
  std::unique_ptr<QTimer> m_refresh_timer;
  bool m_block_table_item_changed = false;
  int m_last_playhead_row = -1;
  u32 m_edit_range_min = std::numeric_limits<u32>::max();
  u32 m_edit_range_max = 0;
  bool m_rebuild_running = false;
  QtAsyncTaskWithProgressDialog* m_rebuild_task = nullptr;
  TasSession::Mode m_cached_mode = TasSession::Mode::Inactive;
  bool m_cached_record_enabled = false;
  u32 m_last_emulation_frame = 0;
  u32 m_cached_movie_size = 0;
  u64 m_cached_movie_revision = 0;
  bool m_last_table_lock_state = false;
  bool m_refresh_pending = false;
  u64 m_refresh_generation = 0;
  std::vector<TasFrame> m_cached_frames;
  std::vector<EditCommand> m_undo_stack;
  std::vector<EditCommand> m_redo_stack;
  bool m_history_replay_active = false;
};
