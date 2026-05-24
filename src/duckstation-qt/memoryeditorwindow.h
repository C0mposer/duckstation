// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "ui_memoryeditorwindow.h"

#include "core/cpu_core.h"
#include "core/memory_scanner.h"
#include "core/types.h"

#include <QtCore/QTimer>
#include <QtWidgets/QWidget>
#include <optional>

class QShortcut;
class QComboBox;
class QLabel;

class MemoryEditorWindow : public QWidget
{
  Q_OBJECT

public:
  explicit MemoryEditorWindow(u32 instance_number, QWidget* parent = nullptr);
  ~MemoryEditorWindow();
  const QString& getGeometryKey() const { return m_window_geometry_key; }

  bool scrollToMemoryAddress(VirtualMemoryAddress address);

  /// Recomputes frozen-byte highlights from all registered freeze lists (RAM Watch, RAM Search, other editors).
  void updateFreezeHighlights();

Q_SIGNALS:
  void closed();

protected:
  void closeEvent(QCloseEvent* event) override;

private:
  void setupAdditionalUi();
  void connectSignals();
  void updateUIEnabled();

  void onSystemStarted();
  void onSystemDestroyed();
  void onSystemPaused();
  void onSystemResumed();

  void timerRefresh();
  void refreshAll();
  void updateMemoryViewRegion();
  void updateDataInspector();

  void onMemoryViewTopAddressChanged(size_t address);

  void onAddressEditingFinished();
  void onDumpAddressTriggered();
  void onMemoryRegionButtonToggled(QAbstractButton*, bool checked);
  void onDataInspectorBaseButtonToggled(QAbstractButton*, bool checked);
  void onDataInspectorEndianButtonToggled(QAbstractButton*, bool checked);
  void onMemorySearchTriggered();
  void onMemorySearchStringChanged(const QString&);
  void onCopySelectionTriggered();
  void onExportSelectionTriggered();
  void onGroupWidthChanged(int index);
  void onFollowPointerTriggered();
  void onInsertNOPTriggered();
  void onInsertReturnTriggered();
  void onPokeTriggered();
  void onAddToWatchAtCursorTriggered();
  void onAddSelectionToWatchTriggered();
  void onToggleFreezeTriggered();
  void onToggleFreezeAtCursorTriggered();
  void onToggleFreezeSelectionTriggered();
  void onClearAllFreezesTriggered();
  void onAddBreakpointTriggered();
  void onMemoryViewContextMenuRequested(const QPoint& point);
  void onSelectionRangeChanged(size_t start, size_t end);

  QString formatNumber(u64 value, bool is_signed, int byte_size) const;
  bool getSelectedRange(VirtualMemoryAddress* start_address, u32* length) const;
  void invalidateRamPagesForRange(VirtualMemoryAddress address, size_t byte_count);
  void refreshAfterMemoryWrite();
  void updateStatusLabel();
  void freezeRange(VirtualMemoryAddress address, u32 length, bool freeze);
  bool isRangeFrozen(VirtualMemoryAddress address, u32 length) const;

  static QString formatAddress(VirtualMemoryAddress address);
  static void setIfChanged(QLineEdit* const widget, const QString& text);

  Ui::MemoryEditorWindow m_ui;
  QString m_window_geometry_key;
  u32 m_instance_number = 1;

  QShortcut* m_go_shortcut = nullptr;
  QShortcut* m_copy_shortcut = nullptr;
  QShortcut* m_export_shortcut = nullptr;
  QShortcut* m_follow_pointer_shortcut = nullptr;
  QShortcut* m_poke_shortcut = nullptr;
  QShortcut* m_insert_nop_shortcut = nullptr;
  QShortcut* m_insert_return_shortcut = nullptr;
  QShortcut* m_toggle_freeze_shortcut = nullptr;
  QComboBox* m_group_width_combo = nullptr;
  QLabel* m_status_label = nullptr;

  QTimer m_refresh_timer;
  MemoryWatchList m_freeze_watches;

  PhysicalMemoryAddress m_next_memory_search_address = 0;
};
