// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "vramviewerwindow.h"
#include "mainwindow.h"
#include "qthost.h"
#include "qtutils.h"

#include "core/gpu_helpers.h"
#include "core/system.h"

#include "common/error.h"

#include <QtCore/QEventLoop>
#include <QtCore/QSignalBlocker>
#include <QtGui/QCloseEvent>
#include <QtGui/QClipboard>
#include <QtGui/QResizeEvent>
#include <QtGui/QCursor>
#include <QtGui/QImage>
#include <QtGui/QMouseEvent>
#include <QtGui/QWheelEvent>
#include <QtGui/QPainter>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QColorDialog>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QGridLayout>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMenu>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QScrollArea>
#include <QtWidgets/QScrollBar>
#include <QtGui/QShortcut>
#include <QtWidgets/QSlider>
#include <QtWidgets/QSpinBox>
#include <QtWidgets/QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <functional>

#include "moc_vramviewerwindow.cpp"

namespace {

static constexpr int VRAM_RENDER_HEIGHT = 512;
static constexpr int DEFAULT_ZOOM = 2;

static QColor DecodeColorFromWord(const u16 word, const bool show_alpha, const bool greyscale)
{
  const u32 rgba = VRAMRGBA5551ToRGBA8888(word);
  int red = static_cast<int>(rgba & 0xFF);
  int green = static_cast<int>((rgba >> 8) & 0xFF);
  int blue = static_cast<int>((rgba >> 16) & 0xFF);
  int alpha = show_alpha ? static_cast<int>((rgba >> 24) & 0xFF) : 255;

  if (greyscale)
  {
    const int grey = static_cast<int>((red * 30 + green * 59 + blue * 11) / 100);
    red = grey;
    green = grey;
    blue = grey;
  }

  return QColor(red, green, blue, alpha);
}

static QRgb BlendOverlay(const QRgb base, const QColor& overlay, const float strength)
{
  if (strength <= 0.0f)
    return base;

  const QColor base_color(base);
  const float amount = std::clamp(strength, 0.0f, 1.0f);
  const int red = static_cast<int>(base_color.red() + (overlay.red() - base_color.red()) * amount);
  const int green = static_cast<int>(base_color.green() + (overlay.green() - base_color.green()) * amount);
  const int blue = static_cast<int>(base_color.blue() + (overlay.blue() - base_color.blue()) * amount);
  return qRgba(red, green, blue, 255);
}

static QString FormatWordHex(const u16 value)
{
  return QStringLiteral("0x%1").arg(value, 4, 16, QChar('0')).toUpper();
}

static u16 FloatColorToWord(const QColor& color)
{
  const u32 packed = ZeroExtend32(static_cast<u8>(color.red())) | (ZeroExtend32(static_cast<u8>(color.green())) << 8) |
                     (ZeroExtend32(static_cast<u8>(color.blue())) << 16) |
                     ((color.alpha() >= 128) ? 0x01000000u : 0u);
  return VRAMRGBA8888ToRGBA5551(packed);
}

static std::vector<u16> ImageToVRAMWords(const QImage& image)
{
  const QImage converted = image.convertToFormat(QImage::Format_RGBA8888);
  std::vector<u16> words(static_cast<size_t>(converted.width()) * static_cast<size_t>(converted.height()));
  for (int y = 0; y < converted.height(); y++)
  {
    for (int x = 0; x < converted.width(); x++)
    {
      const QColor color = converted.pixelColor(x, y);
      words[(static_cast<size_t>(y) * static_cast<size_t>(converted.width())) + static_cast<size_t>(x)] =
        FloatColorToWord(color);
    }
  }

  return words;
}

/// Same mapping as `GPUTextureDebugger::ComputeRecordVRAMRect` (VRAM word coordinates, 1024-wide).
static void RecomputeTextureRecordVRAMWordExtents(GPUTextureDebugger::TextureRecord* record)
{
  using TD = GPUTextureDebugger::TextureDepth;
  const u32 x_shift = (record->depth == TD::Bpp4) ? 2u : ((record->depth == TD::Bpp8) ? 1u : 0u);
  record->vram_left = static_cast<u16>(record->texture_base_x + (record->uv_left >> x_shift));
  record->vram_top = static_cast<u16>(record->texture_base_y + record->uv_top);
  record->vram_right = static_cast<u16>(record->texture_base_x + (record->uv_right >> x_shift));
  record->vram_bottom = static_cast<u16>(record->texture_base_y + record->uv_bottom);
}

static QRect WordRectFromTextureRecord(GPUTextureDebugger::TextureRecord record)
{
  RecomputeTextureRecordVRAMWordExtents(&record);
  QRect r(static_cast<int>(record.vram_left), static_cast<int>(record.vram_top),
          static_cast<int>(record.vram_right) - static_cast<int>(record.vram_left) + 1,
          static_cast<int>(record.vram_bottom) - static_cast<int>(record.vram_top) + 1);
  r = r.normalized();
  if (r.width() >= 1 && r.height() >= 1)
    return r;

  return QRect(static_cast<int>(record.texture_base_x) + static_cast<int>(record.uv_left),
                static_cast<int>(record.texture_base_y) + static_cast<int>(record.uv_top),
                static_cast<int>(record.uv_right) - static_cast<int>(record.uv_left) + 1,
                static_cast<int>(record.uv_bottom) - static_cast<int>(record.uv_top) + 1)
    .normalized();
}

} // namespace

class QScrollArea;

class VRAMCanvasWidget final : public QWidget
{
public:
  explicit VRAMCanvasWidget(QWidget* parent = nullptr) : QWidget(parent)
  {
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    updateWidgetSize();
  }

  void setScrollAreaForPan(QScrollArea* scroll_area)
  {
    m_pan_scroll = scroll_area;
  }

  void setSnapshot(const GPUTextureDebugger::VRAMSnapshot& snapshot)
  {
    m_snapshot = snapshot;
    m_render_dirty = true;
    update();
  }

  void setViewMode(const int mode)
  {
    if (m_mode == mode)
      return;

    m_mode = mode;
    if (m_mode != 2)
      m_has_selection = false;
    m_render_dirty = true;
    updateWidgetSize();
    update();
  }

  void setZoom(const int zoom)
  {
    const int new_zoom = std::max(1, zoom);
    if (m_zoom == new_zoom)
      return;

    m_zoom = new_zoom;
    updateWidgetSize();
    update();
  }

  void setCLUT(const int x, const int y)
  {
    const int max_x = static_cast<int>(VRAM_WIDTH) - 1;
    const int max_y = static_cast<int>(VRAM_HEIGHT) - 1;
    const int clamped_x = std::clamp<int>(x, 0, max_x);
    const int clamped_y = std::clamp<int>(y, 0, max_y);
    if (m_clut_x == clamped_x && m_clut_y == clamped_y)
      return;

    m_clut_x = clamped_x;
    m_clut_y = clamped_y;
    if (m_mode <= 1)
      m_render_dirty = true;
    update();
  }

  void setShowAlpha(const bool enabled)
  {
    if (m_show_alpha == enabled)
      return;
    m_show_alpha = enabled;
    m_render_dirty = true;
    update();
  }

  void setGreyscale(const bool enabled)
  {
    if (m_greyscale == enabled)
      return;
    m_greyscale = enabled;
    m_render_dirty = true;
    update();
  }

  void setShowGrid(const bool enabled)
  {
    if (m_show_grid == enabled)
      return;
    m_show_grid = enabled;
    update();
  }

  void setReadOverlayEnabled(const bool enabled)
  {
    if (m_show_read_overlay == enabled)
      return;
    m_show_read_overlay = enabled;
    m_render_dirty = true;
    update();
  }

  void setWriteOverlayEnabled(const bool enabled)
  {
    if (m_show_write_overlay == enabled)
      return;
    m_show_write_overlay = enabled;
    m_render_dirty = true;
    update();
  }

  void setOverlayColors(const QColor& read_color, const QColor& write_color)
  {
    if (m_read_color == read_color && m_write_color == write_color)
      return;

    m_read_color = read_color;
    m_write_color = write_color;
    if (m_show_read_overlay || m_show_write_overlay)
      m_render_dirty = true;
    update();
  }

  void setFocusRects(const QRect& texture_rect, const QRect& clut_rect)
  {
    m_focus_texture_rect = texture_rect;
    m_focus_clut_rect = clut_rect;
    update();
  }

  void setFocusFlashRect(const QRect& rect, const qreal strength)
  {
    m_focus_flash_rect = rect;
    m_focus_flash_strength = std::clamp<qreal>(strength, 0.0, 1.0);
    update();
  }

  void clearSelection()
  {
    if (!m_has_selection)
      return;

    m_has_selection = false;
    m_selection = {};
    if (on_selection_changed)
      on_selection_changed({}, false);
    update();
  }

  /// Selection in view pixel coordinates (same space as `renderWidth()` x and 512 y).
  void setProgrammaticSelection(const QRect& view_rect)
  {
    if (view_rect.isNull())
      return;

    m_selection = view_rect.normalized();
    m_has_selection = true;
    if (on_selection_changed)
      on_selection_changed(m_selection, false);
    update();
  }

  void setCLUTPicking(const bool enabled)
  {
    m_pick_clut = enabled;
    setCursor(enabled ? Qt::CrossCursor : Qt::ArrowCursor);
  }

  bool isPickingCLUT() const { return m_pick_clut; }
  bool hasSelection() const { return m_has_selection; }
  QRect selectionRect() const { return m_selection.normalized(); }
  int zoom() const { return m_zoom; }

  std::function<void(const QString&)> on_hover_info_changed;
  std::function<void(const QRect&, bool)> on_selection_changed;
  std::function<void(int, int)> on_clut_picked;
  std::function<void(const QPoint&)> on_context_menu_requested;
  /// Positive = zoom in (wheel up); adjusts host zoom slider. `pos_local` is in canvas coordinates.
  std::function<void(int notch_delta, QPointF pos_local)> on_wheel_zoom;

  QColor selectionColor() const
  {
    if (!m_has_selection || m_snapshot.words.size() != (static_cast<size_t>(VRAM_WIDTH) * VRAM_HEIGHT))
      return QColor(Qt::white);

    const QRect selection = m_selection.normalized();
    const int max_x = static_cast<int>(VRAM_WIDTH) - 1;
    const int max_y = static_cast<int>(VRAM_HEIGHT) - 1;
    const int x = std::clamp<int>(selection.left(), 0, max_x);
    const int y = std::clamp<int>(selection.top(), 0, max_y);
    const u16 word = m_snapshot.words[(static_cast<size_t>(y) * VRAM_WIDTH) + static_cast<size_t>(x)];
    return DecodeColorFromWord(word, true, false);
  }

protected:
  void paintEvent(QPaintEvent* event) override
  {
    Q_UNUSED(event);

    ensureRenderCache();

    QPainter painter(this);
    painter.fillRect(rect(), palette().base());
    painter.setRenderHint(QPainter::SmoothPixmapTransform, false);

    if (!m_render_cache.isNull())
      painter.drawImage(QRect(0, 0, width(), height()), m_render_cache);

    if (m_show_grid && m_zoom >= 4)
      drawGrid(&painter);

    if (m_has_selection)
    {
      const QRect selection = scaledRect(m_selection.normalized());
      painter.setPen(QPen(QColor(255, 220, 40), 2));
      painter.setBrush(QColor(255, 220, 40, (m_mode == 2) ? 28 : 22));
      painter.drawRect(selection.adjusted(0, 0, -1, -1));
    }

    if (!m_focus_texture_rect.isNull())
    {
      painter.setPen(QPen(QColor(80, 200, 255), 2));
      painter.setBrush(Qt::NoBrush);
      painter.drawRect(scaledRect(m_focus_texture_rect).adjusted(0, 0, -1, -1));
    }

    if (!m_focus_clut_rect.isNull())
    {
      painter.setPen(QPen(QColor(255, 120, 120), 2));
      painter.setBrush(Qt::NoBrush);
      painter.drawRect(scaledRect(m_focus_clut_rect).adjusted(0, 0, -1, -1));
    }

    if (!m_focus_flash_rect.isNull() && m_focus_flash_strength > 0.0)
    {
      const QRect flash_rect = scaledRect(m_focus_flash_rect).adjusted(0, 0, -1, -1);
      const QColor fill_color(255, 245, 160, static_cast<int>(48.0 + (128.0 * m_focus_flash_strength)));
      const QColor outline_color(255, 240, 120, static_cast<int>(150.0 + (80.0 * m_focus_flash_strength)));
      painter.setPen(QPen(outline_color, 2));
      painter.setBrush(fill_color);
      painter.drawRect(flash_rect);
    }
  }

  void leaveEvent(QEvent* event) override
  {
    Q_UNUSED(event);
    if (on_hover_info_changed)
      on_hover_info_changed({});
  }

  void mousePressEvent(QMouseEvent* event) override
  {
    if (event->button() == Qt::MiddleButton && m_pan_scroll)
    {
      m_middle_panning = true;
      m_middle_pan_last_global = event->globalPosition();
      setCursor(Qt::ClosedHandCursor);
      grabMouse();
      event->accept();
      return;
    }

    const QPoint pixel = widgetPointToViewPixel(event->position().toPoint());
    if (!isPixelInBounds(pixel))
      return;

    if (m_pick_clut && event->button() == Qt::LeftButton)
    {
      const QPoint vram_point = viewPixelToWordCoord(pixel);
      m_pick_clut = false;
      setCursor(Qt::ArrowCursor);
      if (on_clut_picked)
        on_clut_picked(vram_point.x(), vram_point.y());
      return;
    }

    if (m_mode != 2)
      return;

    if (event->button() == Qt::LeftButton)
    {
      m_dragging_selection = true;
      if (!(event->modifiers() & Qt::ShiftModifier) || !m_has_selection)
        m_selection_anchor = pixel;
      else
        m_selection_anchor = m_selection.normalized().topLeft();

      m_selection = QRect(m_selection_anchor, pixel).normalized();
      m_has_selection = true;
      if (on_selection_changed)
        on_selection_changed(m_selection, true);
      update();
      return;
    }

    if (event->button() == Qt::RightButton)
    {
      if (!(m_has_selection && m_selection.normalized().contains(pixel)))
      {
        if (!(event->modifiers() & Qt::ShiftModifier) || !m_has_selection)
          m_selection_anchor = pixel;
        else
          m_selection_anchor = m_selection.normalized().topLeft();

        m_selection = QRect(m_selection_anchor, pixel).normalized();
        m_has_selection = true;
        if (on_selection_changed)
          on_selection_changed(m_selection, true);
      }

      update();
      if (on_context_menu_requested)
        on_context_menu_requested(event->globalPosition().toPoint());
    }
  }

  void mouseMoveEvent(QMouseEvent* event) override
  {
    if (m_middle_panning && m_pan_scroll && (event->buttons() & Qt::MiddleButton))
    {
      const QPointF delta = event->globalPosition() - m_middle_pan_last_global;
      m_middle_pan_last_global = event->globalPosition();
      QScrollBar* const h = m_pan_scroll->horizontalScrollBar();
      QScrollBar* const v = m_pan_scroll->verticalScrollBar();
      h->setValue(h->value() - static_cast<int>(delta.x()));
      v->setValue(v->value() - static_cast<int>(delta.y()));
      event->accept();
      return;
    }

    const QPoint pixel = widgetPointToViewPixel(event->position().toPoint());
    if (on_hover_info_changed)
    {
      if (isPixelInBounds(pixel))
        on_hover_info_changed(formatHoverText(pixel));
      else
        on_hover_info_changed({});
    }

    if (m_mode == 2 && m_dragging_selection && (event->buttons() & Qt::LeftButton) && isPixelInBounds(pixel))
    {
      m_selection = QRect(m_selection_anchor, pixel).normalized();
      m_has_selection = true;
      if (on_selection_changed)
        on_selection_changed(m_selection, true);
      update();
    }
  }

  void wheelEvent(QWheelEvent* event) override
  {
    if (on_wheel_zoom)
    {
      const int delta = event->angleDelta().y() / 120;
      if (delta != 0)
      {
        on_wheel_zoom(delta, event->position());
        event->accept();
        return;
      }
    }

    QWidget::wheelEvent(event);
  }

  void mouseReleaseEvent(QMouseEvent* event) override
  {
    if (event->button() == Qt::MiddleButton && m_middle_panning)
    {
      m_middle_panning = false;
      releaseMouse();
      unsetCursor();
      event->accept();
      return;
    }

    if (m_dragging_selection)
      m_dragging_selection = false;
  }

private:
  int renderWidth() const
  {
    switch (m_mode)
    {
      case 0:
        return VRAM_WIDTH * 4;
      case 1:
        return VRAM_WIDTH * 2;
      case 3:
        return (VRAM_WIDTH * 2) / 3;
      case 2:
      default:
        return VRAM_WIDTH;
    }
  }

  void updateWidgetSize()
  {
    setMinimumSize(renderWidth() * m_zoom, VRAM_RENDER_HEIGHT * m_zoom);
    resize(renderWidth() * m_zoom, VRAM_RENDER_HEIGHT * m_zoom);
  }

  void ensureRenderCache()
  {
    if (!m_render_dirty)
      return;

    rebuildRenderCache();
    m_render_dirty = false;
  }

  void rebuildRenderCache()
  {
    const int width = renderWidth();
    if (m_snapshot.words.size() != (static_cast<size_t>(VRAM_WIDTH) * VRAM_HEIGHT))
    {
      m_render_cache = QImage(width, VRAM_RENDER_HEIGHT, QImage::Format_ARGB32);
      m_render_cache.fill(Qt::black);
      return;
    }

    m_render_cache = QImage(width, VRAM_RENDER_HEIGHT, QImage::Format_ARGB32);
    m_render_cache.fill(Qt::black);

    const auto read_word = [this](const int x, const int y) -> u16 {
      if (x < 0 || y < 0 || x >= VRAM_WIDTH || y >= VRAM_HEIGHT)
        return 0;

      return m_snapshot.words[(static_cast<size_t>(y) * VRAM_WIDTH) + static_cast<size_t>(x)];
    };

    const auto read_heat = [this](const std::vector<u8>& heatmap, const int x, const int y) -> u8 {
      if (heatmap.size() != (static_cast<size_t>(VRAM_WIDTH) * VRAM_HEIGHT) || x < 0 || y < 0 || x >= VRAM_WIDTH ||
          y >= VRAM_HEIGHT)
      {
        return 0;
      }

      return heatmap[(static_cast<size_t>(y) * VRAM_WIDTH) + static_cast<size_t>(x)];
    };

    for (int y = 0; y < VRAM_RENDER_HEIGHT; y++)
    {
      QRgb* const row = reinterpret_cast<QRgb*>(m_render_cache.scanLine(y));

      if (m_mode == 2)
      {
        for (int x = 0; x < VRAM_WIDTH; x++)
        {
          QRgb pixel = DecodeColorFromWord(read_word(x, y), m_show_alpha, m_greyscale).rgba();
          if (m_show_read_overlay)
            pixel = BlendOverlay(pixel, m_read_color, static_cast<float>(read_heat(m_snapshot.read_heatmap, x, y)) / 255.0f);
          if (m_show_write_overlay)
            pixel =
              BlendOverlay(pixel, m_write_color, static_cast<float>(read_heat(m_snapshot.write_heatmap, x, y)) / 255.0f);
          row[x] = pixel;
        }
        continue;
      }

      if (m_mode == 1)
      {
        for (int x = 0; x < VRAM_WIDTH; x++)
        {
          const u16 word = read_word(x, y);
          for (int sub = 0; sub < 2; sub++)
          {
            const u8 index = (sub == 0) ? static_cast<u8>(word & 0xFF) : static_cast<u8>(word >> 8);
            QRgb pixel = DecodeColorFromWord(read_word(m_clut_x + index, m_clut_y), m_show_alpha, m_greyscale).rgba();
            if (m_show_read_overlay)
              pixel =
                BlendOverlay(pixel, m_read_color, static_cast<float>(read_heat(m_snapshot.read_heatmap, x, y)) / 255.0f);
            if (m_show_write_overlay)
            {
              pixel =
                BlendOverlay(pixel, m_write_color, static_cast<float>(read_heat(m_snapshot.write_heatmap, x, y)) / 255.0f);
            }
            row[(x * 2) + sub] = pixel;
          }
        }
        continue;
      }

      if (m_mode == 0)
      {
        for (int x = 0; x < VRAM_WIDTH; x++)
        {
          const u16 word = read_word(x, y);
          for (int sub = 0; sub < 4; sub++)
          {
            const u8 index = static_cast<u8>((word >> (sub * 4)) & 0x0F);
            QRgb pixel = DecodeColorFromWord(read_word(m_clut_x + index, m_clut_y), m_show_alpha, m_greyscale).rgba();
            if (m_show_read_overlay)
              pixel =
                BlendOverlay(pixel, m_read_color, static_cast<float>(read_heat(m_snapshot.read_heatmap, x, y)) / 255.0f);
            if (m_show_write_overlay)
            {
              pixel =
                BlendOverlay(pixel, m_write_color, static_cast<float>(read_heat(m_snapshot.write_heatmap, x, y)) / 255.0f);
            }
            row[(x * 4) + sub] = pixel;
          }
        }
        continue;
      }

      std::vector<u8> bytes(static_cast<size_t>(VRAM_WIDTH) * 2);
      for (int x = 0; x < VRAM_WIDTH; x++)
      {
        const u16 word = read_word(x, y);
        bytes[(static_cast<size_t>(x) * 2) + 0] = static_cast<u8>(word & 0xFF);
        bytes[(static_cast<size_t>(x) * 2) + 1] = static_cast<u8>(word >> 8);
      }

      for (int x = 0; x < width; x++)
      {
        const size_t byte_offset = static_cast<size_t>(x) * 3;
        if ((byte_offset + 2) >= bytes.size())
          break;

        QColor pixel(bytes[byte_offset + 0], bytes[byte_offset + 1], bytes[byte_offset + 2], 255);
        if (m_greyscale)
        {
          const int grey = static_cast<int>((pixel.red() * 30 + pixel.green() * 59 + pixel.blue() * 11) / 100);
          pixel = QColor(grey, grey, grey, 255);
        }

        QRgb rgba = pixel.rgba();
        const int source_word_x =
          std::clamp<int>(static_cast<int>(byte_offset / 2), 0, static_cast<int>(VRAM_WIDTH) - 1);
        if (m_show_read_overlay)
          rgba =
            BlendOverlay(rgba, m_read_color, static_cast<float>(read_heat(m_snapshot.read_heatmap, source_word_x, y)) / 255.0f);
        if (m_show_write_overlay)
        {
          rgba = BlendOverlay(rgba, m_write_color,
                              static_cast<float>(read_heat(m_snapshot.write_heatmap, source_word_x, y)) / 255.0f);
        }
        row[x] = rgba;
      }
    }
  }

  QRect scaledRect(const QRect& rect) const
  {
    return QRect(rect.left() * m_zoom, rect.top() * m_zoom, rect.width() * m_zoom, rect.height() * m_zoom);
  }

  void drawGrid(QPainter* painter)
  {
    painter->save();

    QPen pixel_pen(QColor(255, 255, 255, 24));
    QPen tpage_pen(QColor(255, 110, 110, 80));
    painter->setPen(pixel_pen);

    for (int x = 0; x <= renderWidth(); x++)
      painter->drawLine(x * m_zoom, 0, x * m_zoom, height());
    for (int y = 0; y <= VRAM_RENDER_HEIGHT; y++)
      painter->drawLine(0, y * m_zoom, width(), y * m_zoom);

    painter->setPen(tpage_pen);
    const int tpage_width = (m_mode == 0) ? 256 : ((m_mode == 1) ? 128 : 64);
    for (int x = 0; x <= renderWidth(); x += tpage_width)
      painter->drawLine(x * m_zoom, 0, x * m_zoom, height());
    for (int y = 0; y <= VRAM_RENDER_HEIGHT; y += 256)
      painter->drawLine(0, y * m_zoom, width(), y * m_zoom);

    painter->restore();
  }

  QPoint widgetPointToViewPixel(const QPoint& widget_point) const
  {
    return QPoint(widget_point.x() / m_zoom, widget_point.y() / m_zoom);
  }

  QPoint viewPixelToWordCoord(const QPoint& pixel) const
  {
    switch (m_mode)
    {
      case 0:
        return QPoint(pixel.x() / 4, pixel.y());
      case 1:
        return QPoint(pixel.x() / 2, pixel.y());
      case 3:
      {
        const int wx =
          std::clamp<int>((pixel.x() * 3) / 2, 0, static_cast<int>(VRAM_WIDTH) - 1);
        return QPoint(wx, pixel.y());
      }
      case 2:
      default:
        return pixel;
    }
  }

  bool isPixelInBounds(const QPoint& pixel) const
  {
    return (pixel.x() >= 0 && pixel.y() >= 0 && pixel.x() < renderWidth() && pixel.y() < VRAM_RENDER_HEIGHT);
  }

  QString formatHoverText(const QPoint& pixel) const
  {
    if (!isPixelInBounds(pixel) || m_snapshot.words.size() != (static_cast<size_t>(VRAM_WIDTH) * VRAM_HEIGHT))
      return {};

    if (m_mode == 2)
    {
      const u16 value = m_snapshot.words[(static_cast<size_t>(pixel.y()) * VRAM_WIDTH) + static_cast<size_t>(pixel.x())];
      return tr("Cursor: %1, %2   Value: %3").arg(pixel.x()).arg(pixel.y()).arg(FormatWordHex(value));
    }

    if (m_mode == 1)
    {
      const QPoint word_point = viewPixelToWordCoord(pixel);
      const u16 word = m_snapshot.words[(static_cast<size_t>(word_point.y()) * VRAM_WIDTH) + static_cast<size_t>(word_point.x())];
      const u8 index = (pixel.x() & 1) ? static_cast<u8>(word >> 8) : static_cast<u8>(word & 0xFF);
      return tr("Cursor: %1, %2   Index: %3   CLUT: %4,%5")
        .arg(pixel.x())
        .arg(pixel.y())
        .arg(index)
        .arg(m_clut_x)
        .arg(m_clut_y);
    }

    if (m_mode == 0)
    {
      const QPoint word_point = viewPixelToWordCoord(pixel);
      const u16 word = m_snapshot.words[(static_cast<size_t>(word_point.y()) * VRAM_WIDTH) + static_cast<size_t>(word_point.x())];
      const int shift = (pixel.x() & 3) * 4;
      const u8 index = static_cast<u8>((word >> shift) & 0x0F);
      return tr("Cursor: %1, %2   Index: %3   CLUT: %4,%5")
        .arg(pixel.x())
        .arg(pixel.y())
        .arg(index)
        .arg(m_clut_x)
        .arg(m_clut_y);
    }

    return tr("Cursor: %1, %2").arg(pixel.x()).arg(pixel.y());
  }

  GPUTextureDebugger::VRAMSnapshot m_snapshot;
  QImage m_render_cache;
  int m_mode = 2;
  int m_zoom = DEFAULT_ZOOM;
  int m_clut_x = 0;
  int m_clut_y = 0;
  bool m_show_alpha = false;
  bool m_greyscale = false;
  bool m_show_grid = true;
  bool m_show_read_overlay = true;
  bool m_show_write_overlay = true;
  bool m_render_dirty = true;
  bool m_dragging_selection = false;
  bool m_pick_clut = false;
  bool m_has_selection = false;
  QRect m_selection;
  QPoint m_selection_anchor;
  QRect m_focus_texture_rect;
  QRect m_focus_clut_rect;
  QColor m_read_color = QColor(64, 190, 255);
  QColor m_write_color = QColor(255, 80, 80);
  QRect m_focus_flash_rect;
  qreal m_focus_flash_strength = 0.0;

  QScrollArea* m_pan_scroll = nullptr;
  bool m_middle_panning = false;
  QPointF m_middle_pan_last_global;
};

VRAMViewerWindow::VRAMViewerWindow(QWidget* parent /* = nullptr */) : QWidget(parent)
{
  setupUi();
  connectUi();

  setWindowTitle(tr("VRAM Viewer"));
  resize(1200, 760);

  GPUTextureDebugger::SetVRAMViewerEnabled(true);
  refreshNow();
  m_refresh_timer.start(200);
  m_focus_flash_timer.setInterval(40);
}

VRAMViewerWindow::~VRAMViewerWindow()
{
  GPUTextureDebugger::SetVRAMViewerEnabled(false);
}

void VRAMViewerWindow::setupUi()
{
  QVBoxLayout* const outer_layout = new QVBoxLayout(this);
  outer_layout->setContentsMargins(8, 8, 8, 8);
  outer_layout->setSpacing(6);

  QHBoxLayout* const toolbar_layout = new QHBoxLayout();
  toolbar_layout->setSpacing(6);

  toolbar_layout->addWidget(new QLabel(tr("Mode:"), this));
  m_mode_combo = new QComboBox(this);
  m_mode_combo->addItem(tr("4-bit"));
  m_mode_combo->addItem(tr("8-bit"));
  m_mode_combo->addItem(tr("16-bit"));
  m_mode_combo->addItem(tr("24-bit"));
  m_mode_combo->setCurrentIndex(static_cast<int>(ViewMode::Bpp16));
  toolbar_layout->addWidget(m_mode_combo);

  toolbar_layout->addWidget(new QLabel(tr("Zoom:"), this));
  m_zoom_slider = new QSlider(Qt::Horizontal, this);
  m_zoom_slider->setRange(1, 32);
  m_zoom_slider->setValue(DEFAULT_ZOOM);
  m_zoom_slider->setFixedWidth(120);
  toolbar_layout->addWidget(m_zoom_slider);

  toolbar_layout->addSpacing(8);
  toolbar_layout->addWidget(new QLabel(tr("CLUT X:"), this));
  m_clut_x_spin = new QSpinBox(this);
  m_clut_x_spin->setRange(0, VRAM_WIDTH - 1);
  m_clut_x_spin->setValue(0);
  toolbar_layout->addWidget(m_clut_x_spin);

  toolbar_layout->addWidget(new QLabel(tr("CLUT Y:"), this));
  m_clut_y_spin = new QSpinBox(this);
  m_clut_y_spin->setRange(0, VRAM_HEIGHT - 1);
  m_clut_y_spin->setValue(0);
  toolbar_layout->addWidget(m_clut_y_spin);

  m_pick_clut_button = new QPushButton(tr("Pick CLUT"), this);
  toolbar_layout->addWidget(m_pick_clut_button);

  m_alpha_checkbox = new QCheckBox(tr("Alpha"), this);
  toolbar_layout->addWidget(m_alpha_checkbox);
  m_greyscale_checkbox = new QCheckBox(tr("Greyscale"), this);
  toolbar_layout->addWidget(m_greyscale_checkbox);
  m_grid_checkbox = new QCheckBox(tr("Grid"), this);
  m_grid_checkbox->setChecked(true);
  toolbar_layout->addWidget(m_grid_checkbox);
  m_read_highlight_checkbox = new QCheckBox(tr("Read"), this);
  m_read_highlight_checkbox->setChecked(false);
  toolbar_layout->addWidget(m_read_highlight_checkbox);
  m_write_highlight_checkbox = new QCheckBox(tr("Write"), this);
  m_write_highlight_checkbox->setChecked(false);
  toolbar_layout->addWidget(m_write_highlight_checkbox);

  m_clear_highlights_button = new QPushButton(tr("Clear Highlights"), this);
  toolbar_layout->addWidget(m_clear_highlights_button);
  toolbar_layout->addStretch(1);
  outer_layout->addLayout(toolbar_layout);

  m_canvas = new VRAMCanvasWidget(this);
  m_vram_scroll_content = new QWidget(this);
  m_vram_scroll_grid = new QGridLayout(m_vram_scroll_content);
  m_vram_scroll_grid->setContentsMargins(0, 0, 0, 0);
  m_vram_scroll_grid->setSpacing(0);
  m_vram_scroll_grid->addWidget(m_canvas, 1, 1);

  m_scroll_area = new QScrollArea(this);
  m_scroll_area->setWidgetResizable(false);
  m_scroll_area->setAlignment(Qt::AlignLeft | Qt::AlignTop);
  m_scroll_area->setWidget(m_vram_scroll_content);
  m_canvas->setScrollAreaForPan(m_scroll_area);
  outer_layout->addWidget(m_scroll_area, 1);

  updateVramScrollOverscan();

  m_status_label = new QLabel(this);
  m_status_label->setWordWrap(true);
  outer_layout->addWidget(m_status_label);
}

void VRAMViewerWindow::connectUi()
{
  connect(g_core_thread, &CoreThread::systemStarted, this, &VRAMViewerWindow::refreshNow);
  connect(g_core_thread, &CoreThread::systemDestroyed, this, &VRAMViewerWindow::updateSnapshot);
  connect(&m_refresh_timer, &QTimer::timeout, this, &VRAMViewerWindow::updateSnapshot);
  connect(&m_focus_flash_timer, &QTimer::timeout, this, [this]() {
    m_focus_flash_tick++;
    const qreal strength = std::max<qreal>(0.0, 1.0 - (static_cast<qreal>(m_focus_flash_tick) / 8.0));
    if (strength <= 0.0)
    {
      m_canvas->setFocusFlashRect({}, 0.0);
      m_focus_flash_timer.stop();
      return;
    }
    m_canvas->setFocusFlashRect(m_focus_flash_rect, strength);
  });

  connect(m_mode_combo, qOverload<int>(&QComboBox::currentIndexChanged), this, [this](int) {
    applyViewStateToCanvas();
    updateStatus();
  });
  connect(m_zoom_slider, &QSlider::valueChanged, this, [this](int) {
    const QWidget* const vp = m_scroll_area->viewport();
    if (!vp || vp->width() < 2 || vp->height() < 2)
    {
      applyViewStateToCanvas();
      return;
    }
    const QPoint anchor(vp->width() / 2, vp->height() / 2);
    applyViewStateToCanvas(anchor);
  });
  connect(m_clut_x_spin, qOverload<int>(&QSpinBox::valueChanged), this, [this](int) { applyViewStateToCanvas(); });
  connect(m_clut_y_spin, qOverload<int>(&QSpinBox::valueChanged), this, [this](int) { applyViewStateToCanvas(); });
  connect(m_alpha_checkbox, &QCheckBox::toggled, this, [this](bool) { applyViewStateToCanvas(); });
  connect(m_greyscale_checkbox, &QCheckBox::toggled, this, [this](bool) { applyViewStateToCanvas(); });
  connect(m_grid_checkbox, &QCheckBox::toggled, this, [this](bool) { applyViewStateToCanvas(); });
  connect(m_read_highlight_checkbox, &QCheckBox::toggled, this, [this](bool) { applyViewStateToCanvas(); });
  connect(m_write_highlight_checkbox, &QCheckBox::toggled, this, [this](bool) { applyViewStateToCanvas(); });

  connect(m_pick_clut_button, &QPushButton::clicked, this, [this]() {
    const bool picking = !m_canvas->isPickingCLUT();
    m_canvas->setCLUTPicking(picking);
    m_pick_clut_button->setText(picking ? tr("Picking CLUT...") : tr("Pick CLUT"));
  });

  connect(m_clear_highlights_button, &QPushButton::clicked, this, [this]() {
    GPUTextureDebugger::ClearHeatmaps();
    updateSnapshot();
  });

  m_canvas->on_hover_info_changed = [this](const QString& text) {
    m_last_cursor_hover_line = text;
    updateStatus();
  };
  m_canvas->on_selection_changed = [this](const QRect&, bool) { updateStatus(); };
  m_canvas->on_clut_picked = [this](int x, int y) {
    {
      const QSignalBlocker x_blocker(m_clut_x_spin);
      const QSignalBlocker y_blocker(m_clut_y_spin);
      m_clut_x_spin->setValue(x);
      m_clut_y_spin->setValue(y);
    }
    m_canvas->setCLUTPicking(false);
    m_pick_clut_button->setText(tr("Pick CLUT"));
    applyViewStateToCanvas();
  };
  m_canvas->on_wheel_zoom = [this](const int notch_delta, const QPointF pos_local) {
    Q_UNUSED(pos_local);

    const int z_old = m_zoom_slider->value();
    const int z_new = std::clamp(z_old + notch_delta, m_zoom_slider->minimum(), m_zoom_slider->maximum());
    if (z_new == z_old)
      return;

    m_zoom_slider->setValue(z_new);
  };

  m_canvas->on_context_menu_requested = [this](const QPoint& global_pos) {
    if (!m_canvas->hasSelection() || currentViewMode() != ViewMode::Bpp16)
      return;

    QMenu menu(this);
    QAction* const edit_action = menu.addAction(tr("Edit Selected Pixel(s)..."));
    QAction* const export_action = menu.addAction(tr("Export Selection BMP..."));
    QAction* const import_action = menu.addAction(tr("Import Selection BMP..."));
    QAction* const copy_action = menu.addAction(tr("Copy Selection"));
    QAction* const paste_action = menu.addAction(tr("Paste Into Selection"));
    QAction* const clear_action = menu.addAction(tr("Clear Selection"));
    QAction* const chosen = menu.exec(global_pos);
    if (chosen == edit_action)
      editSelectionColor();
    else if (chosen == export_action)
      exportSelectionBMP();
    else if (chosen == import_action)
      importSelectionBMP();
    else if (chosen == copy_action)
      copySelectionBMP();
    else if (chosen == paste_action)
      pasteSelectionBMP();
    else if (chosen == clear_action)
    {
      m_canvas->clearSelection();
      updateStatus();
    }
  };

  {
    auto* const copy_shortcut = new QShortcut(QKeySequence::Copy, this);
    copy_shortcut->setContext(Qt::WidgetWithChildrenShortcut);
    connect(copy_shortcut, &QShortcut::activated, this, &VRAMViewerWindow::copySelectionBMP);
    auto* const paste_shortcut = new QShortcut(QKeySequence::Paste, this);
    paste_shortcut->setContext(Qt::WidgetWithChildrenShortcut);
    connect(paste_shortcut, &QShortcut::activated, this, &VRAMViewerWindow::pasteSelectionBMP);
  }
}

void VRAMViewerWindow::closeEvent(QCloseEvent* event)
{
  QtUtils::SaveWindowGeometry(this);
  GPUTextureDebugger::SetVRAMViewerEnabled(false);
  emit closed();
  QWidget::closeEvent(event);
}

void VRAMViewerWindow::resizeEvent(QResizeEvent* event)
{
  QWidget::resizeEvent(event);
  updateVramScrollOverscan();
}

void VRAMViewerWindow::refreshNow()
{
  if (System::IsValid())
    Host::RunOnCoreThread([]() { GPUTextureDebugger::SyncFromCurrentGPU(true); }, true);

  updateSnapshot();
}

void VRAMViewerWindow::updateSnapshot()
{
  m_snapshot = GPUTextureDebugger::GetVRAMSnapshot();
  m_canvas->setSnapshot(m_snapshot);
  applyViewStateToCanvas();
  updateStatus();
}

void VRAMViewerWindow::updateStatus()
{
  QString status = tr("Frame: %1").arg(m_snapshot.frame_number);
  if (m_canvas->hasSelection() && currentViewMode() == ViewMode::Bpp16)
  {
    const QRect selection = m_canvas->selectionRect();
    status += tr("   Selection: %1,%2 to %3,%4 (%5x%6)")
                .arg(selection.left())
                .arg(selection.top())
                .arg(selection.right())
                .arg(selection.bottom())
                .arg(selection.width())
                .arg(selection.height());
  }

  status += tr("   CLUT: %1,%2").arg(m_clut_x_spin->value()).arg(m_clut_y_spin->value());
  if (!m_last_cursor_hover_line.isEmpty())
    status += QStringLiteral("   ") + m_last_cursor_hover_line;

  m_status_label->setText(status);
}

void VRAMViewerWindow::syncScrollLayout()
{
  if (!m_vram_scroll_content)
    return;

  if (QLayout* const layout = m_vram_scroll_content->layout())
  {
    layout->invalidate();
    layout->activate();
  }

  m_vram_scroll_content->updateGeometry();
  m_vram_scroll_content->adjustSize();
}

QPoint VRAMViewerWindow::canvasContentOrigin() const
{
  if (!m_canvas || !m_vram_scroll_content)
    return {};

  return m_canvas->mapTo(m_vram_scroll_content, QPoint(0, 0));
}

void VRAMViewerWindow::applyViewStateToCanvas(std::optional<QPoint> zoom_anchor_viewport)
{
  const int old_z = m_canvas->zoom();
  const int new_z = m_zoom_slider->value();

  std::optional<QPointF> anchor_view_pixel;
  if (zoom_anchor_viewport.has_value() && m_scroll_area && m_scroll_area->viewport() && m_vram_scroll_content &&
      old_z > 0 && m_canvas->width() > 0 && m_canvas->height() > 0)
  {
    syncScrollLayout();

    const QPoint anchor_in_content = m_vram_scroll_content->mapFrom(m_scroll_area->viewport(), *zoom_anchor_viewport);
    const QPoint anchor_in_canvas = anchor_in_content - canvasContentOrigin();
    double ox = static_cast<double>(anchor_in_canvas.x());
    double oy = static_cast<double>(anchor_in_canvas.y());
    const double max_x = static_cast<double>(std::max(0, m_canvas->width() - 1));
    const double max_y = static_cast<double>(std::max(0, m_canvas->height() - 1));
    ox = std::clamp(ox, 0.0, max_x);
    oy = std::clamp(oy, 0.0, max_y);
    anchor_view_pixel.emplace(ox / static_cast<double>(old_z), oy / static_cast<double>(old_z));
  }

  m_canvas->setViewMode(m_mode_combo->currentIndex());
  m_canvas->setZoom(m_zoom_slider->value());
  m_canvas->setCLUT(m_clut_x_spin->value(), m_clut_y_spin->value());
  m_canvas->setShowAlpha(m_alpha_checkbox->isChecked());
  m_canvas->setGreyscale(m_greyscale_checkbox->isChecked());
  m_canvas->setShowGrid(m_grid_checkbox->isChecked());
  m_canvas->setReadOverlayEnabled(m_read_highlight_checkbox->isChecked());
  m_canvas->setWriteOverlayEnabled(m_write_highlight_checkbox->isChecked());
  m_canvas->setOverlayColors(QColor(64, 190, 255), QColor(255, 80, 80));
  updateVramScrollOverscan();
  syncScrollLayout();

  if (anchor_view_pixel.has_value() && old_z != new_z && m_scroll_area && m_scroll_area->viewport())
  {
    const QPoint anchor = *zoom_anchor_viewport;
    const int z_now = m_canvas->zoom();
    const QPoint canvas_origin = canvasContentOrigin();
    const int cx = static_cast<int>(
      std::lround(static_cast<double>(canvas_origin.x()) + anchor_view_pixel->x() * static_cast<double>(z_now)));
    const int cy = static_cast<int>(
      std::lround(static_cast<double>(canvas_origin.y()) + anchor_view_pixel->y() * static_cast<double>(z_now)));
    QScrollBar* const hbar = m_scroll_area->horizontalScrollBar();
    QScrollBar* const vbar = m_scroll_area->verticalScrollBar();
    const int h_new = cx - anchor.x();
    const int v_new = cy - anchor.y();
    hbar->setValue(std::clamp(h_new, hbar->minimum(), hbar->maximum()));
    vbar->setValue(std::clamp(v_new, vbar->minimum(), vbar->maximum()));
  }
}

void VRAMViewerWindow::updateVramScrollOverscan()
{
  if (!m_vram_scroll_grid || !m_scroll_area || !m_canvas)
    return;

  const QWidget* const viewport = m_scroll_area->viewport();
  const int vp_w = viewport ? std::max(1, viewport->width()) : 1024;
  const int vp_h = viewport ? std::max(1, viewport->height()) : 768;
  static constexpr int k_min_margin = 512;
  m_vram_overscan_x = std::max(k_min_margin, vp_w / 2 + 128);
  m_vram_overscan_y = std::max(k_min_margin, vp_h / 2 + 128);

  m_vram_scroll_grid->setColumnMinimumWidth(0, m_vram_overscan_x);
  m_vram_scroll_grid->setColumnMinimumWidth(2, m_vram_overscan_x);
  m_vram_scroll_grid->setRowMinimumHeight(0, m_vram_overscan_y);
  m_vram_scroll_grid->setRowMinimumHeight(2, m_vram_overscan_y);
}

void VRAMViewerWindow::ensureZoomScrollableForCentering()
{
  if (!m_scroll_area || !m_zoom_slider || !m_canvas)
    return;

  for (int i = 0; i < 32; i++)
  {
    QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    updateVramScrollOverscan();

    QScrollBar* const h = m_scroll_area->horizontalScrollBar();
    QScrollBar* const v = m_scroll_area->verticalScrollBar();
    if (h->maximum() > 0 || v->maximum() > 0)
      return;

    if (m_zoom_slider->value() >= m_zoom_slider->maximum())
      return;

    {
      const QSignalBlocker b(m_zoom_slider);
      m_zoom_slider->setValue(m_zoom_slider->value() + 1);
      applyViewStateToCanvas();
    }
  }
}

void VRAMViewerWindow::centerOnRect(const QRect& rect)
{
  if (rect.isNull() || !m_scroll_area || !m_scroll_area->viewport() || !m_canvas || !m_vram_scroll_content)
    return;

  syncScrollLayout();

  const int zoom = m_canvas->zoom();
  const QPoint canvas_origin = canvasContentOrigin();
  const double rect_center_x = (static_cast<double>(rect.left()) + (static_cast<double>(rect.width()) / 2.0)) *
                               static_cast<double>(zoom);
  const double rect_center_y = (static_cast<double>(rect.top()) + (static_cast<double>(rect.height()) / 2.0)) *
                               static_cast<double>(zoom);
  const int center_x = static_cast<int>(std::lround(static_cast<double>(canvas_origin.x()) + rect_center_x)) -
                       (m_scroll_area->viewport()->width() / 2);
  const int center_y = static_cast<int>(std::lround(static_cast<double>(canvas_origin.y()) + rect_center_y)) -
                       (m_scroll_area->viewport()->height() / 2);
  QScrollBar* const hbar = m_scroll_area->horizontalScrollBar();
  QScrollBar* const vbar = m_scroll_area->verticalScrollBar();
  hbar->setValue(std::clamp(center_x, hbar->minimum(), hbar->maximum()));
  vbar->setValue(std::clamp(center_y, vbar->minimum(), vbar->maximum()));
}

void VRAMViewerWindow::zoomToFitRect(const QRect& view_rect)
{
  if (view_rect.isNull() || view_rect.width() < 1 || view_rect.height() < 1)
    return;

  const int vp_w = std::max(1, m_scroll_area->viewport()->width());
  const int vp_h = std::max(1, m_scroll_area->viewport()->height());
  static constexpr double k_margin = 0.88;
  const int z_from_w = static_cast<int>(std::floor((static_cast<double>(vp_w) * k_margin) / static_cast<double>(view_rect.width())));
  const int z_from_h = static_cast<int>(std::floor((static_cast<double>(vp_h) * k_margin) / static_cast<double>(view_rect.height())));
  int z = std::min({std::max(1, z_from_w), std::max(1, z_from_h), m_zoom_slider->maximum()});
  z = std::clamp(z, m_zoom_slider->minimum(), m_zoom_slider->maximum());

  {
    const QSignalBlocker blocker(m_zoom_slider);
    m_zoom_slider->setValue(z);
    applyViewStateToCanvas();
  }
}

void VRAMViewerWindow::editSelectionColor()
{
  if (!m_canvas->hasSelection() || currentViewMode() != ViewMode::Bpp16)
    return;

  const QColor initial = m_canvas->selectionColor();
  const QColor selected = QColorDialog::getColor(initial, this, tr("Edit VRAM Pixel Color"));
  if (!selected.isValid())
    return;

  const QRect selection = m_canvas->selectionRect();
  const u16 color_word = FloatColorToWord(selected);

  bool result = false;
  QString error_message;
  Host::RunOnCoreThread(
    [&result, &error_message, selection, color_word]() {
      Error error;
      result = GPUTextureDebugger::ApplyVRAMColorRect(selection.left(), selection.top(), selection.right(),
                                                      selection.bottom(), color_word, &error);
      if (!result)
        error_message = QString::fromStdString(error.GetDescription());
    },
    true);

  if (!result)
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             error_message.isEmpty() ? tr("Failed to edit VRAM pixels.") : error_message);
    return;
  }

  refreshNow();
}

void VRAMViewerWindow::exportSelectionBMP()
{
  if (!m_canvas->hasSelection() || currentViewMode() != ViewMode::Bpp16)
    return;

  const QString path = QFileDialog::getSaveFileName(this, tr("Export Selection BMP"), QString(),
                                                    tr("Bitmap Files (*.bmp)"));
  if (path.isEmpty())
    return;

  const QRect selection = m_canvas->selectionRect();
  QImage image(selection.width(), selection.height(), QImage::Format_ARGB32);
  for (int y = 0; y < selection.height(); y++)
  {
    for (int x = 0; x < selection.width(); x++)
    {
      const int vram_x = selection.left() + x;
      const int vram_y = selection.top() + y;
      const u16 word = m_snapshot.words[(static_cast<size_t>(vram_y) * VRAM_WIDTH) + static_cast<size_t>(vram_x)];
      image.setPixelColor(x, y, DecodeColorFromWord(word, true, false));
    }
  }

  if (!image.save(path, "BMP"))
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), tr("Failed to export BMP."));
  }
}

void VRAMViewerWindow::importSelectionBMP()
{
  if (!m_canvas->hasSelection() || currentViewMode() != ViewMode::Bpp16)
    return;

  const QString path =
    QFileDialog::getOpenFileName(this, tr("Import Selection BMP"), QString(), tr("Image Files (*.bmp *.png *.tga)"));
  if (path.isEmpty())
    return;

  QImage image(path);
  if (image.isNull())
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), tr("Failed to load image."));
    return;
  }

  const QRect selection = m_canvas->selectionRect();
  if (image.size() != selection.size())
    image = image.scaled(selection.size(), Qt::IgnoreAspectRatio, Qt::FastTransformation);

  const std::vector<u16> words = ImageToVRAMWords(image);
  bool result = false;
  QString error_message;
  Host::RunOnCoreThread(
    [&result, &error_message, selection, &words]() {
      Error error;
      result = GPUTextureDebugger::ApplyVRAMWords(selection.left(), selection.top(), selection.width(),
                                                  selection.height(), std::span<const u16>(words), &error);
      if (!result)
        error_message = QString::fromStdString(error.GetDescription());
    },
    true);

  if (!result)
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             error_message.isEmpty() ? tr("Failed to import selection image.") : error_message);
    return;
  }

  refreshNow();
  m_focus_flash_rect = selection;
  m_focus_flash_tick = 0;
  m_canvas->setFocusFlashRect(selection, 1.0);
  m_focus_flash_timer.start();
}

void VRAMViewerWindow::copySelectionBMP()
{
  if (!m_canvas->hasSelection() || currentViewMode() != ViewMode::Bpp16)
    return;

  const QRect selection = m_canvas->selectionRect();
  QImage image(selection.width(), selection.height(), QImage::Format_ARGB32);
  for (int y = 0; y < selection.height(); y++)
  {
    for (int x = 0; x < selection.width(); x++)
    {
      const int vram_x = selection.left() + x;
      const int vram_y = selection.top() + y;
      const u16 word = m_snapshot.words[(static_cast<size_t>(vram_y) * VRAM_WIDTH) + static_cast<size_t>(vram_x)];
      image.setPixelColor(x, y, DecodeColorFromWord(word, true, false));
    }
  }

  QClipboard* const clipboard = QApplication::clipboard();
  if (!clipboard)
    return;

  clipboard->setImage(image);
  updateStatus();
}

void VRAMViewerWindow::pasteSelectionBMP()
{
  if (!m_canvas->hasSelection() || currentViewMode() != ViewMode::Bpp16)
    return;

  QClipboard* const clipboard = QApplication::clipboard();
  if (!clipboard)
    return;

  QImage image = clipboard->image();
  if (image.isNull())
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Information, windowTitle(), tr("Clipboard does not contain an image."));
    return;
  }

  const QRect selection = m_canvas->selectionRect();
  if (image.size() != selection.size())
    image = image.scaled(selection.size(), Qt::IgnoreAspectRatio, Qt::FastTransformation);

  const std::vector<u16> words = ImageToVRAMWords(image);
  bool result = false;
  QString error_message;
  Host::RunOnCoreThread(
    [&result, &error_message, selection, &words]() {
      Error error;
      result = GPUTextureDebugger::ApplyVRAMWords(selection.left(), selection.top(), selection.width(),
                                                  selection.height(), std::span<const u16>(words), &error);
      if (!result)
        error_message = QString::fromStdString(error.GetDescription());
    },
    true);

  if (!result)
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             error_message.isEmpty() ? tr("Failed to paste image into selection.") : error_message);
    return;
  }

  refreshNow();
  m_focus_flash_rect = selection;
  m_focus_flash_tick = 0;
  m_canvas->setFocusFlashRect(selection, 1.0);
  m_focus_flash_timer.start();
}

void VRAMViewerWindow::setViewMode(const ViewMode mode)
{
  const QSignalBlocker blocker(m_mode_combo);
  m_mode_combo->setCurrentIndex(static_cast<int>(mode));
  applyViewStateToCanvas();
}

VRAMViewerWindow::ViewMode VRAMViewerWindow::currentViewMode() const
{
  return static_cast<ViewMode>(m_mode_combo->currentIndex());
}

void VRAMViewerWindow::focusTextureRecord(const u64 id, const TextureFocusKind kind)
{
  if (System::IsValid())
    refreshNow();

  GPUTextureDebugger::TextureRecord record;
  if (!GPUTextureDebugger::GetTextureRecord(id, &record))
    return;

  QtUtils::ShowOrRaiseWindow(this, g_main_window, false);

  const int palette_size = (record.depth == GPUTextureDebugger::TextureDepth::Bpp4) ? 16 :
                           (record.depth == GPUTextureDebugger::TextureDepth::Bpp8) ? 256 :
                                                                                      0;

  {
    const QSignalBlocker x_blocker(m_clut_x_spin);
    const QSignalBlocker y_blocker(m_clut_y_spin);
    m_clut_x_spin->setValue(record.clut_x);
    m_clut_y_spin->setValue(record.clut_y);
  }

  if (kind == TextureFocusKind::DecodedThroughClut)
  {
    if (record.depth == GPUTextureDebugger::TextureDepth::Bpp4)
      setViewMode(ViewMode::Bpp4);
    else if (record.depth == GPUTextureDebugger::TextureDepth::Bpp8)
      setViewMode(ViewMode::Bpp8);
    else
      setViewMode(ViewMode::Bpp16);
  }
  else
  {
    // Raw word layout in VRAM (16-bit texels), including for indexed textures.
    setViewMode(ViewMode::Bpp16);
  }

  const QRect texture_word_rect = WordRectFromTextureRecord(record);
  const QRect clut_rect =
    (palette_size > 0) ? QRect(static_cast<int>(record.clut_x), static_cast<int>(record.clut_y), palette_size, 1) :
                         QRect();

  const ViewMode focus_view_mode = currentViewMode();
  const auto word_rect_to_view_pixels = [](const ViewMode mode, const QRect& r) -> QRect {
    if (r.isEmpty())
      return {};

    if (mode == ViewMode::Bpp4)
      return QRect(r.left() * 4, r.top(), r.width() * 4, r.height());
    if (mode == ViewMode::Bpp8)
      return QRect(r.left() * 2, r.top(), r.width() * 2, r.height());
    return r;
  };

  QRect view_texture_rect = texture_word_rect;
  QRect view_clut_rect = clut_rect;
  if (kind == TextureFocusKind::DecodedThroughClut && palette_size > 0)
  {
    view_texture_rect = word_rect_to_view_pixels(focus_view_mode, texture_word_rect);
    view_clut_rect = word_rect_to_view_pixels(focus_view_mode, clut_rect);
  }

  QRect target;
  if (kind == TextureFocusKind::ClutPaletteRow && palette_size > 0)
    target = clut_rect;
  else if (kind == TextureFocusKind::ClutPaletteRow)
    target = texture_word_rect; // 16-bit textures have no CLUT row; show the texture VRAM instead
  else if (kind == TextureFocusKind::DecodedThroughClut && palette_size > 0)
    target = view_texture_rect;
  else
    target = texture_word_rect;

  if (kind == TextureFocusKind::ClutPaletteRow)
    m_canvas->setFocusRects(QRect(), clut_rect.isEmpty() ? QRect() : clut_rect);
  else if (kind == TextureFocusKind::DecodedThroughClut && palette_size > 0)
    m_canvas->setFocusRects(view_texture_rect, view_clut_rect);
  else
    m_canvas->setFocusRects(texture_word_rect, QRect());

  const QRect center_target = target.normalized();
  if (!center_target.isEmpty() && center_target.width() >= 1 && center_target.height() >= 1)
  {
    QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    zoomToFitRect(center_target);
    ensureZoomScrollableForCentering();
    QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    updateVramScrollOverscan();
    m_canvas->setProgrammaticSelection(center_target);
    centerOnRect(center_target);
    QTimer::singleShot(0, this, [this, center_target]() {
      updateVramScrollOverscan();
      centerOnRect(center_target);
    });
    QTimer::singleShot(50, this, [this, center_target]() {
      updateVramScrollOverscan();
      centerOnRect(center_target);
    });

    m_focus_flash_rect = center_target;
    m_focus_flash_tick = 0;
    m_canvas->setFocusFlashRect(center_target, 1.0);
    m_focus_flash_timer.start();
  }
  updateStatus();
  QtUtils::RaiseWindow(this);
}
