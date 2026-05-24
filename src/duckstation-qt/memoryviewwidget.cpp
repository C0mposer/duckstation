#include "memoryviewwidget.h"
#include "qthost.h"

#include <QtGui/QKeyEvent>
#include <QtGui/QMouseEvent>
#include <QtGui/QPainter>
#include <QtGui/QGuiApplication>
#include <QtWidgets/QScrollBar>
#include <algorithm>
#include <cctype>
#include <cstring>

#include "moc_memoryviewwidget.cpp"

MemoryViewWidget::MemoryViewWidget(QWidget* parent /* = nullptr */, size_t address_offset /* = 0 */,
                                   void* data_ptr /* = nullptr */, size_t data_size /* = 0 */,
                                   bool data_editable /* = false */, EditCallback edit_callback /* = nullptr */)
  : QAbstractScrollArea(parent)
{
  m_bytes_per_line = 16;

  updateMetrics();

  connect(verticalScrollBar(), &QScrollBar::valueChanged, this, &MemoryViewWidget::adjustContent);
  connect(horizontalScrollBar(), &QScrollBar::valueChanged, this, &MemoryViewWidget::adjustContent);

  if (data_ptr)
    setData(address_offset, data_ptr, data_size, data_editable, edit_callback);
}

MemoryViewWidget::~MemoryViewWidget() = default;

int MemoryViewWidget::addressWidth() const
{
  return (8 * m_char_width) + m_char_width;
}

int MemoryViewWidget::hexWidth() const
{
  const size_t group_size = ClampGroupSize(m_group_size);
  const int columns = static_cast<int>(m_bytes_per_line / group_size);
  const int chars_per_column = static_cast<int>(group_size * 2) + 1;
  return ((columns * chars_per_column) + 1) * m_char_width;
}

int MemoryViewWidget::asciiWidth() const
{
  return (m_bytes_per_line * 2 + 1) * m_char_width;
}

void MemoryViewWidget::updateMetrics()
{
  const QFontMetrics fm(fontMetrics());
  m_char_width = fm.horizontalAdvance(QChar('0'));
  m_char_height = fm.height();
}

size_t MemoryViewWidget::selectedAddress() const
{
  return (m_selected_address != INVALID_SELECTED_ADDRESS) ? (m_selected_address + m_address_offset) :
                                                            INVALID_SELECTED_ADDRESS;
}

size_t MemoryViewWidget::topAddress() const
{
  return static_cast<size_t>(verticalScrollBar()->value()) * m_bytes_per_line + m_address_offset;
}

size_t MemoryViewWidget::selectedRangeStartAddress() const
{
  return (m_selection_start != INVALID_SELECTED_ADDRESS) ? (m_selection_start + m_address_offset) : INVALID_SELECTED_ADDRESS;
}

size_t MemoryViewWidget::selectedRangeEndAddress() const
{
  return (m_selection_end != INVALID_SELECTED_ADDRESS) ? (m_selection_end + m_address_offset) : INVALID_SELECTED_ADDRESS;
}

void MemoryViewWidget::setData(size_t address_offset, void* data_ptr, size_t data_size, bool data_editable,
                               EditCallback edit_callback)
{
  m_data = data_ptr;
  m_data_size = data_size;
  m_data_editable = data_editable;
  m_address_offset = address_offset;
  m_selected_address = INVALID_SELECTED_ADDRESS;
  m_selection_anchor_address = INVALID_SELECTED_ADDRESS;
  m_selection_start = INVALID_SELECTED_ADDRESS;
  m_selection_end = INVALID_SELECTED_ADDRESS;
  m_secondary_selected_offsets.clear();
  m_edit_callback = edit_callback;
  m_last_data_start_offset = 0;
  m_last_data.clear();
  adjustContent();
  saveCurrentData();
}

void MemoryViewWidget::setHighlightRange(size_t start, size_t end)
{
  m_highlight_start = start;
  m_highlight_end = end;
  viewport()->update();
}

void MemoryViewWidget::clearHighlightRange()
{
  m_highlight_start = 0;
  m_highlight_end = 0;
  viewport()->update();
}

void MemoryViewWidget::setFrozenHighlightRanges(std::vector<std::pair<size_t, size_t>> ranges)
{
  m_frozen_highlight_ranges = std::move(ranges);
  viewport()->update();
}

void MemoryViewWidget::scrollToOffset(size_t offset, bool select /* = true */)
{
  const unsigned row = static_cast<unsigned>(offset / m_bytes_per_line);
  verticalScrollBar()->setSliderPosition(static_cast<int>(row));
  horizontalScrollBar()->setSliderPosition(0);
  if (select)
    setSelection(offset, false, false);
}

void MemoryViewWidget::scrollToAddress(size_t address)
{
  const unsigned row = static_cast<unsigned>((address - m_start_offset) / m_bytes_per_line);
  verticalScrollBar()->setSliderPosition(static_cast<int>(row));
  horizontalScrollBar()->setSliderPosition(0);
}

void MemoryViewWidget::setGroupSize(u32 group_size)
{
  m_group_size = static_cast<u32>(ClampGroupSize(group_size));
  m_group_edit_hex.clear();
  if (m_selected_address != INVALID_SELECTED_ADDRESS)
    m_selected_address = groupFloor(m_selected_address);
  if (m_selection_anchor_address != INVALID_SELECTED_ADDRESS)
    m_selection_anchor_address = groupFloor(m_selection_anchor_address);
  if (m_selection_start != INVALID_SELECTED_ADDRESS)
    m_selection_start = groupFloor(m_selection_start);
  if (m_selection_end != INVALID_SELECTED_ADDRESS && m_selection_end > 0)
    m_selection_end = groupCeilInclusive(m_selection_end - 1) + 1;
  forceRefresh();
}

std::vector<u8> MemoryViewWidget::copySelectionBytes() const
{
  std::vector<u8> bytes;
  if (!m_data || m_selection_start == INVALID_SELECTED_ADDRESS || m_selection_end == INVALID_SELECTED_ADDRESS ||
      m_selection_end <= m_selection_start)
  {
    return bytes;
  }

  const size_t length = std::min(m_selection_end, m_data_size) - std::min(m_selection_start, m_data_size);
  bytes.resize(length);
  std::memcpy(bytes.data(), static_cast<const u8*>(m_data) + m_selection_start, length);
  return bytes;
}

std::vector<u8> MemoryViewWidget::copySelectionBytesRendered() const
{
  std::vector<u8> bytes;
  if (!m_data || m_selection_start == INVALID_SELECTED_ADDRESS || m_selection_end == INVALID_SELECTED_ADDRESS ||
      m_selection_end <= m_selection_start)
  {
    return bytes;
  }

  const size_t group_size = ClampGroupSize(m_group_size);
  for (size_t addr = m_selection_start; addr < m_selection_end; addr += group_size)
  {
    if (addr >= m_data_size)
      break;
    const size_t available = std::min(group_size, m_data_size - addr);
    u32 value = 0;
    for (size_t i = 0; i < available; i++)
      value |= static_cast<u32>(*(static_cast<const unsigned char*>(m_data) + addr + i)) << (i * 8);

    for (size_t byte_index = 0; byte_index < available; byte_index++)
    {
      const size_t shift = (available - 1 - byte_index) * 8;
      bytes.push_back(static_cast<u8>((value >> shift) & 0xFF));
    }
  }

  return bytes;
}

void MemoryViewWidget::setFont(const QFont& font)
{
  QAbstractScrollArea::setFont(font);
  updateMetrics();
}

void MemoryViewWidget::resizeEvent(QResizeEvent* event)
{
  adjustContent();
}

void MemoryViewWidget::mousePressEvent(QMouseEvent* event)
{
  if ((event->buttons() & Qt::LeftButton) != 0)
  {
    const Qt::KeyboardModifiers mods = event->modifiers();
    updateSelectedByte(event->pos(), (mods & Qt::ShiftModifier) != 0, (mods & Qt::ControlModifier) != 0);
  }

  QAbstractScrollArea::mousePressEvent(event);
}

void MemoryViewWidget::mouseMoveEvent(QMouseEvent* event)
{
  if ((event->buttons() & Qt::LeftButton) != 0)
    updateSelectedByte(event->pos(), true, false);

  QAbstractScrollArea::mouseMoveEvent(event);
}

void MemoryViewWidget::keyPressEvent(QKeyEvent* event)
{
  const int key = event->key();
  if (m_selected_address < m_data_size && m_data_editable)
  {
    if (key == Qt::Key_Backspace)
    {
      if (m_selected_address > 0)
      {
        setSelection(m_selected_address - 1, false, false);
      }
    }
    else
    {
      const QString key_text = event->text();
      if (key_text.length() == 1)
      {
        const char ch = key_text[0].toLatin1();
        if (m_selection_was_ascii)
        {
          expandCurrentDataToInclude(m_selected_address);

          unsigned char* pdata = static_cast<unsigned char*>(m_data) + m_selected_address;
          if (static_cast<unsigned char>(ch) != *pdata)
          {
            *pdata = static_cast<unsigned char>(ch);
            if (m_edit_callback)
              m_edit_callback(m_selected_address, 1);
          }

          setSelection(std::min(m_selected_address + 1, m_data_size - 1), true, false);
        }
        else
        {
          int nibble = -1;
          if (ch >= 'a' && ch <= 'f')
            nibble = ch - 'a' + 0xa;
          else if (ch >= 'A' && ch <= 'F')
            nibble = ch - 'A' + 0xa;
          else if (ch >= '0' && ch <= '9')
            nibble = ch - '0';
          if (nibble >= 0)
          {
            const size_t group_size = ClampGroupSize(m_group_size);
            const size_t group_start = groupFloor(m_selected_address);
            if (group_start + group_size > m_data_size)
              return;

            m_group_edit_hex.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(ch))));
            m_editing_nibble = static_cast<s32>(m_group_edit_hex.size()) - 1;
            if (m_group_edit_hex.size() == (group_size * 2))
            {
              u32 value = 0;
              bool valid_hex = true;
              for (const char nibble_char : m_group_edit_hex)
              {
                value <<= 4;
                if (nibble_char >= '0' && nibble_char <= '9')
                  value |= static_cast<u32>(nibble_char - '0');
                else if (nibble_char >= 'A' && nibble_char <= 'F')
                  value |= static_cast<u32>(nibble_char - 'A' + 10);
                else
                  valid_hex = false;
              }

              if (valid_hex)
              {
                expandCurrentDataToInclude(group_start);
                expandCurrentDataToInclude(group_start + group_size - 1);
                unsigned char* pdata = static_cast<unsigned char*>(m_data) + group_start;
                for (size_t i = 0; i < group_size; i++)
                  pdata[i] = static_cast<unsigned char>((value >> (i * 8)) & 0xFF); // LE grouped writes
                if (m_edit_callback)
                  m_edit_callback(group_start, group_size);
              }

              m_group_edit_hex.clear();
              m_editing_nibble = -1;
              setSelection(std::min(group_start + group_size, m_data_size - 1), false, false);
            }
            else
            {
              forceRefresh();
            }
          }
        }
      }
    }
  }

  if (m_data_size > 0 &&
      ((key >= Qt::Key_Left && key <= Qt::Key_Down) || key == Qt::Key_PageUp || key == Qt::Key_PageDown))
  {
    const size_t step = std::max<size_t>(m_group_size, 1);
    size_t new_selected_address = (m_selected_address == INVALID_SELECTED_ADDRESS) ? 0 : m_selected_address;
    if (key == Qt::Key_Left)
    {
      new_selected_address = (new_selected_address >= step) ? (new_selected_address - step) : 0;
    }
    else if (key == Qt::Key_Right)
    {
      new_selected_address = std::min(new_selected_address + step, m_data_size - 1);
    }
    else if (key == Qt::Key_Up)
    {
      new_selected_address = (new_selected_address < 16) ? new_selected_address : (new_selected_address - 16);
    }
    else if (key == Qt::Key_Down)
    {
      new_selected_address =
        ((new_selected_address + 16) < m_data_size) ? (new_selected_address + 16) : new_selected_address;
    }
    else if (key == Qt::Key_PageUp)
    {
      new_selected_address = (new_selected_address >= (m_rows_visible * m_bytes_per_line)) ?
                               (new_selected_address - (m_rows_visible * m_bytes_per_line)) :
                               0;
    }
    else if (key == Qt::Key_PageDown)
    {
      new_selected_address = std::min((new_selected_address + (m_rows_visible * m_bytes_per_line)), m_data_size - 1);
    }

    const bool extend_selection = (event->modifiers() & Qt::ShiftModifier) != 0;
    setSelection(new_selected_address, false, extend_selection);
    expandCurrentDataToInclude(new_selected_address);
    adjustScrollToInclude(new_selected_address);
    return;
  }

  QAbstractScrollArea::keyPressEvent(event);
}

template<typename T>
static bool RangesOverlap(T x1, T x2, T y1, T y2)
{
  return (x2 >= y1 && x1 < y2);
}

void MemoryViewWidget::paintEvent(QPaintEvent* event)
{
  QPainter painter(viewport());
  painter.setFont(font());
  if (!m_data)
    return;

  const QPalette palette = viewport()->palette();
  const bool dark = QtHost::IsDarkApplicationTheme();
  const QColor alt_fill_color =
    dark ? palette.color(QPalette::AlternateBase).darker(130) : palette.color(QPalette::AlternateBase).lighter(100);
  const QColor selected_color = dark ? palette.color(QPalette::Highlight) : QColor(190, 190, 190);
  const QColor text_color = palette.color(QPalette::WindowText);
  const QColor highlight_color(100, 100, 0);
  const QColor frozen_color = dark ? QColor(70, 40, 120) : QColor(185, 170, 230);
  const QColor frozen_selected_color = dark ? QColor(120, 70, 170) : QColor(165, 120, 235);
  const QColor edited_color = dark ? QColor(255, 80, 80) : QColor(191, 121, 20);
  const int offsetX = horizontalScrollBar()->value();

  int y = m_char_height;
  QString address;

  painter.setPen(text_color);

  y += m_char_height;

  const unsigned num_rows = static_cast<unsigned>(m_end_offset - m_start_offset) / m_bytes_per_line;
  for (unsigned row = 0; row <= num_rows; row++)
  {
    const size_t data_offset = m_start_offset + (row * m_bytes_per_line);
    const unsigned row_address = static_cast<unsigned>(m_address_offset + data_offset);
    const int draw_x = m_char_width / 2 - offsetX;
    if (m_selection_end > m_selection_start &&
        RangesOverlap(data_offset, data_offset + m_bytes_per_line, m_selection_start, m_selection_end))
      painter.fillRect(0, y - m_char_height + 3, addressWidth(), m_char_height, selected_color);
    else if (RangesOverlap(data_offset, data_offset + m_bytes_per_line, m_highlight_start, m_highlight_end))
      painter.fillRect(0, y - m_char_height + 3, addressWidth(), m_char_height, highlight_color);

    const QString address_text(QString::asprintf("%08X", row_address));
    painter.drawText(draw_x, y, address_text);
    y += m_char_height;
  }

  int x;
  int lx = addressWidth();
  painter.drawLine(lx - offsetX, 0, lx - offsetX, height());

  // hex data
  const size_t group_size = ClampGroupSize(m_group_size);
  const unsigned groups_per_line = static_cast<unsigned>(m_bytes_per_line / group_size);
  const int HEX_CHAR_WIDTH = static_cast<int>((group_size * 2 + 1) * m_char_width);

  x = lx - offsetX;
  for (unsigned col = 0; col < groups_per_line; col++)
  {
    if ((col % 2) != 0)
      painter.fillRect(x, 0, HEX_CHAR_WIDTH, height(), alt_fill_color);

    x += HEX_CHAR_WIDTH;
  }

  y = m_char_height;
  x = lx - offsetX + m_char_width;
  for (unsigned col = 0; col < groups_per_line; col++)
  {
    painter.drawText(x, y, QString::asprintf("%X", static_cast<unsigned>(col * group_size)));
    x += HEX_CHAR_WIDTH;
  }

  painter.drawLine(0, y + 3, width(), y + 3);
  y += m_char_height;

  size_t offset = m_start_offset;
  for (unsigned row = 0; row <= num_rows; row++)
  {
    x = lx - offsetX + m_char_width;
    for (unsigned col = 0; col < groups_per_line && offset < m_data_size; col++, offset += group_size)
    {
      const size_t available = std::min(group_size, m_data_size - offset);
      u32 value = 0;
      for (size_t i = 0; i < available; i++)
        value |= static_cast<u32>(*(static_cast<const unsigned char*>(m_data) + offset + i)) << (i * 8);
      bool is_frozen = false;
      for (const auto& [freeze_start, freeze_end] : m_frozen_highlight_ranges)
      {
        if (offset >= freeze_start && offset < freeze_end)
        {
          is_frozen = true;
          break;
        }
      }

      const bool is_selected = isInSelection(offset);
      if (is_selected && is_frozen)
        painter.fillRect(x - m_char_width, y - m_char_height + 4, HEX_CHAR_WIDTH, m_char_height, frozen_selected_color);
      else if (is_selected)
        painter.fillRect(x - m_char_width, y - m_char_height + 4, HEX_CHAR_WIDTH, m_char_height, selected_color);
      else if (is_frozen)
        painter.fillRect(x - m_char_width, y - m_char_height + 4, HEX_CHAR_WIDTH, m_char_height, frozen_color);
      else if (offset >= m_highlight_start && offset < m_highlight_end)
        painter.fillRect(x - m_char_width, y - m_char_height + 4, HEX_CHAR_WIDTH, m_char_height, highlight_color);

      const QString text = QString::asprintf("%0*X", static_cast<int>(group_size * 2), value);
      bool changed = false;
      for (size_t i = 0; i < available; i++)
      {
        const size_t view_offset = (offset + i) - m_last_data_start_offset;
        if (view_offset < m_last_data.size() && *(static_cast<const unsigned char*>(m_data) + offset + i) != m_last_data[view_offset])
        {
          changed = true;
          break;
        }
      }

      if (changed)
      {
        painter.setPen(edited_color);
        painter.drawText(x, y, text);
        painter.setPen(text_color);
      }
      else
        painter.drawText(x, y, text);

      x += HEX_CHAR_WIDTH;
    }
    y += m_char_height;
  }

  lx = addressWidth() + hexWidth();
  painter.drawLine(lx - offsetX, 0, lx - offsetX, height());

  lx += m_char_width;

  y = m_char_height;
  x = (lx - offsetX);
  for (unsigned col = 0; col < m_bytes_per_line; col++)
  {
    const QChar ch = (col < 0xA) ? (static_cast<QChar>('0' + col)) : (static_cast<QChar>('A' + (col - 0xA)));
    painter.drawText(x, y, ch);
    x += 2 * m_char_width;
  }

  y += m_char_height;

  offset = m_start_offset;
  for (unsigned row = 0; row <= num_rows; row++)
  {
    x = lx - offsetX;
    for (unsigned col = 0; col < m_bytes_per_line && offset < m_data_size; col++, offset++)
    {
      unsigned char value;
      std::memcpy(&value, static_cast<const unsigned char*>(m_data) + offset, sizeof(value));
      bool is_frozen = false;
      for (const auto& [freeze_start, freeze_end] : m_frozen_highlight_ranges)
      {
        if (offset >= freeze_start && offset < freeze_end)
        {
          is_frozen = true;
          break;
        }
      }

      const bool is_selected = isInSelection(groupFloor(offset));
      if (is_selected && is_frozen)
        painter.fillRect(x, y - m_char_height + 4, 2 * m_char_width, m_char_height, frozen_selected_color);
      else if (is_selected)
        painter.fillRect(x, y - m_char_height + 4, 2 * m_char_width, m_char_height, selected_color);
      else if (is_frozen)
        painter.fillRect(x, y - m_char_height + 4, 2 * m_char_width, m_char_height, frozen_color);
      else if (offset >= m_highlight_start && offset < m_highlight_end)
        painter.fillRect(x, y - m_char_height + 4, 2 * m_char_width, m_char_height, highlight_color);

      const QChar print_char = std::isprint(value) ? static_cast<QChar>(value) : static_cast<QChar>('.');
      const size_t view_offset = offset - m_last_data_start_offset; // may underflow, but unsigned so it's okay
      if (view_offset < m_last_data.size() && value != m_last_data[view_offset])
      {
        painter.setPen(edited_color);
        painter.drawText(x, y, print_char);
        painter.setPen(text_color);
      }
      else
      {
        painter.drawText(x, y, print_char);
      }
      x += 2 * m_char_width;
    }
    y += m_char_height;
  }
}

void MemoryViewWidget::updateSelectedByte(const QPoint& pos, bool extend_selection, bool toggle_membership)
{
  const int xpos = pos.x() + horizontalScrollBar()->value();
  const int ypos = pos.y();

  size_t new_selection = INVALID_SELECTED_ADDRESS;
  bool new_ascii = false;

  // to left or above hex view
  const int addr_width = addressWidth();
  if (xpos >= addr_width && ypos >= m_char_height)
  {
    const int row = (ypos - m_char_height) / m_char_height;
    const size_t row_address = m_start_offset + (static_cast<unsigned>(row) * m_bytes_per_line);

    // out of Y range
    if (row_address < m_end_offset)
    {
      // in hex view?
      const int hex_end = addr_width + hexWidth() + m_char_width;
      if (xpos < hex_end)
      {
      const int hex_char_width = static_cast<int>((ClampGroupSize(m_group_size) * 2 + 1) * m_char_width);
      const int hex_offset = (xpos - addr_width) / hex_char_width;
      new_selection = row_address + static_cast<size_t>(hex_offset) * ClampGroupSize(m_group_size);
      }
      else
      {
        // in ascii view?
        const int ascii_char_width = 2 * m_char_width;
        const int ascii_end = hex_end + (m_bytes_per_line * ascii_char_width);

        // might be offscreen again
        if (xpos < ascii_end)
        {
          const int ascii_offset = (xpos - hex_end) / ascii_char_width;
          new_selection = row_address + static_cast<size_t>(ascii_offset);
          new_ascii = true;
        }
      }
    }
  }

  setSelection(new_selection, new_ascii, extend_selection, toggle_membership);
}

void MemoryViewWidget::setSelection(size_t new_selection, bool new_ascii, bool extend_selection, bool toggle_membership)
{
  if (new_selection >= m_data_size)
    new_selection = INVALID_SELECTED_ADDRESS;

  if (new_selection == INVALID_SELECTED_ADDRESS)
  {
    const bool changed = (m_selected_address != INVALID_SELECTED_ADDRESS || m_selection_start != INVALID_SELECTED_ADDRESS ||
                          m_selection_end != INVALID_SELECTED_ADDRESS);
    m_selected_address = INVALID_SELECTED_ADDRESS;
    m_selection_anchor_address = INVALID_SELECTED_ADDRESS;
    m_selection_start = INVALID_SELECTED_ADDRESS;
    m_selection_end = INVALID_SELECTED_ADDRESS;
    m_secondary_selected_offsets.clear();
    if (changed)
    {
      m_editing_nibble = -1;
      forceRefresh();
      notifySelectedAddressChanged();
      notifySelectionRangeChanged();
    }
    return;
  }

  const size_t aligned_selection = groupFloor(new_selection);
  const size_t group_size = ClampGroupSize(m_group_size);
  if (toggle_membership)
  {
    if (m_selected_address == aligned_selection)
    {
      m_selected_address = INVALID_SELECTED_ADDRESS;
      m_selection_anchor_address = INVALID_SELECTED_ADDRESS;
      m_selection_start = INVALID_SELECTED_ADDRESS;
      m_selection_end = INVALID_SELECTED_ADDRESS;
      m_secondary_selected_offsets.clear();
    }
    else
    {
      const auto it = m_secondary_selected_offsets.find(aligned_selection);
      if (it != m_secondary_selected_offsets.end())
        m_secondary_selected_offsets.erase(it);
      else
        m_secondary_selected_offsets.insert(aligned_selection);

      if (m_selected_address != INVALID_SELECTED_ADDRESS)
      {
        m_secondary_selected_offsets.insert(m_selected_address);
        m_selection_anchor_address = m_selected_address;
      }
      rebuildSelectionFromSecondary();
    }
    m_group_edit_hex.clear();
    m_editing_nibble = -1;
    forceRefresh();
    notifySelectedAddressChanged();
    notifySelectionRangeChanged();
    return;
  }
  if (!extend_selection || m_selection_anchor_address == INVALID_SELECTED_ADDRESS)
    m_selection_anchor_address = aligned_selection;

  const size_t range_start = std::min(aligned_selection, m_selection_anchor_address);
  const size_t range_end = std::min(m_data_size, groupCeilInclusive(std::max(aligned_selection, m_selection_anchor_address)) + 1);
  const bool changed = (aligned_selection != m_selected_address || new_ascii != m_selection_was_ascii ||
                        range_start != m_selection_start || range_end != m_selection_end);
  if (!changed)
    return;

  m_selected_address = aligned_selection;
  m_selection_was_ascii = new_ascii;
  m_selection_start = range_start;
  m_selection_end = range_end;
  if (!extend_selection)
  {
    m_secondary_selected_offsets.clear();
  }
  else
  {
    m_secondary_selected_offsets.clear();
    for (size_t off = range_start; off + group_size <= range_end; off += group_size)
    {
      if (off != m_selected_address)
        m_secondary_selected_offsets.insert(off);
    }
  }
  m_group_edit_hex.clear();
  m_editing_nibble = -1;
  forceRefresh();
  notifySelectedAddressChanged();
  notifySelectionRangeChanged();
}

void MemoryViewWidget::expandCurrentDataToInclude(size_t offset)
{
  offset = std::min(offset, m_data_size - 1);
  if (offset < m_last_data_start_offset)
  {
    const size_t add_bytes = m_last_data_start_offset - offset;
    const size_t old_size = m_last_data.size();
    m_last_data.resize(old_size + add_bytes);
    std::memmove(&m_last_data[add_bytes], &m_last_data[0], old_size);
    std::memcpy(&m_last_data[0], static_cast<const u8*>(m_data) + offset, add_bytes);
    m_last_data_start_offset = offset;
  }
  else if (offset >= (m_last_data_start_offset + m_last_data.size()))
  {
    const size_t new_size = m_last_data_start_offset + offset + 1;
    const size_t old_size = m_last_data.size();
    m_last_data.resize(new_size);
    std::memcpy(&m_last_data[old_size], static_cast<const u8*>(m_data) + m_last_data_start_offset + old_size,
                new_size - old_size);
  }
}

void MemoryViewWidget::adjustScrollToInclude(size_t offset)
{
  const int row = static_cast<int>(offset / m_bytes_per_line);
  const int scroll_row = verticalScrollBar()->value();
  ;
  const int last_visible_row = scroll_row + m_rows_visible;
  if (row < scroll_row)
    verticalScrollBar()->setValue(row);
  else if (row >= last_visible_row)
    verticalScrollBar()->setValue(row - m_rows_visible + 1);
}

void MemoryViewWidget::saveCurrentData()
{
  if (!m_data)
  {
    m_last_data.clear();
    return;
  }

  const size_t size = m_end_offset - m_start_offset;
  m_last_data_start_offset = m_start_offset;
  m_last_data.resize(size);
  std::memcpy(m_last_data.data(), static_cast<const u8*>(m_data) + m_start_offset, size);
  forceRefresh();
}

void MemoryViewWidget::forceRefresh()
{
  viewport()->update();
}

void MemoryViewWidget::adjustContent()
{
  if (!m_data)
    return;

  int w = addressWidth() + hexWidth() + asciiWidth();
  horizontalScrollBar()->setRange(0, w - viewport()->width());
  horizontalScrollBar()->setPageStep(viewport()->width());

  m_rows_visible = (viewport()->height() - m_char_height) / m_char_height; // -1 for the header
  int val = verticalScrollBar()->value();
  m_start_offset = (size_t)val * m_bytes_per_line;
  m_end_offset = m_start_offset + m_rows_visible * m_bytes_per_line - 1;
  if (m_end_offset >= m_data_size)
    m_end_offset = m_data_size - 1;

  const int lineCount = static_cast<int>(m_data_size / m_bytes_per_line);
  verticalScrollBar()->setRange(0, lineCount - m_rows_visible);
  verticalScrollBar()->setPageStep(m_rows_visible);

  expandCurrentDataToInclude(m_start_offset);
  expandCurrentDataToInclude(m_end_offset);

  forceRefresh();

  emit topAddressChanged(topAddress());
}

void MemoryViewWidget::notifySelectedAddressChanged()
{
  emit selectedAddressChanged(selectedAddress());
}

void MemoryViewWidget::notifySelectionRangeChanged()
{
  emit selectionRangeChanged(selectedRangeStartAddress(), selectedRangeEndAddress());
}

void MemoryViewWidget::rebuildSelectionFromSecondary()
{
  if (m_selected_address == INVALID_SELECTED_ADDRESS && m_secondary_selected_offsets.empty())
  {
    m_selection_start = INVALID_SELECTED_ADDRESS;
    m_selection_end = INVALID_SELECTED_ADDRESS;
    return;
  }

  size_t min_offset =
    (m_selected_address != INVALID_SELECTED_ADDRESS) ? m_selected_address : *m_secondary_selected_offsets.begin();
  size_t max_offset =
    (m_selected_address != INVALID_SELECTED_ADDRESS) ? m_selected_address : *m_secondary_selected_offsets.rbegin();
  if (!m_secondary_selected_offsets.empty())
  {
    min_offset = std::min(min_offset, *m_secondary_selected_offsets.begin());
    max_offset = std::max(max_offset, *m_secondary_selected_offsets.rbegin());
  }
  m_selection_start = min_offset;
  m_selection_end = std::min(m_data_size, groupCeilInclusive(max_offset) + 1);
}

bool MemoryViewWidget::isInSelection(size_t offset) const
{
  return (m_selected_address == offset || m_secondary_selected_offsets.find(offset) != m_secondary_selected_offsets.end());
}

size_t MemoryViewWidget::ClampGroupSize(u32 group_size)
{
  return (group_size == 2 || group_size == 4) ? static_cast<size_t>(group_size) : 1;
}

size_t MemoryViewWidget::groupFloor(size_t offset) const
{
  const size_t clamped_group = ClampGroupSize(m_group_size);
  return (offset / clamped_group) * clamped_group;
}

size_t MemoryViewWidget::groupCeilInclusive(size_t offset) const
{
  const size_t clamped_group = ClampGroupSize(m_group_size);
  return groupFloor(offset) + clamped_group - 1;
}
