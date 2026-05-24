// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "textureviewerwindow.h"
#include "colorpickerbutton.h"
#include "displaywidget.h"
#include "mainwindow.h"
#include "qthost.h"
#include "qtutils.h"
#include "vramviewerwindow.h"

#include "core/host.h"
#include "core/gpu_helpers.h"
#include "core/gpu_texture_debugger.h"
#include "core/system.h"

#include "common/error.h"

#include <span>

#include <QtCore/QDateTime>
#include <QtCore/QDir>
#include <QtCore/QEvent>
#include <QtCore/QFileInfo>
#include <QtCore/QFile>
#include <QtCore/QIODevice>
#include <QtCore/QJsonArray>
#include <QtCore/QJsonDocument>
#include <QtCore/QJsonObject>
#include <QtCore/QJsonParseError>
#include <QtCore/QPointer>
#include <QtCore/QSignalBlocker>
#include <QtGui/QCloseEvent>
#include <QtGui/QMouseEvent>
#include <QtGui/QWheelEvent>
#include <QtGui/QAction>
#include <QtGui/QIcon>
#include <QtGui/QKeySequence>
#include <QtGui/QPainter>
#include <QtGui/QPixmap>
#include <QtWidgets/QAbstractItemView>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QFrame>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QListView>
#include <QtWidgets/QListWidget>
#include <QtWidgets/QMenu>
#include <QtWidgets/QMenuBar>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QColorDialog>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QScrollArea>
#include <QtWidgets/QScrollBar>
#include <QtWidgets/QSizePolicy>
#include <QtWidgets/QSlider>
#include <QtWidgets/QSplitter>
#include <QtWidgets/QStackedWidget>
#include <QtWidgets/QTabBar>
#include <QtWidgets/QToolButton>
#include <QtWidgets/QVBoxLayout>

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <unordered_set>
#include <vector>

class TextureScreenPickEventFilter final : public QObject
{
public:
  explicit TextureScreenPickEventFilter(TextureViewerWindow* viewer, QObject* parent = nullptr)
    : QObject(parent), m_viewer(viewer)
  {
  }

protected:
  bool eventFilter(QObject* watched, QEvent* event) override;

private:
  TextureViewerWindow* m_viewer;
};

namespace {

static constexpr int TEXTURE_REFRESH_MS = 300;
static constexpr int WATCH_POLL_MS = 500;
/// Tracked textures older than this many emulated frames (current frame plus `value - 1` prior) are dropped while
/// capture is live, except pinned / recent screen-pick ids (see `updateSnapshot`).
static constexpr u32 TEXTURE_VIEWER_PRUNE_FRAME_SPAN = 6;

static constexpr int VIEW_TAB_CAPTURED = 0;
static constexpr int VIEW_TAB_PINNED = 1;
static constexpr int VIEW_TAB_SCREEN_PICKED = 2;
static constexpr int VIEW_TAB_GROUPS = 3;

static constexpr int GROUP_LIST_ROLE_ROW_ID = Qt::UserRole;

/// PSX 5551 → sRGB for UI. CLUT strip previews are opaque so entries with A=0 in VRAM still read as visible colors.
static QColor QColorFromPsx5551(const u16 word)
{
  const u32 v = VRAMRGBA5551ToRGBA8888(word);
  return QColor::fromRgb(static_cast<int>(v & 0xFFu), static_cast<int>((v >> 8) & 0xFFu),
                         static_cast<int>((v >> 16) & 0xFFu), 255);
}

static int RecordWidth(const GPUTextureDebugger::TextureRecord& record)
{
  return static_cast<int>(record.uv_right - record.uv_left + 1);
}

static int RecordHeight(const GPUTextureDebugger::TextureRecord& record)
{
  return static_cast<int>(record.uv_bottom - record.uv_top + 1);
}

static QString DepthToString(const GPUTextureDebugger::TextureDepth depth)
{
  switch (depth)
  {
    case GPUTextureDebugger::TextureDepth::Bpp4:
      return TextureViewerWindow::tr("4-bit Indexed");

    case GPUTextureDebugger::TextureDepth::Bpp8:
      return TextureViewerWindow::tr("8-bit Indexed");

    case GPUTextureDebugger::TextureDepth::Bpp16:
    default:
      return TextureViewerWindow::tr("16-bit Direct");
  }
}

static std::vector<u8> ImageToRGBABytes(const QImage& image)
{
  const QImage converted = image.convertToFormat(QImage::Format_RGBA8888);
  const size_t bytes = static_cast<size_t>(converted.width()) * static_cast<size_t>(converted.height()) * 4;
  const u8* const bits = converted.constBits();
  return std::vector<u8>(bits, bits + bytes);
}

static u16 FloatColorToWord(const QColor& color)
{
  const u32 packed = static_cast<u32>(static_cast<u8>(color.red())) |
                     (static_cast<u32>(static_cast<u8>(color.green())) << 8) |
                     (static_cast<u32>(static_cast<u8>(color.blue())) << 16) |
                     ((color.alpha() >= 128) ? 0x01000000u : 0u);
  return VRAMRGBA8888ToRGBA5551(packed);
}

static QString PathStringFromQString(const QString& path)
{
  return QDir::toNativeSeparators(path);
}

static QImage MakeRecordImageLocal(const GPUTextureDebugger::TextureRecord& record)
{
  const int width = RecordWidth(record);
  const int height = RecordHeight(record);
  if (width <= 0 || height <= 0 || record.rgba.size() != static_cast<size_t>(width * height * 4))
  {
    QImage fallback(1, 1, QImage::Format_RGBA8888);
    fallback.fill(Qt::transparent);
    return fallback;
  }

  return QImage(record.rgba.data(), width, height, QImage::Format_RGBA8888).copy();
}

static QIcon MakeGroupListIconFromMemberIds(const std::vector<GPUTextureDebugger::TextureRecord>& textures,
                                            const std::vector<u64>& ids, const int icon_px)
{
  if (ids.empty() || icon_px < 16)
    return {};

  const u64 pick_id = *std::min_element(ids.begin(), ids.end());
  for (const GPUTextureDebugger::TextureRecord& r : textures)
  {
    if (r.id != pick_id)
      continue;

    const QImage img = MakeRecordImageLocal(r);
    if (img.isNull() || img.width() < 1 || img.height() < 1)
      return {};

    return QIcon(QPixmap::fromImage(img).scaled(icon_px, icon_px, Qt::KeepAspectRatio, Qt::FastTransformation));
  }

  return {};
}

static int PaletteSizeForRecord(const GPUTextureDebugger::TextureRecord& record)
{
  switch (record.depth)
  {
    case GPUTextureDebugger::TextureDepth::Bpp4:
      return 16;

    case GPUTextureDebugger::TextureDepth::Bpp8:
      return 256;

    case GPUTextureDebugger::TextureDepth::Bpp16:
    default:
      return 0;
  }
}

/// Wheel over the texture editor viewport zooms (PCSX-Redux VRAM / texture editor behavior).
class TextureEditorViewportWheelFilter final : public QObject
{
public:
  explicit TextureEditorViewportWheelFilter(QSlider* zoom_slider, QObject* parent = nullptr)
    : QObject(parent), m_zoom_slider(zoom_slider)
  {
  }

protected:
  bool eventFilter(QObject* /*watched*/, QEvent* event) override
  {
    if (event->type() != QEvent::Wheel || !m_zoom_slider)
      return false;

    const auto* const we = static_cast<QWheelEvent*>(event);
    const int dy = we->angleDelta().y();
    if (dy == 0)
      return false;

    const int step = (dy > 0) ? 1 : -1;
    const int z =
      std::clamp(m_zoom_slider->value() + step, m_zoom_slider->minimum(), m_zoom_slider->maximum());
    m_zoom_slider->setValue(z);
    return true;
  }

private:
  QPointer<QSlider> m_zoom_slider;
};

class TextureCanvasWidget final : public QWidget
{
public:
  enum class Tool
  {
    Pencil,
    Brush,
    Fill,
    Eyedropper,
  };

  explicit TextureCanvasWidget(QWidget* parent = nullptr) : QWidget(parent)
  {
    setMouseTracking(true);
    updateWidgetSize();
  }

  void setOriginalImage(const QImage& image)
  {
    m_original_image = image.convertToFormat(QImage::Format_RGBA8888);
    update();
  }

  void setEditedImage(const QImage& image)
  {
    m_edited_image = image.convertToFormat(QImage::Format_RGBA8888);
    updateWidgetSize();
    update();
  }

  void setTool(const Tool tool)
  {
    m_tool = tool;
  }

  void setCurrentColor(const QColor& color)
  {
    m_current_color = color;
  }

  void setZoom(const int zoom)
  {
    m_zoom = std::max(1, zoom);
    updateWidgetSize();
    update();
  }

  void setShowOriginal(const bool enabled)
  {
    if (m_show_original == enabled)
      return;

    m_show_original = enabled;
    update();
  }

  const QImage& editedImage() const { return m_edited_image; }

  std::function<void()> on_begin_edit_operation;
  std::function<void()> on_edited;
  std::function<void(const QColor&)> on_color_picked;

  /// Clears in-progress paint/drag and "show original" overlay (e.g. when switching textures).
  void resetInteractionState()
  {
    m_dragging = false;
    m_operation_changed = false;
    m_last_point = QPoint();
    m_show_original = false;
    update();
  }

protected:
  void paintEvent(QPaintEvent* event) override
  {
    Q_UNUSED(event);

    QPainter painter(this);
    painter.fillRect(rect(), palette().base());

    const QImage& image = m_show_original ? m_original_image : m_edited_image;
    if (image.isNull())
      return;

    drawCheckerboard(&painter, image.width(), image.height());
    painter.setRenderHint(QPainter::SmoothPixmapTransform, false);
    painter.drawImage(QRect(0, 0, image.width() * m_zoom, image.height() * m_zoom), image);

  }

  void mousePressEvent(QMouseEvent* event) override
  {
    if (m_show_original || m_edited_image.isNull() || event->button() != Qt::LeftButton)
      return;

    const QPoint pixel = widgetToPixel(event->position().toPoint());
    if (!isPixelValid(pixel))
      return;

    switch (m_tool)
    {
      case Tool::Pencil:
      case Tool::Brush:
      {
        m_dragging = true;
        m_last_point = pixel;
        if (on_begin_edit_operation)
          on_begin_edit_operation();
        m_operation_changed = false;
        paintAt(pixel, m_tool == Tool::Brush ? 1 : 0);
        if (m_operation_changed)
          update();
      }
      break;

      case Tool::Fill:
      {
        if (on_begin_edit_operation)
          on_begin_edit_operation();
        if (fillAt(pixel))
        {
          update();
          if (on_edited)
            on_edited();
        }
      }
      break;

      case Tool::Eyedropper:
        if (on_color_picked)
          on_color_picked(m_edited_image.pixelColor(pixel));
        break;
    }
  }

  void mouseMoveEvent(QMouseEvent* event) override
  {
    if (m_show_original || m_edited_image.isNull())
      return;

    const QPoint pixel = widgetToPixel(event->position().toPoint());
    if (!isPixelValid(pixel))
      return;

    if (!m_dragging || !(event->buttons() & Qt::LeftButton))
      return;

    if (m_tool == Tool::Pencil || m_tool == Tool::Brush)
    {
      drawLine(m_last_point, pixel, m_tool == Tool::Brush ? 1 : 0);
      m_last_point = pixel;
      update();
    }
  }

  void mouseReleaseEvent(QMouseEvent* event) override
  {
    Q_UNUSED(event);
    if (!m_dragging)
      return;

    m_dragging = false;
    if ((m_tool == Tool::Pencil || m_tool == Tool::Brush) && m_operation_changed)
    {
      if (on_edited)
        on_edited();
    }
  }

private:
  void updateWidgetSize()
  {
    const int width = std::max(1, m_edited_image.width()) * m_zoom;
    const int height = std::max(1, m_edited_image.height()) * m_zoom;
    setMinimumSize(width, height);
    resize(width, height);
  }

  QPoint widgetToPixel(const QPoint& point) const
  {
    return QPoint(point.x() / m_zoom, point.y() / m_zoom);
  }

  bool isPixelValid(const QPoint& pixel) const
  {
    return (pixel.x() >= 0 && pixel.y() >= 0 && pixel.x() < m_edited_image.width() && pixel.y() < m_edited_image.height());
  }

  void drawCheckerboard(QPainter* painter, const int width, const int height)
  {
    static constexpr int checker_size = 8;
    for (int y = 0; y < height; y++)
    {
      for (int x = 0; x < width; x++)
      {
        const bool dark = (((x / checker_size) + (y / checker_size)) & 1) != 0;
        painter->fillRect(x * m_zoom, y * m_zoom, m_zoom, m_zoom, dark ? QColor(72, 72, 72) : QColor(102, 102, 102));
      }
    }
  }

  void drawLine(const QPoint& from, const QPoint& to, const int radius)
  {
    int x0 = from.x();
    int y0 = from.y();
    const int x1 = to.x();
    const int y1 = to.y();
    const int dx = std::abs(x1 - x0);
    const int sx = (x0 < x1) ? 1 : -1;
    const int dy = -std::abs(y1 - y0);
    const int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    while (true)
    {
      paintAt(QPoint(x0, y0), radius);
      if (x0 == x1 && y0 == y1)
        break;

      const int e2 = err * 2;
      if (e2 >= dy)
      {
        err += dy;
        x0 += sx;
      }
      if (e2 <= dx)
      {
        err += dx;
        y0 += sy;
      }
    }
  }

  void paintAt(const QPoint& pixel, const int radius)
  {
    for (int dy = -radius; dy <= radius; dy++)
    {
      for (int dx = -radius; dx <= radius; dx++)
      {
        const QPoint candidate(pixel.x() + dx, pixel.y() + dy);
        if (!isPixelValid(candidate))
          continue;

        if (m_edited_image.pixelColor(candidate) != m_current_color)
        {
          m_edited_image.setPixelColor(candidate, m_current_color);
          m_operation_changed = true;
        }
      }
    }
  }

  bool fillAt(const QPoint& start)
  {
    if (!isPixelValid(start))
      return false;

    const QColor target = m_edited_image.pixelColor(start);
    if (target == m_current_color)
      return false;

    std::vector<QPoint> stack;
    stack.push_back(start);
    bool changed = false;
    while (!stack.empty())
    {
      const QPoint point = stack.back();
      stack.pop_back();

      if (!isPixelValid(point) || m_edited_image.pixelColor(point) != target)
        continue;

      m_edited_image.setPixelColor(point, m_current_color);
      changed = true;
      stack.emplace_back(point.x() - 1, point.y());
      stack.emplace_back(point.x() + 1, point.y());
      stack.emplace_back(point.x(), point.y() - 1);
      stack.emplace_back(point.x(), point.y() + 1);
    }

    return changed;
  }

  QImage m_original_image;
  QImage m_edited_image;
  Tool m_tool = Tool::Pencil;
  QColor m_current_color = Qt::white;
  int m_zoom = 8;
  bool m_show_original = false;
  bool m_dragging = false;
  bool m_operation_changed = false;
  QPoint m_last_point;
};

class PaletteStripWidget final : public QWidget
{
public:
  explicit PaletteStripWidget(QWidget* parent = nullptr) : QWidget(parent)
  {
    setMouseTracking(true);
    updateWidgetSize();
  }

  void setPaletteWords(const std::vector<u16>& palette_words)
  {
    m_palette_words = palette_words;
    if (m_palette_words.empty())
      m_selected_index = -1;
    else if (m_selected_index < 0 || m_selected_index >= static_cast<int>(m_palette_words.size()))
      m_selected_index = 0;
    updateWidgetSize();
    update();
  }

  int selectedIndex() const { return m_selected_index; }

  QColor selectedColor() const
  {
    if (m_selected_index < 0 || m_selected_index >= static_cast<int>(m_palette_words.size()))
      return QColor(Qt::white);

    return QColorFromPsx5551(m_palette_words[static_cast<size_t>(m_selected_index)]);
  }

  u16 selectedWord() const
  {
    if (m_selected_index < 0 || m_selected_index >= static_cast<int>(m_palette_words.size()))
      return 0;

    return m_palette_words[static_cast<size_t>(m_selected_index)];
  }

  int paletteSize() const { return static_cast<int>(m_palette_words.size()); }

  QColor paletteColorAt(const int index) const
  {
    if (index < 0 || index >= static_cast<int>(m_palette_words.size()))
      return QColor(Qt::white);

    return QColorFromPsx5551(m_palette_words[static_cast<size_t>(index)]);
  }

  std::function<void(int)> on_selection_changed;
  std::function<void(int)> on_edit_requested;
  /// Invoked on right-click: index is the CLUT entry under the cursor (selection is updated first).
  std::function<void(int)> on_right_click_set_draw_color;

protected:
  void paintEvent(QPaintEvent* event) override
  {
    Q_UNUSED(event);

    QPainter painter(this);
    painter.fillRect(rect(), palette().base());
    for (int i = 0; i < static_cast<int>(m_palette_words.size()); i++)
    {
      const QRect cell = cellRect(i);
      if (!cell.isValid())
        continue;

      painter.fillRect(cell.adjusted(2, 2, -2, -2), QColorFromPsx5551(m_palette_words[static_cast<size_t>(i)]));
      painter.setPen(QPen(QColor(60, 60, 60), 1));
      painter.drawRect(cell.adjusted(1, 1, -2, -2));

      if (i == m_selected_index)
      {
        painter.setPen(QPen(QColor(255, 220, 40), 2));
        painter.drawRect(cell.adjusted(0, 0, -1, -1));
      }
    }
  }

  void mousePressEvent(QMouseEvent* event) override
  {
    const int index = indexFromPoint(event->position().toPoint());
    if (index < 0)
      return;

    if (event->button() == Qt::LeftButton)
    {
      setSelectedIndex(index);
    }
    else if (event->button() == Qt::RightButton)
    {
      setSelectedIndex(index, true);
      if (on_right_click_set_draw_color)
        on_right_click_set_draw_color(index);
      event->accept();
    }
  }

  void mouseDoubleClickEvent(QMouseEvent* event) override
  {
    if (event->button() != Qt::LeftButton)
      return;

    const int index = indexFromPoint(event->position().toPoint());
    if (index < 0)
      return;

    setSelectedIndex(index);
    if (on_edit_requested)
      on_edit_requested(index);
  }

private:
  static constexpr int kCellSize = 22;
  static constexpr int kCellMargin = 2;
  static constexpr int kColumns = 16;

  QRect cellRect(const int index) const
  {
    if (index < 0)
      return {};

    const int row = index / kColumns;
    const int col = index % kColumns;
    return QRect(col * kCellSize + kCellMargin, row * kCellSize + kCellMargin, kCellSize - (kCellMargin * 2),
                 kCellSize - (kCellMargin * 2));
  }

  int indexFromPoint(const QPoint& point) const
  {
    if (m_palette_words.empty())
      return -1;

    const int col = point.x() / kCellSize;
    const int row = point.y() / kCellSize;
    if (col < 0 || col >= kColumns || row < 0)
      return -1;

    const int index = row * kColumns + col;
    return (index >= 0 && index < static_cast<int>(m_palette_words.size())) ? index : -1;
  }

  void setSelectedIndex(const int index, const bool force_notify = false)
  {
    if (index < 0 || index >= static_cast<int>(m_palette_words.size()))
      return;

    if (!force_notify && m_selected_index == index)
      return;

    m_selected_index = index;
    update();
    if (on_selection_changed)
      on_selection_changed(index);
  }

  void updateWidgetSize()
  {
    const int rows = std::max(1, (static_cast<int>(m_palette_words.size()) + (kColumns - 1)) / kColumns);
    const int width = kColumns * kCellSize;
    const int height = rows * kCellSize;
    setMinimumSize(width, height);
    resize(width, height);
  }

  std::vector<u16> m_palette_words;
  int m_selected_index = -1;
};

class TextureEditorDialog final : public QDialog
{
public:
  explicit TextureEditorDialog(const GPUTextureDebugger::TextureRecord& record, TextureViewerWindow* texture_viewer,
                               QWidget* parent = nullptr)
    : QDialog(parent), m_record(record), m_texture_viewer(texture_viewer)
  {
    setupUi();
    connectUi();
    restartForTexture(record);
    resize(980, 720);
    m_watch_timer.start(WATCH_POLL_MS);
  }

  /// Reload VRAM image, undo stacks, palette, and reset all tool / zoom / watch / scroll UI state.
  void restartForTexture(const GPUTextureDebugger::TextureRecord& record)
  {
    m_record = record;
    if (m_texture_viewer)
      m_texture_viewer->ensureSessionOriginalPixelsForTexture(record.id);
    reloadFromTrackedTexture();
    resetEditorToDefaults();
    QImage baseline = m_texture_viewer ? m_texture_viewer->sessionOriginalImageFor(record.id) : QImage();
    if (baseline.isNull())
      baseline = m_canvas->editedImage().copy();
    m_session_baseline_image = std::move(baseline);
    setWindowTitle(tr("Texture Editor #%1").arg(m_record.id));
  }

private:
  void resetEditorToDefaults()
  {
    {
      const QSignalBlocker b0(m_tool_combo);
      m_tool_combo->setCurrentIndex(0);
    }
    {
      const QSignalBlocker b1(m_zoom_slider);
      m_zoom_slider->setValue(8);
    }
    m_color_button->setColor(0xFFFFFFu);
    {
      const QSignalBlocker b2(m_show_original_checkbox);
      m_show_original_checkbox->setChecked(false);
    }
    {
      const QSignalBlocker b3(m_auto_watch_checkbox);
      m_auto_watch_checkbox->setChecked(true);
    }

    m_canvas->setShowOriginal(false);
    m_canvas->setTool(TextureCanvasWidget::Tool::Pencil);
    m_canvas->setZoom(8);
    m_canvas->setCurrentColor(QColor::fromRgb(m_color_button->color()));
    m_canvas->resetInteractionState();

    m_watch_path.clear();
    m_watch_timestamp = QDateTime();
    updateWatchLabel();

    if (m_canvas_scroll_area)
    {
      m_canvas_scroll_area->horizontalScrollBar()->setValue(0);
      m_canvas_scroll_area->verticalScrollBar()->setValue(0);
    }
    if (m_palette_scroll_area)
    {
      m_palette_scroll_area->horizontalScrollBar()->setValue(0);
      m_palette_scroll_area->verticalScrollBar()->setValue(0);
    }

    updateStatus();
  }

  void setupUi()
  {
    QVBoxLayout* const root_layout = new QVBoxLayout(this);
    root_layout->setContentsMargins(0, 0, 0, 0);
    root_layout->setSpacing(0);

    m_menu_bar = new QMenuBar(this);
    QMenu* const file_menu = m_menu_bar->addMenu(tr("&File"));
    m_file_import_bmp_action = file_menu->addAction(tr("Import &BMP..."));
    m_file_export_bmp_action = file_menu->addAction(tr("Export &BMP..."));
    m_file_export_raw_action = file_menu->addAction(tr("Export &Raw..."));

    QMenu* const edit_menu = m_menu_bar->addMenu(tr("&Edit"));
    m_edit_apply_action = edit_menu->addAction(tr("&Apply"));
    m_edit_undo_action = edit_menu->addAction(tr("&Undo"));
    m_edit_redo_action = edit_menu->addAction(tr("&Redo"));
    edit_menu->addSeparator();
    QMenu* const reload_menu = edit_menu->addMenu(tr("Reload from &VRAM"));
    m_edit_reload_texture_action = reload_menu->addAction(tr("Reload &Texture from VRAM"));
    m_edit_reload_palette_action = reload_menu->addAction(tr("Reload &Palette from VRAM"));

    m_edit_undo_action->setShortcut(QKeySequence::Undo);
    m_edit_redo_action->setShortcuts(
      {QKeySequence::Redo, QKeySequence(QStringLiteral("Ctrl+Y")), QKeySequence(QStringLiteral("Ctrl+Shift+Z"))});
    m_edit_undo_action->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    m_edit_redo_action->setShortcutContext(Qt::WidgetWithChildrenShortcut);
    addAction(m_edit_undo_action);
    addAction(m_edit_redo_action);
    root_layout->setMenuBar(m_menu_bar);

    QVBoxLayout* const outer_layout = new QVBoxLayout();
    outer_layout->setContentsMargins(8, 8, 8, 8);
    outer_layout->setSpacing(6);
    root_layout->addLayout(outer_layout, 1);

    QHBoxLayout* const toolbar_layout = new QHBoxLayout();
    toolbar_layout->addWidget(new QLabel(tr("Tool:"), this));
    m_tool_combo = new QComboBox(this);
    m_tool_combo->addItem(tr("Pencil"));
    m_tool_combo->addItem(tr("Brush"));
    m_tool_combo->addItem(tr("Fill"));
    m_tool_combo->addItem(tr("Eyedropper"));
    toolbar_layout->addWidget(m_tool_combo);

    toolbar_layout->addWidget(new QLabel(tr("Zoom:"), this));
    m_zoom_slider = new QSlider(Qt::Horizontal, this);
    m_zoom_slider->setRange(2, 32);
    m_zoom_slider->setValue(8);
    m_zoom_slider->setFixedWidth(120);
    toolbar_layout->addWidget(m_zoom_slider);

    toolbar_layout->addWidget(new QLabel(tr("Color:"), this));
    m_color_button = new ColorPickerButton(this);
    m_color_button->setFixedWidth(44);
    m_color_button->setColor(0xFFFFFFu);
    toolbar_layout->addWidget(m_color_button);

    m_show_original_checkbox = new QCheckBox(tr("Show Original"), this);
    toolbar_layout->addWidget(m_show_original_checkbox);
    m_auto_watch_checkbox = new QCheckBox(tr("Auto Reimport"), this);
    m_auto_watch_checkbox->setChecked(true);
    toolbar_layout->addWidget(m_auto_watch_checkbox);
    toolbar_layout->addStretch(1);
    outer_layout->addLayout(toolbar_layout);

    QSplitter* const splitter = new QSplitter(Qt::Horizontal, this);
    m_canvas_scroll_area = new QScrollArea(splitter);
    m_canvas_scroll_area->setWidgetResizable(false);
    m_canvas_scroll_area->setAlignment(Qt::AlignCenter);
    m_canvas = new TextureCanvasWidget(m_canvas_scroll_area);
    m_canvas_scroll_area->setWidget(m_canvas);
    m_viewport_wheel_filter = new TextureEditorViewportWheelFilter(m_zoom_slider, this);
    m_canvas_scroll_area->viewport()->installEventFilter(m_viewport_wheel_filter);
    splitter->addWidget(m_canvas_scroll_area);

    QWidget* const info_panel = new QWidget(splitter);
    QVBoxLayout* const info_layout = new QVBoxLayout(info_panel);
    info_layout->setContentsMargins(0, 0, 0, 0);
    info_layout->setSpacing(6);
    m_info_label = new QLabel(info_panel);
    m_info_label->setWordWrap(true);
    info_layout->addWidget(m_info_label);

    m_watch_path_label = new QLabel(info_panel);
    m_watch_path_label->setWordWrap(true);
    info_layout->addWidget(m_watch_path_label);

    m_palette_info_label = new QLabel(info_panel);
    m_palette_info_label->setWordWrap(true);
    info_layout->addWidget(m_palette_info_label);

    m_palette_scroll_area = new QScrollArea(info_panel);
    m_palette_scroll_area->setWidgetResizable(false);
    m_palette_scroll_area->setAlignment(Qt::AlignLeft | Qt::AlignTop);
    m_palette_strip = new PaletteStripWidget(m_palette_scroll_area);
    m_palette_strip->setToolTip(tr("Left-click to select a CLUT entry. Right-click to use it as the active draw color."));
    m_palette_scroll_area->setWidget(m_palette_strip);
    info_layout->addWidget(m_palette_scroll_area);

    m_edit_palette_button = new QPushButton(tr("Edit Palette Color..."), info_panel);
    info_layout->addWidget(m_edit_palette_button);

    m_revert_original_button = new QPushButton(tr("Revert to Original"), info_panel);
    m_view_texture_button = new QPushButton(tr("View Texture in VRAM"), info_panel);
    m_view_texture_clut_preview_button = new QPushButton(tr("View Texture in VRAM (CLUT Applied)"), info_panel);
    m_view_clut_button = new QPushButton(tr("View CLUT in VRAM"), info_panel);

    info_layout->addWidget(m_revert_original_button);
    info_layout->addSpacing(6);
    info_layout->addWidget(m_view_texture_button);
    info_layout->addWidget(m_view_texture_clut_preview_button);
    info_layout->addWidget(m_view_clut_button);
    info_layout->addStretch(1);
    splitter->addWidget(info_panel);
    splitter->setStretchFactor(0, 1);
    splitter->setStretchFactor(1, 0);
    outer_layout->addWidget(splitter, 1);

    m_status_label = new QLabel(this);
    m_status_label->setWordWrap(true);
    outer_layout->addWidget(m_status_label);
  }

  void connectUi()
  {
    connect(&m_watch_timer, &QTimer::timeout, this, [this]() { pollWatchFile(); });

    m_canvas->on_begin_edit_operation = [this]() { pushUndoState(); };
    m_canvas->on_edited = [this]() {
      m_dirty = true;
      updateUiState();
      applyEditedImage();
    };
    m_canvas->on_color_picked = [this](const QColor& color) {
      m_color_button->setColor(static_cast<u32>(color.rgb()) & 0x00FFFFFFu);
      m_canvas->setCurrentColor(color);
    };

    connect(m_tool_combo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int index) {
      m_canvas->setTool(static_cast<TextureCanvasWidget::Tool>(index));
    });
    connect(m_zoom_slider, &QSlider::valueChanged, this, [this](int value) { m_canvas->setZoom(value); });
    connect(m_color_button, &ColorPickerButton::colorChanged, this,
            [this](quint32 color) { m_canvas->setCurrentColor(QColor::fromRgb(color)); });
    connect(m_show_original_checkbox, &QCheckBox::toggled, this,
            [this](bool enabled) { m_canvas->setShowOriginal(enabled); });
    m_palette_strip->on_selection_changed = [this](int) {
      updatePaletteInfoLabel();
      updateUiState();
    };
    m_palette_strip->on_edit_requested = [this](int) { editSelectedPaletteColor(); };
    m_palette_strip->on_right_click_set_draw_color = [this](int index) {
      const QColor color = m_palette_strip->paletteColorAt(index);
      m_color_button->setColor(static_cast<u32>(color.rgb()) & 0x00FFFFFFu);
      m_canvas->setCurrentColor(color);
      updatePaletteInfoLabel();
      updateUiState();
    };
    connect(m_edit_palette_button, &QPushButton::clicked, this, &TextureEditorDialog::editSelectedPaletteColor);

    connect(m_file_import_bmp_action, &QAction::triggered, this, &TextureEditorDialog::importBMP);
    connect(m_file_export_bmp_action, &QAction::triggered, this, &TextureEditorDialog::exportBMP);
    connect(m_file_export_raw_action, &QAction::triggered, this, &TextureEditorDialog::exportRaw);
    connect(m_edit_apply_action, &QAction::triggered, this, [this]() { applyEditedImage(); });
    connect(m_edit_undo_action, &QAction::triggered, this, &TextureEditorDialog::undo);
    connect(m_edit_redo_action, &QAction::triggered, this, &TextureEditorDialog::redo);
    connect(m_edit_reload_texture_action, &QAction::triggered, this, &TextureEditorDialog::reloadFromTrackedTexture);
    connect(m_edit_reload_palette_action, &QAction::triggered, this, &TextureEditorDialog::reloadPaletteFromVRAM);

    connect(m_revert_original_button, &QPushButton::clicked, this, &TextureEditorDialog::revertToSessionOriginal);
    connect(m_view_texture_button, &QPushButton::clicked, this, [this]() { viewInVRAM(false); });
    connect(m_view_texture_clut_preview_button, &QPushButton::clicked, this, [this]() { viewInVRAMWithClutPreview(); });
    connect(m_view_clut_button, &QPushButton::clicked, this, [this]() { viewInVRAM(true); });
  }

  void updateInfoLabel()
  {
    m_info_label->setText(
      tr("ID: %1\nSize: %2 x %3\nDepth: %4\nTexture Base: %5, %6\nCLUT: %7, %8\nPage: %9\nLast Seen Frame: %10\nDraw Count: %11")
        .arg(m_record.id)
        .arg(RecordWidth(m_record))
        .arg(RecordHeight(m_record))
        .arg(DepthToString(m_record.depth))
        .arg(m_record.texture_base_x)
        .arg(m_record.texture_base_y)
        .arg(m_record.clut_x)
        .arg(m_record.clut_y)
        .arg(m_record.page)
        .arg(m_record.last_seen_frame)
        .arg(m_record.draw_count));
  }

  void updatePaletteInfoLabel()
  {
    const int palette_size = PaletteSizeForRecord(m_record);
    const bool has_palette = (palette_size > 0);
    m_palette_scroll_area->setVisible(has_palette);
    m_edit_palette_button->setVisible(has_palette);
    if (m_edit_reload_palette_action)
      m_edit_reload_palette_action->setVisible(has_palette);
    if (!has_palette)
    {
      m_palette_info_label->setText(tr("Palette: not used for direct-color textures."));
      return;
    }

    const int index = m_palette_strip->selectedIndex();
    if (index < 0)
    {
      m_palette_info_label->setText(
        tr("Palette: %1 colors at %2, %3").arg(palette_size).arg(m_record.clut_x).arg(m_record.clut_y));
      return;
    }

    const QColor color = m_palette_strip->selectedColor();
    m_palette_info_label->setText(
      tr("Palette: %1 colors at %2, %3\nSelected: %4   Value: %5   RGB: %6, %7, %8")
        .arg(palette_size)
        .arg(m_record.clut_x)
        .arg(m_record.clut_y)
        .arg(index)
        .arg(QStringLiteral("0x%1").arg(m_palette_strip->selectedWord(), 4, 16, QChar('0')).toUpper())
        .arg(color.red())
        .arg(color.green())
        .arg(color.blue()));
  }

  void updateWatchLabel()
  {
    if (m_watch_path.isEmpty())
      m_watch_path_label->setText(tr("Watch File: none"));
    else
      m_watch_path_label->setText(tr("Watch File: %1").arg(PathStringFromQString(m_watch_path)));
  }

  void updateUiState()
  {
    m_edit_apply_action->setEnabled(m_dirty);
    m_edit_undo_action->setEnabled(!m_undo_stack.empty());
    m_edit_redo_action->setEnabled(!m_redo_stack.empty());
    m_edit_palette_button->setEnabled(PaletteSizeForRecord(m_record) > 0 && m_palette_strip->selectedIndex() >= 0);
    if (m_edit_reload_palette_action)
      m_edit_reload_palette_action->setEnabled(PaletteSizeForRecord(m_record) > 0);
    m_view_texture_clut_preview_button->setEnabled(true);
    m_view_clut_button->setEnabled(PaletteSizeForRecord(m_record) > 0);
  }

  void updateStatus(const QString& extra = {})
  {
    QString status = extra;
    if (status.isEmpty())
      status = m_dirty ? tr("Changes pending.") : tr("In sync with VRAM.");
    m_status_label->setText(status);
    updateUiState();
  }

  void pushUndoState()
  {
    m_undo_stack.push_back(m_canvas->editedImage());
    if (m_undo_stack.size() > 64)
      m_undo_stack.erase(m_undo_stack.begin());
    m_redo_stack.clear();
    updateUiState();
  }

  void reloadFromTrackedTexture()
  {
    if (System::IsValid())
      Host::RunOnCoreThread([]() { GPUTextureDebugger::SyncFromCurrentGPU(true); }, true);

    GPUTextureDebugger::TextureRecord record;
    if (!GPUTextureDebugger::GetTextureRecord(m_record.id, &record))
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                               tr("The tracked texture could not be reloaded."));
      return;
    }

    m_record = record;
    const QImage image = MakeRecordImageLocal(record);
    m_canvas->setOriginalImage(image);
    m_canvas->setEditedImage(image);
    m_undo_stack.clear();
    m_redo_stack.clear();
    m_dirty = false;
    updateInfoLabel();
    reloadPaletteFromVRAM();
    updateWatchLabel();
    updateStatus();
  }

  void reloadPaletteFromVRAM()
  {
    const int palette_size = PaletteSizeForRecord(m_record);
    if (palette_size <= 0)
    {
      m_palette_strip->setPaletteWords({});
      updatePaletteInfoLabel();
      return;
    }

    if (System::IsValid())
      Host::RunOnCoreThread([]() { GPUTextureDebugger::SyncFromCurrentGPU(true); }, true);

    const GPUTextureDebugger::VRAMSnapshot snapshot = GPUTextureDebugger::GetVRAMSnapshot();
    std::vector<u16> palette_words;
    if (snapshot.words.size() == (static_cast<size_t>(VRAM_WIDTH) * VRAM_HEIGHT))
    {
      palette_words.reserve(static_cast<size_t>(palette_size));
      for (int i = 0; i < palette_size; i++)
      {
        const int x = std::clamp<int>(static_cast<int>(m_record.clut_x) + i, 0, static_cast<int>(VRAM_WIDTH) - 1);
        const int y = std::clamp<int>(static_cast<int>(m_record.clut_y), 0, static_cast<int>(VRAM_HEIGHT) - 1);
        palette_words.push_back(snapshot.words[(static_cast<size_t>(y) * VRAM_WIDTH) + static_cast<size_t>(x)]);
      }
    }

    m_palette_strip->setPaletteWords(palette_words);
    updatePaletteInfoLabel();
    updateUiState();
  }

  void editSelectedPaletteColor()
  {
    const int palette_size = PaletteSizeForRecord(m_record);
    const int index = m_palette_strip->selectedIndex();
    if (palette_size <= 0 || index < 0)
      return;

    const QColor initial = m_palette_strip->selectedColor();
    const QColor color = QColorDialog::getColor(initial, this, tr("Edit Palette Color"));
    if (!color.isValid())
      return;

    const std::vector<u16> palette_word = {FloatColorToWord(color)};
    bool result = false;
    QString error_message;
    const u32 x = static_cast<u32>(m_record.clut_x) + static_cast<u32>(index);
    const u32 y = static_cast<u32>(m_record.clut_y);
    Host::RunOnCoreThread(
      [&result, &error_message, x, y, &palette_word]() {
        Error error;
        result = GPUTextureDebugger::ApplyVRAMWords(x, y, 1, 1, std::span<const u16>(palette_word), &error);
        if (!result)
          error_message = QString::fromStdString(error.GetDescription());
      },
      true);

    if (!result)
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                               error_message.isEmpty() ? tr("Failed to edit palette color.") : error_message);
      return;
    }

    reloadFromTrackedTexture();
    updateStatus(tr("Palette color applied to VRAM."));
  }

  void revertToSessionOriginal()
  {
    QString restore_error;
    if (m_texture_viewer && m_texture_viewer->applySessionOriginalVRAMRestore(m_record.id, &restore_error))
    {
      reloadFromTrackedTexture();
      updateStatus(tr("Reverted to original and synced to VRAM."));
      return;
    }

    if (!restore_error.isEmpty())
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), restore_error);
      return;
    }

    QImage source = m_texture_viewer ? m_texture_viewer->sessionOriginalImageFor(m_record.id) : QImage();
    if (source.isNull())
      source = m_session_baseline_image;
    if (source.isNull())
      return;

    pushUndoState();
    m_canvas->setOriginalImage(source.copy());
    m_canvas->setEditedImage(source.copy());
    m_dirty = true;
    if (!applyEditedImage(tr("Reverted to original and synced to VRAM.")))
      updateStatus(tr("Revert failed: could not write VRAM."));
  }

  void undo()
  {
    if (m_undo_stack.empty())
      return;

    m_redo_stack.push_back(m_canvas->editedImage());
    const QImage previous = m_undo_stack.back();
    m_undo_stack.pop_back();
    m_canvas->setEditedImage(previous);
    m_dirty = true;
    if (!applyEditedImage(tr("Undo synced to VRAM.")))
      updateStatus(tr("Undo failed: could not write VRAM."));
  }

  void redo()
  {
    if (m_redo_stack.empty())
      return;

    m_undo_stack.push_back(m_canvas->editedImage());
    const QImage next = m_redo_stack.back();
    m_redo_stack.pop_back();
    m_canvas->setEditedImage(next);
    m_dirty = true;
    if (!applyEditedImage(tr("Redo synced to VRAM.")))
      updateStatus(tr("Redo failed: could not write VRAM."));
  }

  void setWatchPath(const QString& path)
  {
    m_watch_path = path;
    m_watch_timestamp = QFileInfo(path).lastModified();
    updateWatchLabel();
  }

  void importBMP()
  {
    const QString path = QFileDialog::getOpenFileName(this, tr("Import Texture BMP"), QString(),
                                                      tr("Bitmap Files (*.bmp)"));
    if (path.isEmpty())
      return;

    std::vector<u8> rgba;
    Error error;
    if (!GPUTextureDebugger::ImportTextureBMP(m_record.id, path.toStdString(), &rgba, &error))
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                               QString::fromStdString(error.GetDescription()));
      return;
    }

    const QImage image(rgba.data(), RecordWidth(m_record), RecordHeight(m_record), QImage::Format_RGBA8888);
    pushUndoState();
    m_canvas->setEditedImage(image.copy());
    m_dirty = true;
    setWatchPath(path);
    m_auto_watch_checkbox->setChecked(true);
    if (!applyEditedImage(tr("Imported BMP and synced to VRAM.")))
      updateStatus(tr("Import failed: could not write VRAM."));
  }

  void exportBMP()
  {
    const QString path = QFileDialog::getSaveFileName(this, tr("Export Texture BMP"), QString(),
                                                      tr("Bitmap Files (*.bmp)"));
    if (path.isEmpty())
      return;

    Error error;
    const std::vector<u8> rgba = ImageToRGBABytes(m_canvas->editedImage());
    if (!GPUTextureDebugger::ExportTextureBMP(m_record.id, &rgba, path.toStdString(), &error))
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                               QString::fromStdString(error.GetDescription()));
      return;
    }

    setWatchPath(path);
    m_auto_watch_checkbox->setChecked(true);
    updateStatus(tr("Exported BMP."));
  }

  void exportRaw()
  {
    const QString path = QFileDialog::getSaveFileName(this, tr("Export Raw Texture Package"), QString(),
                                                      tr("Any File (*)"));
    if (path.isEmpty())
      return;

    Error error;
    const std::vector<u8> rgba = ImageToRGBABytes(m_canvas->editedImage());
    if (!GPUTextureDebugger::ExportTextureRaw(m_record.id, &rgba, path.toStdString(), &error))
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                               QString::fromStdString(error.GetDescription()));
      return;
    }

    updateStatus(tr("Exported raw texture package."));
  }

  /// Writes the current edited image to VRAM. On success clears `m_dirty` and updates status.
  /// @param success_status shown on success (translated string).
  /// @return false if the core apply failed (shows error dialog; leaves `m_dirty` unchanged).
  bool applyEditedImage(const QString& success_status = QString())
  {
    const std::vector<u8> rgba = ImageToRGBABytes(m_canvas->editedImage());
    bool result = false;
    QString error_message;
    Host::RunOnCoreThread(
      [&result, &error_message, this, &rgba]() {
        Error error;
        result = GPUTextureDebugger::ApplyTexturePixels(m_record.id, rgba, &error);
        if (!result)
          error_message = QString::fromStdString(error.GetDescription());
      },
      true);

    if (!result)
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                               error_message.isEmpty() ? tr("Failed to apply edited texture.") : error_message);
      return false;
    }

    m_dirty = false;
    reloadPaletteFromVRAM();
    updateStatus(success_status.isEmpty() ? tr("Applied texture edits to VRAM.") : success_status);
    return true;
  }

  void pollWatchFile()
  {
    if (!m_auto_watch_checkbox->isChecked() || m_watch_path.isEmpty())
      return;

    QFileInfo info(m_watch_path);
    if (!info.exists())
      return;

    const QDateTime last_modified = info.lastModified();
    if (!m_watch_timestamp.isValid() || last_modified <= m_watch_timestamp)
      return;

    m_watch_timestamp = last_modified;

    std::vector<u8> rgba;
    Error error;
    if (!GPUTextureDebugger::ImportTextureBMP(m_record.id, m_watch_path.toStdString(), &rgba, &error))
    {
      updateStatus(tr("Auto reimport failed: %1").arg(QString::fromStdString(error.GetDescription())));
      return;
    }

    const QImage image(rgba.data(), RecordWidth(m_record), RecordHeight(m_record), QImage::Format_RGBA8888);
    pushUndoState();
    m_canvas->setEditedImage(image.copy());
    m_dirty = true;
    if (!applyEditedImage(tr("Auto reimported BMP and synced to VRAM.")))
      updateStatus(tr("Auto reimport failed: could not write VRAM."));
  }

  void viewInVRAM(const bool focus_clut)
  {
    if (!g_main_window)
      return;

    VRAMViewerWindow* const viewer = g_main_window->getVRAMViewerWindow();
    QtUtils::ShowOrRaiseWindow(viewer, this, false);
    QtUtils::RaiseWindow(viewer);
    viewer->focusTextureRecord(m_record.id, focus_clut ? VRAMViewerWindow::TextureFocusKind::ClutPaletteRow :
                                                        VRAMViewerWindow::TextureFocusKind::RawVRAM16);
  }

  void viewInVRAMWithClutPreview()
  {
    if (!g_main_window)
      return;

    VRAMViewerWindow* const viewer = g_main_window->getVRAMViewerWindow();
    QtUtils::ShowOrRaiseWindow(viewer, this, false);
    QtUtils::RaiseWindow(viewer);
    viewer->focusTextureRecord(m_record.id, VRAMViewerWindow::TextureFocusKind::DecodedThroughClut);
  }

  GPUTextureDebugger::TextureRecord m_record;
  TextureViewerWindow* m_texture_viewer = nullptr;
  TextureCanvasWidget* m_canvas = nullptr;
  QScrollArea* m_canvas_scroll_area = nullptr;
  TextureEditorViewportWheelFilter* m_viewport_wheel_filter = nullptr;
  QComboBox* m_tool_combo = nullptr;
  QSlider* m_zoom_slider = nullptr;
  ColorPickerButton* m_color_button = nullptr;
  QCheckBox* m_show_original_checkbox = nullptr;
  QCheckBox* m_auto_watch_checkbox = nullptr;
  QLabel* m_info_label = nullptr;
  QLabel* m_watch_path_label = nullptr;
  QLabel* m_palette_info_label = nullptr;
  QLabel* m_status_label = nullptr;
  QScrollArea* m_palette_scroll_area = nullptr;
  PaletteStripWidget* m_palette_strip = nullptr;
  QMenuBar* m_menu_bar = nullptr;
  QAction* m_file_import_bmp_action = nullptr;
  QAction* m_file_export_bmp_action = nullptr;
  QAction* m_file_export_raw_action = nullptr;
  QAction* m_edit_apply_action = nullptr;
  QAction* m_edit_undo_action = nullptr;
  QAction* m_edit_redo_action = nullptr;
  QAction* m_edit_reload_texture_action = nullptr;
  QAction* m_edit_reload_palette_action = nullptr;
  QPushButton* m_revert_original_button = nullptr;
  QPushButton* m_edit_palette_button = nullptr;
  QPushButton* m_view_texture_button = nullptr;
  QPushButton* m_view_texture_clut_preview_button = nullptr;
  QPushButton* m_view_clut_button = nullptr;
  QTimer m_watch_timer;
  QString m_watch_path;
  QDateTime m_watch_timestamp;
  QImage m_session_baseline_image;
  std::vector<QImage> m_undo_stack;
  std::vector<QImage> m_redo_stack;
  bool m_dirty = false;
};

} // namespace

TextureViewerWindow::TextureViewerWindow(QWidget* parent /* = nullptr */) : QWidget(parent)
{
  m_screen_pick_event_filter = new TextureScreenPickEventFilter(this);
  setupUi();
  connectUi();
  setWindowTitle(tr("Texture Viewer"));
  resize(1180, 760);

  m_refresh_timer.start(TEXTURE_REFRESH_MS);
  setCaptureEnabled(true);
  refreshNow();
}

TextureViewerWindow::~TextureViewerWindow()
{
  cancelPickFromScreenMode();
  Host::RunOnCoreThread([]() { GPUTextureDebugger::DisarmScreenPick(); }, true);
  GPUTextureDebugger::SetCaptureEnabled(false);
  GPUTextureDebugger::SetCapturePaused(false);
  m_auto_paused_for_screen_pick = false;
}

void TextureViewerWindow::setupUi()
{
  QVBoxLayout* const outer_layout = new QVBoxLayout(this);
  outer_layout->setContentsMargins(8, 8, 8, 8);
  outer_layout->setSpacing(6);

  m_view_tab_bar = new QTabBar(this);
  m_view_tab_bar->setExpanding(false);
  m_view_tab_bar->addTab(tr("Captured"));
  m_view_tab_bar->addTab(tr("Pinned"));
  m_view_tab_bar->addTab(tr("Screen Picked"));
  m_view_tab_bar->addTab(tr("Groups"));
  m_view_tab_bar->setCurrentIndex(VIEW_TAB_CAPTURED);
  outer_layout->addWidget(m_view_tab_bar);

  QHBoxLayout* const toolbar_layout = new QHBoxLayout();
  toolbar_layout->setSpacing(6);
  m_enable_capture_checkbox = new QCheckBox(tr("Capture"), this);
  m_enable_capture_checkbox->setChecked(true);
  toolbar_layout->addWidget(m_enable_capture_checkbox);
  m_pause_capture_checkbox = new QCheckBox(tr("Pause"), this);
  toolbar_layout->addWidget(m_pause_capture_checkbox);
  m_always_capture_checkbox = new QCheckBox(tr("Always Capture"), this);
  m_always_capture_checkbox->setChecked(false);
  m_always_capture_checkbox->setToolTip(
    tr("When off, textures from only the most recent emulated frames are kept (plus pinned and screen-picked ids) to "
       "limit memory use. When on, every captured texture is kept for the session, like the original texture viewer."));
  toolbar_layout->addWidget(m_always_capture_checkbox);

  QPushButton* const clear_button = new QPushButton(tr("Clear"), this);
  QPushButton* const refresh_button = new QPushButton(tr("Refresh"), this);
  m_pick_from_screen_button = new QPushButton(tr("Pick from Screen"), this);
  toolbar_layout->addWidget(clear_button);
  toolbar_layout->addWidget(refresh_button);
  toolbar_layout->addWidget(m_pick_from_screen_button);
  m_create_manual_group_button = new QPushButton(tr("Create Manual Group…"), this);
  m_create_manual_group_button->setToolTip(
    tr("From the Captured or Pinned tab, select two or more textures (Ctrl+click), then create a named manual group "
       "for atlas export. The Groups tab also lists textures that share the same CLUT."));
  toolbar_layout->addWidget(m_create_manual_group_button);

  toolbar_layout->addSpacing(8);
  toolbar_layout->addWidget(new QLabel(tr("Filter:"), this));
  m_filter_edit = new QLineEdit(this);
  m_filter_edit->setPlaceholderText(tr("Search by ID, size, depth, or coordinates"));
  toolbar_layout->addWidget(m_filter_edit, 1);

  toolbar_layout->addWidget(new QLabel(tr("Depth:"), this));
  m_depth_filter_combo = new QComboBox(this);
  m_depth_filter_combo->addItem(tr("All"));
  m_depth_filter_combo->addItem(tr("4-bit"));
  m_depth_filter_combo->addItem(tr("8-bit"));
  m_depth_filter_combo->addItem(tr("16-bit"));
  toolbar_layout->addWidget(m_depth_filter_combo);

  toolbar_layout->addWidget(new QLabel(tr("Sort:"), this));
  m_sort_combo = new QComboBox(this);
  m_sort_combo->addItem(tr("Newest"));
  m_sort_combo->addItem(tr("Most Drawn"));
  m_sort_combo->addItem(tr("Largest"));
  m_sort_combo->addItem(tr("Oldest"));
  m_sort_combo->addItem(tr("Page"));
  toolbar_layout->addWidget(m_sort_combo);

  toolbar_layout->addWidget(new QLabel(tr("Thumbnails:"), this));
  m_thumbnail_size_slider = new QSlider(Qt::Horizontal, this);
  m_thumbnail_size_slider->setRange(48, 160);
  m_thumbnail_size_slider->setValue(88);
  m_thumbnail_size_slider->setFixedWidth(140);
  toolbar_layout->addWidget(m_thumbnail_size_slider);
  outer_layout->addLayout(toolbar_layout);

  m_view_stack = new QStackedWidget(this);

  m_textures_page = new QWidget(m_view_stack);
  {
    QVBoxLayout* const textures_page_layout = new QVBoxLayout(m_textures_page);
    textures_page_layout->setContentsMargins(0, 0, 0, 0);
    textures_page_layout->setSpacing(0);

    QSplitter* const splitter = new QSplitter(Qt::Horizontal, m_textures_page);
    m_texture_list = new QListWidget(splitter);
    m_texture_list->setViewMode(QListView::IconMode);
    m_texture_list->setResizeMode(QListView::Adjust);
    m_texture_list->setMovement(QListView::Static);
    m_texture_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_texture_list->setContextMenuPolicy(Qt::CustomContextMenu);
    m_texture_list->setSelectionMode(QAbstractItemView::ExtendedSelection);
    splitter->addWidget(m_texture_list);

    QWidget* const detail_panel = new QWidget(splitter);
    QVBoxLayout* const detail_layout = new QVBoxLayout(detail_panel);
    detail_layout->setContentsMargins(0, 0, 0, 0);
    detail_layout->setSpacing(6);
    m_preview_label = new QLabel(detail_panel);
    m_preview_label->setAlignment(Qt::AlignCenter);
    m_preview_label->setFixedSize(320, 320);
    m_preview_label->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    m_preview_label->setScaledContents(false);
    m_preview_label->setFrameStyle(QFrame::StyledPanel | QFrame::Sunken);
    detail_layout->addWidget(m_preview_label);

    m_details_label = new QLabel(detail_panel);
    m_details_label->setWordWrap(true);
    detail_layout->addWidget(m_details_label);

    m_edit_button = new QPushButton(tr("Edit Texture"), detail_panel);
    m_favorite_button = new QToolButton(detail_panel);
    m_favorite_button->setCheckable(true);
    m_favorite_button->setText(tr("Pin Favorite"));
    m_view_texture_button = new QPushButton(tr("View Texture in VRAM"), detail_panel);
    m_view_texture_clut_preview_button = new QPushButton(tr("View Texture in VRAM (CLUT Applied)"), detail_panel);
    m_view_clut_button = new QPushButton(tr("View CLUT in VRAM"), detail_panel);
    detail_layout->addWidget(m_edit_button);
    detail_layout->addWidget(m_favorite_button);
    detail_layout->addWidget(m_view_texture_button);
    detail_layout->addWidget(m_view_texture_clut_preview_button);
    detail_layout->addWidget(m_view_clut_button);
    detail_layout->addStretch(1);
    splitter->addWidget(detail_panel);
    splitter->setStretchFactor(0, 1);
    splitter->setStretchFactor(1, 0);
    textures_page_layout->addWidget(splitter);
  }
  m_view_stack->addWidget(m_textures_page);

  m_groups_page = new QWidget(m_view_stack);
  {
    QVBoxLayout* const groups_outer = new QVBoxLayout(m_groups_page);
    groups_outer->setContentsMargins(0, 0, 0, 0);
    groups_outer->setSpacing(6);

    QHBoxLayout* const groups_toolbar = new QHBoxLayout();
    m_group_export_atlas_button = new QPushButton(tr("Export Group Atlas…"), m_groups_page);
    m_group_import_atlas_button = new QPushButton(tr("Import Group Atlas…"), m_groups_page);
    m_group_auto_watch_atlas_checkbox = new QCheckBox(tr("Watch Atlas BMP"), m_groups_page);
    m_group_auto_watch_atlas_checkbox->setChecked(true);
    m_group_auto_watch_atlas_checkbox->setToolTip(
      tr("When enabled, re-imports the selected group's BMP+JSON sidecar whenever the BMP file changes on disk."));
    groups_toolbar->addWidget(m_group_export_atlas_button);
    groups_toolbar->addWidget(m_group_import_atlas_button);
    groups_toolbar->addWidget(m_group_auto_watch_atlas_checkbox);
    groups_toolbar->addStretch(1);
    groups_outer->addLayout(groups_toolbar);

    QSplitter* const group_splitter = new QSplitter(Qt::Horizontal, m_groups_page);
    m_group_list = new QListWidget(group_splitter);
    m_group_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_group_list->setViewMode(QListView::ListMode);
    m_group_list->setUniformItemSizes(true);
    m_group_list->setWordWrap(true);

    QWidget* const group_right = new QWidget(group_splitter);
    QVBoxLayout* const group_right_layout = new QVBoxLayout(group_right);
    group_right_layout->setContentsMargins(0, 0, 0, 0);
    group_right_layout->setSpacing(6);
    m_group_member_list = new QListWidget(group_right);
    m_group_member_list->setViewMode(QListView::IconMode);
    m_group_member_list->setResizeMode(QListView::Adjust);
    m_group_member_list->setMovement(QListView::Static);
    m_group_member_list->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_group_member_list->setSelectionMode(QAbstractItemView::SingleSelection);
    m_group_member_list->setContextMenuPolicy(Qt::CustomContextMenu);
    group_right_layout->addWidget(m_group_member_list, 1);

    m_group_preview_label = new QLabel(group_right);
    m_group_preview_label->setAlignment(Qt::AlignCenter);
    m_group_preview_label->setFixedSize(280, 280);
    m_group_preview_label->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Fixed);
    m_group_preview_label->setScaledContents(false);
    m_group_preview_label->setFrameStyle(QFrame::StyledPanel | QFrame::Sunken);
    group_right_layout->addWidget(m_group_preview_label);

    m_group_details_label = new QLabel(group_right);
    m_group_details_label->setWordWrap(true);
    group_right_layout->addWidget(m_group_details_label);

    group_splitter->addWidget(m_group_list);
    group_splitter->addWidget(group_right);
    group_splitter->setStretchFactor(0, 0);
    group_splitter->setStretchFactor(1, 1);
    groups_outer->addWidget(group_splitter, 1);
  }
  m_view_stack->addWidget(m_groups_page);

  outer_layout->addWidget(m_view_stack, 1);

  m_group_atlas_watch_timer.setInterval(WATCH_POLL_MS);

  m_status_label = new QLabel(this);
  m_status_label->setWordWrap(true);
  outer_layout->addWidget(m_status_label);

  connect(clear_button, &QPushButton::clicked, this, &TextureViewerWindow::clearTrackedTextures);
  connect(refresh_button, &QPushButton::clicked, this, &TextureViewerWindow::refreshNow);
  connect(m_pick_from_screen_button, &QPushButton::clicked, this, [this]() {
    if (m_screen_pick_waiting_click)
      cancelPickFromScreenMode();
    else
      startPickFromScreenMode();
  });
}

void TextureViewerWindow::connectUi()
{
  connect(g_core_thread, &CoreThread::systemStarted, this, &TextureViewerWindow::refreshNow);
  connect(g_core_thread, &CoreThread::systemDestroyed, this, &TextureViewerWindow::updateSnapshot);
  connect(&m_refresh_timer, &QTimer::timeout, this, &TextureViewerWindow::updateSnapshot);

  connect(m_enable_capture_checkbox, &QCheckBox::toggled, this, &TextureViewerWindow::setCaptureEnabled);
  connect(m_pause_capture_checkbox, &QCheckBox::toggled, this, [this](const bool checked) {
    setCapturePaused(checked);
    if (!checked)
      m_auto_paused_for_screen_pick = false;
  });
  connect(m_always_capture_checkbox, &QCheckBox::toggled, this, [this](bool) { updateStatus(); });
  connect(m_filter_edit, &QLineEdit::textChanged, this, [this](const QString&) {
    rebuildTextureList();
    if (m_view_tab_bar && m_view_tab_bar->currentIndex() == VIEW_TAB_GROUPS)
      refreshGroupMemberList();
  });
  connect(m_depth_filter_combo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int) {
    rebuildTextureList();
    if (m_view_tab_bar && m_view_tab_bar->currentIndex() == VIEW_TAB_GROUPS)
      refreshGroupMemberList();
  });
  connect(m_sort_combo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int) {
    rebuildTextureList();
    if (m_view_tab_bar && m_view_tab_bar->currentIndex() == VIEW_TAB_GROUPS)
      refreshGroupMemberList();
  });
  connect(m_view_tab_bar, &QTabBar::currentChanged, this, [this](const int index) {
    if (m_sort_combo)
    {
      m_sort_combo->setEnabled(m_view_tab_bar->currentIndex() != VIEW_TAB_SCREEN_PICKED &&
                               m_view_tab_bar->currentIndex() != VIEW_TAB_GROUPS);
    }
    if (m_view_stack)
      m_view_stack->setCurrentIndex(index == VIEW_TAB_GROUPS ? 1 : 0);
    if (m_create_manual_group_button)
    {
      m_create_manual_group_button->setEnabled(index == VIEW_TAB_CAPTURED || index == VIEW_TAB_PINNED);
    }
    if (index == VIEW_TAB_CAPTURED && m_auto_paused_for_screen_pick && m_pause_capture_checkbox)
    {
      m_auto_paused_for_screen_pick = false;
      const QSignalBlocker blocker(m_pause_capture_checkbox);
      m_pause_capture_checkbox->setChecked(false);
      setCapturePaused(false);
    }
    if (index == VIEW_TAB_GROUPS)
      rebuildGroupListUi();
    rebuildTextureList();
  });
  connect(m_thumbnail_size_slider, &QSlider::valueChanged, this, [this](int) {
    rebuildTextureList();
    if (m_view_tab_bar && m_view_tab_bar->currentIndex() == VIEW_TAB_GROUPS)
    {
      rebuildGroupListUi();
      refreshGroupMemberList();
    }
  });
  connect(m_texture_list, &QListWidget::itemSelectionChanged, this, &TextureViewerWindow::updatePreview);
  connect(m_texture_list, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
    if (!item)
      return;
    openTextureEditorForTextureId(item->data(Qt::UserRole).value<qulonglong>());
  });
  connect(m_texture_list, &QListWidget::customContextMenuRequested, this,
          &TextureViewerWindow::onTextureContextMenuRequested);
  connect(m_edit_button, &QPushButton::clicked, this, &TextureViewerWindow::openSelectedTextureEditor);
  connect(m_favorite_button, &QToolButton::clicked, this, &TextureViewerWindow::toggleSelectedFavorite);
  connect(m_view_texture_button, &QPushButton::clicked, this, [this]() { viewSelectedTextureInVRAM(false); });
  connect(m_view_texture_clut_preview_button, &QPushButton::clicked, this,
          &TextureViewerWindow::viewSelectedTextureInVRAMWithClutPreview);
  connect(m_view_clut_button, &QPushButton::clicked, this, [this]() { viewSelectedTextureInVRAM(true); });

  if (m_sort_combo && m_view_tab_bar)
  {
    m_sort_combo->setEnabled(m_view_tab_bar->currentIndex() != VIEW_TAB_SCREEN_PICKED &&
                             m_view_tab_bar->currentIndex() != VIEW_TAB_GROUPS);
  }

  connect(m_create_manual_group_button, &QPushButton::clicked, this,
          &TextureViewerWindow::onCreateManualGroupFromSelection);
  connect(m_group_export_atlas_button, &QPushButton::clicked, this, &TextureViewerWindow::onExportSelectedGroupAtlas);
  connect(m_group_import_atlas_button, &QPushButton::clicked, this, &TextureViewerWindow::onImportGroupAtlas);
  connect(&m_group_atlas_watch_timer, &QTimer::timeout, this, &TextureViewerWindow::pollGroupAtlasWatchFile);
  m_group_atlas_watch_timer.start();

  connect(m_group_list, &QListWidget::currentItemChanged, this,
          [this](QListWidgetItem* /*current*/, QListWidgetItem* /*previous*/) {
            refreshGroupMemberList();
            updateGroupMemberPreview();
          });
  connect(m_group_member_list, &QListWidget::itemSelectionChanged, this,
          &TextureViewerWindow::updateGroupMemberPreview);
  connect(m_group_member_list, &QListWidget::itemDoubleClicked, this, [this](QListWidgetItem* item) {
    if (!item)
      return;
    openTextureEditorForTextureId(item->data(Qt::UserRole).value<qulonglong>());
  });
  connect(m_group_member_list, &QListWidget::customContextMenuRequested, this,
          &TextureViewerWindow::onGroupMemberContextMenuRequested);
}

void TextureViewerWindow::closeEvent(QCloseEvent* event)
{
  QtUtils::SaveWindowGeometry(this);
  cancelPickFromScreenMode();
  GPUTextureDebugger::DisarmScreenPick();
  GPUTextureDebugger::SetCaptureEnabled(false);
  GPUTextureDebugger::SetCapturePaused(false);
  m_auto_paused_for_screen_pick = false;
  m_session_original_rgba_by_texture.clear();
  m_session_original_indexed_vram_by_texture.clear();
  emit closed();
  QWidget::closeEvent(event);
}

void TextureViewerWindow::updateSnapshot()
{
  bool screen_pick_finished_empty = false;
  std::vector<u64> pick_results;
  if (GPUTextureDebugger::TakeScreenPickResults(&pick_results))
  {
    m_last_screen_pick_ids = std::move(pick_results);
    screen_pick_finished_empty = m_last_screen_pick_ids.empty();
    if (m_view_tab_bar)
    {
      const QSignalBlocker blocker(m_view_tab_bar);
      m_view_tab_bar->setCurrentIndex(VIEW_TAB_SCREEN_PICKED);
    }
    if (m_view_stack)
      m_view_stack->setCurrentIndex(0);
    if (m_sort_combo)
      m_sort_combo->setEnabled(false);

    if (!screen_pick_finished_empty && m_pause_capture_checkbox && m_enable_capture_checkbox &&
        m_enable_capture_checkbox->isChecked() && !m_pause_capture_checkbox->isChecked())
    {
      const QSignalBlocker blocker(m_pause_capture_checkbox);
      m_pause_capture_checkbox->setChecked(true);
      setCapturePaused(true);
      m_auto_paused_for_screen_pick = true;
    }
  }

  if (System::IsValid() && m_enable_capture_checkbox && m_enable_capture_checkbox->isChecked() &&
      m_pause_capture_checkbox && !m_pause_capture_checkbox->isChecked() && m_always_capture_checkbox &&
      !m_always_capture_checkbox->isChecked())
  {
    std::vector<u64> preserve = m_favorite_texture_ids;
    preserve.insert(preserve.end(), m_last_screen_pick_ids.begin(), m_last_screen_pick_ids.end());
    std::sort(preserve.begin(), preserve.end());
    preserve.erase(std::unique(preserve.begin(), preserve.end()), preserve.end());

    const std::vector<u64> preserve_copy = preserve;
    Host::RunOnCoreThread(
      [preserve_copy]() {
        const u32 frame = System::GetFrameNumber();
        GPUTextureDebugger::PruneTextureRecordsByFrameAge(
          frame, TEXTURE_VIEWER_PRUNE_FRAME_SPAN,
          preserve_copy.empty() ? std::span<const u64>() :
                                   std::span<const u64>(preserve_copy.data(), preserve_copy.size()));
      },
      true);
  }

  m_snapshot = GPUTextureDebugger::GetSnapshot();
  rebuildClutGroupMapFromSnapshot();
  pruneManualTextureGroups();
  if (m_view_tab_bar && m_view_tab_bar->currentIndex() == VIEW_TAB_GROUPS)
    rebuildGroupListUi();

  m_favorite_texture_ids.erase(
    std::remove_if(m_favorite_texture_ids.begin(), m_favorite_texture_ids.end(),
                   [this](const u64 id) {
                     return std::none_of(m_snapshot.textures.begin(), m_snapshot.textures.end(),
                                         [id](const GPUTextureDebugger::TextureRecord& record) { return record.id == id; });
                   }),
    m_favorite_texture_ids.end());
  rebuildTextureList();
  updateStatus();
  if (screen_pick_finished_empty && m_status_label)
  {
    const GPUTextureDebugger::ScreenPickDiagnostics d = GPUTextureDebugger::GetLastScreenPickDiagnostics();
    QString detail;
    if (d.invalid_surface_mapping)
    {
      detail = tr("Display mapping failed (no render surface). ");
    }
    else if (!d.armed_at_start)
    {
      detail = tr("Pick was not armed. ");
    }
    else
    {
      if (d.draws_considered == 0)
        detail = tr("No textured draw geometry was available (capture-time history is empty). Run a few frames with "
                    "Capture on, then try again; for picking while paused, geometry is taken from the last frames "
                    "before pause. ");
      else if (!d.had_vram_texel)
        detail = tr("Click was outside the emulated display area. ");
      else if (d.geometric_hits == 0)
        detail = tr("No draw covered VRAM (%1,%2); the game may be drawing off-screen or to a buffer not shown. ")
                   .arg(d.vram_texel_x)
                   .arg(d.vram_texel_y);
      else if (d.lookup_failures_after_geometry > 0)
        detail = tr("%1 draw(s) covered the pixel but no tracked texture matched (capture more frames / same "
                    "texture page). ")
                   .arg(d.lookup_failures_after_geometry);
    }

    m_status_label->setText(
      tr("Screen pick did not resolve to any tracked texture. %1Keep Capture on, let the game draw a few frames, "
         "then try again.")
        .arg(detail));
  }
}

void TextureViewerWindow::refreshNow()
{
  if (System::IsValid())
    Host::RunOnCoreThread([]() { GPUTextureDebugger::SyncFromCurrentGPU(true); }, true);

  updateSnapshot();
}

void TextureViewerWindow::rebuildTextureList()
{
  const u64 previous_selection = selectedTextureId();
  const int thumb_size = m_thumbnail_size_slider->value();
  const int tab = m_view_tab_bar ? m_view_tab_bar->currentIndex() : VIEW_TAB_CAPTURED;

  std::vector<GPUTextureDebugger::TextureRecord> visible_records;
  visible_records.reserve(m_snapshot.textures.size());

  if (tab == VIEW_TAB_SCREEN_PICKED)
  {
    for (const u64 id : m_last_screen_pick_ids)
    {
      const auto it = std::find_if(m_snapshot.textures.begin(), m_snapshot.textures.end(),
                                   [id](const GPUTextureDebugger::TextureRecord& r) { return r.id == id; });
      if (it != m_snapshot.textures.end() && passesFilter(*it))
        visible_records.push_back(*it);
    }
  }
  else
  {
    for (const GPUTextureDebugger::TextureRecord& record : m_snapshot.textures)
    {
      if (passesFilter(record))
        visible_records.push_back(record);
    }
  }

  const auto sort_mode = m_sort_combo ? m_sort_combo->currentIndex() : 0;
  if (tab != VIEW_TAB_SCREEN_PICKED)
  {
    std::sort(visible_records.begin(), visible_records.end(),
              [this, sort_mode](const GPUTextureDebugger::TextureRecord& lhs,
                                const GPUTextureDebugger::TextureRecord& rhs) {
                switch (sort_mode)
                {
                  case 1:
                    if (lhs.draw_count != rhs.draw_count)
                      return lhs.draw_count > rhs.draw_count;
                    break;

                  case 2:
                  {
                    const int lhs_area = RecordWidth(lhs) * RecordHeight(lhs);
                    const int rhs_area = RecordWidth(rhs) * RecordHeight(rhs);
                    if (lhs_area != rhs_area)
                      return lhs_area > rhs_area;
                  }
                  break;

                  case 3:
                    if (lhs.id != rhs.id)
                      return lhs.id < rhs.id;
                    break;

                  case 4:
                    if (lhs.page != rhs.page)
                      return lhs.page < rhs.page;
                    if (lhs.texture_base_x != rhs.texture_base_x)
                      return lhs.texture_base_x < rhs.texture_base_x;
                    if (lhs.texture_base_y != rhs.texture_base_y)
                      return lhs.texture_base_y < rhs.texture_base_y;
                    break;

                  case 0:
                  default:
                    if (lhs.id != rhs.id)
                      return lhs.id > rhs.id;
                    break;
                }

                return lhs.id > rhs.id;
              });
  }

  m_rebuilding_list = true;
  m_texture_list->clear();
  m_texture_list->setIconSize(QSize(thumb_size, thumb_size));

  for (const GPUTextureDebugger::TextureRecord& record : visible_records)
  {
    const QImage image = MakeRecordImageLocal(record);
    QListWidgetItem* const item = new QListWidgetItem();
    item->setData(Qt::UserRole, QVariant::fromValue<qulonglong>(record.id));
    item->setText(
      tr("%1#%2  %3 x %4  %5\nPage %6  CLUT %7,%8\nFrame %9  Draws %10")
        .arg(isFavoriteTextureId(record.id) ? QStringLiteral("[P] ") : QString())
        .arg(record.id)
        .arg(RecordWidth(record))
        .arg(RecordHeight(record))
        .arg(DepthToString(record.depth))
        .arg(record.page)
        .arg(record.clut_x)
        .arg(record.clut_y)
        .arg(record.last_seen_frame)
        .arg(record.draw_count));
    item->setToolTip(describeRecord(record));
    item->setIcon(QIcon(QPixmap::fromImage(image).scaled(thumb_size, thumb_size, Qt::KeepAspectRatio,
                                                        Qt::FastTransformation)));
    m_texture_list->addItem(item);
  }

  m_rebuilding_list = false;

  u64 selection_id = previous_selection;
  if (tab == VIEW_TAB_SCREEN_PICKED && !m_last_screen_pick_ids.empty())
  {
    for (const u64 id : m_last_screen_pick_ids)
    {
      if (std::any_of(visible_records.begin(), visible_records.end(),
                      [id](const GPUTextureDebugger::TextureRecord& r) { return r.id == id; }))
      {
        selection_id = id;
        break;
      }
    }
  }

  if (selection_id != 0)
  {
    if (QListWidgetItem* const item = findItemById(selection_id))
      item->setSelected(true);
  }
  else if (m_texture_list->count() > 0)
  {
    m_texture_list->item(0)->setSelected(true);
  }

  updatePreview();
}

void TextureViewerWindow::updatePreview()
{
  if (m_view_tab_bar && m_view_tab_bar->currentIndex() == VIEW_TAB_GROUPS)
    return;

  const std::optional<GPUTextureDebugger::TextureRecord> record = selectedRecord();
  const bool has_record = record.has_value();
  m_edit_button->setEnabled(has_record);
  m_favorite_button->setEnabled(has_record);
  m_view_texture_button->setEnabled(has_record);
  m_view_texture_clut_preview_button->setEnabled(has_record);
  m_view_clut_button->setEnabled(has_record && record->depth != GPUTextureDebugger::TextureDepth::Bpp16);

  if (!has_record)
  {
    m_preview_label->setPixmap(QPixmap());
    m_preview_label->setText(tr("No texture selected."));
    m_details_label->clear();
    updateFavoriteButton();
    return;
  }

  const QImage image = MakeRecordImageLocal(record.value());
  static constexpr QSize k_main_preview_size(320, 320);
  const QPixmap pixmap =
    QPixmap::fromImage(image).scaled(k_main_preview_size, Qt::KeepAspectRatio, Qt::FastTransformation);
  m_preview_label->setPixmap(pixmap);
  m_preview_label->setText({});
  m_details_label->setText(describeRecord(record.value()));
  updateFavoriteButton();
}

void TextureViewerWindow::updateStatus()
{
  m_status_label->setText(
    tr("Tracked textures: %1   Visible: %2   Pinned: %3   Capture: %4   Pause: %5   Always: %6   Renderer: %7")
      .arg(m_snapshot.textures.size())
      .arg(m_texture_list ? m_texture_list->count() : 0)
      .arg(m_favorite_texture_ids.size())
      .arg(m_snapshot.capture_enabled ? tr("On") : tr("Off"))
      .arg(m_snapshot.capture_paused ? tr("Yes") : tr("No"))
      .arg(m_always_capture_checkbox && m_always_capture_checkbox->isChecked() ? tr("On") : tr("Off"))
      .arg(m_snapshot.hardware_renderer_active ? tr("Hardware") : tr("Unavailable")));
}

void TextureViewerWindow::setCaptureEnabled(const bool enabled)
{
  GPUTextureDebugger::SetCaptureEnabled(enabled);
  m_snapshot.capture_enabled = enabled;
  m_pause_capture_checkbox->setEnabled(enabled);
  if (m_always_capture_checkbox)
    m_always_capture_checkbox->setEnabled(enabled);
  if (!enabled)
    m_auto_paused_for_screen_pick = false;
  if (!enabled && m_pause_capture_checkbox->isChecked())
  {
    const QSignalBlocker blocker(m_pause_capture_checkbox);
    m_pause_capture_checkbox->setChecked(false);
    GPUTextureDebugger::SetCapturePaused(false);
    m_snapshot.capture_paused = false;
  }
  if (enabled)
    refreshNow();
  else
    updateStatus();
}

void TextureViewerWindow::setCapturePaused(const bool paused)
{
  GPUTextureDebugger::SetCapturePaused(paused);
  m_snapshot.capture_paused = paused;
  updateStatus();
}

void TextureViewerWindow::clearTrackedTextures()
{
  GPUTextureDebugger::ClearTextures();
  m_session_original_rgba_by_texture.clear();
  m_session_original_indexed_vram_by_texture.clear();
  updateSnapshot();
}

void TextureViewerWindow::openSelectedTextureEditor()
{
  openTextureEditorForTextureId(selectedTextureId());
}

void TextureViewerWindow::openTextureEditorForTextureId(const u64 id)
{
  if (id == 0)
    return;

  std::optional<GPUTextureDebugger::TextureRecord> record;
  for (const GPUTextureDebugger::TextureRecord& r : m_snapshot.textures)
  {
    if (r.id == id)
    {
      record = r;
      break;
    }
  }
  if (!record.has_value() && System::IsValid())
  {
    GPUTextureDebugger::TextureRecord fetched{};
    if (GPUTextureDebugger::GetTextureRecord(id, &fetched))
      record = std::move(fetched);
  }
  if (!record.has_value())
    return;

  if (m_texture_editor_dialog)
  {
    // TextureEditorDialog has no Q_OBJECT; use dynamic_cast (RTTI) instead of qobject_cast.
    if (auto* const editor = dynamic_cast<TextureEditorDialog*>(m_texture_editor_dialog.data()))
    {
      editor->restartForTexture(*record);
      QtUtils::ShowOrRaiseWindow(editor, this, false);
      return;
    }

    m_texture_editor_dialog.clear();
  }

  TextureEditorDialog* const dialog = new TextureEditorDialog(*record, this, this);
  m_texture_editor_dialog = dialog;
  dialog->setAttribute(Qt::WA_DeleteOnClose);
  dialog->show();
}

void TextureViewerWindow::viewTextureRecordInVRAM(const GPUTextureDebugger::TextureRecord& record, const bool focus_clut)
{
  if (!g_main_window)
    return;

  VRAMViewerWindow* const viewer = g_main_window->getVRAMViewerWindow();
  QtUtils::ShowOrRaiseWindow(viewer, this, false);
  QtUtils::RaiseWindow(viewer);
  viewer->focusTextureRecord(record.id, focus_clut ? VRAMViewerWindow::TextureFocusKind::ClutPaletteRow :
                                                    VRAMViewerWindow::TextureFocusKind::RawVRAM16);
}

void TextureViewerWindow::viewTextureRecordInVRAMWithClutPreview(const GPUTextureDebugger::TextureRecord& record)
{
  if (!g_main_window)
    return;

  VRAMViewerWindow* const viewer = g_main_window->getVRAMViewerWindow();
  QtUtils::ShowOrRaiseWindow(viewer, this, false);
  QtUtils::RaiseWindow(viewer);
  viewer->focusTextureRecord(record.id, VRAMViewerWindow::TextureFocusKind::DecodedThroughClut);
}

void TextureViewerWindow::viewSelectedTextureInVRAM(const bool focus_clut)
{
  const std::optional<GPUTextureDebugger::TextureRecord> record = selectedRecord();
  if (!record.has_value())
    return;
  viewTextureRecordInVRAM(*record, focus_clut);
}

void TextureViewerWindow::viewSelectedTextureInVRAMWithClutPreview()
{
  const std::optional<GPUTextureDebugger::TextureRecord> record = selectedRecord();
  if (!record.has_value())
    return;
  viewTextureRecordInVRAMWithClutPreview(*record);
}

void TextureViewerWindow::onTextureContextMenuRequested(const QPoint& pos)
{
  if (m_texture_list)
    showTextureContextMenuForList(m_texture_list, pos);
}

void TextureViewerWindow::onGroupMemberContextMenuRequested(const QPoint& pos)
{
  if (m_group_member_list)
    showTextureContextMenuForList(m_group_member_list, pos);
}

void TextureViewerWindow::showTextureContextMenuForList(QListWidget* list, const QPoint& pos)
{
  if (!list || m_rebuilding_list)
    return;

  std::optional<GPUTextureDebugger::TextureRecord> record;
  if (QListWidgetItem* const item_at = list->itemAt(pos))
  {
    const u64 id = item_at->data(Qt::UserRole).value<qulonglong>();
    for (const GPUTextureDebugger::TextureRecord& r : m_snapshot.textures)
    {
      if (r.id == id)
      {
        record = r;
        break;
      }
    }
  }
  if (!record.has_value())
  {
    const QList<QListWidgetItem*> sel = list->selectedItems();
    if (!sel.isEmpty())
    {
      const u64 id = sel.front()->data(Qt::UserRole).value<qulonglong>();
      for (const GPUTextureDebugger::TextureRecord& r : m_snapshot.textures)
      {
        if (r.id == id)
        {
          record = r;
          break;
        }
      }
    }
  }
  if (!record.has_value())
    return;

  QMenu menu(this);
  QAction* const edit_action = menu.addAction(tr("Edit Texture"));
  QAction* const favorite_action =
    menu.addAction(isFavoriteTextureId(record->id) ? tr("Unpin Favorite") : tr("Pin Favorite"));
  QAction* const view_texture_action = menu.addAction(tr("View Texture in VRAM"));
  QAction* const view_texture_clut_action = menu.addAction(tr("View Texture in VRAM (CLUT Applied)"));
  QAction* const view_clut_action =
    (record->depth != GPUTextureDebugger::TextureDepth::Bpp16) ? menu.addAction(tr("View CLUT in VRAM")) : nullptr;
  QAction* const view_clut_group_action =
    (record->depth != GPUTextureDebugger::TextureDepth::Bpp16) ?
      menu.addAction(tr("Show Textures with Shared CLUT")) :
      menu.addAction(tr("Show in Groups Tab"));
  QAction* const revert_session_action =
    hasSessionOriginalPixelsForTexture(record->id) ? menu.addAction(tr("Revert Texture to Session Original")) : nullptr;

  QAction* const chosen = menu.exec(list->viewport()->mapToGlobal(pos));
  if (chosen == edit_action)
    openTextureEditorForTextureId(record->id);
  else if (chosen == favorite_action)
  {
    setFavoriteTextureId(record->id, !isFavoriteTextureId(record->id));
    rebuildTextureList();
    if (m_view_tab_bar && m_view_tab_bar->currentIndex() == VIEW_TAB_GROUPS)
      refreshGroupMemberList();
    updateFavoriteButton();
  }
  else if (chosen == view_texture_action)
    viewTextureRecordInVRAM(*record, false);
  else if (chosen == view_texture_clut_action)
    viewTextureRecordInVRAMWithClutPreview(*record);
  else if (chosen == view_clut_action)
    viewTextureRecordInVRAM(*record, true);
  else if (chosen == view_clut_group_action)
    showGroupTabAndSelectRowForTexture(record->id);
  else if (revert_session_action && chosen == revert_session_action)
    revertTextureToSessionOriginalById(record->id);
}

void TextureViewerWindow::removeScreenPickEventFilter()
{
  if (m_screen_pick_event_filter && g_main_window && g_main_window->getDisplayWidget())
    g_main_window->getDisplayWidget()->removeEventFilter(m_screen_pick_event_filter);

  if (m_pick_from_screen_button)
    m_pick_from_screen_button->setText(tr("Pick from Screen"));
}

void TextureViewerWindow::startPickFromScreenMode()
{
  if (!QtHost::IsSystemValid())
  {
    QMessageBox::information(this, tr("Texture Viewer"),
                             tr("Start the emulated system before picking a texture from the screen."));
    return;
  }

  DisplayWidget* const dw = g_main_window ? g_main_window->getDisplayWidget() : nullptr;
  if (!dw)
  {
    QMessageBox::warning(this, tr("Texture Viewer"),
                         tr("No game display surface is available. Use a windowed or embedded display layout."));
    return;
  }

  if (m_pause_capture_checkbox && m_pause_capture_checkbox->isChecked())
  {
    const QSignalBlocker blocker(m_pause_capture_checkbox);
    m_pause_capture_checkbox->setChecked(false);
    setCapturePaused(false);
  }
  if (m_enable_capture_checkbox && !m_enable_capture_checkbox->isChecked())
  {
    const QSignalBlocker blocker(m_enable_capture_checkbox);
    m_enable_capture_checkbox->setChecked(true);
    setCaptureEnabled(true);
  }
  else if (!m_snapshot.capture_enabled)
  {
    setCaptureEnabled(true);
  }

  Host::RunOnCoreThread([]() { GPUTextureDebugger::SetScreenPickArmed(true); }, true);
  dw->installEventFilter(m_screen_pick_event_filter);
  m_screen_pick_waiting_click = true;
  m_pick_from_screen_button->setText(tr("Cancel Screen Pick"));
  m_status_label->setText(
    tr("Click the game image. With Capture on, textured primitive geometry is kept for screen pick (including "
       "while paused). After the click, lines tagged [TextureScreenPick] go to the DuckStation log (enable Logging → "
       "Log To Window / console / file in Settings) and on Windows also to the debugger output (Visual Studio: "
       "View → Output, show \"Debug\")."));
}

void TextureViewerWindow::cancelPickFromScreenMode()
{
  if (!m_screen_pick_waiting_click)
    return;

  m_screen_pick_waiting_click = false;
  removeScreenPickEventFilter();
  Host::RunOnCoreThread([]() { GPUTextureDebugger::DisarmScreenPick(); }, true);
}

void TextureViewerWindow::finishScreenPickFromDisplay(const QPointF& surface_pos)
{
  if (!m_screen_pick_waiting_click)
    return;

  m_screen_pick_waiting_click = false;
  removeScreenPickEventFilter();

  const float sx = static_cast<float>(surface_pos.x());
  const float sy = static_cast<float>(surface_pos.y());
  Host::RunOnCoreThread([sx, sy]() { GPUTextureDebugger::RunScreenPickAtHostSurfaceCoordinates(sx, sy); }, true);

  if (System::IsValid())
    Host::RunOnCoreThread([]() { GPUTextureDebugger::SyncFromCurrentGPU(true); }, true);

  updateSnapshot();
}

bool TextureViewerWindow::passesFilterForTab(const GPUTextureDebugger::TextureRecord& record, const int tab_index) const
{
  if (tab_index == VIEW_TAB_PINNED && !isFavoriteTextureId(record.id))
    return false;

  if (m_depth_filter_combo)
  {
    const int depth_index = m_depth_filter_combo->currentIndex();
    if ((depth_index == 1 && record.depth != GPUTextureDebugger::TextureDepth::Bpp4) ||
        (depth_index == 2 && record.depth != GPUTextureDebugger::TextureDepth::Bpp8) ||
        (depth_index == 3 && record.depth != GPUTextureDebugger::TextureDepth::Bpp16))
    {
      return false;
    }
  }

  const QString filter = m_filter_edit->text().trimmed();
  if (filter.isEmpty())
    return true;

  const QString haystack =
    tr("%1 %2 %3 %4 %5 %6 %7 %8 %9 %10 %11 %12")
      .arg(record.id)
      .arg(RecordWidth(record))
      .arg(RecordHeight(record))
      .arg(DepthToString(record.depth))
      .arg(record.page)
      .arg(record.clut_x)
      .arg(record.clut_y)
      .arg(record.texture_base_x)
      .arg(record.texture_base_y)
      .arg(record.last_seen_frame)
      .arg(record.draw_count)
      .arg(isFavoriteTextureId(record.id) ? tr("pinned") : QString());
  return haystack.contains(filter, Qt::CaseInsensitive);
}

bool TextureViewerWindow::passesFilter(const GPUTextureDebugger::TextureRecord& record) const
{
  const int tab = m_view_tab_bar ? m_view_tab_bar->currentIndex() : VIEW_TAB_CAPTURED;
  return passesFilterForTab(record, tab);
}

std::optional<GPUTextureDebugger::TextureRecord> TextureViewerWindow::selectedRecord() const
{
  const QList<QListWidgetItem*> items = m_texture_list->selectedItems();
  if (items.isEmpty())
    return std::nullopt;

  const u64 id = items.front()->data(Qt::UserRole).value<qulonglong>();
  for (const GPUTextureDebugger::TextureRecord& record : m_snapshot.textures)
  {
    if (record.id == id)
      return record;
  }

  return std::nullopt;
}

u64 TextureViewerWindow::selectedTextureId() const
{
  const QList<QListWidgetItem*> items = m_texture_list->selectedItems();
  return items.isEmpty() ? 0 : items.front()->data(Qt::UserRole).value<qulonglong>();
}

QListWidgetItem* TextureViewerWindow::findItemById(const u64 id) const
{
  for (int i = 0; i < m_texture_list->count(); i++)
  {
    QListWidgetItem* const item = m_texture_list->item(i);
    if (item->data(Qt::UserRole).value<qulonglong>() == id)
      return item;
  }

  return nullptr;
}

bool TextureViewerWindow::isFavoriteTextureId(const u64 id) const
{
  return std::find(m_favorite_texture_ids.begin(), m_favorite_texture_ids.end(), id) != m_favorite_texture_ids.end();
}

void TextureViewerWindow::setFavoriteTextureId(const u64 id, const bool favorite)
{
  const auto it = std::find(m_favorite_texture_ids.begin(), m_favorite_texture_ids.end(), id);
  if (favorite)
  {
    if (it == m_favorite_texture_ids.end())
      m_favorite_texture_ids.push_back(id);
  }
  else if (it != m_favorite_texture_ids.end())
  {
    m_favorite_texture_ids.erase(it);
  }
}

void TextureViewerWindow::toggleSelectedFavorite()
{
  const u64 id = selectedTextureId();
  if (id == 0)
    return;

  setFavoriteTextureId(id, !isFavoriteTextureId(id));
  rebuildTextureList();
  updateStatus();
}

void TextureViewerWindow::updateFavoriteButton()
{
  const u64 id = selectedTextureId();
  const bool favorite = (id != 0 && isFavoriteTextureId(id));
  m_favorite_button->setChecked(favorite);
  m_favorite_button->setText(favorite ? tr("Unpin Favorite") : tr("Pin Favorite"));
}

QImage TextureViewerWindow::makeRecordImage(const GPUTextureDebugger::TextureRecord& record)
{
  return MakeRecordImageLocal(record);
}

QString TextureViewerWindow::describeRecord(const GPUTextureDebugger::TextureRecord& record)
{
  return tr("ID: %1\nSize: %2 x %3\nDepth: %4\nPage: %5\nTexture Base: %6, %7\nCLUT: %8, %9\nUV: %10, %11 to %12, %13\nVRAM: %14, %15 to %16, %17\nLast Seen Frame: %18\nDraw Count: %19\nSemi-Transparent: %20")
    .arg(record.id)
    .arg(RecordWidth(record))
    .arg(RecordHeight(record))
    .arg(DepthToString(record.depth))
    .arg(record.page)
    .arg(record.texture_base_x)
    .arg(record.texture_base_y)
    .arg(record.clut_x)
    .arg(record.clut_y)
    .arg(record.uv_left)
    .arg(record.uv_top)
    .arg(record.uv_right)
    .arg(record.uv_bottom)
    .arg(record.vram_left)
    .arg(record.vram_top)
    .arg(record.vram_right)
    .arg(record.vram_bottom)
    .arg(record.last_seen_frame)
    .arg(record.draw_count)
    .arg(record.has_semi_transparency ? tr("Yes") : tr("No"));
}

void TextureViewerWindow::ensureSessionOriginalPixelsForTexture(const u64 id)
{
  if (id == 0 || m_session_original_rgba_by_texture.find(id) != m_session_original_rgba_by_texture.end())
    return;

  if (System::IsValid())
    Host::RunOnCoreThread([]() { GPUTextureDebugger::SyncFromCurrentGPU(true); }, true);

  GPUTextureDebugger::TextureRecord rec;
  if (!GPUTextureDebugger::GetTextureRecord(id, &rec) || rec.rgba.empty())
    return;

  m_session_original_rgba_by_texture[id] = rec.rgba;

  if (rec.depth != GPUTextureDebugger::TextureDepth::Bpp4 && rec.depth != GPUTextureDebugger::TextureDepth::Bpp8)
    return;

  const u32 palette_size = (rec.depth == GPUTextureDebugger::TextureDepth::Bpp4) ? 16u : 256u;
  const int tex_w = static_cast<int>(rec.vram_right) - static_cast<int>(rec.vram_left) + 1;
  const int tex_h = static_cast<int>(rec.vram_bottom) - static_cast<int>(rec.vram_top) + 1;
  if (tex_w < 1 || tex_h < 1)
    return;

  const GPUTextureDebugger::VRAMSnapshot snapshot = GPUTextureDebugger::GetVRAMSnapshot();
  if (snapshot.words.size() != static_cast<size_t>(VRAM_WIDTH) * static_cast<size_t>(VRAM_HEIGHT))
    return;

  SessionOriginalIndexedVRAMSnapshot snap;
  snap.clut_x = rec.clut_x;
  snap.clut_y = rec.clut_y;
  snap.vram_left = rec.vram_left;
  snap.vram_top = rec.vram_top;
  snap.vram_right = rec.vram_right;
  snap.vram_bottom = rec.vram_bottom;

  snap.clut_words.reserve(palette_size);
  for (u32 i = 0; i < palette_size; i++)
  {
    const int x = std::clamp<int>(static_cast<int>(rec.clut_x) + static_cast<int>(i), 0, static_cast<int>(VRAM_WIDTH) - 1);
    const int y = std::clamp<int>(static_cast<int>(rec.clut_y), 0, static_cast<int>(VRAM_HEIGHT) - 1);
    snap.clut_words.push_back(snapshot.words[(static_cast<size_t>(y) * VRAM_WIDTH) + static_cast<size_t>(x)]);
  }

  snap.texel_words.reserve(static_cast<size_t>(tex_w) * static_cast<size_t>(tex_h));
  for (int row = 0; row < tex_h; row++)
  {
    const int y = std::clamp<int>(static_cast<int>(rec.vram_top) + row, 0, static_cast<int>(VRAM_HEIGHT) - 1);
    for (int col = 0; col < tex_w; col++)
    {
      const int x = std::clamp<int>(static_cast<int>(rec.vram_left) + col, 0, static_cast<int>(VRAM_WIDTH) - 1);
      snap.texel_words.push_back(snapshot.words[(static_cast<size_t>(y) * VRAM_WIDTH) + static_cast<size_t>(x)]);
    }
  }

  if (snap.clut_words.size() == palette_size &&
      snap.texel_words.size() == static_cast<size_t>(tex_w) * static_cast<size_t>(tex_h))
  {
    m_session_original_indexed_vram_by_texture[id] = std::move(snap);
  }
}

QImage TextureViewerWindow::sessionOriginalImageFor(const u64 id)
{
  const auto it = m_session_original_rgba_by_texture.find(id);
  if (it == m_session_original_rgba_by_texture.end() || it->second.empty())
    return {};

  GPUTextureDebugger::TextureRecord rec;
  if (!GPUTextureDebugger::GetTextureRecord(id, &rec))
  {
    for (const GPUTextureDebugger::TextureRecord& r : m_snapshot.textures)
    {
      if (r.id == id)
      {
        rec = r;
        break;
      }
    }
  }

  const int w = RecordWidth(rec);
  const int h = RecordHeight(rec);
  if (w < 1 || h < 1)
    return {};
  if (it->second.size() != static_cast<size_t>(w) * static_cast<size_t>(h) * 4u)
    return {};

  return QImage(it->second.data(), w, h, QImage::Format_RGBA8888).copy();
}

bool TextureViewerWindow::hasSessionOriginalPixelsForTexture(const u64 id) const
{
  const auto it = m_session_original_rgba_by_texture.find(id);
  return it != m_session_original_rgba_by_texture.end() && !it->second.empty();
}

void TextureViewerWindow::revertSelectedTextureToSessionOriginal()
{
  revertTextureToSessionOriginalById(selectedTextureId());
}

void TextureViewerWindow::revertTextureToSessionOriginalById(const u64 id)
{
  if (id == 0 || !hasSessionOriginalPixelsForTexture(id))
    return;

  QString error_message;
  if (applySessionOriginalVRAMRestore(id, &error_message))
  {
    updateSnapshot();
    if (m_status_label)
      m_status_label->setText(tr("Texture reverted to session-original pixels."));
    return;
  }

  if (!error_message.isEmpty())
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), error_message);
    return;
  }
}

bool TextureViewerWindow::applySessionOriginalVRAMRestore(const u64 id, QString* out_error)
{
  if (id == 0)
    return false;

  const auto indexed_it = m_session_original_indexed_vram_by_texture.find(id);
  if (indexed_it != m_session_original_indexed_vram_by_texture.end())
  {
    const SessionOriginalIndexedVRAMSnapshot& snap = indexed_it->second;
    if (snap.clut_words.empty() || snap.texel_words.empty())
    {
      if (out_error)
        *out_error = tr("Session-original indexed snapshot is incomplete.");
      return false;
    }

    const int tex_w_i = static_cast<int>(snap.vram_right) - static_cast<int>(snap.vram_left) + 1;
    const int tex_h_i = static_cast<int>(snap.vram_bottom) - static_cast<int>(snap.vram_top) + 1;
    if (tex_w_i < 1 || tex_h_i < 1)
    {
      if (out_error)
        *out_error = tr("Session-original texture word snapshot has invalid VRAM bounds.");
      return false;
    }

    const u32 tex_w = static_cast<u32>(tex_w_i);
    const u32 tex_h = static_cast<u32>(tex_h_i);
    const size_t expected_texels = static_cast<size_t>(tex_w) * static_cast<size_t>(tex_h);
    if (snap.texel_words.size() != expected_texels)
    {
      if (out_error)
        *out_error = tr("Session-original texture word snapshot has unexpected dimensions.");
      return false;
    }

    const u32 clut_w = static_cast<u32>(snap.clut_words.size());
    if (clut_w == 0 || clut_w > 256u)
    {
      if (out_error)
        *out_error = tr("Session-original CLUT snapshot has invalid width.");
      return false;
    }

    bool ok = false;
    QString err;
    Host::RunOnCoreThread(
      [&ok, &err, &snap, tex_w, tex_h, clut_w]() {
        Error error;
        ok = GPUTextureDebugger::ApplyVRAMWords(snap.clut_x, snap.clut_y, clut_w, 1,
                                                std::span<const u16>(snap.clut_words.data(), snap.clut_words.size()),
                                                &error);
        if (!ok)
        {
          err = QString::fromStdString(error.GetDescription());
          return;
        }

        ok = GPUTextureDebugger::ApplyVRAMWords(snap.vram_left, snap.vram_top, tex_w, tex_h,
                                                std::span<const u16>(snap.texel_words.data(), snap.texel_words.size()),
                                                &error);
        if (!ok)
          err = QString::fromStdString(error.GetDescription());
      },
      true);

    if (!ok && out_error)
      *out_error = err.isEmpty() ? tr("Failed to restore session-original VRAM.") : err;
    return ok;
  }

  const QImage img = sessionOriginalImageFor(id);
  if (img.isNull())
    return false;

  const std::vector<u8> rgba = ImageToRGBABytes(img);
  bool ok = false;
  QString err;
  Host::RunOnCoreThread(
    [&ok, &err, id, &rgba]() {
      Error error;
      ok = GPUTextureDebugger::ApplyTexturePixels(id, rgba, &error);
      if (!ok)
        err = QString::fromStdString(error.GetDescription());
    },
    true);

  if (!ok && out_error)
    *out_error = err.isEmpty() ? tr("Failed to apply session-original pixels.") : err;
  return ok;
}

QString TextureViewerWindow::clutGroupKeyString(const GPUTextureDebugger::TextureRecord& record) const
{
  if (record.depth == GPUTextureDebugger::TextureDepth::Bpp16)
    return {};

  return QStringLiteral("%1,%2,%3,%4")
    .arg(record.clut_x)
    .arg(record.clut_y)
    .arg(static_cast<int>(record.depth))
    .arg(record.palette_bits);
}

void TextureViewerWindow::rebuildClutGroupMapFromSnapshot()
{
  m_clut_group_key_to_ids.clear();
  for (const GPUTextureDebugger::TextureRecord& r : m_snapshot.textures)
  {
    const QString key_q = clutGroupKeyString(r);
    if (key_q.isEmpty())
      continue;

    m_clut_group_key_to_ids[key_q.toStdString()].push_back(r.id);
  }
}

void TextureViewerWindow::pruneManualTextureGroups()
{
  std::unordered_set<u64> alive;
  alive.reserve(m_snapshot.textures.size());
  for (const GPUTextureDebugger::TextureRecord& r : m_snapshot.textures)
    alive.insert(r.id);

  for (ManualTextureGroup& g : m_manual_texture_groups)
  {
    g.texture_ids.erase(std::remove_if(g.texture_ids.begin(), g.texture_ids.end(),
                                       [&alive](const u64 id) { return alive.find(id) == alive.end(); }),
                        g.texture_ids.end());
  }

  m_manual_texture_groups.erase(
    std::remove_if(m_manual_texture_groups.begin(), m_manual_texture_groups.end(),
                   [](const ManualTextureGroup& g) { return g.texture_ids.empty(); }),
    m_manual_texture_groups.end());
}

std::vector<u64> TextureViewerWindow::textureIdsForSelectedGroupRow() const
{
  if (!m_group_list)
    return {};

  QListWidgetItem* const item = m_group_list->currentItem();
  if (!item || !(item->flags() & Qt::ItemIsSelectable))
    return {};

  const QString row = item->data(GROUP_LIST_ROLE_ROW_ID).toString();
  if (row.isEmpty() || row == QLatin1String("section"))
    return {};

  if (row.startsWith(QLatin1String("clut|")))
  {
    const std::string key = row.mid(QStringLiteral("clut|").length()).toStdString();
    const auto it = m_clut_group_key_to_ids.find(key);
    if (it == m_clut_group_key_to_ids.end())
      return {};
    return it->second;
  }

  if (row.startsWith(QLatin1String("manual|")))
  {
    bool ok = false;
    const int idx = row.mid(QStringLiteral("manual|").length()).toInt(&ok);
    if (!ok || idx < 0 || idx >= static_cast<int>(m_manual_texture_groups.size()))
      return {};
    return m_manual_texture_groups[static_cast<size_t>(idx)].texture_ids;
  }

  if (row.startsWith(QLatin1String("direct|")))
  {
    bool ok = false;
    const u64 id = row.mid(QStringLiteral("direct|").length()).toULongLong(&ok);
    if (!ok || id == 0)
      return {};
    return {id};
  }

  return {};
}

void TextureViewerWindow::rebuildGroupListUi(const QString& prefer_select_row_id)
{
  if (!m_group_list)
    return;

  const QString previous_row_id =
    m_group_list->currentItem() ? m_group_list->currentItem()->data(GROUP_LIST_ROLE_ROW_ID).toString() : QString();

  const int thumb_main = m_thumbnail_size_slider ? m_thumbnail_size_slider->value() : 88;
  const int group_icon_px = std::clamp(thumb_main * 2 / 3, 40, 96);
  m_group_list->setIconSize(QSize(group_icon_px, group_icon_px));

  m_group_list->clear();

  const auto add_section = [this](const QString& title) {
    QListWidgetItem* const it = new QListWidgetItem(title);
    it->setFlags(Qt::NoItemFlags);
    it->setData(GROUP_LIST_ROLE_ROW_ID, QStringLiteral("section"));
    m_group_list->addItem(it);
  };

  add_section(tr("— Shared CLUT (indexed, 2+ textures) —"));
  {
    std::vector<std::pair<std::string, size_t>> keys;
    keys.reserve(m_clut_group_key_to_ids.size());
    for (const auto& kv : m_clut_group_key_to_ids)
    {
      if (kv.second.size() > 1)
        keys.push_back({kv.first, kv.second.size()});
    }
    std::sort(keys.begin(), keys.end(),
              [](const std::pair<std::string, size_t>& a, const std::pair<std::string, size_t>& b) {
                return a.first < b.first;
              });

    if (keys.empty())
    {
      QListWidgetItem* const it = new QListWidgetItem(tr("(none)"));
      it->setFlags(Qt::NoItemFlags);
      it->setData(GROUP_LIST_ROLE_ROW_ID, QStringLiteral("section"));
      m_group_list->addItem(it);
    }
    else
    {
      for (const auto& kv : keys)
      {
        const QString row_id = QStringLiteral("clut|%1").arg(QString::fromStdString(kv.first));
        QListWidgetItem* const it = new QListWidgetItem(
          tr("CLUT %1\n%2 texture(s)").arg(QString::fromStdString(kv.first)).arg(static_cast<qulonglong>(kv.second)));
        it->setData(GROUP_LIST_ROLE_ROW_ID, row_id);
        const auto id_it = m_clut_group_key_to_ids.find(kv.first);
        if (id_it != m_clut_group_key_to_ids.end())
          it->setIcon(MakeGroupListIconFromMemberIds(m_snapshot.textures, id_it->second, group_icon_px));
        m_group_list->addItem(it);
      }
    }
  }

  add_section(tr("— 16-bit direct —"));
  {
    std::vector<GPUTextureDebugger::TextureRecord> bpp16;
    for (const GPUTextureDebugger::TextureRecord& r : m_snapshot.textures)
    {
      if (r.depth == GPUTextureDebugger::TextureDepth::Bpp16)
        bpp16.push_back(r);
    }
    std::sort(bpp16.begin(), bpp16.end(),
              [](const GPUTextureDebugger::TextureRecord& a, const GPUTextureDebugger::TextureRecord& b) {
                return a.id > b.id;
              });

    if (bpp16.empty())
    {
      QListWidgetItem* const it = new QListWidgetItem(tr("(none)"));
      it->setFlags(Qt::NoItemFlags);
      it->setData(GROUP_LIST_ROLE_ROW_ID, QStringLiteral("section"));
      m_group_list->addItem(it);
    }
    else
    {
      for (const GPUTextureDebugger::TextureRecord& r : bpp16)
      {
        const QString row_id = QStringLiteral("direct|%1").arg(static_cast<qulonglong>(r.id));
        QListWidgetItem* const it = new QListWidgetItem(
          tr("#%1  %2×%3  16-bit").arg(static_cast<qulonglong>(r.id)).arg(RecordWidth(r)).arg(RecordHeight(r)));
        it->setData(GROUP_LIST_ROLE_ROW_ID, row_id);
        it->setIcon(MakeGroupListIconFromMemberIds(m_snapshot.textures, {r.id}, group_icon_px));
        m_group_list->addItem(it);
      }
    }
  }

  add_section(tr("— Manual groups —"));
  if (m_manual_texture_groups.empty())
  {
    QListWidgetItem* const it = new QListWidgetItem(tr("(none — use toolbar “Create Manual Group…”)"));
    it->setFlags(Qt::NoItemFlags);
    it->setData(GROUP_LIST_ROLE_ROW_ID, QStringLiteral("section"));
    m_group_list->addItem(it);
  }
  else
  {
    for (size_t i = 0; i < m_manual_texture_groups.size(); i++)
    {
      const ManualTextureGroup& g = m_manual_texture_groups[i];
      const QString row_id = QStringLiteral("manual|%1").arg(static_cast<int>(i));
      QListWidgetItem* const it = new QListWidgetItem(
        tr("%1\n%2 texture(s)").arg(g.name).arg(static_cast<qulonglong>(g.texture_ids.size())));
      it->setData(GROUP_LIST_ROLE_ROW_ID, row_id);
      it->setIcon(MakeGroupListIconFromMemberIds(m_snapshot.textures, g.texture_ids, group_icon_px));
      m_group_list->addItem(it);
    }
  }

  if (!prefer_select_row_id.isEmpty())
  {
    for (int i = 0; i < m_group_list->count(); i++)
    {
      QListWidgetItem* const it = m_group_list->item(i);
      if (!it || !(it->flags() & Qt::ItemIsSelectable))
        continue;
      if (it->data(GROUP_LIST_ROLE_ROW_ID).toString() == prefer_select_row_id)
      {
        m_group_list->setCurrentItem(it);
        return;
      }
    }
  }

  if (!previous_row_id.isEmpty())
  {
    for (int i = 0; i < m_group_list->count(); i++)
    {
      QListWidgetItem* const it = m_group_list->item(i);
      if (it && it->data(GROUP_LIST_ROLE_ROW_ID).toString() == previous_row_id)
      {
        m_group_list->setCurrentItem(it);
        return;
      }
    }
  }

  for (int i = 0; i < m_group_list->count(); i++)
  {
    QListWidgetItem* const it = m_group_list->item(i);
    if (it && (it->flags() & Qt::ItemIsSelectable))
    {
      m_group_list->setCurrentItem(it);
      return;
    }
  }
}

void TextureViewerWindow::showGroupTabAndSelectRowForTexture(const u64 texture_id)
{
  std::optional<GPUTextureDebugger::TextureRecord> record;
  for (const GPUTextureDebugger::TextureRecord& r : m_snapshot.textures)
  {
    if (r.id == texture_id)
    {
      record = r;
      break;
    }
  }
  if (!record.has_value())
    return;

  QString prefer;
  if (record->depth == GPUTextureDebugger::TextureDepth::Bpp16)
    prefer = QStringLiteral("direct|%1").arg(static_cast<qulonglong>(texture_id));
  else
  {
    const QString k = clutGroupKeyString(*record);
    if (k.isEmpty())
      return;
    prefer = QStringLiteral("clut|%1").arg(k);
  }

  if (m_view_tab_bar)
  {
    const QSignalBlocker tab_blocker(m_view_tab_bar);
    m_view_tab_bar->setCurrentIndex(VIEW_TAB_GROUPS);
  }
  if (m_view_stack)
    m_view_stack->setCurrentIndex(1);
  if (m_sort_combo)
    m_sort_combo->setEnabled(false);

  rebuildGroupListUi(prefer);
  rebuildTextureList();

  if (!prefer.isEmpty() && prefer.startsWith(QLatin1String("clut|")))
  {
    QListWidgetItem* const cur = m_group_list ? m_group_list->currentItem() : nullptr;
    const QString selected_id = cur ? cur->data(GROUP_LIST_ROLE_ROW_ID).toString() : QString();
    if (selected_id != prefer)
    {
      QMessageBox::information(
        this, tr("Texture Viewer"),
        tr("This texture is the only tracked texture using that CLUT right now. Shared CLUT groups are shown only "
           "when at least two textures share the same CLUT (use a manual group to bundle unrelated textures)."));
    }
  }
}

void TextureViewerWindow::refreshGroupMemberList()
{
  if (!m_group_member_list || !m_thumbnail_size_slider)
    return;

  const std::vector<u64> ids = textureIdsForSelectedGroupRow();
  const int thumb_size = m_thumbnail_size_slider->value();
  m_group_member_list->clear();
  m_group_member_list->setIconSize(QSize(thumb_size, thumb_size));

  std::vector<GPUTextureDebugger::TextureRecord> visible;
  visible.reserve(ids.size());
  for (const u64 id : ids)
  {
    const auto it = std::find_if(m_snapshot.textures.begin(), m_snapshot.textures.end(),
                                 [id](const GPUTextureDebugger::TextureRecord& r) { return r.id == id; });
    if (it != m_snapshot.textures.end() && passesFilterForTab(*it, VIEW_TAB_CAPTURED))
      visible.push_back(*it);
  }

  std::sort(visible.begin(), visible.end(),
            [](const GPUTextureDebugger::TextureRecord& a, const GPUTextureDebugger::TextureRecord& b) {
              return a.id > b.id;
            });

  for (const GPUTextureDebugger::TextureRecord& record : visible)
  {
    const QImage image = MakeRecordImageLocal(record);
    QListWidgetItem* const item = new QListWidgetItem();
    item->setData(Qt::UserRole, QVariant::fromValue<qulonglong>(record.id));
    item->setText(tr("#%1  %2×%3")
                    .arg(static_cast<qulonglong>(record.id))
                    .arg(RecordWidth(record))
                    .arg(RecordHeight(record)));
    item->setToolTip(describeRecord(record));
    item->setIcon(QIcon(QPixmap::fromImage(image).scaled(thumb_size, thumb_size, Qt::KeepAspectRatio,
                                                        Qt::FastTransformation)));
    m_group_member_list->addItem(item);
  }

  if (m_group_export_atlas_button)
    m_group_export_atlas_button->setEnabled(!visible.empty());

  if (m_group_member_list->count() > 0)
    m_group_member_list->item(0)->setSelected(true);
  else
    updateGroupMemberPreview();
}

void TextureViewerWindow::updateGroupMemberPreview()
{
  if (!m_group_preview_label || !m_group_details_label || !m_group_member_list)
    return;

  const QList<QListWidgetItem*> items = m_group_member_list->selectedItems();
  if (items.isEmpty())
  {
    m_group_preview_label->setPixmap(QPixmap());
    m_group_preview_label->setText(tr("No texture selected."));
    m_group_details_label->clear();
    return;
  }

  const u64 id = items.front()->data(Qt::UserRole).value<qulonglong>();
  std::optional<GPUTextureDebugger::TextureRecord> record;
  for (const GPUTextureDebugger::TextureRecord& r : m_snapshot.textures)
  {
    if (r.id == id)
    {
      record = r;
      break;
    }
  }

  if (!record.has_value())
  {
    m_group_preview_label->setPixmap(QPixmap());
    m_group_preview_label->setText(tr("Texture is no longer tracked."));
    m_group_details_label->clear();
    return;
  }

  const QImage image = MakeRecordImageLocal(record.value());
  static constexpr QSize k_group_preview_size(280, 280);
  const QPixmap pixmap =
    QPixmap::fromImage(image).scaled(k_group_preview_size, Qt::KeepAspectRatio, Qt::FastTransformation);
  m_group_preview_label->setPixmap(pixmap);
  m_group_preview_label->setText({});
  m_group_details_label->setText(describeRecord(record.value()));
}

void TextureViewerWindow::onCreateManualGroupFromSelection()
{
  const int tab = m_view_tab_bar ? m_view_tab_bar->currentIndex() : VIEW_TAB_CAPTURED;
  if (tab != VIEW_TAB_CAPTURED && tab != VIEW_TAB_PINNED)
    return;

  const QList<QListWidgetItem*> selected = m_texture_list ? m_texture_list->selectedItems() : QList<QListWidgetItem*>();
  if (selected.size() < 2)
  {
    QMessageBox::information(this, tr("Texture Viewer"),
                             tr("Select at least two textures in the list (Ctrl+click), then try again."));
    return;
  }

  bool ok = false;
  const QString name =
    QInputDialog::getText(this, tr("Manual texture group"), tr("Group name:"), QLineEdit::Normal, QString(), &ok);
  if (!ok || name.trimmed().isEmpty())
    return;

  ManualTextureGroup group;
  group.name = name.trimmed();
  std::unordered_set<u64> seen;
  for (QListWidgetItem* const it : selected)
  {
    const u64 id = it->data(Qt::UserRole).value<qulonglong>();
    if (id == 0 || seen.count(id) != 0)
      continue;
    seen.insert(id);
    group.texture_ids.push_back(id);
  }

  if (group.texture_ids.size() < 2)
  {
    QMessageBox::information(this, tr("Texture Viewer"),
                             tr("Need at least two distinct textures (after applying the current filter)."));
    return;
  }

  m_manual_texture_groups.push_back(std::move(group));

  if (m_view_tab_bar)
  {
    const QSignalBlocker blocker(m_view_tab_bar);
    m_view_tab_bar->setCurrentIndex(VIEW_TAB_GROUPS);
  }
  if (m_view_stack)
    m_view_stack->setCurrentIndex(1);
  if (m_sort_combo)
  {
    m_sort_combo->setEnabled(m_view_tab_bar->currentIndex() != VIEW_TAB_SCREEN_PICKED &&
                             m_view_tab_bar->currentIndex() != VIEW_TAB_GROUPS);
  }

  const QString want_row =
    QStringLiteral("manual|%1").arg(static_cast<int>(m_manual_texture_groups.size() - 1));
  rebuildGroupListUi(want_row);

  refreshGroupMemberList();
  rebuildTextureList();
  if (m_status_label)
    m_status_label->setText(tr("Created manual group \"%1\".").arg(m_manual_texture_groups.back().name));
}

namespace {

static QString JsonSidecarPathForBmp(const QString& bmp_path)
{
  QFileInfo fi(bmp_path);
  return fi.dir().filePath(fi.completeBaseName() + QStringLiteral(".json"));
}

static int PickNearSquareColumns(const int n, const int max_w, const int max_h, const int padding_px)
{
  if (n <= 0)
    return 1;

  int best_cols = 1;
  double best_ratio = 1e9;
  for (int cols = 1; cols <= n; cols++)
  {
    const int rows = (n + cols - 1) / cols;
    const int atlas_w = cols * max_w + (cols > 0 ? (cols - 1) * padding_px : 0);
    const int atlas_h = rows * max_h + (rows > 0 ? (rows - 1) * padding_px : 0);
    const double short_side = static_cast<double>(std::min(atlas_w, atlas_h));
    const double long_side = static_cast<double>(std::max(atlas_w, atlas_h));
    if (short_side < 1.0)
      continue;
    const double ratio = long_side / short_side;
    if (ratio < best_ratio)
    {
      best_ratio = ratio;
      best_cols = cols;
    }
  }

  return best_cols;
}

} // namespace

void TextureViewerWindow::onExportSelectedGroupAtlas()
{
  const std::vector<u64> raw_ids = textureIdsForSelectedGroupRow();
  std::vector<GPUTextureDebugger::TextureRecord> recs;
  recs.reserve(raw_ids.size());
  for (const u64 id : raw_ids)
  {
    const auto it = std::find_if(m_snapshot.textures.begin(), m_snapshot.textures.end(),
                                 [id](const GPUTextureDebugger::TextureRecord& r) { return r.id == id; });
    if (it != m_snapshot.textures.end() && passesFilterForTab(*it, VIEW_TAB_CAPTURED))
      recs.push_back(*it);
  }

  if (recs.empty())
  {
    QMessageBox::warning(this, tr("Texture Viewer"), tr("No textures in this group match the current filter."));
    return;
  }

  std::sort(recs.begin(), recs.end(),
            [](const GPUTextureDebugger::TextureRecord& a, const GPUTextureDebugger::TextureRecord& b) {
              return a.id < b.id;
            });

  int max_w = 1;
  int max_h = 1;
  for (const GPUTextureDebugger::TextureRecord& r : recs)
  {
    max_w = std::max(max_w, RecordWidth(r));
    max_h = std::max(max_h, RecordHeight(r));
  }

  const int padding_px = 1;
  const int n = static_cast<int>(recs.size());
  const int cols = PickNearSquareColumns(n, max_w, max_h, padding_px);
  const int rows = (n + cols - 1) / cols;
  const int atlas_w = cols * max_w + (cols > 0 ? (cols - 1) * padding_px : 0);
  const int atlas_h = rows * max_h + (rows > 0 ? (rows - 1) * padding_px : 0);

  const QString bmp_path = QFileDialog::getSaveFileName(this, tr("Export group atlas BMP"), QString(),
                                                        tr("Bitmap Files (*.bmp)"));
  if (bmp_path.isEmpty())
    return;

  QImage atlas(atlas_w, atlas_h, QImage::Format_RGBA8888);
  atlas.fill(QColor(48, 48, 48, 255));

  QJsonArray entries_json;
  for (int i = 0; i < n; i++)
  {
    const GPUTextureDebugger::TextureRecord& r = recs[static_cast<size_t>(i)];
    const int col = i % cols;
    const int row = i / cols;
    const int ox = col * (max_w + padding_px);
    const int oy = row * (max_h + padding_px);
    const int tw = RecordWidth(r);
    const int th = RecordHeight(r);
    if (tw > 0 && th > 0 && r.rgba.size() == static_cast<size_t>(tw * th * 4))
    {
      const QImage tile(r.rgba.data(), tw, th, QImage::Format_RGBA8888);
      for (int ty = 0; ty < th; ty++)
      {
        for (int tx = 0; tx < tw; tx++)
        {
          atlas.setPixelColor(ox + tx, oy + ty, tile.pixelColor(tx, ty));
        }
      }
    }

    QJsonObject e;
    e[QStringLiteral("texture_id")] = QString::number(static_cast<qulonglong>(r.id));
    e[QStringLiteral("column")] = col;
    e[QStringLiteral("row")] = row;
    e[QStringLiteral("pixel_width")] = tw;
    e[QStringLiteral("pixel_height")] = th;
    entries_json.append(e);
  }

  bool shared_clut = true;
  u16 clut_x = 0;
  u16 clut_y = 0;
  u16 palette_bits = 0;
  int indexed_bpp = 0;
  const GPUTextureDebugger::TextureRecord* first_indexed = nullptr;
  for (const GPUTextureDebugger::TextureRecord& r : recs)
  {
    if (r.depth == GPUTextureDebugger::TextureDepth::Bpp16)
    {
      shared_clut = false;
      break;
    }
    if (!first_indexed)
    {
      first_indexed = &r;
      clut_x = r.clut_x;
      clut_y = r.clut_y;
      palette_bits = r.palette_bits;
      indexed_bpp = (r.depth == GPUTextureDebugger::TextureDepth::Bpp8) ? 8 : 4;
    }
    else if (r.clut_x != clut_x || r.clut_y != clut_y || r.depth != first_indexed->depth ||
             r.palette_bits != palette_bits)
    {
      shared_clut = false;
      break;
    }
  }
  if (!first_indexed)
    shared_clut = false;

  QJsonObject root;
  root[QStringLiteral("format")] = QStringLiteral("duckstation_texture_group_atlas");
  root[QStringLiteral("version")] = 1;
  root[QStringLiteral("padding_px")] = padding_px;
  root[QStringLiteral("bit_count")] = 32;
  root[QStringLiteral("atlas_width")] = atlas_w;
  root[QStringLiteral("atlas_height")] = atlas_h;
  root[QStringLiteral("columns")] = cols;
  root[QStringLiteral("rows")] = rows;
  root[QStringLiteral("max_cell_width")] = max_w;
  root[QStringLiteral("max_cell_height")] = max_h;
  root[QStringLiteral("shared_clut")] = shared_clut;
  if (shared_clut && first_indexed)
  {
    root[QStringLiteral("clut_x")] = static_cast<int>(clut_x);
    root[QStringLiteral("clut_y")] = static_cast<int>(clut_y);
    root[QStringLiteral("indexed_bpp")] = indexed_bpp;
    root[QStringLiteral("palette_bits")] = static_cast<int>(palette_bits);
  }
  if (m_group_list && m_group_list->currentItem())
    root[QStringLiteral("group_row_id")] = m_group_list->currentItem()->data(GROUP_LIST_ROLE_ROW_ID).toString();
  root[QStringLiteral("entries")] = entries_json;

  const QString json_path = JsonSidecarPathForBmp(bmp_path);
  {
    QFile jf(json_path);
    if (!jf.open(QIODevice::WriteOnly | QIODevice::Truncate))
    {
      QMessageBox::critical(this, tr("Texture Viewer"),
                            tr("Failed to write manifest JSON:\n%1").arg(json_path));
      return;
    }
    jf.write(QJsonDocument(root).toJson(QJsonDocument::Indented));
  }

  if (!atlas.save(bmp_path, "BMP"))
  {
    QMessageBox::critical(this, tr("Texture Viewer"), tr("Failed to write BMP:\n%1").arg(bmp_path));
    return;
  }

  m_group_atlas_watch_bmp_path = bmp_path;
  m_group_atlas_watch_timestamp = QFileInfo(bmp_path).lastModified();
  if (m_group_auto_watch_atlas_checkbox)
    m_group_auto_watch_atlas_checkbox->setChecked(true);
  if (m_status_label)
  {
    m_status_label->setText(tr("Exported group atlas and manifest (Watch Atlas BMP enabled):\n%1\n%2")
                               .arg(bmp_path)
                               .arg(json_path));
  }
}

void TextureViewerWindow::onImportGroupAtlas()
{
  const QString bmp_path = QFileDialog::getOpenFileName(this, tr("Import group atlas BMP"), QString(),
                                                        tr("Bitmap Files (*.bmp)"));
  if (bmp_path.isEmpty())
    return;

  const QString json_path = JsonSidecarPathForBmp(bmp_path);
  QString err;
  if (!applyGroupAtlasImport(bmp_path, json_path, &err))
  {
    QMessageBox::critical(this, tr("Texture Viewer"), err);
    return;
  }

  m_group_atlas_watch_bmp_path = bmp_path;
  m_group_atlas_watch_timestamp = QFileInfo(bmp_path).lastModified();
  refreshNow();
  if (m_status_label)
    m_status_label->setText(tr("Imported group atlas."));
}

void TextureViewerWindow::pollGroupAtlasWatchFile()
{
  if (!m_group_auto_watch_atlas_checkbox || !m_group_auto_watch_atlas_checkbox->isChecked())
    return;
  if (m_view_tab_bar && m_view_tab_bar->currentIndex() != VIEW_TAB_GROUPS)
    return;
  if (m_group_atlas_watch_bmp_path.isEmpty())
    return;

  QFileInfo info(m_group_atlas_watch_bmp_path);
  if (!info.exists())
    return;

  const QDateTime last_modified = info.lastModified();
  if (m_group_atlas_watch_timestamp.isValid() && last_modified <= m_group_atlas_watch_timestamp)
    return;

  m_group_atlas_watch_timestamp = last_modified;
  const QString json_path = JsonSidecarPathForBmp(m_group_atlas_watch_bmp_path);
  QString err;
  if (!applyGroupAtlasImport(m_group_atlas_watch_bmp_path, json_path, &err))
  {
    if (m_status_label)
      m_status_label->setText(tr("Group atlas auto reimport failed: %1").arg(err));
    return;
  }

  refreshNow();
  if (m_status_label)
    m_status_label->setText(tr("Group atlas auto reimported."));
}

bool TextureViewerWindow::applyGroupAtlasImport(const QString& bmp_path, const QString& json_path, QString* out_error)
{
  if (!System::IsValid())
  {
    if (out_error)
      *out_error = tr("Start the emulated system before importing a group atlas.");
    return false;
  }

  QFile jf(json_path);
  if (!jf.open(QIODevice::ReadOnly))
  {
    if (out_error)
      *out_error = tr("Could not open manifest JSON:\n%1").arg(json_path);
    return false;
  }

  QJsonParseError parse_error{};
  const QJsonDocument doc = QJsonDocument::fromJson(jf.readAll(), &parse_error);
  if (parse_error.error != QJsonParseError::NoError || !doc.isObject())
  {
    if (out_error)
      *out_error = tr("Invalid JSON (%1).").arg(parse_error.errorString());
    return false;
  }

  const QJsonObject root = doc.object();
  if (root.value(QStringLiteral("format")).toString() != QStringLiteral("duckstation_texture_group_atlas") ||
      root.value(QStringLiteral("version")).toInt() != 1)
  {
    if (out_error)
      *out_error = tr("Manifest is not a supported duckstation_texture_group_atlas v1 file.");
    return false;
  }

  const int padding_px = root.value(QStringLiteral("padding_px")).toInt(1);
  const int bit_count = root.value(QStringLiteral("bit_count")).toInt();
  const int atlas_w = root.value(QStringLiteral("atlas_width")).toInt();
  const int atlas_h = root.value(QStringLiteral("atlas_height")).toInt();
  const int max_cell_w = root.value(QStringLiteral("max_cell_width")).toInt();
  const int max_cell_h = root.value(QStringLiteral("max_cell_height")).toInt();
  const bool manifest_shared_clut = root.value(QStringLiteral("shared_clut")).toBool();
  const int manifest_clut_x = root.value(QStringLiteral("clut_x")).toInt(-1);
  const int manifest_clut_y = root.value(QStringLiteral("clut_y")).toInt(-1);

  if (bit_count != 32 || atlas_w < 1 || atlas_h < 1 || max_cell_w < 1 || max_cell_h < 1 || padding_px < 0)
  {
    if (out_error)
      *out_error = tr("Manifest has invalid dimensions or bit_count.");
    return false;
  }

  const QJsonArray entries = root.value(QStringLiteral("entries")).toArray();
  if (entries.isEmpty())
  {
    if (out_error)
      *out_error = tr("Manifest has no entries.");
    return false;
  }

  QImage atlas;
  if (!atlas.load(bmp_path))
  {
    if (out_error)
      *out_error = tr("Failed to load BMP:\n%1").arg(bmp_path);
    return false;
  }

  atlas = atlas.convertToFormat(QImage::Format_RGBA8888);
  if (atlas.width() != atlas_w || atlas.height() != atlas_h)
  {
    if (out_error)
    {
      const QString bmp_name = QFileInfo(bmp_path).fileName();
      *out_error =
        tr("The group atlas BMP was saved at the wrong size for its manifest.\n\n"
           "File “%1” is %2×%3 pixels, but the JSON sidecar next to it says the atlas must be %4×%5 "
           "(from DuckStation’s export).\n\n"
           "Resize or re-save the BMP to exactly %4×%5 pixels, or export the group atlas again from the Texture Viewer.")
          .arg(bmp_name)
          .arg(atlas.width())
          .arg(atlas.height())
          .arg(atlas_w)
          .arg(atlas_h);
    }
    return false;
  }

  struct Entry
  {
    u64 texture_id{};
    int col{};
    int row{};
    int pixel_w{};
    int pixel_h{};
  };
  std::vector<Entry> parsed;
  parsed.reserve(entries.size());

  for (const QJsonValue& v : entries)
  {
    if (!v.isObject())
      continue;
    const QJsonObject o = v.toObject();
    bool id_ok = false;
    const u64 tid = o.value(QStringLiteral("texture_id")).toString().toULongLong(&id_ok);
    const int col = o.value(QStringLiteral("column")).toInt();
    const int row = o.value(QStringLiteral("row")).toInt();
    const int pw = o.value(QStringLiteral("pixel_width")).toInt();
    const int ph = o.value(QStringLiteral("pixel_height")).toInt();
    if (!id_ok || tid == 0 || pw < 1 || ph < 1)
    {
      if (out_error)
        *out_error = tr("Manifest entry is missing a valid texture_id or size.");
      return false;
    }
    parsed.push_back({tid, col, row, pw, ph});
  }

  if (parsed.empty())
  {
    if (out_error)
      *out_error = tr("No usable manifest entries.");
    return false;
  }

  for (const Entry& e : parsed)
  {
    const int ox = e.col * (max_cell_w + padding_px);
    const int oy = e.row * (max_cell_h + padding_px);
    if (ox < 0 || oy < 0 || ox + e.pixel_w > atlas_w || oy + e.pixel_h > atlas_h)
    {
      if (out_error)
        *out_error = tr("Entry for texture %1 lies outside the atlas (origin %2,%3 size %4×%5).")
                       .arg(static_cast<qulonglong>(e.texture_id))
                       .arg(ox)
                       .arg(oy)
                       .arg(e.pixel_w)
                       .arg(e.pixel_h);
      return false;
    }
  }

  std::vector<std::vector<u8>> rgba_buffers;
  rgba_buffers.reserve(parsed.size());
  for (const Entry& e : parsed)
  {
    const int ox = e.col * (max_cell_w + padding_px);
    const int oy = e.row * (max_cell_h + padding_px);
    const QImage slice = atlas.copy(ox, oy, e.pixel_w, e.pixel_h);
    rgba_buffers.push_back(ImageToRGBABytes(slice));
  }

  std::vector<GPUTextureDebugger::TextureRecord> core_records;
  core_records.reserve(parsed.size());
  for (const Entry& e : parsed)
  {
    GPUTextureDebugger::TextureRecord r{};
    if (!GPUTextureDebugger::GetTextureRecord(e.texture_id, &r))
    {
      if (out_error)
        *out_error = tr("Texture id %1 is not tracked (capture it again or check the manifest).")
                       .arg(static_cast<qulonglong>(e.texture_id));
      return false;
    }
    const int ew = RecordWidth(r);
    const int eh = RecordHeight(r);
    if (ew != e.pixel_w || eh != e.pixel_h)
    {
      if (out_error)
        *out_error = tr("Texture %1 is now %2×%3 in VRAM; manifest expects %4×%5.")
                       .arg(static_cast<qulonglong>(e.texture_id))
                       .arg(ew)
                       .arg(eh)
                       .arg(e.pixel_w)
                       .arg(e.pixel_h);
      return false;
    }
    core_records.push_back(std::move(r));
  }

  bool batch_shared = manifest_shared_clut;
  if (batch_shared)
  {
    const GPUTextureDebugger::TextureRecord* first_i = nullptr;
    for (const GPUTextureDebugger::TextureRecord& r : core_records)
    {
      if (r.depth == GPUTextureDebugger::TextureDepth::Bpp16)
      {
        batch_shared = false;
        break;
      }
      if (!first_i)
        first_i = &r;
      else if (r.clut_x != first_i->clut_x || r.clut_y != first_i->clut_y || r.depth != first_i->depth)
      {
        batch_shared = false;
        break;
      }
    }
    if (!first_i)
      batch_shared = false;
    if (batch_shared && first_i && root.contains(QStringLiteral("clut_x")) && root.contains(QStringLiteral("clut_y")))
    {
      if (static_cast<int>(first_i->clut_x) != manifest_clut_x || static_cast<int>(first_i->clut_y) != manifest_clut_y)
        batch_shared = false;
    }
  }

  bool ok = false;
  QString err;
  Host::RunOnCoreThread(
    [&ok, &err, batch_shared, &parsed, &rgba_buffers]() {
      std::vector<GPUTextureDebugger::IndexedTextureRGBAUpdate> batch;
      if (batch_shared)
      {
        batch.reserve(parsed.size());
        for (size_t i = 0; i < parsed.size(); i++)
        {
          const std::vector<u8>& buf = rgba_buffers[i];
          batch.push_back({parsed[i].texture_id, std::span<const u8>(buf.data(), buf.size())});
        }
        Error error;
        ok = GPUTextureDebugger::ApplyTexturePixelsIndexedSharedClutGroup(
          std::span<const GPUTextureDebugger::IndexedTextureRGBAUpdate>(batch.data(), batch.size()), &error);
        if (!ok)
          err = QString::fromStdString(error.GetDescription());
        return;
      }

      Error error;
      ok = true;
      for (size_t i = 0; i < parsed.size(); i++)
      {
        ok = GPUTextureDebugger::ApplyTexturePixels(parsed[i].texture_id,
                                                    std::span<const u8>(rgba_buffers[i].data(), rgba_buffers[i].size()),
                                                    &error);
        if (!ok)
        {
          err = QString::fromStdString(error.GetDescription());
          return;
        }
      }
    },
    true);

  if (!ok && out_error)
    *out_error = err.isEmpty() ? tr("Core rejected atlas import.") : err;
  return ok;
}

bool TextureScreenPickEventFilter::eventFilter(QObject* watched, QEvent* event)
{
  if (!m_viewer || event->type() != QEvent::MouseButtonPress)
    return false;

  const auto* const me = static_cast<const QMouseEvent*>(event);
  if (me->button() != Qt::LeftButton)
    return false;

  auto* const dw = qobject_cast<DisplayWidget*>(watched);
  if (!dw)
    return false;

  const std::optional<QPointF> surf = dw->mapWidgetPositionToSurface(me->position().toPoint());
  if (!surf.has_value())
    return true;

  m_viewer->finishScreenPickFromDisplay(*surf);
  return true;
}

#include "moc_textureviewerwindow.cpp"
