#pragma once

#include "common/types.h"

#include <QtWidgets/QAbstractScrollArea>
#include <set>
#include <string>
#include <utility>
#include <vector>

// Based on https://stackoverflow.com/questions/46375673/how-can-realize-my-own-memory-viewer-by-qt

class MemoryViewWidget : public QAbstractScrollArea
{
  Q_OBJECT

public:
  static constexpr size_t INVALID_SELECTED_ADDRESS = ~static_cast<size_t>(0);

  using EditCallback = void (*)(size_t offset, size_t bytes);

  explicit MemoryViewWidget(QWidget* parent = nullptr, size_t address_offset = 0, void* data_ptr = nullptr,
                            size_t data_size = 0, bool data_editable = false, EditCallback edit_callback = nullptr);
  ~MemoryViewWidget();

  size_t addressOffset() const { return m_address_offset; }
  size_t dataSize() const { return m_data_size; }
  size_t selectedAddress() const;
  size_t topAddress() const;
  size_t selectedRangeStartAddress() const;
  size_t selectedRangeEndAddress() const;

  void setData(size_t address_offset, void* data_ptr, size_t data_size, bool data_editable, EditCallback edit_callback);
  void setHighlightRange(size_t start, size_t end);
  void setFrozenHighlightRanges(std::vector<std::pair<size_t, size_t>> ranges);
  void clearHighlightRange();
  void scrollToOffset(size_t offset, bool select = true);
  void scrollToAddress(size_t address);
  void setGroupSize(u32 group_size);
  u32 groupSize() const { return m_group_size; }
  void setFont(const QFont& font);
  std::vector<u8> copySelectionBytes() const;
  std::vector<u8> copySelectionBytesRendered() const;

  void saveCurrentData();
  void forceRefresh();

Q_SIGNALS:
  void topAddressChanged(size_t address);
  void selectedAddressChanged(size_t address);
  void selectionRangeChanged(size_t start, size_t end);

protected:
  void paintEvent(QPaintEvent* event) override;
  void resizeEvent(QResizeEvent* event) override;
  void mousePressEvent(QMouseEvent* event) override;
  void mouseMoveEvent(QMouseEvent* event) override;
  void keyPressEvent(QKeyEvent* event) override;

private:
  int addressWidth() const;
  int hexWidth() const;
  int asciiWidth() const;
  void updateMetrics();
  void updateSelectedByte(const QPoint& pos, bool extend_selection, bool toggle_membership);
  void setSelection(size_t new_selection, bool new_ascii, bool extend_selection, bool toggle_membership = false);
  void expandCurrentDataToInclude(size_t offset);
  void adjustScrollToInclude(size_t offset);
  void adjustContent();
  void notifySelectedAddressChanged();
  void notifySelectionRangeChanged();
  static size_t ClampGroupSize(u32 group_size);
  size_t groupFloor(size_t offset) const;
  size_t groupCeilInclusive(size_t offset) const;
  void rebuildSelectionFromSecondary();
  bool isInSelection(size_t offset) const;

  void* m_data = nullptr;
  size_t m_data_size = 0;
  size_t m_address_offset = 0;

  size_t m_start_offset = 0;
  size_t m_end_offset = 0;

  size_t m_highlight_start = 0;
  size_t m_highlight_end = 0;
  std::vector<std::pair<size_t, size_t>> m_frozen_highlight_ranges;

  size_t m_selected_address = INVALID_SELECTED_ADDRESS;
  size_t m_selection_anchor_address = INVALID_SELECTED_ADDRESS;
  size_t m_selection_start = INVALID_SELECTED_ADDRESS;
  size_t m_selection_end = INVALID_SELECTED_ADDRESS;
  std::set<size_t> m_secondary_selected_offsets;
  s32 m_editing_nibble = -1;
  bool m_selection_was_ascii = false;
  bool m_data_editable = false;
  u32 m_group_size = 1;
  std::string m_group_edit_hex;

  u32 m_bytes_per_line = 0;

  int m_char_width = 0;
  int m_char_height = 0;

  int m_rows_visible = 0;

  EditCallback m_edit_callback = nullptr;
  std::vector<u8> m_last_data;
  size_t m_last_data_start_offset = 0;
};
