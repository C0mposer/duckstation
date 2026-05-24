// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "core/gpu_texture_debugger.h"

#include <QtCore/QTimer>
#include <QtWidgets/QWidget>

#include <optional>

class QCheckBox;
class QCloseEvent;
class QComboBox;
class QLabel;
class QScrollArea;
class QSlider;
class QSpinBox;
class QGridLayout;
class QPushButton;
class QResizeEvent;
class VRAMCanvasWidget;

class VRAMViewerWindow final : public QWidget
{
  Q_OBJECT

public:
  explicit VRAMViewerWindow(QWidget* parent = nullptr);
  ~VRAMViewerWindow() override;

  enum class TextureFocusKind : u8
  {
    RawVRAM16,
    ClutPaletteRow,
    DecodedThroughClut,
  };

  void focusTextureRecord(u64 id, TextureFocusKind kind);

Q_SIGNALS:
  void closed();

protected:
  void closeEvent(QCloseEvent* event) override;
  void resizeEvent(QResizeEvent* event) override;

private:
  enum class ViewMode : u8
  {
    Bpp4 = 0,
    Bpp8 = 1,
    Bpp16 = 2,
    Bpp24 = 3,
  };

  void setupUi();
  void connectUi();
  void refreshNow();
  void updateSnapshot();
  void updateStatus();
  /// @param zoom_anchor_viewport If set and zoom level changes, scroll is adjusted so the same VRAM
  /// pixel stays under this point (scroll-area viewport coordinates).
  void applyViewStateToCanvas(std::optional<QPoint> zoom_anchor_viewport = std::nullopt);
  void syncScrollLayout();
  QPoint canvasContentOrigin() const;
  void updateVramScrollOverscan();
  /// If the whole scroll content fits in the viewport, scroll max is 0 and centering cannot move; bump zoom.
  void ensureZoomScrollableForCentering();
  void centerOnRect(const QRect& rect);
  void zoomToFitRect(const QRect& view_rect);
  void editSelectionColor();
  void exportSelectionBMP();
  void importSelectionBMP();
  void copySelectionBMP();
  void pasteSelectionBMP();
  void setViewMode(ViewMode mode);
  ViewMode currentViewMode() const;

  QTimer m_refresh_timer;
  QTimer m_focus_flash_timer;
  QScrollArea* m_scroll_area = nullptr;
  VRAMCanvasWidget* m_canvas = nullptr;
  QComboBox* m_mode_combo = nullptr;
  QSlider* m_zoom_slider = nullptr;
  QSpinBox* m_clut_x_spin = nullptr;
  QSpinBox* m_clut_y_spin = nullptr;
  QCheckBox* m_alpha_checkbox = nullptr;
  QCheckBox* m_greyscale_checkbox = nullptr;
  QCheckBox* m_grid_checkbox = nullptr;
  QCheckBox* m_read_highlight_checkbox = nullptr;
  QCheckBox* m_write_highlight_checkbox = nullptr;
  QPushButton* m_pick_clut_button = nullptr;
  QPushButton* m_clear_highlights_button = nullptr;
  QLabel* m_status_label = nullptr;

  QWidget* m_vram_scroll_content = nullptr;
  QGridLayout* m_vram_scroll_grid = nullptr;
  int m_vram_overscan_x = 512;
  int m_vram_overscan_y = 512;
  int m_focus_flash_tick = 0;
  QRect m_focus_flash_rect;

  GPUTextureDebugger::VRAMSnapshot m_snapshot;
  /// Last in-bounds cursor line from the canvas (`formatHoverText`); shown together with frame/CLUT in `updateStatus`.
  QString m_last_cursor_hover_line;
};
