// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "ui_debuggerwindow.h"

#include "core/cpu_core.h"
#include "core/types.h"

#include <QtCore/QTimer>
#include <QtWidgets/QMainWindow>
#include <optional>

#include "core/memory_scanner.h"

namespace Bus {
enum class MemoryRegion;
}

class DebuggerRegistersModel;
class DebuggerStackModel;
class QComboBox;
class QLabel;

class DebuggerWindow : public QMainWindow
{
  Q_OBJECT

public:
  explicit DebuggerWindow(QWidget* parent = nullptr);
  ~DebuggerWindow() override;

  void reportMessage(const QString& message);
  void updateBreakpointHitCounts(const CPU::BreakpointList& bps);

  void refreshBreakpointList();
  void refreshBreakpointList(const CPU::BreakpointList& bps);

Q_SIGNALS:
  void closed();

protected:
  void closeEvent(QCloseEvent* event) override;
  bool eventFilter(QObject* watched, QEvent* event) override;

private:
  void setupAdditionalUi();
  void connectSignals();
  void setupMemoryDockShortcutsAndMenus();

  void invalidateRamPagesForRange(VirtualMemoryAddress address, size_t byte_count);

  void onMemoryGroupWidthChanged(int index);
  void onMemoryViewContextMenuRequested(const QPoint& point);
  void onMemoryViewCopySelection();
  void onMemoryViewExportSelection();
  void onMemoryViewFollowPointer();
  void onMemoryViewInsertNOP();
  void onMemoryViewInsertReturn();
  void onMemoryViewPoke();
  void onMemoryViewAddBreakpoint();
  void onMemoryViewAddToWatchAtCursor();
  void onMemoryViewAddSelectionToWatch();
  void onMemoryViewToggleFreezeAtCursor();
  void onMemoryViewToggleFreezeSelection();
  void onMemoryViewClearAllFreezes();
  void onMemoryViewGoToAddressShortcut();
  void onSelectionRangeChanged(size_t start, size_t end);
  void updateMemoryFreezeHighlights();
  void updateMemoryStatusLabel();

  bool getDebuggerMemorySelectedRange(VirtualMemoryAddress* start_address, u32* length) const;
  void debuggerMemoryFreezeRange(VirtualMemoryAddress address, u32 length, bool freeze);
  bool debuggerMemoryIsRangeFrozen(VirtualMemoryAddress address, u32 length) const;

  void insertNOPAtSelectedCodeAddress();
  void insertReturnAtSelectedCodeAddress();

  void onRegisterViewContextMenuRequested(const QPoint& pos);
  void onRegisterViewPokeOrEditShortcut();
  void openRegisterEditorForRow(u32 row_index);

  void onBreakpointListContextMenuRequested(const QPoint& pos);
  void createModels();
  void setUIEnabled(bool enabled, bool allow_pause);
  void saveCurrentState();
  void setMemoryViewRegion(Bus::MemoryRegion region);
  void toggleBreakpoint(VirtualMemoryAddress address);
  void clearBreakpoints();
  bool tryFollowLoadStore(VirtualMemoryAddress address);
  void scrollToPC(bool center);
  void scrollToCodeAddress(VirtualMemoryAddress address, bool center);
  bool scrollToMemoryAddress(VirtualMemoryAddress address);
  void addBreakpoint(CPU::BreakpointType type, u32 address);
  void removeBreakpoint(CPU::BreakpointType type, u32 address);

  void onSystemStarted();
  void onSystemDestroyed();
  void onSystemPaused();
  void onSystemResumed();

  void timerRefresh();
  void refreshAll();

  void onPauseActionTriggered(bool paused);
  void onRunToCursorTriggered();
  void onGoToPCTriggered();
  void onGoToAddressTriggered();
  void onDumpAddressTriggered();
  void onTraceTriggered();
  void onAddBreakpointTriggered();
  void onToggleBreakpointTriggered();
  void onClearBreakpointsTriggered();
  void onBreakpointListItemChanged(QTreeWidgetItem* item, int column);
  void onStepIntoActionTriggered();
  void onStepOverActionTriggered();
  void onStepOutActionTriggered();
  void onCodeViewAddressActivated(VirtualMemoryAddress address);
  void onCodeViewToggleBreakpointActivated(VirtualMemoryAddress address);
  void onCodeViewCommentActivated(VirtualMemoryAddress address);
  void onCodeViewContextMenuRequested(const QPoint& pt);
  void onMemorySearchTriggered();
  void onMemorySearchStringChanged(const QString&);

  Ui::DebuggerWindow m_ui;

  DebuggerRegistersModel* m_registers_model;
  DebuggerStackModel* m_stack_model;

  QTimer m_refresh_timer;

  Bus::MemoryRegion m_active_memory_region;

  PhysicalMemoryAddress m_next_memory_search_address = 0;

  MemoryWatchList m_memory_freeze_watches;
  QComboBox* m_memory_group_width_combo = nullptr;
  QLabel* m_memory_status_label = nullptr;
};
