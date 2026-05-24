// SPDX-FileCopyrightText: 2019-2024 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "ui_memoryscannerwindow.h"

#include "core/memory_scanner.h"

#include <QtCore/QPoint>
#include <QtCore/QTimer>
#include <QtWidgets/QButtonGroup>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QTableWidget>
#include <QtWidgets/QWidget>
#include <optional>
#include <vector>

class QMenu;

class MemoryScannerWindow : public QWidget
{
  Q_OBJECT

public:
  MemoryScannerWindow();
  ~MemoryScannerWindow();

  /// Invoked from the UI thread once per emulated frame when the main window receives Host::OnEmulatedFrameEnd.
  void onEmulatedFrameEnd();

  void refreshGlobalFreezeHighlighting();

Q_SIGNALS:
  void closed();

protected:
  void closeEvent(QCloseEvent* event) override;

private:
  enum : int
  {
    MAX_DISPLAYED_SCAN_RESULTS = 5000,
    SCAN_INTERVAL = 100,
  };

  void onSystemStarted();
  void onSystemDestroyed();

  void newSearchClicked();
  void searchAgainClicked();
  void resetSearchClicked();

  void addToWatchClicked();
  void addManualWatchAddressClicked();
  void freezeWatchClicked();
  void removeWatchClicked();

  void onScanTableContextMenuRequested(const QPoint& pos);
  void freezeSelectedScanResults();
  void deleteSelectedScanResults();

  void scanCurrentItemChanged(QTableWidgetItem* current, QTableWidgetItem* previous);
  void scanItemChanged(QTableWidgetItem* item);
  void scanItemDoubleClicked(QTableWidgetItem* item);
  void watchCurrentItemChanged(QTableWidgetItem* current, QTableWidgetItem* previous);
  void watchItemChanged(QTableWidgetItem* item);
  void watchItemDoubleClicked(QTableWidgetItem* item);
  void updateScanValue();
  void updateScanUi();

  void setupAdditionalUi();
  void setupBizhawkUi();
  void connectUi();
  void setupScanTableContextMenuAndShortcuts();
  void attachScanResultShortcutsToTable(QTableWidget* table);
  void enableUi(bool enabled);
  void updateResults();
  void updateResultsValues();
  void updateBizhawkResults();
  void updateBizhawkResultsValues();
  void updateWatch();
  void updateWatchValues();

  void tryOpenAddressInMemoryEditor(VirtualMemoryAddress address);

  int getSelectedResultIndexFirst() const;
  int getSelectedResultIndexLast() const;
  int getSelectedWatchIndexFirst() const;
  int getSelectedWatchIndexLast() const;

  std::vector<u32> getSelectedScanResultRowsUniqueDescending() const;

  QTableWidgetItem* createValueItem(MemoryAccessSize size, u32 value, bool is_signed, bool editable) const;
  QTableWidgetItem* createValueItem(MemoryAccessSize size, u32 value, bool is_signed, bool editable,
                                    bool hex_display) const;
  QTableWidgetItem* createBizhawkValueItem(MemoryAccessSize size, u32 value, bool editable,
                                            MemoryWatchList::DisplayType display_type) const;

  void onMainTabChanged(int index);
  void bizhawkSearchClicked();
  void bizhawkNewClicked();
  void syncBizhawkScannerFromUi();
  MemoryWatchList::DisplayType getBizhawkDisplayType() const;
  bool readBizhawkCompareValue(u32* out_value) const;
  void populateBizhawkDisplayCombo();
  void applyBizhawkSpecificValueInputMask();
  void updateBizhawkStatsLabel();
  void freezeScanResultsForActiveTab();
  void unfreezeSelectedScanResultsForActiveTab();
  void unfreezeAllScanResultFreezes();
  void pokeSelectedScanResultsForActiveTab();
  void viewSelectedScanResultInMemoryEditor();
  void addSelectedScanResultsToRamWatch();
  void showFreezeFeedback(QTableWidget* table, int row_first, int row_last, int count);
  bool prepareBizhawkSearchOperatorAndValue();
  bool readBizhawkSpecificAddressValue(u32* out_value) const;
  bool bizhawkShouldSearchAgain() const;
  void runBizhawkInitialRamDump();
  void updateBizhawkControlStates();
  void onBizhawkScanTableContextMenuRequested(const QPoint& pos);
  void freezeSelectedBizhawkScanResults();
  void deleteSelectedBizhawkScanResults();
  void decorateScanResultRow(QTableWidget* table, int row, u32 address, MemoryAccessSize size_at_address) const;
  void refreshScanResultFreezeHighlights();
  void populateScanResultTableContextMenu(QMenu* menu, bool bizhawk_table);
  void removeResultFreezesForDuckRows(const std::vector<u32>& rows_unique_descending);
  void removeResultFreezesForBizhawkRows(const std::vector<u32>& rows_unique_descending);
  bool duckScanSelectionAllFrozen() const;
  bool bizhawkScanSelectionAllFrozen() const;
  void bizhawkAddSelectedToWatchClicked();
  int getSelectedBizhawkResultIndexFirst() const;
  int getSelectedBizhawkResultIndexLast() const;
  std::vector<u32> getSelectedBizhawkScanResultRowsUniqueDescending() const;
  void bizhawkScanCurrentItemChanged(QTableWidgetItem* current, QTableWidgetItem* previous);
  void bizhawkScanItemChanged(QTableWidgetItem* item);
  void bizhawkScanItemDoubleClicked(QTableWidgetItem* item);

  void setupIntegratedWatchTableExtensions();
  void onIntegratedWatchTableContextMenuRequested(const QPoint& pos);
  void integratedWatchEditSelection();
  void integratedWatchDuplicateSelection();
  void integratedWatchCopySelection();
  void integratedWatchPokeSelection();
  void integratedWatchAddBreakpointForSelection();
  void integratedWatchViewInMemoryEditor();

  std::string getWatchSavePath(bool saving);
  void saveWatches();
  void reloadWatches();
  void clearWatches();

  Ui::MemoryScannerWindow m_ui;

  MemoryScan m_scanner;
  MemoryScan m_bizhawk_scanner;
  MemoryWatchList m_watch;
  /// Freezes applied from the scan result tables only (not shown in the watch list).
  MemoryWatchList m_result_freezes;

  QTimer* m_update_timer = nullptr;
  std::string m_watch_save_filename;

  QButtonGroup* m_bizhawk_compare_mode_group = nullptr;
  QButtonGroup* m_bizhawk_range_group = nullptr;
  QButtonGroup* m_bizhawk_value_op_group = nullptr;
  QLineEdit* m_bizhawk_specific_value = nullptr;
  QLineEdit* m_bizhawk_specific_address = nullptr;
  QLineEdit* m_bizhawk_difference_of = nullptr;
  QLineEdit* m_bizhawk_different_by = nullptr;
  QComboBox* m_bizhawk_size = nullptr;
  QComboBox* m_bizhawk_display = nullptr;
  QPushButton* m_bizhawk_search = nullptr;
  QPushButton* m_bizhawk_add_watch = nullptr;
  QCheckBox* m_bizhawk_search_every_frame = nullptr;

  void syncBizhawkSearchEveryFrameAppearance();
};
