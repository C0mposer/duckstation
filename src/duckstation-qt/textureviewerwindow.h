// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "core/gpu_texture_debugger.h"

#include <QtCore/QPointer>
#include <QtCore/QTimer>
#include <QtCore/QPointF>
#include <QtGui/QImage>
#include <QtWidgets/QWidget>

#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

class QCheckBox;
class QCloseEvent;
class QComboBox;
class QTabBar;
class QStackedWidget;
class QListWidget;
class QLineEdit;
class QLabel;
class QListWidgetItem;
class QPushButton;
class QSlider;
class QToolButton;
class QDialog;
class TextureScreenPickEventFilter;

class TextureViewerWindow final : public QWidget
{
  Q_OBJECT
  friend class TextureScreenPickEventFilter;

public:
  explicit TextureViewerWindow(QWidget* parent = nullptr);
  ~TextureViewerWindow() override;

  /// Session-original RGBA captured on first texture-editor open per id (cleared when the viewer closes or list clears).
  void ensureSessionOriginalPixelsForTexture(u64 id);
  QImage sessionOriginalImageFor(u64 id);
  bool hasSessionOriginalPixelsForTexture(u64 id) const;

  /// Restores session-original VRAM for indexed textures (exact CLUT + texels) or applies decoded RGBA for 16bpp.
  bool applySessionOriginalVRAMRestore(u64 id, QString* out_error = nullptr);

Q_SIGNALS:
  void closed();

protected:
  void closeEvent(QCloseEvent* event) override;

private:
  void setupUi();
  void connectUi();
  void updateSnapshot();
  void refreshNow();
  void rebuildTextureList();
  void updatePreview();
  void updateStatus();
  void setCaptureEnabled(bool enabled);
  void setCapturePaused(bool paused);
  void clearTrackedTextures();
  void openSelectedTextureEditor();
  void openTextureEditorForTextureId(u64 id);
  void viewSelectedTextureInVRAM(bool focus_clut);
  void viewSelectedTextureInVRAMWithClutPreview();
  void viewTextureRecordInVRAM(const GPUTextureDebugger::TextureRecord& record, bool focus_clut);
  void viewTextureRecordInVRAMWithClutPreview(const GPUTextureDebugger::TextureRecord& record);
  void onTextureContextMenuRequested(const QPoint& pos);
  void onGroupMemberContextMenuRequested(const QPoint& pos);
  void showTextureContextMenuForList(QListWidget* list, const QPoint& pos);
  void toggleSelectedFavorite();
  bool passesFilter(const GPUTextureDebugger::TextureRecord& record) const;
  std::optional<GPUTextureDebugger::TextureRecord> selectedRecord() const;
  u64 selectedTextureId() const;
  QListWidgetItem* findItemById(u64 id) const;
  bool isFavoriteTextureId(u64 id) const;
  void setFavoriteTextureId(u64 id, bool favorite);
  void updateFavoriteButton();
  void startPickFromScreenMode();
  void cancelPickFromScreenMode();
  void finishScreenPickFromDisplay(const QPointF& surface_pos);
  void removeScreenPickEventFilter();

  static QImage makeRecordImage(const GPUTextureDebugger::TextureRecord& record);
  static QString describeRecord(const GPUTextureDebugger::TextureRecord& record);

  void revertSelectedTextureToSessionOriginal();
  void revertTextureToSessionOriginalById(u64 id);

  void rebuildClutGroupMapFromSnapshot();
  void pruneManualTextureGroups();
  void rebuildGroupListUi(const QString& prefer_select_row_id = QString());
  void showGroupTabAndSelectRowForTexture(u64 texture_id);
  void refreshGroupMemberList();
  void updateGroupMemberPreview();
  void onCreateManualGroupFromSelection();
  void onExportSelectedGroupAtlas();
  void onImportGroupAtlas();
  void pollGroupAtlasWatchFile();
  QString clutGroupKeyString(const GPUTextureDebugger::TextureRecord& record) const;
  std::vector<u64> textureIdsForSelectedGroupRow() const;
  bool passesFilterForTab(const GPUTextureDebugger::TextureRecord& record, int tab_index) const;
  bool applyGroupAtlasImport(const QString& bmp_path, const QString& json_path, QString* out_error);

  QTimer m_refresh_timer;
  QTabBar* m_view_tab_bar = nullptr;
  QStackedWidget* m_view_stack = nullptr;
  QWidget* m_textures_page = nullptr;
  QWidget* m_groups_page = nullptr;
  QListWidget* m_group_list = nullptr;
  QListWidget* m_group_member_list = nullptr;
  QLabel* m_group_preview_label = nullptr;
  QLabel* m_group_details_label = nullptr;
  QPushButton* m_create_manual_group_button = nullptr;
  QPushButton* m_group_export_atlas_button = nullptr;
  QPushButton* m_group_import_atlas_button = nullptr;
  QCheckBox* m_group_auto_watch_atlas_checkbox = nullptr;
  QTimer m_group_atlas_watch_timer;
  QString m_group_atlas_watch_bmp_path;
  QDateTime m_group_atlas_watch_timestamp;

  struct ManualTextureGroup
  {
    QString name;
    std::vector<u64> texture_ids;
  };
  std::vector<ManualTextureGroup> m_manual_texture_groups;
  std::unordered_map<std::string, std::vector<u64>> m_clut_group_key_to_ids;

  QListWidget* m_texture_list = nullptr;
  QLineEdit* m_filter_edit = nullptr;
  QComboBox* m_depth_filter_combo = nullptr;
  QComboBox* m_sort_combo = nullptr;
  QSlider* m_thumbnail_size_slider = nullptr;
  QLabel* m_preview_label = nullptr;
  QLabel* m_details_label = nullptr;
  QLabel* m_status_label = nullptr;
  QCheckBox* m_enable_capture_checkbox = nullptr;
  QCheckBox* m_pause_capture_checkbox = nullptr;
  /// When checked, do not age-prune tracked textures (original unlimited capture). Off by default.
  QCheckBox* m_always_capture_checkbox = nullptr;
  QPushButton* m_edit_button = nullptr;
  QPushButton* m_view_texture_button = nullptr;
  QPushButton* m_view_clut_button = nullptr;
  QPushButton* m_view_texture_clut_preview_button = nullptr;
  QToolButton* m_favorite_button = nullptr;
  QPushButton* m_pick_from_screen_button = nullptr;
  QObject* m_screen_pick_event_filter = nullptr;

  GPUTextureDebugger::Snapshot m_snapshot;
  std::vector<u64> m_favorite_texture_ids;
  std::vector<u64> m_last_screen_pick_ids;
  bool m_screen_pick_waiting_click = false;
  /// After a successful screen pick we auto-pause capture; switching back to Captured resumes only if this is set.
  bool m_auto_paused_for_screen_pick = false;
  bool m_rebuilding_list = false;

  /// When non-null, "Edit Texture" reuses this dialog and fully resets it for the new record.
  QPointer<QDialog> m_texture_editor_dialog;

  /// First captured RGBA8 decode per texture id while this window is open; used for revert / texture editor.
  std::unordered_map<u64, std::vector<u8>> m_session_original_rgba_by_texture;

  /// For 4/8bpp textures, exact VRAM halfwords for the CLUT row and packed texel region at first editor open.
  struct SessionOriginalIndexedVRAMSnapshot
  {
    u16 clut_x{};
    u16 clut_y{};
    u16 vram_left{};
    u16 vram_top{};
    u16 vram_right{};
    u16 vram_bottom{};
    std::vector<u16> clut_words;
    std::vector<u16> texel_words;
  };
  std::unordered_map<u64, SessionOriginalIndexedVRAMSnapshot> m_session_original_indexed_vram_by_texture;
};
