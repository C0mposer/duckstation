// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#pragma once

#include "core/memory_scanner.h"

#include <QtCore/QTimer>
#include <QtGui/QColor>
#include <QtWidgets/QWidget>

#include <optional>
#include <vector>

class QCheckBox;
class QCloseEvent;
class QLabel;
class QMenuBar;
class QPoint;
class QTableWidget;
class QToolBar;

class RamWatchWindow final : public QWidget
{
  Q_OBJECT

public:
  RamWatchWindow();
  ~RamWatchWindow() override;

  bool addWatch(std::string description, u32 address, MemoryAccessSize size, bool is_signed, bool freeze,
                MemoryWatchList::DisplayType display_type = MemoryWatchList::DisplayType::Hex,
                bool big_endian = false);
  bool saveCurrentFile();

  /// Re-applies row background colors for freeze highlighting (including freezes from other tools).
  void refreshFreezeRowBackgrounds();

  /// Watch entry editor dialog. When \a dialog_parent is null, the RAM Watch window is used as the parent.
  bool promptWatchEntry(MemoryWatchList::Entry* entry, const QString& title, bool address_and_notes_editable = true,
                        const QString& default_notes = {}, QWidget* dialog_parent = nullptr);

Q_SIGNALS:
  void closed();

protected:
  void closeEvent(QCloseEvent* event) override;
  bool eventFilter(QObject* object, QEvent* event) override;

private:
  enum Column : int
  {
    AddressColumn = 0,
    ValueColumn,
    PrevColumn,
    ChangesColumn,
    DiffColumn,
    TypeColumn,
    DomainColumn,
    NotesColumn,
    ColumnCount
  };

  void setupUi();
  void connectUi();
  void updateUi();
  void reloadTable();
  void updateValues();
  void updateWindowTitle();
  void updateStatusMessage(const QString& message = {});
  void updateOSDMessages();
  void clearOSDMessages();
  void updateChangeColumnVisibility();

  void onSystemStarted();
  void onSystemDestroyed();

  void newWatchFile();
  void openWatchFile();
  void appendWatchFile();
  void saveWatchFile();
  void saveWatchFileAs();
  void addManualAddress();
  void editSelection();
  void removeSelection();
  void duplicateSelection();
  void splitSelection();
  void pokeSelection();
  void freezeSelection();
  void unfreezeAll();
  void insertSeparator();
  void clearChangeCounts();
  void purgeDuplicateWatches();
  void moveSelectionUp();
  void moveSelectionDown();
  void moveSelectionTop();
  void moveSelectionBottom();
  void selectAllRows();
  void copySelection();
  void pasteSelection();
  void viewSelectionInMemoryEditor();
  void addBreakpointForSelection();
  void onContextMenuRequested(const QPoint& pos);
  void onHeaderSectionClicked(int logical_index);
  void onTableDoubleClicked();
  void openSelection();
  void setPreviousValueMode(MemoryWatchList::PreviousValueMode mode);
  void setShowChangesVisible(bool enabled);
  void setDisplayOnScreenEnabled(bool enabled);
  void setDoubleClickToPoke(bool enabled);

  bool promptSeparatorText(QString* text, const QString& title, const QString& initial_text = {}) const;

  std::vector<int> selectedRows() const;
  bool hasSelection() const;
  bool hasSelectedWatches() const;
  bool hasSelectedSeparatorsOnly() const;
  bool isSeparatorEntry(const MemoryWatchList::Entry& entry) const;
  bool isEntrySplittable(const MemoryWatchList::Entry& entry) const;
  bool canSelectionBeSplit() const;
  std::string makeSeparatorDescription(const QString& text) const;
  QString separatorTextFromDescription(const std::string& description) const;
  QString formatAddress(u32 address) const;
  QString formatValue(const MemoryWatchList::Entry& entry) const;
  QString formatDiff(const MemoryWatchList::Entry& entry) const;
  QString formatTypeCode(const MemoryWatchList::Entry& entry) const;
  QString formatDomain(const MemoryWatchList::Entry& entry) const;
  QString formatEntryDisplayString(const MemoryWatchList::Entry& entry) const;
  std::optional<u32> parseValueForDisplayType(const QString& text, const MemoryWatchList::Entry& entry) const;
  std::vector<MemoryWatchList::DisplayType> getValidDisplayTypes(MemoryAccessSize size) const;
  QString displayTypeToString(MemoryWatchList::DisplayType type) const;
  QColor backgroundColorForEntry(const MemoryWatchList::Entry& entry) const;
  void applyRowStyling(int row, const MemoryWatchList::Entry& entry) const;
  void reselectRows(const std::vector<int>& rows);

  bool checkDirtyBeforeDiscard();
  bool loadFromPath(const std::string& path, bool append);
  bool saveToPath(const std::string& path);
  std::string getAutoloadPath() const;

  static u32 maskValueForSize(u32 value, MemoryAccessSize size);
  static s64 diffValue(u32 lhs, u32 rhs);
  static std::optional<MemoryAccessSize> splitChildSize(MemoryAccessSize size);

  MemoryWatchList m_watch;
  QTimer m_update_timer;

  QTableWidget* m_watch_table = nullptr;
  QMenuBar* m_menu_bar = nullptr;
  QToolBar* m_tool_bar = nullptr;
  QLabel* m_watch_count_label = nullptr;
  QLabel* m_status_label = nullptr;
  QCheckBox* m_autoload_checkbox = nullptr;

  std::string m_current_path;
  std::string m_game_autoload_filename;
  QString m_last_status_message;
  MemoryWatchList::PreviousValueMode m_previous_value_mode = MemoryWatchList::PreviousValueMode::LastFrame;
  int m_sorted_column = -1;
  bool m_sort_reverse = false;
  bool m_show_changes = false;
  bool m_display_on_screen = false;
  bool m_double_click_to_poke = true;
  int m_last_osd_row_count = 0;
  std::vector<int> m_row_heights;
  int m_resizing_row = -1;
  int m_resize_start_y = 0;
  int m_resize_initial_height = 0;
};
