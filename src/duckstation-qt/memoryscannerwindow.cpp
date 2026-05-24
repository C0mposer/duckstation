// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "memoryscannerwindow.h"
#include "mainwindow.h"
#include "memoryeditorwindow.h"
#include "ramwatchwindow.h"
#include "qthost.h"
#include "qtutils.h"

#include "core/bus.h"
#include "core/cpu_core.h"
#include "core/settings.h"
#include "core/system.h"

#include "util/imgui_manager.h"
#include "util/translation.h"

#include "common/assert.h"
#include "common/bitutils.h"
#include "common/error.h"
#include "common/file_system.h"
#include "common/path.h"
#include "common/string_util.h"

#include <QtCore/QCoreApplication>
#include <QtCore/QRegularExpression>
#include <QtCore/QSignalBlocker>
#include <QtCore/QTimer>
#include <QtGui/QColor>
#include <QtGui/QPalette>
#include <QtGui/QDoubleValidator>
#include <QtGui/QKeySequence>
#include <QtGui/QRegularExpressionValidator>
#include <QtGui/QShortcut>
#include <QtGui/QClipboard>
#include <QtWidgets/QApplication>
#include <QtWidgets/QButtonGroup>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QGridLayout>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMenu>
#include <QtWidgets/QRadioButton>
#include <QtWidgets/QStyledItemDelegate>
#include <QtWidgets/QTabWidget>
#include <QtWidgets/QTreeWidgetItemIterator>
#include <QtWidgets/QVBoxLayout>
#include <bit>
#include <algorithm>
#include <array>
#include <functional>
#include <iterator>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "moc_memoryscannerwindow.cpp"

using namespace Qt::StringLiterals;

namespace {

std::optional<u32> FindWatchListIndexForAddressAndSize(const MemoryWatchList& watch, u32 address, MemoryAccessSize size)
{
  const MemoryWatchList::EntryVector entries = watch.GetEntries();
  for (u32 i = 0; i < static_cast<u32>(entries.size()); i++)
  {
    if (entries[i].address == address && entries[i].size == size)
      return i;
  }

  return std::nullopt;
}

/// Per-cell flag so the scan table delegate can blend selection with the freeze tint.
constexpr int ScanResultFrozenItemRole = Qt::UserRole + 15;

static QColor BlendFreezeWithSelection(const QColor& freeze, const QColor& selection, float selection_weight)
{
  const float t = std::clamp(selection_weight, 0.0f, 1.0f);
  const float inv = 1.0f - t;
  const auto ch = [t, inv](const int sel, const int frz) {
    return qBound(0, static_cast<int>(std::lround(sel * t + frz * inv)), 255);
  };
  return QColor(ch(selection.red(), freeze.red()), ch(selection.green(), freeze.green()),
                 ch(selection.blue(), freeze.blue()));
}

static u32 ByteCountForAccessSize(MemoryAccessSize size)
{
  switch (size)
  {
    case MemoryAccessSize::Byte:
      return 1;
    case MemoryAccessSize::HalfWord:
      return 2;
    case MemoryAccessSize::Word:
    default:
      return 4;
  }
}

class ScanResultTableDelegate final : public QStyledItemDelegate
{
public:
  using QStyledItemDelegate::QStyledItemDelegate;

  void paint(QPainter* painter, const QStyleOptionViewItem& option, const QModelIndex& index) const override
  {
    QStyleOptionViewItem opt = option;
    initStyleOption(&opt, index);

    const bool frozen = index.data(ScanResultFrozenItemRole).toBool();
    if (frozen && (opt.state & QStyle::State_Selected))
    {
      const QColor frozen_bg = QtHost::IsDarkApplicationTheme() ? QColor(35, 60, 100) : QColor(210, 228, 255);
      QPalette::ColorGroup cg = QPalette::Active;
      if (!(opt.state & QStyle::State_Enabled))
        cg = QPalette::Disabled;
      else if (!(opt.state & QStyle::State_Active))
        cg = QPalette::Inactive;

      const QColor hl = opt.palette.color(cg, QPalette::Highlight);
      const QColor blended = BlendFreezeWithSelection(frozen_bg, hl, 0.42f);
      opt.palette.setColor(cg, QPalette::Highlight, blended);
    }

    QStyledItemDelegate::paint(painter, opt, index);
  }
};

} // namespace

static constexpr std::array<const char*, 6> s_size_strings = {
  {TRANSLATE_NOOP("MemoryScannerWindow", "Byte"), TRANSLATE_NOOP("MemoryScannerWindow", "Halfword"),
   TRANSLATE_NOOP("MemoryScannerWindow", "Word"), TRANSLATE_NOOP("MemoryScannerWindow", "Signed Byte"),
   TRANSLATE_NOOP("MemoryScannerWindow", "Signed Halfword"), TRANSLATE_NOOP("MemoryScannerWindow", "Signed Word")}};

static QString formatHexValue(u32 value, MemoryAccessSize size)
{
  const u32 width = (2u << static_cast<u32>(size));
  return QStringLiteral("0x%1").arg(static_cast<uint>(value), width, 16, QChar('0'));
}

static std::optional<PhysicalMemoryAddress> parseHexAddressText(const QString& value)
{
  QString trimmed = value.trimmed();
  if (trimmed.startsWith("0x"_L1, Qt::CaseInsensitive))
    trimmed = trimmed.mid(2);
  if (trimmed.isEmpty())
    return std::nullopt;

  bool ok = false;
  const uint address = trimmed.toUInt(&ok, 16);
  if (!ok)
    return std::nullopt;

  return static_cast<PhysicalMemoryAddress>(address);
}

static QString formatHexAndDecValue(u32 value, MemoryAccessSize size, bool is_signed)
{
  const u32 width = (2u << static_cast<u32>(size));
  if (is_signed)
  {
    u32 value_raw = value;
    if (size == MemoryAccessSize::Byte)
      value_raw &= 0xFF;
    else if (size == MemoryAccessSize::HalfWord)
      value_raw &= 0xFFFF;
    return QStringLiteral("%1 (0x%2)")
      .arg(static_cast<int>(value))
      .arg(static_cast<u32>(value_raw), width, 16, QChar('0'));
  }
  else
  {
    return QStringLiteral("0x%1 (%2)")
      .arg(static_cast<u32>(value), width, 16, QChar('0'))
      .arg(static_cast<uint>(value));
  }
}

static QString formatValue(u32 value, bool is_signed)
{
  if (is_signed)
    return QString::number(static_cast<int>(value));
  else
    return QString::number(static_cast<uint>(value));
}

static u32 maskValueForBizhawkSize(u32 value, MemoryAccessSize size)
{
  switch (size)
  {
    case MemoryAccessSize::Byte:
      return value & 0xFFu;
    case MemoryAccessSize::HalfWord:
      return value & 0xFFFFu;
    case MemoryAccessSize::Word:
    default:
      return value;
  }
}

static QString formatBizhawkCell(u32 value, MemoryAccessSize size, MemoryWatchList::DisplayType display_type)
{
  const u32 v = maskValueForBizhawkSize(value, size);
  switch (display_type)
  {
    case MemoryWatchList::DisplayType::Hex:
    {
      const int width = (size == MemoryAccessSize::Byte) ? 2 : ((size == MemoryAccessSize::HalfWord) ? 4 : 8);
      const QString digits = QStringLiteral("%1").arg(v, width, 16, QChar('0')).toUpper();
      return QStringLiteral("0x%1").arg(digits);
    }

    case MemoryWatchList::DisplayType::Signed:
      if (size == MemoryAccessSize::Byte)
        return QString::number(static_cast<qint8>(Truncate8(v)));
      if (size == MemoryAccessSize::HalfWord)
        return QString::number(static_cast<qint16>(Truncate16(v)));
      return QString::number(static_cast<qint32>(v));

    case MemoryWatchList::DisplayType::Unsigned:
      return QString::number(v);

    case MemoryWatchList::DisplayType::Binary:
    {
      QString binary = QString::number(v, 2).rightJustified(
        (size == MemoryAccessSize::Byte) ? 8 : ((size == MemoryAccessSize::HalfWord) ? 16 : 32), QChar('0'));
      for (qsizetype i = binary.size() - 4; i > 0; i -= 4)
        binary.insert(i, QLatin1Char(' '));
      return binary;
    }

    case MemoryWatchList::DisplayType::Float:
      return QString::number(std::bit_cast<float>(v));

    case MemoryWatchList::DisplayType::Fixed12_4:
      return QString::number(static_cast<double>(static_cast<qint16>(Truncate16(v))) / 16.0, 'f', 4);

    case MemoryWatchList::DisplayType::Fixed20_12:
      return QString::number(static_cast<double>(static_cast<qint32>(v)) / 4096.0, 'f', 6);

    case MemoryWatchList::DisplayType::Fixed16_16:
    default:
      return QString::number(static_cast<double>(static_cast<qint32>(v)) / 65536.0, 'f', 6);
  }
}

static std::optional<u32> parseBizhawkSearchText(const QString& text, MemoryAccessSize size,
                                                 MemoryWatchList::DisplayType display_type)
{
  const QString trimmed = text.trimmed();
  const std::string value_text = trimmed.toStdString();
  switch (display_type)
  {
    case MemoryWatchList::DisplayType::Hex:
    {
      std::string digits = value_text;
      if (StringUtil::StartsWithNoCase(digits, "0x"))
        digits.erase(0, 2);
      const std::optional<u32> parsed = StringUtil::FromChars<u32>(digits, 16);
      return parsed.has_value() ? std::optional<u32>(maskValueForBizhawkSize(parsed.value(), size)) : std::nullopt;
    }

    case MemoryWatchList::DisplayType::Unsigned:
    {
      const std::optional<u32> parsed = StringUtil::FromChars<u32>(value_text, 10);
      return parsed.has_value() ? std::optional<u32>(maskValueForBizhawkSize(parsed.value(), size)) : std::nullopt;
    }

    case MemoryWatchList::DisplayType::Signed:
    {
      const std::optional<s32> parsed = StringUtil::FromChars<s32>(value_text);
      return parsed.has_value() ?
               std::optional<u32>(maskValueForBizhawkSize(static_cast<u32>(parsed.value()), size)) :
               std::nullopt;
    }

    case MemoryWatchList::DisplayType::Binary:
    {
      std::string digits = value_text;
      if (StringUtil::StartsWithNoCase(digits, "0b"))
        digits.erase(0, 2);
      digits.erase(std::remove(digits.begin(), digits.end(), ' '), digits.end());
      const std::optional<u32> parsed = StringUtil::FromChars<u32>(digits, 2);
      return parsed.has_value() ? std::optional<u32>(maskValueForBizhawkSize(parsed.value(), size)) : std::nullopt;
    }

    case MemoryWatchList::DisplayType::Float:
    {
      bool ok = false;
      const float parsed = trimmed.toFloat(&ok);
      return ok ? std::optional<u32>(std::bit_cast<u32>(parsed)) : std::nullopt;
    }

    case MemoryWatchList::DisplayType::Fixed12_4:
    {
      bool ok = false;
      const double parsed = trimmed.toDouble(&ok);
      return ok ? std::optional<u32>(
                      maskValueForBizhawkSize(static_cast<u32>(static_cast<qint32>(parsed * 16.0)), size)) :
                  std::nullopt;
    }

    case MemoryWatchList::DisplayType::Fixed20_12:
    {
      bool ok = false;
      const double parsed = trimmed.toDouble(&ok);
      return ok ? std::optional<u32>(
                      maskValueForBizhawkSize(static_cast<u32>(static_cast<qint32>(parsed * 4096.0)), size)) :
                  std::nullopt;
    }

    case MemoryWatchList::DisplayType::Fixed16_16:
    default:
    {
      bool ok = false;
      const double parsed = trimmed.toDouble(&ok);
      return ok ? std::optional<u32>(
                      maskValueForBizhawkSize(static_cast<u32>(static_cast<qint32>(parsed * 65536.0)), size)) :
                  std::nullopt;
    }
  }
}

static std::vector<MemoryWatchList::DisplayType> validBizhawkDisplayTypes(MemoryAccessSize size)
{
  switch (size)
  {
    case MemoryAccessSize::Byte:
      return {MemoryWatchList::DisplayType::Unsigned, MemoryWatchList::DisplayType::Signed,
              MemoryWatchList::DisplayType::Hex, MemoryWatchList::DisplayType::Binary};

    case MemoryAccessSize::HalfWord:
      return {MemoryWatchList::DisplayType::Unsigned, MemoryWatchList::DisplayType::Signed,
              MemoryWatchList::DisplayType::Hex, MemoryWatchList::DisplayType::Binary,
              MemoryWatchList::DisplayType::Fixed12_4};

    case MemoryAccessSize::Word:
    default:
      return {MemoryWatchList::DisplayType::Unsigned, MemoryWatchList::DisplayType::Signed,
              MemoryWatchList::DisplayType::Hex, MemoryWatchList::DisplayType::Binary,
              MemoryWatchList::DisplayType::Fixed20_12, MemoryWatchList::DisplayType::Fixed16_16,
              MemoryWatchList::DisplayType::Float};
  }
}

static QColor IntegratedWatchRowBackground(const MemoryWatchList::Entry& entry)
{
  if (entry.freeze || MemoryWatchList::IsAnyRegisteredFrozenMemoryTouchingAddressRange(entry.address, entry.size))
  {
    return QtHost::IsDarkApplicationTheme() ? QColor(35, 60, 100) : QColor(224, 255, 255);
  }
  return {};
}

static QString displayTypeLabel(MemoryWatchList::DisplayType type)
{
  switch (type)
  {
    case MemoryWatchList::DisplayType::Hex:
      return QCoreApplication::translate("MemoryScannerWindow", "Hex");
    case MemoryWatchList::DisplayType::Signed:
      return QCoreApplication::translate("MemoryScannerWindow", "Signed");
    case MemoryWatchList::DisplayType::Unsigned:
      return QCoreApplication::translate("MemoryScannerWindow", "Unsigned");
    case MemoryWatchList::DisplayType::Binary:
      return QCoreApplication::translate("MemoryScannerWindow", "Binary");
    case MemoryWatchList::DisplayType::Float:
      return QCoreApplication::translate("MemoryScannerWindow", "Float");
    case MemoryWatchList::DisplayType::Fixed12_4:
      return QCoreApplication::translate("MemoryScannerWindow", "Fixed Point 12.4");
    case MemoryWatchList::DisplayType::Fixed20_12:
      return QCoreApplication::translate("MemoryScannerWindow", "Fixed Point 20.12");
    case MemoryWatchList::DisplayType::Fixed16_16:
    default:
      return QCoreApplication::translate("MemoryScannerWindow", "Fixed Point 16.16");
  }
}

MemoryScannerWindow::MemoryScannerWindow() : QWidget()
{
  m_ui.setupUi(this);
  setupAdditionalUi();
  connectUi();

  m_ui.cheatEngineAddress->setText(tr("Address of RAM for HxD Usage: 0x%1")
                                     .arg(reinterpret_cast<qulonglong>(Bus::g_unprotected_ram), 16, 16, QChar('0')));
  m_watch.RegisterForFrameEndFreezeWrites();
  m_result_freezes.RegisterForFrameEndFreezeWrites();
}

MemoryScannerWindow::~MemoryScannerWindow() = default;

void MemoryScannerWindow::setupAdditionalUi()
{
  QtUtils::SetColumnWidthsForTableView(m_ui.scanTable, {-1, 100, 100, 100});
  QtUtils::SetColumnWidthsForTableView(m_ui.watchTable, {-1, 100, 100, 150, 40});

  m_ui.scanTable->setContextMenuPolicy(Qt::CustomContextMenu);

  setupBizhawkUi();

  m_ui.scanTable->setItemDelegate(new ScanResultTableDelegate(m_ui.scanTable));
  m_ui.bizhawkScanTable->setItemDelegate(new ScanResultTableDelegate(m_ui.bizhawkScanTable));

  for (QTableWidget* const table : {m_ui.scanTable, m_ui.bizhawkScanTable, m_ui.watchTable})
    table->setWordWrap(false);
}

void MemoryScannerWindow::connectUi()
{
  m_ui.scanStartAddress->setText(formatHexValue(m_scanner.GetStartAddress(), MemoryAccessSize::Word));
  m_ui.scanEndAddress->setText(formatHexValue(m_scanner.GetEndAddress(), MemoryAccessSize::Word));
  m_ui.scanOperator->setCurrentIndex(static_cast<int>(m_scanner.GetOperator()));
  m_ui.scanSize->setCurrentIndex(static_cast<int>(m_scanner.GetSize()));

  connect(m_ui.scanValue, &QLineEdit::textChanged, this, &MemoryScannerWindow::updateScanValue);
  connect(m_ui.scanValueBase, QOverload<int>::of(&QComboBox::currentIndexChanged),
          [this](int index) { updateScanValue(); });
  connect(m_ui.scanSize, QOverload<int>::of(&QComboBox::currentIndexChanged), [this](int index) {
    m_scanner.SetSize(static_cast<MemoryAccessSize>(index));
    m_scanner.ResetSearch();
    updateResults();
  });
  connect(m_ui.scanValueSigned, QOverload<int>::of(&QComboBox::currentIndexChanged), [this](int index) {
    m_scanner.SetValueSigned(index == 0);
    m_scanner.ResetSearch();
    updateResults();
  });
  connect(m_ui.scanOperator, QOverload<int>::of(&QComboBox::currentIndexChanged),
          [this](int index) { m_scanner.SetOperator(static_cast<MemoryScan::Operator>(index)); });
  connect(m_ui.scanStartAddress, &QLineEdit::textChanged, [this](const QString& value) {
    if (const std::optional<PhysicalMemoryAddress> address = parseHexAddressText(value))
      m_scanner.SetStartAddress(*address);
  });
  connect(m_ui.scanEndAddress, &QLineEdit::textChanged, [this](const QString& value) {
    if (const std::optional<PhysicalMemoryAddress> address = parseHexAddressText(value))
      m_scanner.SetEndAddress(*address);
  });
  connect(m_ui.scanPresetRange, QOverload<int>::of(&QComboBox::currentIndexChanged), [this](int index) {
    if (index == 0)
    {
      m_ui.scanStartAddress->setText(formatHexValue(0, MemoryAccessSize::Word));
      m_ui.scanEndAddress->setText(formatHexValue(Bus::g_ram_size, MemoryAccessSize::Word));
    }
    else if (index == 1)
    {
      m_ui.scanStartAddress->setText(formatHexValue(CPU::SCRATCHPAD_ADDR, MemoryAccessSize::Word));
      m_ui.scanEndAddress->setText(formatHexValue(CPU::SCRATCHPAD_ADDR + CPU::SCRATCHPAD_SIZE, MemoryAccessSize::Word));
    }
    else
    {
      m_ui.scanStartAddress->setText(formatHexValue(Bus::BIOS_BASE, MemoryAccessSize::Word));
      m_ui.scanEndAddress->setText(formatHexValue(Bus::BIOS_BASE + Bus::BIOS_SIZE, MemoryAccessSize::Word));
    }
  });
  connect(m_ui.scanNewSearch, &QPushButton::clicked, this, &MemoryScannerWindow::newSearchClicked);
  connect(m_ui.scanSearchAgain, &QPushButton::clicked, this, &MemoryScannerWindow::searchAgainClicked);
  connect(m_ui.scanResetSearch, &QPushButton::clicked, this, &MemoryScannerWindow::resetSearchClicked);
  connect(m_ui.scanAddWatch, &QPushButton::clicked, this, &MemoryScannerWindow::addToWatchClicked);
  connect(m_ui.scanAddManualAddress, &QPushButton::clicked, this, &MemoryScannerWindow::addManualWatchAddressClicked);
  connect(m_ui.scanFreezeWatch, &QPushButton::clicked, this, &MemoryScannerWindow::freezeWatchClicked);
  connect(m_ui.scanRemoveWatch, &QPushButton::clicked, this, &MemoryScannerWindow::removeWatchClicked);
  connect(m_ui.scanTable, &QTableWidget::currentItemChanged, this, &MemoryScannerWindow::scanCurrentItemChanged);
  connect(m_ui.scanTable, &QTableWidget::itemChanged, this, &MemoryScannerWindow::scanItemChanged);
  connect(m_ui.scanTable, &QTableWidget::itemDoubleClicked, this, &MemoryScannerWindow::scanItemDoubleClicked);
  connect(m_ui.watchTable, &QTableWidget::currentItemChanged, this, &MemoryScannerWindow::watchCurrentItemChanged);
  connect(m_ui.watchTable, &QTableWidget::itemChanged, this, &MemoryScannerWindow::watchItemChanged);
  connect(m_ui.watchTable, &QTableWidget::itemDoubleClicked, this, &MemoryScannerWindow::watchItemDoubleClicked);
  connect(m_ui.showIntegratedRamWatchCheckBox, &QCheckBox::toggled, this, [this](bool checked) {
    m_ui.integratedRamWatchPanel->setVisible(checked);
  });
  m_ui.integratedRamWatchPanel->setVisible(m_ui.showIntegratedRamWatchCheckBox->isChecked());

  m_update_timer = new QTimer(this);
  connect(m_update_timer, &QTimer::timeout, this, &MemoryScannerWindow::updateScanUi);

  connect(g_core_thread, &CoreThread::systemStarted, this, &MemoryScannerWindow::onSystemStarted);
  connect(g_core_thread, &CoreThread::systemDestroyed, this, &MemoryScannerWindow::onSystemDestroyed);

  if (QtHost::IsSystemValid())
    onSystemStarted();
  else
    enableUi(false);

  connect(m_ui.mainTabWidget, &QTabWidget::currentChanged, this, &MemoryScannerWindow::onMainTabChanged);
  connect(m_ui.bizhawkNewSearchButton, &QPushButton::clicked, this, &MemoryScannerWindow::bizhawkNewClicked);
  if (m_bizhawk_compare_mode_group)
  {
    connect(m_bizhawk_compare_mode_group, &QButtonGroup::idClicked, this,
            [this](int) { updateBizhawkControlStates(); });
    connect(m_bizhawk_value_op_group, &QButtonGroup::idClicked, this,
            [this](int) { updateBizhawkControlStates(); });
  }

  setupScanTableContextMenuAndShortcuts();
  setupIntegratedWatchTableExtensions();
}

void MemoryScannerWindow::enableUi(bool enabled)
{
  const bool has_results = (m_scanner.GetResultCount() > 0);

  m_ui.mainTabWidget->setEnabled(enabled);
  m_ui.scanValue->setEnabled(enabled);
  m_ui.scanValueBase->setEnabled(enabled);
  m_ui.scanValueSigned->setEnabled(enabled);
  m_ui.scanSize->setEnabled(enabled);
  m_ui.scanOperator->setEnabled(enabled);
  m_ui.scanStartAddress->setEnabled(enabled);
  m_ui.scanEndAddress->setEnabled(enabled);
  m_ui.scanPresetRange->setEnabled(enabled);
  m_ui.scanResultCount->setEnabled(enabled);
  m_ui.scanNewSearch->setEnabled(enabled);
  m_ui.scanSearchAgain->setEnabled(enabled && has_results);
  m_ui.scanResetSearch->setEnabled(enabled && has_results);
  m_ui.scanAddWatch->setEnabled(enabled && !m_ui.scanTable->selectedItems().empty());
  m_ui.watchTable->setEnabled(enabled);
  m_ui.scanAddManualAddress->setEnabled(enabled);
  m_ui.scanFreezeWatch->setEnabled(enabled && !m_ui.watchTable->selectedItems().empty());
  m_ui.scanRemoveWatch->setEnabled(enabled && !m_ui.watchTable->selectedItems().empty());

  m_ui.bizhawkScanTable->setEnabled(enabled);
  if (m_bizhawk_search)
    m_bizhawk_search->setEnabled(enabled);
  if (m_bizhawk_search_every_frame)
    m_bizhawk_search_every_frame->setEnabled(enabled);
  if (m_bizhawk_add_watch)
    m_bizhawk_add_watch->setEnabled(enabled && !m_ui.bizhawkScanTable->selectedItems().empty());
  if (m_ui.bizhawkControlsHost)
    m_ui.bizhawkControlsHost->setEnabled(enabled);
  m_ui.bizhawkNewSearchButton->setEnabled(enabled);
  updateBizhawkControlStates();
}

void MemoryScannerWindow::closeEvent(QCloseEvent* event)
{
  QtUtils::SaveWindowGeometry(this);
  QWidget::closeEvent(event);
  emit closed();
}

int MemoryScannerWindow::getSelectedResultIndexFirst() const
{
  QList<QTableWidgetSelectionRange> sel = m_ui.scanTable->selectedRanges();
  if (sel.isEmpty())
    return -1;

  return sel.front().topRow();
}

int MemoryScannerWindow::getSelectedResultIndexLast() const
{
  QList<QTableWidgetSelectionRange> sel = m_ui.scanTable->selectedRanges();
  if (sel.isEmpty())
    return -1;

  return sel.front().bottomRow();
}

int MemoryScannerWindow::getSelectedWatchIndexFirst() const
{
  QList<QTableWidgetSelectionRange> sel = m_ui.watchTable->selectedRanges();
  if (sel.isEmpty())
    return -1;

  return sel.front().topRow();
}

int MemoryScannerWindow::getSelectedWatchIndexLast() const
{
  QList<QTableWidgetSelectionRange> sel = m_ui.watchTable->selectedRanges();
  if (sel.isEmpty())
    return -1;

  return sel.front().bottomRow();
}

std::vector<u32> MemoryScannerWindow::getSelectedScanResultRowsUniqueDescending() const
{
  std::vector<u32> rows;
  for (const QTableWidgetSelectionRange& range : m_ui.scanTable->selectedRanges())
  {
    for (int r = range.topRow(); r <= range.bottomRow(); ++r)
    {
      if (r >= 0 && static_cast<u32>(r) < m_scanner.GetResultCount())
        rows.push_back(static_cast<u32>(r));
    }
  }

  std::sort(rows.begin(), rows.end());
  rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
  std::sort(rows.begin(), rows.end(), std::greater<u32>());
  return rows;
}

void MemoryScannerWindow::setupScanTableContextMenuAndShortcuts()
{
  connect(m_ui.scanTable, &QWidget::customContextMenuRequested, this,
          &MemoryScannerWindow::onScanTableContextMenuRequested);

  // Scope hotkeys to each results table so they do not fight with the integrated watch table (same window, same keys).
  attachScanResultShortcutsToTable(m_ui.scanTable);
  attachScanResultShortcutsToTable(m_ui.bizhawkScanTable);
}

void MemoryScannerWindow::attachScanResultShortcutsToTable(QTableWidget* table)
{
  if (!table)
    return;

  const Qt::ShortcutContext ctx = Qt::WidgetWithChildrenShortcut;

  {
    auto* const sc = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_F), table);
    sc->setContext(ctx);
    connect(sc, &QShortcut::activated, this, &MemoryScannerWindow::freezeScanResultsForActiveTab);
  }
  {
    auto* const sc = new QShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_U), table);
    sc->setContext(ctx);
    connect(sc, &QShortcut::activated, this, &MemoryScannerWindow::unfreezeSelectedScanResultsForActiveTab);
  }
  {
    auto* const sc = new QShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_F), table);
    sc->setContext(ctx);
    connect(sc, &QShortcut::activated, this, &MemoryScannerWindow::unfreezeAllScanResultFreezes);
  }
  {
    auto* const sc = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_P), table);
    sc->setContext(ctx);
    connect(sc, &QShortcut::activated, this, &MemoryScannerWindow::pokeSelectedScanResultsForActiveTab);
  }
  {
    auto* const sc = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_W), table);
    sc->setContext(ctx);
    connect(sc, &QShortcut::activated, this, &MemoryScannerWindow::addSelectedScanResultsToRamWatch);
  }
  {
    auto* const sc = new QShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_M), table);
    sc->setContext(ctx);
    connect(sc, &QShortcut::activated, this, &MemoryScannerWindow::viewSelectedScanResultInMemoryEditor);
  }

  auto* const delete_shortcut = new QShortcut(QKeySequence(Qt::Key_Delete), table);
  delete_shortcut->setContext(ctx);
  connect(delete_shortcut, &QShortcut::activated, this, [this]() {
    if (m_ui.mainTabWidget->currentIndex() == 0)
      deleteSelectedBizhawkScanResults();
    else
      deleteSelectedScanResults();
  });
}

void MemoryScannerWindow::onScanTableContextMenuRequested(const QPoint& pos)
{
  if (m_scanner.GetResultCount() == 0 || m_ui.scanTable->rowCount() == 0)
    return;

  QMenu* const menu = QtUtils::NewPopupMenu(this);
  populateScanResultTableContextMenu(menu, false);
  menu->popup(m_ui.scanTable->viewport()->mapToGlobal(pos));
}

void MemoryScannerWindow::freezeSelectedScanResults()
{
  const int indexFirst = getSelectedResultIndexFirst();
  if (indexFirst < 0)
    return;

  const int indexLast = getSelectedResultIndexLast();
  const MemoryWatchList::DisplayType display_type =
    m_scanner.GetValueSigned() ? MemoryWatchList::DisplayType::Signed : MemoryWatchList::DisplayType::Unsigned;

  const bool all_frozen = duckScanSelectionAllFrozen();
  if (all_frozen)
  {
    for (int index = indexFirst; index <= indexLast; index++)
    {
      const MemoryScan::Result& res = m_scanner.GetResults()[static_cast<u32>(index)];
      if (const std::optional<u32> entry_index =
            FindWatchListIndexForAddressAndSize(m_result_freezes, res.address, m_scanner.GetSize()))
        m_result_freezes.RemoveEntry(entry_index.value());
    }
  }
  else
  {
    for (int index = indexFirst; index <= indexLast; index++)
    {
      const MemoryScan::Result& res = m_scanner.GetResults()[static_cast<u32>(index)];

      if (!m_result_freezes.AddEntry({}, res.address, m_scanner.GetSize(), m_scanner.GetValueSigned(), true, display_type))
      {
        if (const std::optional<u32> entry_index =
              FindWatchListIndexForAddressAndSize(m_result_freezes, res.address, m_scanner.GetSize()))
          m_result_freezes.SetEntryFreeze(entry_index.value(), true);
      }
    }
  }

  m_result_freezes.UpdateValues();
  refreshScanResultFreezeHighlights();
  showFreezeFeedback(m_ui.scanTable, indexFirst, indexLast, indexLast - indexFirst + 1);
  if (g_main_window)
    g_main_window->refreshGlobalMemoryFreezeDecorations();
}

void MemoryScannerWindow::deleteSelectedScanResults()
{
  const std::vector<u32> rows = getSelectedScanResultRowsUniqueDescending();
  if (rows.empty())
    return;

  removeResultFreezesForDuckRows(rows);

  for (const u32 row : rows)
    m_scanner.RemoveResult(row);

  updateResults();
}

void MemoryScannerWindow::onSystemStarted()
{
  if (!m_update_timer->isActive())
    m_update_timer->start(SCAN_INTERVAL);

  enableUi(true);

  // this is a bit yuck, but the title is cleared by the time that onSystemDestroyed() is called,
  // which means we can't generate it there to save...
  m_watch_save_filename = QStringLiteral("%1.ini").arg(QtHost::GetCurrentGameTitle()).toStdString();
  Path::SanitizeFileName(&m_watch_save_filename);

  reloadWatches();
  runBizhawkInitialRamDump();
}

void MemoryScannerWindow::onSystemDestroyed()
{
  if (m_update_timer->isActive())
    m_update_timer->stop();

  if (m_bizhawk_search_every_frame)
  {
    m_bizhawk_search_every_frame->setChecked(false);
    syncBizhawkSearchEveryFrameAppearance();
  }

  m_bizhawk_scanner.ResetSearch();
  updateBizhawkResults();

  clearWatches();
  m_result_freezes.ClearEntries();
  m_watch_save_filename = {};

  enableUi(false);
}

void MemoryScannerWindow::newSearchClicked()
{
  // swap back to any value if we're set to changed value
  if (m_ui.scanOperator->currentIndex() == static_cast<int>(MemoryScan::Operator::NotEqualLast))
    m_ui.scanOperator->setCurrentIndex(static_cast<int>(MemoryScan::Operator::Any));

  m_scanner.Search();
  updateResults();

  // swap to changed value if we're set to any value
  if (m_ui.scanOperator->currentIndex() == static_cast<int>(MemoryScan::Operator::Any))
    m_ui.scanOperator->setCurrentIndex(static_cast<int>(MemoryScan::Operator::NotEqualLast));
}

void MemoryScannerWindow::searchAgainClicked()
{
  m_scanner.SearchAgain();
  updateResults();
}

void MemoryScannerWindow::resetSearchClicked()
{
  m_scanner.ResetSearch();
  updateResults();

  // swap back to any value if we're set to changed value
  if (m_ui.scanOperator->currentIndex() == static_cast<int>(MemoryScan::Operator::NotEqualLast))
    m_ui.scanOperator->setCurrentIndex(static_cast<int>(MemoryScan::Operator::Any));
}

void MemoryScannerWindow::addToWatchClicked()
{
  const int indexFirst = getSelectedResultIndexFirst();
  const int indexLast = getSelectedResultIndexLast();
  if (indexFirst < 0)
    return;

  for (int index = indexFirst; index <= indexLast; index++)
  {
    const MemoryScan::Result& res = m_scanner.GetResults()[static_cast<u32>(index)];
    const MemoryWatchList::DisplayType display_type =
      m_scanner.GetValueSigned() ? MemoryWatchList::DisplayType::Signed : MemoryWatchList::DisplayType::Unsigned;
    if (RamWatchWindow* const ram_watch = g_main_window->getRamWatchWindow())
      ram_watch->addWatch({}, res.address, m_scanner.GetSize(), m_scanner.GetValueSigned(), false, display_type);
    m_watch.AddEntry({}, res.address, m_scanner.GetSize(), m_scanner.GetValueSigned(), false, display_type);
    updateWatch();
  }
}

void MemoryScannerWindow::addManualWatchAddressClicked()
{
  std::optional<unsigned> address = QtUtils::PromptForAddress(this, windowTitle(), tr("Enter manual address:"), false);
  if (!address.has_value())
    return;

  QStringList items;
  for (const char* title : s_size_strings)
    items.append(tr(title));

  bool ok = false;
  const QString selected_item =
    QInputDialog::getItem(this, windowTitle(), tr("Select data size:"), items, 0, false, &ok);
  const qsizetype index = items.indexOf(selected_item);
  if (index < 0 || !ok)
    return;

  if (index == 1 || index == 4)
    address.value() &= 0xFFFFFFFE;
  else if (index == 2 || index == 5)
    address.value() &= 0xFFFFFFFC;

  const MemoryAccessSize size = static_cast<MemoryAccessSize>(index % 3);
  const MemoryWatchList::DisplayType display_type =
    (index > 3) ? MemoryWatchList::DisplayType::Signed : MemoryWatchList::DisplayType::Unsigned;
  if (RamWatchWindow* const ram_watch = g_main_window->getRamWatchWindow())
    ram_watch->addWatch({}, address.value(), size, (index > 3), false, display_type);
  m_watch.AddEntry({}, address.value(), size, (index > 3), false, display_type);
  updateWatch();
}

void MemoryScannerWindow::freezeWatchClicked()
{
  const int indexFirst = getSelectedWatchIndexFirst();
  const int indexLast = getSelectedWatchIndexLast();
  if (indexFirst < 0)
    return;

  const bool freeze = m_watch.GetEntryFreeze(indexFirst);

  for (int index = indexLast; index >= indexFirst; index--)
    m_watch.SetEntryFreeze(static_cast<u32>(index), !freeze);

  updateWatch();
  if (g_main_window)
    g_main_window->refreshGlobalMemoryFreezeDecorations();
}

void MemoryScannerWindow::removeWatchClicked()
{
  const int indexFirst = getSelectedWatchIndexFirst();
  const int indexLast = getSelectedWatchIndexLast();
  if (indexFirst < 0)
    return;

  for (int index = indexLast; index >= indexFirst; index--)
  {
    m_watch.RemoveEntry(static_cast<u32>(index));
    updateWatch();
  }
}

void MemoryScannerWindow::scanCurrentItemChanged(QTableWidgetItem* current, QTableWidgetItem* previous)
{
  m_ui.scanAddWatch->setEnabled((current != nullptr));
}

void MemoryScannerWindow::scanItemDoubleClicked(QTableWidgetItem* item)
{
  const QModelIndex index = m_ui.scanTable->indexFromItem(item);
  if (!index.isValid() || index.column() != 0)
    return;

  tryOpenAddressInMemoryEditor(item->data(Qt::UserRole).toUInt());
}

void MemoryScannerWindow::tryOpenAddressInMemoryEditor(VirtualMemoryAddress address)
{
  MemoryEditorWindow* const editor = g_main_window->getMemoryEditorWindow();
  if (!editor->scrollToMemoryAddress(address))
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             tr("Failed to open memory editor at specified address."));
    return;
  }

  QtUtils::ShowOrRaiseWindow(editor, g_main_window, true);
}

void MemoryScannerWindow::scanItemChanged(QTableWidgetItem* item)
{
  const u32 index = static_cast<u32>(item->row());
  switch (item->column())
  {
    case 1:
    {
      bool value_ok = false;
      if (m_scanner.GetValueSigned())
      {
        int value = item->text().toInt(&value_ok);
        if (value_ok)
          m_scanner.SetResultValue(index, static_cast<u32>(value));
      }
      else
      {
        uint value = item->text().toUInt(&value_ok);
        if (value_ok)
          m_scanner.SetResultValue(index, static_cast<u32>(value));
      }
    }
    break;

    default:
      break;
  }
}

void MemoryScannerWindow::watchItemChanged(QTableWidgetItem* item)
{
  const u32 index = static_cast<u32>(item->row());
  if (index >= m_watch.GetEntryCount())
    return;

  switch (item->column())
  {
    case 4:
    {
      m_watch.SetEntryFreeze(index, (item->checkState() == Qt::Checked));
      if (g_main_window)
        g_main_window->refreshGlobalMemoryFreezeDecorations();
    }
    break;

    case 0:
    {
      m_watch.SetEntryDescription(index, item->text().toStdString());
    }
    break;

    case 3:
    {
      const MemoryWatchList::Entry& entry = m_watch.GetEntry(index);
      if (entry.is_signed)
      {
        const std::optional<s32> value = StringUtil::FromChars<s32>(item->text().toStdString());
        if (value.has_value())
          m_watch.SetEntryValue(index, static_cast<u32>(value.value()));
      }
      else
      {
        const std::optional<u32> value = StringUtil::FromCharsWithOptionalBase<u32>(item->text().toStdString());
        if (value.has_value())
          m_watch.SetEntryValue(index, value.value());
      }

      const QSignalBlocker sb(m_ui.watchTable);
      item->setText(formatHexAndDecValue(entry.value, entry.size, entry.is_signed));
    }
    break;

    default:
      break;
  }
}

void MemoryScannerWindow::watchCurrentItemChanged(QTableWidgetItem* current, QTableWidgetItem* previous)
{
  m_ui.scanFreezeWatch->setEnabled((current != nullptr));
  m_ui.scanRemoveWatch->setEnabled((current != nullptr));
}

void MemoryScannerWindow::watchItemDoubleClicked(QTableWidgetItem* item)
{
  const QModelIndex index = m_ui.watchTable->indexFromItem(item);
  if (!index.isValid() || index.column() != 1)
    return;

  tryOpenAddressInMemoryEditor(item->data(Qt::UserRole).toUInt());
}

void MemoryScannerWindow::updateScanValue()
{
  QString value = m_ui.scanValue->text();
  if (value.startsWith("0x"_L1))
    value.remove(0, 2);

  bool ok = false;
  uint uint_value = value.toUInt(&ok, (m_ui.scanValueBase->currentIndex() > 0) ? 16 : 10);
  if (ok)
    m_scanner.SetValue(uint_value);
}

QTableWidgetItem* MemoryScannerWindow::createValueItem(MemoryAccessSize size, u32 value, bool is_signed,
                                                       bool editable) const
{
  return createValueItem(size, value, is_signed, editable, m_ui.scanValueBase->currentIndex() > 0);
}

QTableWidgetItem* MemoryScannerWindow::createValueItem(MemoryAccessSize size, u32 value, bool is_signed, bool editable,
                                                       bool hex_display) const
{
  QTableWidgetItem* item;
  if (!hex_display)
    item = new QTableWidgetItem(formatValue(value, is_signed));
  else
    item = new QTableWidgetItem(formatHexValue(value, size));

  if (!editable)
    item->setFlags(item->flags() & ~(Qt::ItemIsEditable));

  item->setTextAlignment(Qt::AlignCenter | Qt::AlignHCenter);
  return item;
}

void MemoryScannerWindow::updateResults()
{
  QSignalBlocker sb(m_ui.scanTable);
  const MemoryScan::ResultVector& results = m_scanner.GetResults();
  const int n = static_cast<int>(std::min<u32>(MAX_DISPLAYED_SCAN_RESULTS, static_cast<u32>(results.size())));

  const bool sort_was = m_ui.scanTable->isSortingEnabled();
  m_ui.scanTable->setSortingEnabled(false);
  m_ui.scanTable->setUpdatesEnabled(false);

  m_ui.scanTable->setRowCount(n);

  const bool hex_display = (m_ui.scanValueBase->currentIndex() > 0);
  const bool is_signed = m_scanner.GetValueSigned();
  const MemoryAccessSize sz = m_scanner.GetSize();
  const bool decorate_freeze = MemoryWatchList::HasAnyRegisteredFrozenEntry();

  for (int row = 0; row < n; ++row)
  {
    const MemoryScan::Result& res = results[static_cast<size_t>(row)];

    QTableWidgetItem* address_item = new QTableWidgetItem(formatHexValue(res.address, MemoryAccessSize::Word));
    address_item->setFlags(address_item->flags() & ~(Qt::ItemIsEditable));
    address_item->setTextAlignment(Qt::AlignCenter | Qt::AlignHCenter);
    address_item->setData(Qt::UserRole, static_cast<uint>(res.address));
    m_ui.scanTable->setItem(row, 0, address_item);

    m_ui.scanTable->setItem(row, 1, createValueItem(sz, res.value, is_signed, true, hex_display));
    m_ui.scanTable->setItem(row, 2, createValueItem(sz, res.last_value, is_signed, false, hex_display));
    m_ui.scanTable->setItem(row, 3, createValueItem(sz, res.first_value, is_signed, false, hex_display));

    if (decorate_freeze)
      decorateScanResultRow(m_ui.scanTable, row, res.address, sz);
  }

  m_ui.scanTable->setUpdatesEnabled(true);
  m_ui.scanTable->setSortingEnabled(sort_was);

  m_ui.scanResultCount->setText((n < static_cast<int>(results.size())) ?
                                  tr("%1 (only showing first %2)").arg(results.size()).arg(n) :
                                  QString::number(m_scanner.GetResultCount()));

  m_ui.scanResetSearch->setEnabled(!results.empty());
  m_ui.scanSearchAgain->setEnabled(!results.empty());
  m_ui.scanAddWatch->setEnabled(false);
}

void MemoryScannerWindow::updateResultsValues()
{
  QSignalBlocker sb(m_ui.scanTable);

  const QBrush changed_color(QtHost::IsDarkApplicationTheme() ? QColor(255, 80, 80) : QColor(191, 121, 20));
  const QBrush default_fg = m_ui.scanTable->viewport()->palette().brush(QPalette::Text);
  const bool decorate_freeze = MemoryWatchList::HasAnyRegisteredFrozenEntry();

  int row = 0;
  for (const MemoryScan::Result& res : m_scanner.GetResults())
  {
    if (res.value_changed)
    {
      if (QTableWidgetItem* item = m_ui.scanTable->item(row, 1))
      {
        if (m_ui.scanValueBase->currentIndex() == 0)
          item->setText(formatValue(res.value, m_scanner.GetValueSigned()));
        else
          item->setText(formatHexValue(res.value, m_scanner.GetSize()));
        item->setForeground(changed_color);
      }
    }
    else if (QTableWidgetItem* item = m_ui.scanTable->item(row, 1))
    {
      item->setForeground(default_fg);
    }

    if (decorate_freeze)
      decorateScanResultRow(m_ui.scanTable, row, res.address, m_scanner.GetSize());

    row++;
    if (row == MAX_DISPLAYED_SCAN_RESULTS)
      break;
  }
}

void MemoryScannerWindow::updateWatch()
{
  m_watch.UpdateValues();

  QSignalBlocker sb(m_ui.watchTable);
  m_ui.watchTable->setRowCount(0);

  const MemoryWatchList::EntryVector entries = m_watch.GetEntries();
  if (!entries.empty())
  {
    int row = 0;
    for (const MemoryWatchList::Entry& res : entries)
    {
      m_ui.watchTable->insertRow(row);

      QTableWidgetItem* description_item = new QTableWidgetItem(QString::fromStdString(res.description));
      m_ui.watchTable->setItem(row, 0, description_item);

      QTableWidgetItem* address_item = new QTableWidgetItem(formatHexValue(res.address, MemoryAccessSize::Word));
      address_item->setFlags(address_item->flags() & ~(Qt::ItemIsEditable));
      address_item->setData(Qt::UserRole, static_cast<uint>(res.address));
      m_ui.watchTable->setItem(row, 1, address_item);

      QTableWidgetItem* size_item =
        new QTableWidgetItem(tr(s_size_strings[static_cast<u32>(res.size) + (res.is_signed ? 3 : 0)]));
      size_item->setFlags(address_item->flags() & ~(Qt::ItemIsEditable));
      m_ui.watchTable->setItem(row, 2, size_item);

      QTableWidgetItem* value_item = new QTableWidgetItem(formatHexAndDecValue(res.value, res.size, res.is_signed));

      m_ui.watchTable->setItem(row, 3, value_item);

      QTableWidgetItem* freeze_item = new QTableWidgetItem();
      freeze_item->setFlags(freeze_item->flags() | (Qt::ItemIsEditable | Qt::ItemIsUserCheckable));
      freeze_item->setCheckState(res.freeze ? Qt::Checked : Qt::Unchecked);
      m_ui.watchTable->setItem(row, 4, freeze_item);

      const QColor bg = IntegratedWatchRowBackground(res);
      for (int c = 0; c < m_ui.watchTable->columnCount(); ++c)
      {
        if (QTableWidgetItem* const it = m_ui.watchTable->item(row, c))
          it->setBackground(bg.isValid() ? QBrush(bg) : QBrush());
      }

      row++;
    }
  }

  m_ui.scanSaveWatch->setEnabled(!entries.empty());
  m_ui.scanFreezeWatch->setEnabled(false);
  m_ui.scanRemoveWatch->setEnabled(false);
}

void MemoryScannerWindow::updateWatchValues()
{
  QSignalBlocker sb(m_ui.watchTable);
  int row = 0;
  const MemoryWatchList::EntryVector entries = m_watch.GetEntries();
  for (const MemoryWatchList::Entry& res : entries)
  {
    if (res.changed)
    {
      if (m_ui.scanValueBase->currentIndex() == 0)
        m_ui.watchTable->item(row, 3)->setText(formatValue(res.value, res.is_signed));
      else
        m_ui.watchTable->item(row, 3)->setText(formatHexAndDecValue(res.value, res.size, res.is_signed));
    }
    row++;
  }
}

void MemoryScannerWindow::freezeScanResultsForActiveTab()
{
  if (m_ui.mainTabWidget->currentIndex() == 0)
  {
    if (getSelectedBizhawkResultIndexFirst() < 0)
    {
      Host::AddOSDMessage(OSDMessageType::Warning,
                          tr("Select addresses in the scan results, then press Ctrl+F to freeze or unfreeze them.")
                            .toStdString());
      return;
    }
    freezeSelectedBizhawkScanResults();
  }
  else
  {
    if (getSelectedResultIndexFirst() < 0)
    {
      Host::AddOSDMessage(OSDMessageType::Warning,
                          tr("Select addresses in the scan results, then press Ctrl+F to freeze or unfreeze them.")
                            .toStdString());
      return;
    }
    freezeSelectedScanResults();
  }
}

void MemoryScannerWindow::showFreezeFeedback(QTableWidget* table, int row_first, int row_last, int count)
{
  if (count <= 0 || !table)
    return;

  Host::AddOSDMessage(OSDMessageType::Info,
                      tr("Updated freeze state for %1 address(es) in RAM Search.").arg(count).toStdString());

  const QColor flash = QtHost::IsDarkApplicationTheme() ? QColor(70, 130, 70) : QColor(190, 255, 190);
  for (int r = row_first; r <= row_last; ++r)
  {
    for (int c = 0; c < table->columnCount(); ++c)
    {
      if (QTableWidgetItem* it = table->item(r, c))
      {
        it->setData(Qt::UserRole + 10, it->background());
        it->setBackground(flash);
      }
    }
  }

  QTimer::singleShot(450, this, [this, table, row_first, row_last]() {
    for (int r = row_first; r <= row_last; ++r)
    {
      for (int c = 0; c < table->columnCount(); ++c)
      {
        if (QTableWidgetItem* it = table->item(r, c))
        {
          const QVariant prev = it->data(Qt::UserRole + 10);
          if (prev.canConvert<QBrush>())
            it->setBackground(prev.value<QBrush>());
          else
            it->setBackground(Qt::NoBrush);
        }
      }
    }
    refreshScanResultFreezeHighlights();
  });
}

void MemoryScannerWindow::decorateScanResultRow(QTableWidget* table, const int row, const u32 address,
                                                const MemoryAccessSize size_at_address) const
{
  if (!table || row < 0 || row >= table->rowCount())
    return;

  const bool frozen = FindWatchListIndexForAddressAndSize(m_result_freezes, address, size_at_address).has_value() ||
                      MemoryWatchList::IsAnyRegisteredFrozenMemoryTouchingAddressRange(address, size_at_address);
  const QColor frozen_bg = QtHost::IsDarkApplicationTheme() ? QColor(35, 60, 100) : QColor(210, 228, 255);
  const QBrush frozen_brush(frozen_bg);

  for (int c = 0; c < table->columnCount(); ++c)
  {
    if (QTableWidgetItem* const it = table->item(row, c))
    {
      it->setData(ScanResultFrozenItemRole, frozen);
      if (frozen)
        it->setBackground(frozen_brush);
      else
        it->setBackground(Qt::NoBrush);
    }
  }
}

void MemoryScannerWindow::refreshScanResultFreezeHighlights()
{
  int row = 0;
  for (const MemoryScan::Result& res : m_scanner.GetResults())
  {
    if (row >= m_ui.scanTable->rowCount() || row == MAX_DISPLAYED_SCAN_RESULTS)
      break;
    decorateScanResultRow(m_ui.scanTable, row, res.address, m_scanner.GetSize());
    row++;
  }

  row = 0;
  for (const MemoryScan::Result& res : m_bizhawk_scanner.GetResults())
  {
    if (row >= m_ui.bizhawkScanTable->rowCount() || row == MAX_DISPLAYED_SCAN_RESULTS)
      break;
    decorateScanResultRow(m_ui.bizhawkScanTable, row, res.address, m_bizhawk_scanner.GetSize());
    row++;
  }
}

bool MemoryScannerWindow::duckScanSelectionAllFrozen() const
{
  const int first = getSelectedResultIndexFirst();
  if (first < 0)
    return false;

  const int last = getSelectedResultIndexLast();
  for (int i = first; i <= last; i++)
  {
    const MemoryScan::Result& res = m_scanner.GetResults()[static_cast<u32>(i)];
    if (!FindWatchListIndexForAddressAndSize(m_result_freezes, res.address, m_scanner.GetSize()))
      return false;
  }

  return true;
}

bool MemoryScannerWindow::bizhawkScanSelectionAllFrozen() const
{
  const int first = getSelectedBizhawkResultIndexFirst();
  if (first < 0)
    return false;

  const int last = getSelectedBizhawkResultIndexLast();
  for (int i = first; i <= last; i++)
  {
    const MemoryScan::Result& res = m_bizhawk_scanner.GetResults()[static_cast<u32>(i)];
    if (!FindWatchListIndexForAddressAndSize(m_result_freezes, res.address, m_bizhawk_scanner.GetSize()))
      return false;
  }

  return true;
}

void MemoryScannerWindow::removeResultFreezesForDuckRows(const std::vector<u32>& rows_unique_descending)
{
  std::vector<u32> indices;
  for (const u32 row : rows_unique_descending)
  {
    if (row >= m_scanner.GetResultCount())
      continue;
    const MemoryScan::Result& res = m_scanner.GetResults()[row];
    if (const std::optional<u32> entry_index =
          FindWatchListIndexForAddressAndSize(m_result_freezes, res.address, m_scanner.GetSize()))
      indices.push_back(entry_index.value());
  }

  std::sort(indices.begin(), indices.end(), std::greater<u32>());
  indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
  for (const u32 idx : indices)
    m_result_freezes.RemoveEntry(idx);
}

void MemoryScannerWindow::removeResultFreezesForBizhawkRows(const std::vector<u32>& rows_unique_descending)
{
  std::vector<u32> indices;
  for (const u32 row : rows_unique_descending)
  {
    if (row >= m_bizhawk_scanner.GetResultCount())
      continue;
    const MemoryScan::Result& res = m_bizhawk_scanner.GetResults()[row];
    if (const std::optional<u32> entry_index =
          FindWatchListIndexForAddressAndSize(m_result_freezes, res.address, m_bizhawk_scanner.GetSize()))
      indices.push_back(entry_index.value());
  }

  std::sort(indices.begin(), indices.end(), std::greater<u32>());
  indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
  for (const u32 idx : indices)
    m_result_freezes.RemoveEntry(idx);
}

void MemoryScannerWindow::populateScanResultTableContextMenu(QMenu* menu, const bool bizhawk_table)
{
  const bool all_frozen = bizhawk_table ? bizhawkScanSelectionAllFrozen() : duckScanSelectionAllFrozen();
  menu->addAction(all_frozen ? tr("&Unfreeze Address\tCtrl+F") : tr("&Freeze Address\tCtrl+F"), this,
                  bizhawk_table ? &MemoryScannerWindow::freezeSelectedBizhawkScanResults :
                                &MemoryScannerWindow::freezeSelectedScanResults);
  menu->addSeparator();
  menu->addAction(tr("&Remove Selected\tDel"), this,
                  bizhawk_table ? &MemoryScannerWindow::deleteSelectedBizhawkScanResults :
                                &MemoryScannerWindow::deleteSelectedScanResults);
  menu->addAction(tr("Add to RAM &Watch\tCtrl+W"), this, &MemoryScannerWindow::addSelectedScanResultsToRamWatch);
  menu->addAction(tr("&Poke...\tCtrl+P"), this, &MemoryScannerWindow::pokeSelectedScanResultsForActiveTab);
  menu->addAction(tr("View in &Memory Editor\tCtrl+Shift+M"), this,
                  &MemoryScannerWindow::viewSelectedScanResultInMemoryEditor);
  menu->addSeparator();
  menu->addAction(tr("Unfreeze &Selection\tCtrl+Shift+U"), this,
                  &MemoryScannerWindow::unfreezeSelectedScanResultsForActiveTab);
  menu->addAction(tr("Unfreeze &All\tCtrl+Shift+F"), this, &MemoryScannerWindow::unfreezeAllScanResultFreezes);
}

void MemoryScannerWindow::unfreezeSelectedScanResultsForActiveTab()
{
  if (m_ui.mainTabWidget->currentIndex() == 0)
  {
    const int first = getSelectedBizhawkResultIndexFirst();
    if (first < 0)
    {
      Host::AddOSDMessage(OSDMessageType::Warning,
                          tr("Select addresses in the scan results to unfreeze them.").toStdString());
      return;
    }
    const int last = getSelectedBizhawkResultIndexLast();
    std::vector<u32> indices;
    for (int i = first; i <= last; i++)
    {
      const MemoryScan::Result& res = m_bizhawk_scanner.GetResults()[static_cast<u32>(i)];
      if (const std::optional<u32> entry_index =
            FindWatchListIndexForAddressAndSize(m_result_freezes, res.address, m_bizhawk_scanner.GetSize()))
        indices.push_back(entry_index.value());
    }
    std::sort(indices.begin(), indices.end(), std::greater<u32>());
    indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
    for (const u32 idx : indices)
      m_result_freezes.RemoveEntry(idx);
    m_result_freezes.UpdateValues();
    refreshScanResultFreezeHighlights();
  }
  else
  {
    const int first = getSelectedResultIndexFirst();
    if (first < 0)
    {
      Host::AddOSDMessage(OSDMessageType::Warning,
                          tr("Select addresses in the scan results to unfreeze them.").toStdString());
      return;
    }
    const int last = getSelectedResultIndexLast();
    std::vector<u32> indices;
    for (int i = first; i <= last; i++)
    {
      const MemoryScan::Result& res = m_scanner.GetResults()[static_cast<u32>(i)];
      if (const std::optional<u32> entry_index =
            FindWatchListIndexForAddressAndSize(m_result_freezes, res.address, m_scanner.GetSize()))
        indices.push_back(entry_index.value());
    }
    std::sort(indices.begin(), indices.end(), std::greater<u32>());
    indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
    for (const u32 idx : indices)
      m_result_freezes.RemoveEntry(idx);
    m_result_freezes.UpdateValues();
    refreshScanResultFreezeHighlights();
  }

  if (g_main_window)
    g_main_window->refreshGlobalMemoryFreezeDecorations();
}

void MemoryScannerWindow::unfreezeAllScanResultFreezes()
{
  m_result_freezes.ClearEntries();
  refreshScanResultFreezeHighlights();
  if (g_main_window)
    g_main_window->refreshGlobalMemoryFreezeDecorations();
}

void MemoryScannerWindow::addSelectedScanResultsToRamWatch()
{
  if (m_ui.mainTabWidget->currentIndex() == 0)
    bizhawkAddSelectedToWatchClicked();
  else
    addToWatchClicked();
}

void MemoryScannerWindow::viewSelectedScanResultInMemoryEditor()
{
  if (m_ui.mainTabWidget->currentIndex() == 0)
  {
    const int row = getSelectedBizhawkResultIndexFirst();
    if (row < 0)
      return;
    tryOpenAddressInMemoryEditor(
      static_cast<VirtualMemoryAddress>(m_bizhawk_scanner.GetResults()[static_cast<u32>(row)].address));
  }
  else
  {
    const int row = getSelectedResultIndexFirst();
    if (row < 0)
      return;
    tryOpenAddressInMemoryEditor(
      static_cast<VirtualMemoryAddress>(m_scanner.GetResults()[static_cast<u32>(row)].address));
  }
}

void MemoryScannerWindow::pokeSelectedScanResultsForActiveTab()
{
  if (!QtHost::IsSystemValid())
    return;

  if (m_ui.mainTabWidget->currentIndex() == 0)
  {
    const int first = getSelectedBizhawkResultIndexFirst();
    if (first < 0)
      return;
    const int last = getSelectedBizhawkResultIndexLast();
    m_bizhawk_scanner.UpdateResultsValues();
    const MemoryAccessSize sz = m_bizhawk_scanner.GetSize();
    const MemoryWatchList::DisplayType display_type = getBizhawkDisplayType();
    const QString default_text =
      formatBizhawkCell(m_bizhawk_scanner.GetResults()[static_cast<u32>(first)].value, sz, display_type);

    QDialog dlg(this);
    dlg.setWindowTitle(tr("Poke"));
    auto* const layout = new QFormLayout(&dlg);
    auto* const value_edit = new QLineEdit(default_text, &dlg);
    value_edit->selectAll();
    layout->addRow(tr("Poke value:"), value_edit);
    auto* const buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    if (dlg.exec() != QDialog::Accepted)
      return;

    const QString value_text = value_edit->text().trimmed();
    if (value_text.isEmpty())
      return;

    const std::optional<u32> parsed = parseBizhawkSearchText(value_text, sz, display_type);
    if (!parsed.has_value())
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Warning, windowTitle(), tr("Invalid poke value."));
      return;
    }

    const u32 write_value = parsed.value();
    std::vector<u32> addresses;
    addresses.reserve(static_cast<size_t>(last - first + 1));
    for (int i = first; i <= last; i++)
      addresses.push_back(m_bizhawk_scanner.GetResults()[static_cast<u32>(i)].address);

    Host::RunOnCoreThread([addresses = std::move(addresses), sz, write_value]() {
      for (const u32 address : addresses)
      {
        switch (sz)
        {
          case MemoryAccessSize::Byte:
            CPU::SafeWriteMemoryByte(address, Truncate8(write_value));
            break;
          case MemoryAccessSize::HalfWord:
            CPU::SafeWriteMemoryHalfWord(address, Truncate16(write_value));
            break;
          case MemoryAccessSize::Word:
          default:
            CPU::SafeWriteMemoryWord(address, write_value);
            break;
        }
        MemoryWatchList::UpdateRegisteredFrozenMemoryAfterPoke(address, ByteCountForAccessSize(sz));
      }
    });

    m_bizhawk_scanner.UpdateResultsValues();
    updateBizhawkResultsValues();
  }
  else
  {
    const int first = getSelectedResultIndexFirst();
    if (first < 0)
      return;
    const int last = getSelectedResultIndexLast();
    m_scanner.UpdateResultsValues();
    const MemoryAccessSize sz = m_scanner.GetSize();
    const MemoryWatchList::DisplayType display_type =
      m_ui.scanValueBase->currentIndex() > 0 ? MemoryWatchList::DisplayType::Hex :
                                               (m_scanner.GetValueSigned() ? MemoryWatchList::DisplayType::Signed :
                                                                             MemoryWatchList::DisplayType::Unsigned);

    const QString default_text =
      (m_ui.scanValueBase->currentIndex() == 0) ?
        formatValue(m_scanner.GetResults()[static_cast<u32>(first)].value, m_scanner.GetValueSigned()) :
        formatHexValue(m_scanner.GetResults()[static_cast<u32>(first)].value, sz);

    QDialog dlg(this);
    dlg.setWindowTitle(tr("Poke"));
    auto* const layout = new QFormLayout(&dlg);
    auto* const value_edit = new QLineEdit(default_text, &dlg);
    value_edit->selectAll();
    layout->addRow(tr("Poke value:"), value_edit);
    auto* const buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    if (dlg.exec() != QDialog::Accepted)
      return;

    const QString value_text = value_edit->text().trimmed();
    if (value_text.isEmpty())
      return;

    const std::optional<u32> parsed = parseBizhawkSearchText(value_text, sz, display_type);
    if (!parsed.has_value())
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Warning, windowTitle(), tr("Invalid poke value."));
      return;
    }

    const u32 write_value = parsed.value();
    std::vector<u32> addresses;
    addresses.reserve(static_cast<size_t>(last - first + 1));
    for (int i = first; i <= last; i++)
      addresses.push_back(m_scanner.GetResults()[static_cast<u32>(i)].address);

    Host::RunOnCoreThread([addresses = std::move(addresses), sz, write_value]() {
      for (const u32 address : addresses)
      {
        switch (sz)
        {
          case MemoryAccessSize::Byte:
            CPU::SafeWriteMemoryByte(address, Truncate8(write_value));
            break;
          case MemoryAccessSize::HalfWord:
            CPU::SafeWriteMemoryHalfWord(address, Truncate16(write_value));
            break;
          case MemoryAccessSize::Word:
          default:
            CPU::SafeWriteMemoryWord(address, write_value);
            break;
        }
        MemoryWatchList::UpdateRegisteredFrozenMemoryAfterPoke(address, ByteCountForAccessSize(sz));
      }
    });

    m_scanner.UpdateResultsValues();
    updateResultsValues();
  }
}

MemoryWatchList::DisplayType MemoryScannerWindow::getBizhawkDisplayType() const
{
  if (!m_bizhawk_display || m_bizhawk_display->count() == 0)
    return MemoryWatchList::DisplayType::Unsigned;
  const QVariant v = m_bizhawk_display->currentData();
  if (v.isValid())
    return static_cast<MemoryWatchList::DisplayType>(v.toUInt());
  return MemoryWatchList::DisplayType::Unsigned;
}

void MemoryScannerWindow::populateBizhawkDisplayCombo()
{
  if (!m_bizhawk_display || !m_bizhawk_size)
    return;

  const MemoryAccessSize sz = static_cast<MemoryAccessSize>(m_bizhawk_size->currentData().toInt());
  const MemoryWatchList::DisplayType previous = getBizhawkDisplayType();

  QSignalBlocker sb(m_bizhawk_display);
  m_bizhawk_display->clear();
  for (const MemoryWatchList::DisplayType dt : validBizhawkDisplayTypes(sz))
  {
    m_bizhawk_display->addItem(displayTypeLabel(dt), QVariant(static_cast<uint>(static_cast<u8>(dt))));
  }

  const auto types = validBizhawkDisplayTypes(sz);
  const auto it = std::find(types.begin(), types.end(), previous);
  m_bizhawk_display->setCurrentIndex((it != types.end()) ? static_cast<int>(std::distance(types.begin(), it)) : 0);
}

void MemoryScannerWindow::applyBizhawkSpecificValueInputMask()
{
  if (!m_bizhawk_specific_value)
    return;

  const MemoryWatchList::DisplayType dt = getBizhawkDisplayType();
  switch (dt)
  {
    case MemoryWatchList::DisplayType::Unsigned:
      m_bizhawk_specific_value->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("^[0-9]*$")),
                                                                             m_bizhawk_specific_value));
      break;

    case MemoryWatchList::DisplayType::Signed:
      m_bizhawk_specific_value->setValidator(
        new QRegularExpressionValidator(QRegularExpression(QStringLiteral("^-?[0-9]*$")), m_bizhawk_specific_value));
      break;

    case MemoryWatchList::DisplayType::Hex:
      m_bizhawk_specific_value->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("^(0[xX])?[0-9A-Fa-f]*$")), m_bizhawk_specific_value));
      break;

    case MemoryWatchList::DisplayType::Binary:
      m_bizhawk_specific_value->setValidator(new QRegularExpressionValidator(
        QRegularExpression(QStringLiteral("^(0[bB])?[01 ]*$")), m_bizhawk_specific_value));
      break;

    case MemoryWatchList::DisplayType::Float:
    {
      auto* const dv =
        new QDoubleValidator(static_cast<double>(std::numeric_limits<float>::lowest()),
                             static_cast<double>(std::numeric_limits<float>::max()), 9, m_bizhawk_specific_value);
      dv->setNotation(QDoubleValidator::StandardNotation);
      m_bizhawk_specific_value->setValidator(dv);
    }
    break;

    case MemoryWatchList::DisplayType::Fixed12_4:
    case MemoryWatchList::DisplayType::Fixed20_12:
    case MemoryWatchList::DisplayType::Fixed16_16:
    default:
      m_bizhawk_specific_value->setValidator(
        new QRegularExpressionValidator(QRegularExpression(QStringLiteral("^[-+0-9.eE]*$")), m_bizhawk_specific_value));
      break;
  }
}

void MemoryScannerWindow::updateBizhawkStatsLabel()
{
  const u32 n = m_bizhawk_scanner.GetResultCount();
  m_ui.bizhawkStatsLabel->setText(tr("%1 addresses — Main RAM").arg(static_cast<qulonglong>(n)));
}

void MemoryScannerWindow::bizhawkNewClicked()
{
  if (!QtHost::IsSystemValid())
    return;

  if (m_bizhawk_search_every_frame)
  {
    m_bizhawk_search_every_frame->setChecked(false);
    syncBizhawkSearchEveryFrameAppearance();
  }

  syncBizhawkScannerFromUi();
  m_bizhawk_scanner.SetOperator(MemoryScan::Operator::Any);
  m_bizhawk_scanner.SetValue(0);
  m_bizhawk_scanner.Search();
  updateBizhawkResults();
}

void MemoryScannerWindow::setupBizhawkUi()
{
  QtUtils::SetColumnWidthsForTableView(m_ui.bizhawkScanTable, {-1, 100, 100});
  m_ui.bizhawkScanTable->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(m_ui.bizhawkScanTable, &QWidget::customContextMenuRequested, this,
          &MemoryScannerWindow::onBizhawkScanTableContextMenuRequested);

  QWidget* const host = m_ui.bizhawkControlsHost;
  auto* const host_layout = new QVBoxLayout(host);
  host_layout->setContentsMargins(2, 2, 2, 2);

  m_bizhawk_compare_mode_group = new QButtonGroup(this);
  m_bizhawk_range_group = new QButtonGroup(this);
  m_bizhawk_value_op_group = new QButtonGroup(this);

  host_layout->addWidget(new QLabel(tr("Compare To / By:"), host));

  auto add_compare_row = [&](int id, const QString& text, QLineEdit** out_edit) {
    auto* const row = new QHBoxLayout();
    auto* const rb = new QRadioButton(text, host);
    m_bizhawk_compare_mode_group->addButton(rb, id);
    row->addWidget(rb);
    if (out_edit)
    {
      *out_edit = new QLineEdit(host);
      (*out_edit)->setMaximumWidth(120);
      row->addWidget(*out_edit, 1);
    }
    else
    {
      row->addStretch(1);
    }
    host_layout->addLayout(row);
  };

  add_compare_row(0, tr("Previous Value"), nullptr);
  add_compare_row(1, tr("Specific Value:"), &m_bizhawk_specific_value);
  m_bizhawk_specific_value->setText(QStringLiteral("0"));
  add_compare_row(2, tr("Specific Address:"), &m_bizhawk_specific_address);
  m_bizhawk_specific_address->setText(QStringLiteral("000000"));

  {
    auto* const row = new QHBoxLayout();
    auto* const rb = new QRadioButton(tr("Specific Changes"), host);
    rb->setEnabled(false);
    m_bizhawk_compare_mode_group->addButton(rb, 3);
    row->addWidget(rb);
    row->addStretch(1);
    host_layout->addLayout(row);
  }

  add_compare_row(4, tr("Difference of:"), &m_bizhawk_difference_of);
  m_bizhawk_difference_of->setText(QStringLiteral("0"));
  m_bizhawk_compare_mode_group->button(0)->setChecked(true);

  host_layout->addSpacing(8);
  host_layout->addWidget(new QLabel(tr("Comparison Operator:"), host));

  const std::array<QString, 7> op_texts = {{
    tr("Equal To"),
    tr("Not Equal To"),
    tr("Less Than"),
    tr("Greater Than"),
    tr("Less Than or Equal To"),
    tr("Greater Than or Equal To"),
    tr("Different by:"),
  }};

  for (int i = 0; i < 7; i++)
  {
    auto* const row = new QHBoxLayout();
    auto* const rb = new QRadioButton(op_texts[static_cast<size_t>(i)], host);
    m_bizhawk_value_op_group->addButton(rb, i);
    row->addWidget(rb);
    if (i == 6)
    {
      m_bizhawk_different_by = new QLineEdit(host);
      m_bizhawk_different_by->setText(QStringLiteral("0"));
      m_bizhawk_different_by->setMaximumWidth(80);
      row->addWidget(m_bizhawk_different_by);
    }
    row->addStretch(1);
    host_layout->addLayout(row);
  }
  m_bizhawk_value_op_group->button(0)->setChecked(true);

  host_layout->addSpacing(8);
  host_layout->addWidget(new QLabel(tr("Search Range:"), host));
  {
    auto* const row = new QHBoxLayout();
    auto* const b2 = new QRadioButton(tr("2 MB"), host);
    auto* const b8 = new QRadioButton(tr("8 MB"), host);
    m_bizhawk_range_group->addButton(b2, 0);
    m_bizhawk_range_group->addButton(b8, 1);
    b2->setChecked(true);
    row->addWidget(b2);
    row->addWidget(b8);
    row->addStretch(1);
    host_layout->addLayout(row);
  }

  auto* const props = new QGridLayout();
  props->addWidget(new QLabel(tr("Size:"), host), 0, 0);
  m_bizhawk_size = new QComboBox(host);
  m_bizhawk_size->addItem(tr("1 Byte"), static_cast<int>(MemoryAccessSize::Byte));
  m_bizhawk_size->addItem(tr("2 Byte"), static_cast<int>(MemoryAccessSize::HalfWord));
  m_bizhawk_size->addItem(tr("4 Byte"), static_cast<int>(MemoryAccessSize::Word));
  m_bizhawk_size->setCurrentIndex(2);
  props->addWidget(m_bizhawk_size, 0, 1);
  props->addWidget(new QLabel(tr("Display:"), host), 1, 0);
  m_bizhawk_display = new QComboBox(host);
  props->addWidget(m_bizhawk_display, 1, 1);
  host_layout->addLayout(props);

  populateBizhawkDisplayCombo();
  applyBizhawkSpecificValueInputMask();

  {
    auto* const row = new QHBoxLayout();
    m_bizhawk_search = new QPushButton(tr("Search"), host);
    row->addWidget(m_bizhawk_search, 1);
    host_layout->addLayout(row);
  }

  m_bizhawk_search_every_frame = new QCheckBox(tr("Repeat Search (Every Frame)"), host);
  m_bizhawk_search_every_frame->setToolTip(
    tr("When enabled, the current search is re-run once per emulated frame while a game is running. "
       "Uses the same rules as the Search button: with results, it narrows (Search Again); without results, it "
       "starts a new full scan."));
  connect(m_bizhawk_search_every_frame, &QCheckBox::toggled, this, [this](bool on) {
    syncBizhawkSearchEveryFrameAppearance();
    if (!on || !QtHost::IsSystemValid())
      return;

    m_bizhawk_scanner.UpdateResultsValues();
    if (!prepareBizhawkSearchOperatorAndValue())
      return;

    if (bizhawkShouldSearchAgain())
      m_bizhawk_scanner.SearchAgain();
    else
      m_bizhawk_scanner.Search();

    if (m_ui.mainTabWidget->currentIndex() == 0)
      updateBizhawkResults();
  });
  syncBizhawkSearchEveryFrameAppearance();
  host_layout->addWidget(m_bizhawk_search_every_frame);

  m_bizhawk_add_watch = new QPushButton(tr("Add Selected Results To Watch List"), host);
  connect(m_bizhawk_add_watch, &QPushButton::clicked, this, &MemoryScannerWindow::bizhawkAddSelectedToWatchClicked);
  host_layout->addWidget(m_bizhawk_add_watch);
  host_layout->addStretch(1);

  connect(m_bizhawk_search, &QPushButton::clicked, this, &MemoryScannerWindow::bizhawkSearchClicked);
  connect(m_bizhawk_specific_value, &QLineEdit::returnPressed, this, [this]() {
    if (!m_bizhawk_compare_mode_group || m_bizhawk_compare_mode_group->checkedId() != 1)
      return;
    bizhawkSearchClicked();
  });
  connect(m_bizhawk_size, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
    populateBizhawkDisplayCombo();
    applyBizhawkSpecificValueInputMask();
    updateBizhawkControlStates();
  });
  connect(m_bizhawk_display, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
    applyBizhawkSpecificValueInputMask();
    updateBizhawkControlStates();
  });

  connect(m_ui.bizhawkScanTable, &QTableWidget::currentItemChanged, this,
          &MemoryScannerWindow::bizhawkScanCurrentItemChanged);
  connect(m_ui.bizhawkScanTable, &QTableWidget::itemChanged, this, &MemoryScannerWindow::bizhawkScanItemChanged);
  connect(m_ui.bizhawkScanTable, &QTableWidget::itemDoubleClicked, this,
          &MemoryScannerWindow::bizhawkScanItemDoubleClicked);

  updateBizhawkControlStates();
}

void MemoryScannerWindow::syncBizhawkSearchEveryFrameAppearance()
{
  if (!m_bizhawk_search_every_frame)
    return;

  const bool on = m_bizhawk_search_every_frame->isChecked();
  QFont f = m_bizhawk_search_every_frame->font();
  f.setBold(on);
  m_bizhawk_search_every_frame->setFont(f);

  if (on)
  {
    if (QtHost::IsDarkApplicationTheme())
    {
      m_bizhawk_search_every_frame->setStyleSheet(
        QStringLiteral("QCheckBox { padding: 6px; border-radius: 4px; background-color: rgba(90, 140, 220, 0.35); "
                         "border: 1px solid rgba(140, 180, 255, 0.6); }"));
    }
    else
    {
      m_bizhawk_search_every_frame->setStyleSheet(
        QStringLiteral("QCheckBox { padding: 6px; border-radius: 4px; background-color: rgba(200, 220, 255, 0.95); "
                         "border: 1px solid rgba(120, 160, 230, 0.85); }"));
    }
  }
  else
  {
    m_bizhawk_search_every_frame->setStyleSheet(QString());
  }
}

void MemoryScannerWindow::onMainTabChanged(int index)
{
  if (index == 0)
  {
    updateBizhawkResults();
    updateBizhawkStatsLabel();
  }
  else
    updateResults();

  refreshScanResultFreezeHighlights();
}

void MemoryScannerWindow::updateBizhawkControlStates()
{
  if (!m_bizhawk_value_op_group || !m_bizhawk_compare_mode_group)
    return;

  if (QAbstractButton* const b = m_bizhawk_compare_mode_group->button(3))
    b->setEnabled(false);

  const int cmp = m_bizhawk_compare_mode_group->checkedId();
  const bool prev = (cmp == 0);
  if (QAbstractButton* const diff_by_btn = m_bizhawk_value_op_group->button(6))
  {
    diff_by_btn->setEnabled(prev);
    if (!prev && m_bizhawk_value_op_group->checkedId() == 6)
      m_bizhawk_value_op_group->button(0)->setChecked(true);
  }
  if (m_bizhawk_different_by)
    m_bizhawk_different_by->setEnabled(prev && m_bizhawk_value_op_group->checkedId() == 6);

  if (m_bizhawk_specific_value)
    m_bizhawk_specific_value->setEnabled(cmp == 1);
  if (m_bizhawk_specific_address)
    m_bizhawk_specific_address->setEnabled(cmp == 2);
  if (m_bizhawk_difference_of)
    m_bizhawk_difference_of->setEnabled(cmp == 4);
}

void MemoryScannerWindow::syncBizhawkScannerFromUi()
{
  const MemoryAccessSize sz = static_cast<MemoryAccessSize>(m_bizhawk_size->currentData().toInt());
  m_bizhawk_scanner.SetSize(sz);
  m_bizhawk_scanner.SetValueSigned(getBizhawkDisplayType() == MemoryWatchList::DisplayType::Signed);
  m_bizhawk_scanner.SetStartAddress(0);
  u32 end = 0x200000;
  if (m_bizhawk_range_group->checkedId() == 1)
    end = std::min<u32>(0x800000u, Bus::g_ram_size);
  else
    end = std::min<u32>(0x200000u, Bus::g_ram_size);
  m_bizhawk_scanner.SetEndAddress(end);
}

bool MemoryScannerWindow::readBizhawkCompareValue(u32* out_value) const
{
  const MemoryAccessSize sz = static_cast<MemoryAccessSize>(m_bizhawk_size->currentData().toInt());
  const std::optional<u32> parsed =
    parseBizhawkSearchText(m_bizhawk_specific_value->text(), sz, getBizhawkDisplayType());
  if (!parsed.has_value())
    return false;
  *out_value = parsed.value();
  return true;
}

bool MemoryScannerWindow::readBizhawkSpecificAddressValue(u32* out_value) const
{
  QString s = m_bizhawk_specific_address->text().trimmed();
  bool ok = false;
  u32 addr = s.toUInt(&ok, 16);
  if (!ok)
    return false;

  const MemoryAccessSize sz = static_cast<MemoryAccessSize>(m_bizhawk_size->currentData().toInt());
  if (sz == MemoryAccessSize::HalfWord)
    addr &= ~1u;
  else if (sz == MemoryAccessSize::Word)
    addr &= ~3u;

  const bool is_signed = getBizhawkDisplayType() == MemoryWatchList::DisplayType::Signed;
  if (sz == MemoryAccessSize::Byte)
  {
    u8 b = 0;
    if (!CPU::SafeReadMemoryByte(addr, &b))
      return false;
    *out_value = is_signed ? SignExtend32(b) : ZeroExtend32(b);
  }
  else if (sz == MemoryAccessSize::HalfWord)
  {
    u16 b = 0;
    if (!CPU::SafeReadMemoryHalfWord(addr, &b))
      return false;
    *out_value = is_signed ? SignExtend32(b) : ZeroExtend32(b);
  }
  else
  {
    u32 w = 0;
    if (!CPU::SafeReadMemoryWord(addr, &w))
      return false;
    *out_value = w;
  }

  return true;
}

bool MemoryScannerWindow::prepareBizhawkSearchOperatorAndValue()
{
  syncBizhawkScannerFromUi();
  const int cmp = m_bizhawk_compare_mode_group->checkedId();
  const int vop = m_bizhawk_value_op_group->checkedId();
  if (cmp == 3)
    return false;

  u32 comp = 0;
  MemoryScan::Operator op = MemoryScan::Operator::Any;

  static constexpr std::array<MemoryScan::Operator, 6> k_prev_ops = {
    MemoryScan::Operator::EqualLast,
    MemoryScan::Operator::NotEqualLast,
    MemoryScan::Operator::LessThanLast,
    MemoryScan::Operator::GreaterThanLast,
    MemoryScan::Operator::LessEqualLast,
    MemoryScan::Operator::GreaterEqualLast,
  };
  static constexpr std::array<MemoryScan::Operator, 6> k_val_ops = {
    MemoryScan::Operator::Equal,
    MemoryScan::Operator::NotEqual,
    MemoryScan::Operator::LessThan,
    MemoryScan::Operator::GreaterThan,
    MemoryScan::Operator::LessEqual,
    MemoryScan::Operator::GreaterEqual,
  };

  if (cmp == 0)
  {
    if (vop == 6)
    {
      const MemoryAccessSize sz = static_cast<MemoryAccessSize>(m_bizhawk_size->currentData().toInt());
      const std::optional<u32> parsed =
        parseBizhawkSearchText(m_bizhawk_different_by->text(), sz, getBizhawkDisplayType());
      if (!parsed.has_value())
        return false;
      comp = parsed.value();
      op = MemoryScan::Operator::ChangedBy;
    }
    else
    {
      op = k_prev_ops[static_cast<size_t>(vop)];
    }
  }
  else if (cmp == 1)
  {
    if (vop == 6 || !readBizhawkCompareValue(&comp))
      return false;
    op = k_val_ops[static_cast<size_t>(vop)];
  }
  else if (cmp == 2)
  {
    if (vop == 6 || !readBizhawkSpecificAddressValue(&comp))
      return false;
    op = k_val_ops[static_cast<size_t>(vop)];
  }
  else if (cmp == 4)
  {
    const MemoryAccessSize sz = static_cast<MemoryAccessSize>(m_bizhawk_size->currentData().toInt());
    const std::optional<u32> parsed =
      parseBizhawkSearchText(m_bizhawk_difference_of->text(), sz, getBizhawkDisplayType());
    if (!parsed.has_value() || vop != 0)
      return false;
    comp = parsed.value();
    op = MemoryScan::Operator::ChangedBy;
  }
  else
  {
    return false;
  }

  m_bizhawk_scanner.SetValue(comp);
  m_bizhawk_scanner.SetOperator(op);
  return true;
}

bool MemoryScannerWindow::bizhawkShouldSearchAgain() const
{
  return m_bizhawk_scanner.GetResultCount() > 0;
}

void MemoryScannerWindow::runBizhawkInitialRamDump()
{
  if (!QtHost::IsSystemValid())
    return;

  syncBizhawkScannerFromUi();
  m_bizhawk_scanner.SetOperator(MemoryScan::Operator::Any);
  m_bizhawk_scanner.SetValue(0);
  m_bizhawk_scanner.Search();
  updateBizhawkResults();
}

void MemoryScannerWindow::bizhawkSearchClicked()
{
  if (!QtHost::IsSystemValid())
    return;
  if (!prepareBizhawkSearchOperatorAndValue())
    return;

  if (bizhawkShouldSearchAgain())
    m_bizhawk_scanner.SearchAgain();
  else
    m_bizhawk_scanner.Search();

  updateBizhawkResults();
}

QTableWidgetItem* MemoryScannerWindow::createBizhawkValueItem(MemoryAccessSize size, u32 value, bool editable,
                                                              MemoryWatchList::DisplayType display_type) const
{
  QTableWidgetItem* item = new QTableWidgetItem(formatBizhawkCell(value, size, display_type));
  if (!editable)
    item->setFlags(item->flags() & ~(Qt::ItemIsEditable));
  item->setTextAlignment(Qt::AlignCenter | Qt::AlignHCenter);
  return item;
}

void MemoryScannerWindow::updateBizhawkResults()
{
  QSignalBlocker sb(m_ui.bizhawkScanTable);
  const MemoryScan::ResultVector& results = m_bizhawk_scanner.GetResults();
  const int n = static_cast<int>(std::min<u32>(MAX_DISPLAYED_SCAN_RESULTS, static_cast<u32>(results.size())));

  const bool sort_was = m_ui.bizhawkScanTable->isSortingEnabled();
  m_ui.bizhawkScanTable->setSortingEnabled(false);
  m_ui.bizhawkScanTable->setUpdatesEnabled(false);

  m_ui.bizhawkScanTable->setRowCount(n);

  const MemoryAccessSize sz = m_bizhawk_scanner.GetSize();
  const MemoryWatchList::DisplayType display_type = getBizhawkDisplayType();
  const bool decorate_freeze = MemoryWatchList::HasAnyRegisteredFrozenEntry();

  for (int row = 0; row < n; ++row)
  {
    const MemoryScan::Result& res = results[static_cast<size_t>(row)];

    QTableWidgetItem* address_item = new QTableWidgetItem(formatHexValue(res.address, MemoryAccessSize::Word));
    address_item->setFlags(address_item->flags() & ~(Qt::ItemIsEditable));
    address_item->setTextAlignment(Qt::AlignCenter | Qt::AlignHCenter);
    address_item->setData(Qt::UserRole, static_cast<uint>(res.address));
    m_ui.bizhawkScanTable->setItem(row, 0, address_item);

    m_ui.bizhawkScanTable->setItem(row, 1, createBizhawkValueItem(sz, res.value, true, display_type));
    m_ui.bizhawkScanTable->setItem(row, 2, createBizhawkValueItem(sz, res.last_value, false, display_type));

    if (decorate_freeze)
      decorateScanResultRow(m_ui.bizhawkScanTable, row, res.address, sz);
  }

  m_ui.bizhawkScanTable->setUpdatesEnabled(true);
  m_ui.bizhawkScanTable->setSortingEnabled(sort_was);

  updateBizhawkStatsLabel();

  if (m_bizhawk_search_every_frame)
    m_bizhawk_search_every_frame->setEnabled(QtHost::IsSystemValid());
  if (m_bizhawk_add_watch)
    m_bizhawk_add_watch->setEnabled(QtHost::IsSystemValid() && !m_ui.bizhawkScanTable->selectedItems().empty());
}

void MemoryScannerWindow::updateBizhawkResultsValues()
{
  QSignalBlocker sb(m_ui.bizhawkScanTable);

  const QBrush changed_color(QtHost::IsDarkApplicationTheme() ? QColor(255, 80, 80) : QColor(191, 121, 20));
  const QBrush default_fg = m_ui.bizhawkScanTable->viewport()->palette().brush(QPalette::Text);
  const MemoryAccessSize sz = m_bizhawk_scanner.GetSize();
  const MemoryWatchList::DisplayType display_type = getBizhawkDisplayType();
  const bool decorate_freeze = MemoryWatchList::HasAnyRegisteredFrozenEntry();

  int row = 0;
  for (const MemoryScan::Result& res : m_bizhawk_scanner.GetResults())
  {
    if (QTableWidgetItem* const val_item = m_ui.bizhawkScanTable->item(row, 1))
    {
      val_item->setText(formatBizhawkCell(res.value, sz, display_type));
      val_item->setForeground(res.value_changed ? changed_color : default_fg);
    }
    if (QTableWidgetItem* const prev_item = m_ui.bizhawkScanTable->item(row, 2))
      prev_item->setText(formatBizhawkCell(res.last_value, sz, display_type));

    if (decorate_freeze)
      decorateScanResultRow(m_ui.bizhawkScanTable, row, res.address, sz);

    row++;
    if (row == MAX_DISPLAYED_SCAN_RESULTS)
      break;
  }
}

void MemoryScannerWindow::onBizhawkScanTableContextMenuRequested(const QPoint& pos)
{
  if (m_bizhawk_scanner.GetResultCount() == 0 || m_ui.bizhawkScanTable->rowCount() == 0)
    return;

  QMenu* const menu = QtUtils::NewPopupMenu(this);
  populateScanResultTableContextMenu(menu, true);
  menu->popup(m_ui.bizhawkScanTable->viewport()->mapToGlobal(pos));
}

int MemoryScannerWindow::getSelectedBizhawkResultIndexFirst() const
{
  QList<QTableWidgetSelectionRange> sel = m_ui.bizhawkScanTable->selectedRanges();
  if (sel.isEmpty())
    return -1;
  return sel.front().topRow();
}

int MemoryScannerWindow::getSelectedBizhawkResultIndexLast() const
{
  QList<QTableWidgetSelectionRange> sel = m_ui.bizhawkScanTable->selectedRanges();
  if (sel.isEmpty())
    return -1;
  return sel.front().bottomRow();
}

std::vector<u32> MemoryScannerWindow::getSelectedBizhawkScanResultRowsUniqueDescending() const
{
  std::vector<u32> rows;
  for (const QTableWidgetSelectionRange& range : m_ui.bizhawkScanTable->selectedRanges())
  {
    for (int r = range.topRow(); r <= range.bottomRow(); ++r)
    {
      if (r >= 0 && static_cast<u32>(r) < m_bizhawk_scanner.GetResultCount())
        rows.push_back(static_cast<u32>(r));
    }
  }

  std::sort(rows.begin(), rows.end());
  rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
  std::sort(rows.begin(), rows.end(), std::greater<u32>());
  return rows;
}

void MemoryScannerWindow::freezeSelectedBizhawkScanResults()
{
  const int indexFirst = getSelectedBizhawkResultIndexFirst();
  if (indexFirst < 0)
    return;

  const int indexLast = getSelectedBizhawkResultIndexLast();
  const MemoryWatchList::DisplayType display_type = getBizhawkDisplayType();
  const bool is_signed = (display_type == MemoryWatchList::DisplayType::Signed);

  const bool all_frozen = bizhawkScanSelectionAllFrozen();
  if (all_frozen)
  {
    for (int index = indexFirst; index <= indexLast; index++)
    {
      const MemoryScan::Result& res = m_bizhawk_scanner.GetResults()[static_cast<u32>(index)];
      if (const std::optional<u32> entry_index =
            FindWatchListIndexForAddressAndSize(m_result_freezes, res.address, m_bizhawk_scanner.GetSize()))
        m_result_freezes.RemoveEntry(entry_index.value());
    }
  }
  else
  {
    for (int index = indexFirst; index <= indexLast; index++)
    {
      const MemoryScan::Result& res = m_bizhawk_scanner.GetResults()[static_cast<u32>(index)];

      if (!m_result_freezes.AddEntry({}, res.address, m_bizhawk_scanner.GetSize(), is_signed, true, display_type))
      {
        if (const std::optional<u32> entry_index =
              FindWatchListIndexForAddressAndSize(m_result_freezes, res.address, m_bizhawk_scanner.GetSize()))
          m_result_freezes.SetEntryFreeze(entry_index.value(), true);
      }
    }
  }

  m_result_freezes.UpdateValues();
  refreshScanResultFreezeHighlights();
  showFreezeFeedback(m_ui.bizhawkScanTable, indexFirst, indexLast, indexLast - indexFirst + 1);
  if (g_main_window)
    g_main_window->refreshGlobalMemoryFreezeDecorations();
}

void MemoryScannerWindow::deleteSelectedBizhawkScanResults()
{
  const std::vector<u32> rows = getSelectedBizhawkScanResultRowsUniqueDescending();
  if (rows.empty())
    return;

  removeResultFreezesForBizhawkRows(rows);

  for (const u32 row : rows)
    m_bizhawk_scanner.RemoveResult(row);

  updateBizhawkResults();
}

void MemoryScannerWindow::bizhawkAddSelectedToWatchClicked()
{
  const int indexFirst = getSelectedBizhawkResultIndexFirst();
  const int indexLast = getSelectedBizhawkResultIndexLast();
  if (indexFirst < 0)
    return;

  for (int index = indexFirst; index <= indexLast; index++)
  {
    const MemoryScan::Result& res = m_bizhawk_scanner.GetResults()[static_cast<u32>(index)];
    const MemoryWatchList::DisplayType display_type = getBizhawkDisplayType();
    const bool is_signed = (display_type == MemoryWatchList::DisplayType::Signed);
    if (RamWatchWindow* const ram_watch = g_main_window->getRamWatchWindow())
      ram_watch->addWatch({}, res.address, m_bizhawk_scanner.GetSize(), is_signed, false, display_type);
    m_watch.AddEntry({}, res.address, m_bizhawk_scanner.GetSize(), is_signed, false, display_type);
    updateWatch();
  }
}

void MemoryScannerWindow::bizhawkScanCurrentItemChanged(QTableWidgetItem* current, QTableWidgetItem* /*previous*/)
{
  if (m_bizhawk_add_watch)
    m_bizhawk_add_watch->setEnabled(QtHost::IsSystemValid() && (current != nullptr));
}

void MemoryScannerWindow::bizhawkScanItemChanged(QTableWidgetItem* item)
{
  const u32 index = static_cast<u32>(item->row());
  switch (item->column())
  {
    case 1:
    {
      const MemoryAccessSize sz = m_bizhawk_scanner.GetSize();
      const std::optional<u32> parsed = parseBizhawkSearchText(item->text(), sz, getBizhawkDisplayType());
      if (parsed.has_value())
        m_bizhawk_scanner.SetResultValue(index, parsed.value());
    }
    break;

    default:
      break;
  }
}

void MemoryScannerWindow::bizhawkScanItemDoubleClicked(QTableWidgetItem* item)
{
  const QModelIndex index = m_ui.bizhawkScanTable->indexFromItem(item);
  if (!index.isValid() || index.column() != 0)
    return;

  tryOpenAddressInMemoryEditor(item->data(Qt::UserRole).toUInt());
}

void MemoryScannerWindow::updateScanUi()
{
  m_scanner.UpdateResultsValues();
  m_bizhawk_scanner.UpdateResultsValues();
  m_watch.UpdateValues();
  m_result_freezes.UpdateValues();

  if (m_ui.mainTabWidget->currentIndex() == 0)
    updateBizhawkResultsValues();
  else
    updateResultsValues();

  updateWatchValues();
}

void MemoryScannerWindow::onEmulatedFrameEnd()
{
  if (!QtHost::IsSystemValid())
    return;

  const bool auto_search = m_bizhawk_search_every_frame && m_bizhawk_search_every_frame->isChecked();
  const bool bizhawk_tab = (m_ui.mainTabWidget->currentIndex() == 0);

  if (auto_search)
  {
    m_bizhawk_scanner.UpdateResultsValues();
    if (bizhawkShouldSearchAgain() && prepareBizhawkSearchOperatorAndValue())
    {
      m_bizhawk_scanner.SearchAgain();
      if (bizhawk_tab)
        updateBizhawkResults();
    }
    else if (bizhawk_tab)
    {
      updateBizhawkResultsValues();
    }
    return;
  }

  if (bizhawk_tab)
  {
    m_bizhawk_scanner.UpdateResultsValues();
    updateBizhawkResultsValues();
  }
}

void MemoryScannerWindow::refreshGlobalFreezeHighlighting()
{
  refreshScanResultFreezeHighlights();

  for (int row = 0; row < m_ui.watchTable->rowCount() && row < static_cast<int>(m_watch.GetEntryCount()); ++row)
  {
    const MemoryWatchList::Entry& entry = m_watch.GetEntry(static_cast<u32>(row));
    const QColor bg = IntegratedWatchRowBackground(entry);
    for (int c = 0; c < m_ui.watchTable->columnCount(); ++c)
    {
      if (QTableWidgetItem* const it = m_ui.watchTable->item(row, c))
        it->setBackground(bg.isValid() ? QBrush(bg) : QBrush());
    }
  }
}

void MemoryScannerWindow::setupIntegratedWatchTableExtensions()
{
  m_ui.watchTable->setContextMenuPolicy(Qt::CustomContextMenu);
  connect(m_ui.watchTable, &QWidget::customContextMenuRequested, this,
          &MemoryScannerWindow::onIntegratedWatchTableContextMenuRequested);

  // Parent shortcuts to the watch table so they only apply when this subtree has focus (not the scan results).
  QTableWidget* const wt = m_ui.watchTable;
  const Qt::ShortcutContext ctx = Qt::WidgetWithChildrenShortcut;

  {
    auto* const sc = new QShortcut(QKeySequence::Delete, wt);
    sc->setContext(ctx);
    connect(sc, &QShortcut::activated, this, &MemoryScannerWindow::removeWatchClicked);
  }
  {
    auto* const sc = new QShortcut(QKeySequence::Copy, wt);
    sc->setContext(ctx);
    connect(sc, &QShortcut::activated, this, &MemoryScannerWindow::integratedWatchCopySelection);
  }
  {
    auto* const sc = new QShortcut(QKeySequence(Qt::Key_Return), wt);
    sc->setContext(ctx);
    connect(sc, &QShortcut::activated, this, &MemoryScannerWindow::integratedWatchPokeSelection);
  }
  {
    auto* const sc = new QShortcut(QKeySequence(Qt::Key_Enter), wt);
    sc->setContext(ctx);
    connect(sc, &QShortcut::activated, this, &MemoryScannerWindow::integratedWatchPokeSelection);
  }
  {
    auto* const sc = new QShortcut(QKeySequence::SelectAll, wt);
    sc->setContext(ctx);
    connect(sc, &QShortcut::activated, this, [this]() { m_ui.watchTable->selectAll(); });
  }
  {
    auto* const sc = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_F), wt);
    sc->setContext(ctx);
    connect(sc, &QShortcut::activated, this, &MemoryScannerWindow::freezeWatchClicked);
  }
}

void MemoryScannerWindow::onIntegratedWatchTableContextMenuRequested(const QPoint& pos)
{
  if (m_watch.GetEntryCount() == 0 || m_ui.watchTable->rowCount() == 0)
    return;

  QMenu* const menu = QtUtils::NewPopupMenu(this);
  const int first = getSelectedWatchIndexFirst();
  const bool has_sel = (first >= 0);

  if (!has_sel)
    return;

  const bool all_frozen = [&]() {
    const int last = getSelectedWatchIndexLast();
    for (int i = first; i <= last; i++)
    {
      if (!m_watch.GetEntry(static_cast<u32>(i)).freeze)
        return false;
    }
    return true;
  }();

  menu->addAction(tr("&Edit"), this, &MemoryScannerWindow::integratedWatchEditSelection);
  menu->addAction(tr("&Remove"), this, &MemoryScannerWindow::removeWatchClicked);
  menu->addAction(tr("&Duplicate"), this, &MemoryScannerWindow::integratedWatchDuplicateSelection);
  menu->addAction(all_frozen ? tr("&Unfreeze Address") : tr("&Freeze Address"), this,
                  &MemoryScannerWindow::freezeWatchClicked);
  menu->addAction(tr("&Poke"), this, &MemoryScannerWindow::integratedWatchPokeSelection);
  menu->addAction(tr("View in Memory Editor"), this, &MemoryScannerWindow::integratedWatchViewInMemoryEditor);
  menu->addSeparator();
  menu->addAction(tr("Add Breakpoint..."), this, &MemoryScannerWindow::integratedWatchAddBreakpointForSelection);
  menu->addSeparator();
  menu->addAction(tr("&Copy"), this, &MemoryScannerWindow::integratedWatchCopySelection);

  menu->popup(m_ui.watchTable->viewport()->mapToGlobal(pos));
}

void MemoryScannerWindow::integratedWatchEditSelection()
{
  RamWatchWindow* const rw = g_main_window->getRamWatchWindow();
  if (!rw)
    return;

  const int first = getSelectedWatchIndexFirst();
  const int last = getSelectedWatchIndexLast();
  if (first < 0 || first != last)
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Information, windowTitle(),
                             tr("Select a single watch row to edit."));
    return;
  }

  auto entries = m_watch.GetEntries();
  MemoryWatchList::Entry edited = entries[static_cast<size_t>(first)];
  if (!rw->promptWatchEntry(&edited, tr("Edit Watch"), true, QString::fromStdString(edited.description), this))
    return;

  const MemoryWatchList::Entry& orig = entries[static_cast<size_t>(first)];
  const bool reset_state =
    (edited.size != orig.size || edited.big_endian != orig.big_endian || edited.address != orig.address);
  if (reset_state)
  {
    edited.value = 0;
    edited.previous_value = 0;
    edited.original_value = 0;
    edited.change_count = 0;
    edited.changed = false;
  }

  entries[static_cast<size_t>(first)] = edited;
  m_watch.SetEntries(std::move(entries), true);
  updateWatch();
  saveWatches();
  if (g_main_window)
    g_main_window->refreshGlobalMemoryFreezeDecorations();
}

void MemoryScannerWindow::integratedWatchDuplicateSelection()
{
  const int first = getSelectedWatchIndexFirst();
  const int last = getSelectedWatchIndexLast();
  if (first < 0)
    return;

  for (int i = last; i >= first; i--)
  {
    const MemoryWatchList::Entry e = m_watch.GetEntry(static_cast<u32>(i));
    m_watch.AddEntry(e, true, false);
  }

  updateWatch();
  saveWatches();
}

void MemoryScannerWindow::integratedWatchCopySelection()
{
  QString text;
  const int first = getSelectedWatchIndexFirst();
  const int last = getSelectedWatchIndexLast();
  if (first < 0)
    return;

  for (int i = first; i <= last; i++)
  {
    const MemoryWatchList::Entry& e = m_watch.GetEntry(static_cast<u32>(i));
    if (!text.isEmpty())
      text.append(QLatin1Char('\n'));
    text.append(QStringLiteral("%1\t%2\t%3")
                    .arg(QString::fromStdString(e.description))
                    .arg(formatHexValue(e.address, MemoryAccessSize::Word))
                    .arg(formatHexAndDecValue(e.value, e.size, e.is_signed)));
  }

  QApplication::clipboard()->setText(text);
}

void MemoryScannerWindow::integratedWatchPokeSelection()
{
  const int row = getSelectedWatchIndexFirst();
  if (row < 0)
    return;

  const MemoryWatchList::Entry& entry = m_watch.GetEntry(static_cast<u32>(row));
  bool ok = false;
  const QString text = QInputDialog::getText(this, windowTitle(), tr("Poke value:"), QLineEdit::Normal,
                                             formatHexAndDecValue(entry.value, entry.size, entry.is_signed), &ok);
  if (!ok || text.trimmed().isEmpty())
    return;

  std::optional<u32> parsed;
  if (entry.is_signed)
  {
    const std::optional<s32> sv = StringUtil::FromChars<s32>(text.trimmed().toStdString());
    if (sv.has_value())
      parsed = static_cast<u32>(sv.value());
  }
  else
  {
    parsed = StringUtil::FromCharsWithOptionalBase<u32>(text.trimmed().toStdString());
  }

  if (!parsed.has_value())
    return;

  m_watch.SetEntryValue(static_cast<u32>(row), parsed.value());
  updateWatch();
}

void MemoryScannerWindow::integratedWatchAddBreakpointForSelection()
{
  const int first = getSelectedWatchIndexFirst();
  const int last = getSelectedWatchIndexLast();
  if (first < 0)
    return;

  const QStringList options = {tr("Read"), tr("Write")};
  bool ok = false;
  const QString option =
    QInputDialog::getItem(this, windowTitle(), tr("Breakpoint type:"), options, 0, false, &ok);
  if (!ok || option.isEmpty())
    return;

  const CPU::BreakpointType type =
    (option == tr("Write")) ? CPU::BreakpointType::Write : CPU::BreakpointType::Read;

  std::vector<VirtualMemoryAddress> addresses;
  for (int i = first; i <= last; i++)
    addresses.push_back(m_watch.GetEntry(static_cast<u32>(i)).address);

  Host::RunOnCoreThread([this, addresses = std::move(addresses), type]() {
    bool failed = false;
    for (const VirtualMemoryAddress address : addresses)
      failed |= !CPU::AddBreakpoint(type, address, false, true);

    Host::RunOnUIThread([this, failed]() {
      if (failed)
      {
        QtUtils::AsyncMessageBox(this, QMessageBox::Warning, windowTitle(),
                                 tr("One or more breakpoints could not be added."));
        return;
      }

      if (g_main_window)
        g_main_window->ensureDebuggerVisibleAndRefreshBreakpoints();
    });
  });
}

void MemoryScannerWindow::integratedWatchViewInMemoryEditor()
{
  const int row = getSelectedWatchIndexFirst();
  if (row < 0)
    return;

  tryOpenAddressInMemoryEditor(m_watch.GetEntry(static_cast<u32>(row)).address);
}

std::string MemoryScannerWindow::getWatchSavePath(bool saving)
{
  std::string ret;

  if (m_watch_save_filename.empty())
    return ret;

  const std::string dir = Path::Combine(EmuFolders::DataRoot, "watches");
  if (saving && !FileSystem::DirectoryExists(dir.c_str()))
  {
    Error error;
    if (!FileSystem::CreateDirectory(dir.c_str(), false, &error))
    {
      QtUtils::AsyncMessageBox(
        this, QMessageBox::Critical, windowTitle(),
        tr("Failed to create watches directory: %1").arg(QString::fromStdString(error.GetDescription())));
      return ret;
    }
  }

  ret = Path::Combine(dir, m_watch_save_filename);
  return ret;
}

void MemoryScannerWindow::saveWatches()
{
  if (!m_watch.HasEntriesChanged())
    return;

  const std::string path = getWatchSavePath(true);
  if (path.empty())
    return;

  Error error;
  if (!m_watch.SaveToFile(path.c_str(), &error))
  {
    QtUtils::AsyncMessageBox(
      this, QMessageBox::Critical, windowTitle(),
      tr("Failed to save watches to file: %1").arg(QString::fromStdString(error.GetDescription())));
  }
}

void MemoryScannerWindow::reloadWatches()
{
  saveWatches();

  m_watch.ClearEntries();

  const std::string path = getWatchSavePath(false);
  if (!path.empty() && FileSystem::FileExists(path.c_str()))
  {
    Error error;
    if (!m_watch.LoadFromFile(path.c_str(), &error))
    {
      QtUtils::AsyncMessageBox(
        this, QMessageBox::Critical, windowTitle(),
        tr("Failed to load watches from file: %1").arg(QString::fromStdString(error.GetDescription())));
    }
  }

  updateWatch();
}

void MemoryScannerWindow::clearWatches()
{
  saveWatches();

  m_watch.ClearEntries();
  updateWatch();
}
