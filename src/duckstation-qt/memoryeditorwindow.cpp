// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "memoryeditorwindow.h"
#include "mainwindow.h"
#include "qthost.h"
#include "ramwatchwindow.h"
#include "qtutils.h"

#include "core/bus.h"
#include "core/cpu_code_cache.h"
#include "core/cpu_core_private.h"
#include "core/memory_scanner.h"

#include "common/assert.h"
#include "common/string_util.h"

#include <QtGui/QShortcut>
#include <QtGui/QClipboard>
#include <QtGui/QGuiApplication>
#include <QtWidgets/QAbstractScrollArea>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QLabel>
#include <QtWidgets/QMenu>
#include <algorithm>
#include <bit>

#include "moc_memoryeditorwindow.cpp"

static constexpr int TIMER_REFRESH_INTERVAL_MS = 100;

static int GetHexDigitsForByteWidth(const size_t byte_width)
{
  return static_cast<int>(std::clamp<size_t>(byte_width, 1, 4) * 2);
}

static QString HexPokePrefillFromMemory(VirtualMemoryAddress start_address, MemoryAccessSize access_size, int hex_digits)
{
  u32 raw = 0;
  switch (access_size)
  {
    case MemoryAccessSize::Byte:
    {
      u8 v = 0;
      if (!CPU::SafeReadMemoryByte(start_address, &v))
        return QStringLiteral("0");
      raw = v;
    }
    break;

    case MemoryAccessSize::HalfWord:
    {
      u16 v = 0;
      if (!CPU::SafeReadMemoryHalfWord(start_address, &v))
        return QStringLiteral("0");
      raw = v;
    }
    break;

    case MemoryAccessSize::Word:
    default:
      if (!CPU::SafeReadMemoryWord(start_address, &raw))
        return QStringLiteral("0");
      break;
  }

  return QStringLiteral("%1").arg(raw, hex_digits, 16, QChar('0')).toUpper();
}

static bool IsWatchableAddress(VirtualMemoryAddress address)
{
  if ((address & CPU::SCRATCHPAD_ADDR_MASK) == CPU::SCRATCHPAD_ADDR &&
      (address & CPU::SCRATCHPAD_OFFSET_MASK) < CPU::SCRATCHPAD_SIZE)
  {
    return true;
  }

  const PhysicalMemoryAddress phys_address = CPU::VirtualAddressToPhysical(address);
  return (phys_address < Bus::RAM_MIRROR_END);
}

MemoryEditorWindow::MemoryEditorWindow(u32 instance_number, QWidget* parent /* = nullptr */) : QWidget(parent)
{
  m_instance_number = std::max<u32>(instance_number, 1);
  m_window_geometry_key = QStringLiteral("MemoryEditorWindow%1").arg(m_instance_number);

  m_ui.setupUi(this);
  setWindowTitle(tr("Memory Editor #%1").arg(m_instance_number));
  setupAdditionalUi();
  connectSignals();
  updateUIEnabled();
  updateMemoryViewRegion();
  updateDataInspector();
  m_freeze_watches.RegisterForFrameEndFreezeWrites();
}

MemoryEditorWindow::~MemoryEditorWindow() = default;

void MemoryEditorWindow::onSystemStarted()
{
  updateUIEnabled();
}

void MemoryEditorWindow::onSystemDestroyed()
{
  updateUIEnabled();
}

void MemoryEditorWindow::onSystemPaused()
{
  updateUIEnabled();
  refreshAll();
}

void MemoryEditorWindow::onSystemResumed()
{
  updateUIEnabled();
}

void MemoryEditorWindow::timerRefresh()
{
  m_freeze_watches.UpdateValues();
  updateFreezeHighlights();
  m_ui.memoryView->forceRefresh();
  updateDataInspector();
  updateStatusLabel();
}

void MemoryEditorWindow::refreshAll()
{
  m_freeze_watches.UpdateValues();
  updateFreezeHighlights();
  m_ui.memoryView->forceRefresh();
  updateDataInspector();
  updateStatusLabel();
}

void MemoryEditorWindow::onMemoryViewTopAddressChanged(size_t address)
{
  m_ui.address->setText(formatAddress(static_cast<VirtualMemoryAddress>(address)));
}

void MemoryEditorWindow::onAddressEditingFinished()
{
  QString address_str = m_ui.address->text();
  if (address_str.startsWith(QStringLiteral("0x")) || address_str.startsWith(QStringLiteral("0X")))
    address_str = address_str.mid(2);

  const std::optional<VirtualMemoryAddress> address =
    StringUtil::FromChars<VirtualMemoryAddress>(address_str.toStdString(), 16);
  if (!address.has_value())
  {
    m_ui.address->setText(formatAddress(static_cast<VirtualMemoryAddress>(m_ui.memoryView->topAddress())));
    return;
  }

  scrollToMemoryAddress(address.value());
}

void MemoryEditorWindow::onDumpAddressTriggered()
{
  std::optional<VirtualMemoryAddress> address =
    QtUtils::PromptForAddress(this, windowTitle(), tr("Enter memory address:"), false);
  if (!address.has_value())
    return;

  scrollToMemoryAddress(address.value());
}

void MemoryEditorWindow::onMemoryRegionButtonToggled(QAbstractButton*, bool checked)
{
  if (!checked)
    return;

  updateMemoryViewRegion();
}

void MemoryEditorWindow::onDataInspectorBaseButtonToggled(QAbstractButton*, bool checked)
{
  if (!checked)
    return;

  updateDataInspector();
}

void MemoryEditorWindow::onDataInspectorEndianButtonToggled(QAbstractButton*, bool checked)
{
  if (!checked)
    return;

  updateDataInspector();
}

void MemoryEditorWindow::onMemorySearchTriggered()
{
  m_ui.memoryView->clearHighlightRange();

  const QString pattern_str = m_ui.memorySearchString->text();
  if (pattern_str.isEmpty())
    return;

  std::vector<u8> pattern;
  std::vector<u8> mask;
  u8 spattern = 0;
  u8 smask = 0;
  bool msb = false;

  pattern.reserve(static_cast<size_t>(pattern_str.length()) / 2);
  mask.reserve(static_cast<size_t>(pattern_str.length()) / 2);

  for (int i = 0; i < pattern_str.length(); i++)
  {
    const QChar ch = pattern_str[i];
    if (ch == ' ')
      continue;

    if (ch == '?')
    {
      spattern = (spattern << 4);
      smask = (smask << 4);
    }
    else if (ch.isDigit())
    {
      spattern = (spattern << 4) | static_cast<u8>(ch.digitValue());
      smask = (smask << 4) | 0xF;
    }
    else if (ch.unicode() >= 'a' && ch.unicode() <= 'f')
    {
      spattern = (spattern << 4) | (0xA + static_cast<u8>(ch.unicode() - 'a'));
      smask = (smask << 4) | 0xF;
    }
    else if (ch.unicode() >= 'A' && ch.unicode() <= 'F')
    {
      spattern = (spattern << 4) | (0xA + static_cast<u8>(ch.unicode() - 'A'));
      smask = (smask << 4) | 0xF;
    }
    else
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                               tr("Invalid search pattern. It should contain hex digits or question marks."));
      return;
    }

    if (msb)
    {
      pattern.push_back(spattern);
      mask.push_back(smask);
      spattern = 0;
      smask = 0;
    }

    msb = !msb;
  }

  if (msb)
  {
    // partial byte on the end
    spattern = (spattern << 4);
    smask = (smask << 4);
    pattern.push_back(spattern);
    mask.push_back(smask);
  }

  if (pattern.empty())
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             tr("Invalid search pattern. It should contain hex digits or question marks."));
    return;
  }

  std::optional<PhysicalMemoryAddress> found_address =
    Bus::SearchMemory(m_next_memory_search_address, pattern.data(), mask.data(), static_cast<u32>(pattern.size()));
  bool wrapped_around = false;
  if (!found_address.has_value())
  {
    found_address = Bus::SearchMemory(0, pattern.data(), mask.data(), static_cast<u32>(pattern.size()));
    if (!found_address.has_value())
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), tr("Pattern not found in memory."));
      return;
    }

    wrapped_around = true;
  }

  m_next_memory_search_address = found_address.value() + 1;
  if (scrollToMemoryAddress(found_address.value()))
  {
    const size_t highlight_offset = found_address.value() - m_ui.memoryView->addressOffset();
    m_ui.memoryView->setHighlightRange(highlight_offset, highlight_offset + pattern.size());
  }

  if (wrapped_around)
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Information, windowTitle(),
                             tr("Pattern found at 0x%1 (passed the end of memory).")
                               .arg(static_cast<uint>(found_address.value()), 8, 16, static_cast<QChar>('0')));
  }
  else
  {
    QtUtils::AsyncMessageBox(
      this, QMessageBox::Information, windowTitle(),
      tr("Pattern found at 0x%1.").arg(static_cast<uint>(found_address.value()), 8, 16, static_cast<QChar>('0')));
  }
}

void MemoryEditorWindow::onMemorySearchStringChanged(const QString&)
{
  m_next_memory_search_address = 0;
}

void MemoryEditorWindow::onCopySelectionTriggered()
{
  const std::vector<u8> bytes = m_ui.memoryView->copySelectionBytes();
  if (bytes.empty())
    return;

  QString text;
  text.reserve(static_cast<int>(bytes.size() * 2));
  for (size_t i = 0; i < bytes.size(); i++)
  {
    text.append(QString::asprintf("%02X", static_cast<uint>(bytes[i])));
  }

  if (QClipboard* const clipboard = QGuiApplication::clipboard())
    clipboard->setText(text);
}

void MemoryEditorWindow::onExportSelectionTriggered()
{
  const std::vector<u8> bytes = m_ui.memoryView->copySelectionBytesRendered();
  if (bytes.empty())
    return;

  QString text;
  text.reserve(static_cast<int>(bytes.size() * 3));
  for (size_t i = 0; i < bytes.size(); i++)
  {
    if (i > 0)
      text.append(' ');
    text.append(QString::asprintf("%02X", static_cast<uint>(bytes[i])));
  }

  if (QClipboard* const clipboard = QGuiApplication::clipboard())
    clipboard->setText(text);
}

void MemoryEditorWindow::onGroupWidthChanged(int index)
{
  const QVariant value = m_group_width_combo->itemData(index);
  const u32 group_width = value.isValid() ? value.toUInt() : 1;
  m_ui.memoryView->setGroupSize(group_width);
}

void MemoryEditorWindow::onFollowPointerTriggered()
{
  const size_t selected_address = m_ui.memoryView->selectedAddress();
  if (selected_address == MemoryViewWidget::INVALID_SELECTED_ADDRESS)
    return;

  u32 pointer_value = 0;
  if (!CPU::SafeReadMemoryWord(static_cast<VirtualMemoryAddress>(selected_address), &pointer_value))
    return;

  // BizHawk-style PSX pointer follow: only accept KSEG0 RAM pointers.
  if (pointer_value >= 0x80000000u && pointer_value < 0x80800000u)
    pointer_value &= 0x007FFFFFu;

  if (!scrollToMemoryAddress(static_cast<VirtualMemoryAddress>(pointer_value)))
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             tr("Pointer target is outside the active memory regions."));
  }
}

void MemoryEditorWindow::onInsertNOPTriggered()
{
  const size_t selected_address = m_ui.memoryView->selectedAddress();
  if (selected_address == MemoryViewWidget::INVALID_SELECTED_ADDRESS)
    return;

  const VirtualMemoryAddress address = static_cast<VirtualMemoryAddress>(selected_address);
  if ((address & 0x3u) != 0)
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), tr("Address must be 4-byte aligned."));
    return;
  }

  CPU::SafeWriteMemoryWord(address, 0x00000000u);
  invalidateRamPagesForRange(address, sizeof(u32));
  refreshAfterMemoryWrite();
}

void MemoryEditorWindow::onInsertReturnTriggered()
{
  const size_t selected_address = m_ui.memoryView->selectedAddress();
  if (selected_address == MemoryViewWidget::INVALID_SELECTED_ADDRESS)
    return;

  const VirtualMemoryAddress address = static_cast<VirtualMemoryAddress>(selected_address);
  if ((address & 0x3u) != 0)
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), tr("Address must be 4-byte aligned."));
    return;
  }

  CPU::SafeWriteMemoryWord(address, 0x03E00008u);     // JR RA
  CPU::SafeWriteMemoryWord(address + 4, 0x00000000u); // NOP delay slot
  invalidateRamPagesForRange(address, sizeof(u32) * 2);
  refreshAfterMemoryWrite();
}

void MemoryEditorWindow::onPokeTriggered()
{
  VirtualMemoryAddress start_address;
  u32 length = 0;
  if (!getSelectedRange(&start_address, &length))
    return;

  static constexpr MemoryAccessSize sizes[] = {MemoryAccessSize::Byte, MemoryAccessSize::HalfWord, MemoryAccessSize::Word};
  const MemoryAccessSize access_size = sizes[std::min(static_cast<size_t>(m_ui.memoryView->groupSize() >> 1), size_t(2))];
  const int hex_digits = GetHexDigitsForByteWidth(m_ui.memoryView->groupSize());
  const QString prefill = HexPokePrefillFromMemory(start_address, access_size, hex_digits);

  QDialog dialog(this);
  dialog.setWindowTitle(tr("Poke"));
  QFormLayout* layout = new QFormLayout(&dialog);
  QLineEdit* value_edit = new QLineEdit(prefill, &dialog);
  value_edit->setMaxLength(hex_digits + 2); // Optional 0x prefix.
  value_edit->setPlaceholderText(QStringLiteral("%1 hex digits").arg(hex_digits));
  value_edit->selectAll();
  QComboBox* endian_combo = new QComboBox(&dialog);
  endian_combo->addItem(tr("Little Endian"));
  endian_combo->addItem(tr("Big Endian"));
  layout->addRow(tr("Value (hex):"), value_edit);
  layout->addRow(tr("Endianness:"), endian_combo);
  QDialogButtonBox* button_box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
  layout->addWidget(button_box);
  connect(button_box, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
  connect(button_box, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
  if (dialog.exec() != QDialog::Accepted)
    return;

  std::string value_text = value_edit->text().trimmed().toStdString();
  if (StringUtil::StartsWithNoCase(value_text, "0x"))
    value_text.erase(0, 2);

  const std::optional<u32> value = StringUtil::FromChars<u32>(value_text, 16);
  if (!value.has_value())
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), tr("Invalid hex value."));
    return;
  }

  const bool big_endian = (endian_combo->currentIndex() == 1);
  for (u32 offset = 0; offset < length; offset += static_cast<u32>(m_ui.memoryView->groupSize()))
  {
    const VirtualMemoryAddress address = start_address + offset;
    switch (access_size)
    {
      case MemoryAccessSize::Byte:
        CPU::SafeWriteMemoryByte(address, Truncate8(value.value()));
        break;
      case MemoryAccessSize::HalfWord:
        CPU::SafeWriteMemoryHalfWord(address, big_endian ? ByteSwap(Truncate16(value.value())) : Truncate16(value.value()));
        break;
      case MemoryAccessSize::Word:
        CPU::SafeWriteMemoryWord(address, big_endian ? ByteSwap(value.value()) : value.value());
        break;
    }

    invalidateRamPagesForRange(address, static_cast<size_t>(m_ui.memoryView->groupSize()));
  }

  MemoryWatchList::UpdateRegisteredFrozenMemoryAfterPoke(start_address, length);
  refreshAfterMemoryWrite();
}

void MemoryEditorWindow::onAddToWatchAtCursorTriggered()
{
  const size_t selected_address = m_ui.memoryView->selectedAddress();
  if (selected_address == MemoryViewWidget::INVALID_SELECTED_ADDRESS)
    return;

  RamWatchWindow* const ram_watch = g_main_window->getRamWatchWindow();
  if (!ram_watch)
    return;

  const u32 group_size = std::max<u32>(1u, m_ui.memoryView->groupSize());
  const MemoryAccessSize size = (group_size >= 4) ? MemoryAccessSize::Word :
                                (group_size >= 2) ? MemoryAccessSize::HalfWord :
                                                    MemoryAccessSize::Byte;
  const u32 address = static_cast<u32>(selected_address);
  if (!IsWatchableAddress(address))
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             tr("Selected address is outside watchable RAM/Scratchpad regions."));
    return;
  }
  QtUtils::ShowOrRaiseWindow(ram_watch, g_main_window, true);
  ram_watch->addWatch({}, address, size, false, false);
}

void MemoryEditorWindow::onAddSelectionToWatchTriggered()
{
  VirtualMemoryAddress start_address;
  u32 length = 0;
  if (!getSelectedRange(&start_address, &length))
    return;

  RamWatchWindow* const ram_watch = g_main_window->getRamWatchWindow();
  if (!ram_watch)
    return;

  const u32 group_size = std::max<u32>(1u, m_ui.memoryView->groupSize());
  const MemoryAccessSize size = (group_size >= 4) ? MemoryAccessSize::Word :
                                (group_size >= 2) ? MemoryAccessSize::HalfWord :
                                                    MemoryAccessSize::Byte;
  u32 skipped = 0;
  QtUtils::ShowOrRaiseWindow(ram_watch, g_main_window, true);
  for (u32 offset = 0; offset < length; offset += group_size)
  {
    const u32 address = start_address + offset;
    if (!IsWatchableAddress(address))
    {
      skipped++;
      continue;
    }
    ram_watch->addWatch({}, address, size, false, false);
  }
  if (skipped > 0)
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Warning, windowTitle(),
                             tr("Skipped %1 address(es) outside watchable RAM/Scratchpad regions.").arg(skipped));
  }
}

void MemoryEditorWindow::onToggleFreezeTriggered()
{
  onToggleFreezeSelectionTriggered();
}

void MemoryEditorWindow::onToggleFreezeAtCursorTriggered()
{
  const size_t selected_address = m_ui.memoryView->selectedAddress();
  if (selected_address == MemoryViewWidget::INVALID_SELECTED_ADDRESS)
    return;

  const VirtualMemoryAddress address = static_cast<VirtualMemoryAddress>(selected_address);
  const u32 length = m_ui.memoryView->groupSize();
  const bool should_freeze = !isRangeFrozen(address, length);
  freezeRange(address, length, should_freeze);
  updateFreezeHighlights();
  updateStatusLabel();
  if (g_main_window)
    g_main_window->refreshGlobalMemoryFreezeDecorations();
}

void MemoryEditorWindow::onToggleFreezeSelectionTriggered()
{
  VirtualMemoryAddress start_address;
  u32 length = 0;
  if (!getSelectedRange(&start_address, &length))
    return;

  const bool should_freeze = !isRangeFrozen(start_address, length);
  freezeRange(start_address, length, should_freeze);
  updateFreezeHighlights();
  updateStatusLabel();
  if (g_main_window)
    g_main_window->refreshGlobalMemoryFreezeDecorations();
}

void MemoryEditorWindow::onClearAllFreezesTriggered()
{
  m_freeze_watches.ClearEntries();
  updateFreezeHighlights();
  updateStatusLabel();
  if (g_main_window)
    g_main_window->refreshGlobalMemoryFreezeDecorations();
}

void MemoryEditorWindow::onAddBreakpointTriggered()
{
  const size_t selected_address = m_ui.memoryView->selectedAddress();
  if (selected_address == MemoryViewWidget::INVALID_SELECTED_ADDRESS)
    return;

  const QStringList options = {tr("Execute"), tr("Read"), tr("Write")};
  bool ok = false;
  const QString option = QInputDialog::getItem(this, windowTitle(), tr("Breakpoint type:"), options, 0, false, &ok);
  if (!ok || option.isEmpty())
    return;

  CPU::BreakpointType type = CPU::BreakpointType::Execute;
  if (option == tr("Read"))
    type = CPU::BreakpointType::Read;
  else if (option == tr("Write"))
    type = CPU::BreakpointType::Write;

  Host::RunOnCoreThread([this, type, selected_address]() {
    const bool result = CPU::AddBreakpoint(type, static_cast<VirtualMemoryAddress>(selected_address), false, true);
    Host::RunOnUIThread([this, result]() {
      if (!result)
      {
        QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                                 tr("Failed to add breakpoint. It may already exist."));
        return;
      }

      if (g_main_window)
        g_main_window->ensureDebuggerVisibleAndRefreshBreakpoints();
    });
  });
}

void MemoryEditorWindow::onMemoryViewContextMenuRequested(const QPoint& point)
{
  QMenu* const menu = QtUtils::NewPopupMenu(this);
  menu->addAction(tr("Copy"), this, &MemoryEditorWindow::onCopySelectionTriggered);
  menu->addAction(tr("Export"), this, &MemoryEditorWindow::onExportSelectionTriggered);
  menu->addSeparator();
  menu->addAction(tr("Follow Pointer"), this, &MemoryEditorWindow::onFollowPointerTriggered);
  menu->addAction(tr("Poke..."), this, &MemoryEditorWindow::onPokeTriggered);
  menu->addAction(tr("Add to Watch at Cursor"), this, &MemoryEditorWindow::onAddToWatchAtCursorTriggered);
  menu->addAction(tr("Add Selection to Watch"), this, &MemoryEditorWindow::onAddSelectionToWatchTriggered);
  menu->addSeparator();
  menu->addAction(tr("Insert NOP"), this, &MemoryEditorWindow::onInsertNOPTriggered);
  menu->addAction(tr("Insert Return"), this, &MemoryEditorWindow::onInsertReturnTriggered);
  menu->addSeparator();
  menu->addAction(tr("Add Breakpoint..."), this, &MemoryEditorWindow::onAddBreakpointTriggered);
  menu->addSeparator();
  menu->addAction(tr("Unfreeze All"), this, &MemoryEditorWindow::onClearAllFreezesTriggered);
  menu->addAction(tr("Freeze / Unfreeze at Cursor"), this, &MemoryEditorWindow::onToggleFreezeAtCursorTriggered);
  menu->addAction(tr("Freeze / Unfreeze Selection"), this, &MemoryEditorWindow::onToggleFreezeSelectionTriggered);
  menu->popup(m_ui.memoryView->mapToGlobal(point));
}

void MemoryEditorWindow::onSelectionRangeChanged(size_t, size_t)
{
  updateStatusLabel();
}

bool MemoryEditorWindow::getSelectedRange(VirtualMemoryAddress* start_address, u32* length) const
{
  const size_t range_start = m_ui.memoryView->selectedRangeStartAddress();
  const size_t range_end = m_ui.memoryView->selectedRangeEndAddress();
  if (range_start == MemoryViewWidget::INVALID_SELECTED_ADDRESS || range_end == MemoryViewWidget::INVALID_SELECTED_ADDRESS ||
      range_end <= range_start)
  {
    return false;
  }

  *start_address = static_cast<VirtualMemoryAddress>(range_start);
  *length = static_cast<u32>(range_end - range_start);
  return true;
}

void MemoryEditorWindow::invalidateRamPagesForRange(VirtualMemoryAddress address, size_t byte_count)
{
  if (byte_count == 0)
    return;

  const PhysicalMemoryAddress phys_start = CPU::VirtualAddressToPhysical(address);
  if (phys_start >= Bus::g_ram_size)
    return;

  const u64 phys_end_u64 = static_cast<u64>(phys_start) + byte_count - 1;
  const PhysicalMemoryAddress phys_end = static_cast<PhysicalMemoryAddress>(phys_end_u64);
  const u32 start_page = static_cast<u32>(phys_start) >> HOST_PAGE_SHIFT;
  const u32 end_page = static_cast<u32>(phys_end) >> HOST_PAGE_SHIFT;
  Host::RunOnCoreThread([start_page, end_page]() {
    for (u32 i = start_page; i <= end_page; i++)
    {
      if (Bus::g_ram_code_bits[i])
        CPU::CodeCache::InvalidateBlocksWithPageIndex(i);
    }
  });
}

void MemoryEditorWindow::refreshAfterMemoryWrite()
{
  m_ui.memoryView->forceRefresh();
  updateDataInspector();
  updateStatusLabel();
}

void MemoryEditorWindow::updateFreezeHighlights()
{
  std::vector<std::pair<size_t, size_t>> ranges;
  const size_t region_start = m_ui.memoryView->addressOffset();
  const size_t region_end = region_start + m_ui.memoryView->dataSize();

  std::vector<MemoryWatchList::FrozenPhysicalRange> frozen;
  MemoryWatchList::CollectRegisteredFrozenPhysicalRanges(&frozen);
  for (const MemoryWatchList::FrozenPhysicalRange& fr : frozen)
  {
    const u64 fr_end = static_cast<u64>(fr.start) + static_cast<u64>(fr.byte_length);
    const u64 isect_lo = std::max(static_cast<u64>(region_start), static_cast<u64>(fr.start));
    const u64 isect_hi = std::min(static_cast<u64>(region_end), fr_end);
    if (isect_lo < isect_hi)
    {
      ranges.emplace_back(static_cast<size_t>(isect_lo - region_start),
                          static_cast<size_t>(isect_hi - region_start));
    }
  }

  m_ui.memoryView->setFrozenHighlightRanges(std::move(ranges));
}

void MemoryEditorWindow::updateStatusLabel()
{
  const size_t selected_address = m_ui.memoryView->selectedAddress();
  const size_t range_start = m_ui.memoryView->selectedRangeStartAddress();
  const size_t range_end = m_ui.memoryView->selectedRangeEndAddress();
  const u32 selection_length =
    (range_start != MemoryViewWidget::INVALID_SELECTED_ADDRESS && range_end > range_start) ?
      static_cast<u32>(range_end - range_start) :
      0u;

  QString value_summary = tr("<none>");
  if (selected_address != MemoryViewWidget::INVALID_SELECTED_ADDRESS)
  {
    u32 value = 0;
    if (CPU::SafeReadMemoryWord(static_cast<VirtualMemoryAddress>(selected_address), &value))
      value_summary = QString::asprintf("0x%08X", value);
  }

  const QString cursor_text =
    (selected_address != MemoryViewWidget::INVALID_SELECTED_ADDRESS) ?
      formatAddress(static_cast<VirtualMemoryAddress>(selected_address)) :
      tr("<none>");
  const u32 freeze_count = m_freeze_watches.GetEntryCount();
  m_status_label->setText(
    tr("Cursor: %1 | Selection: %2 bytes | Value: %3 | Frozen entries: %4")
      .arg(cursor_text)
      .arg(selection_length)
      .arg(value_summary)
      .arg(freeze_count));
}

void MemoryEditorWindow::freezeRange(VirtualMemoryAddress address, u32 length, bool freeze)
{
  const u32 group_size = std::max<u32>(1u, m_ui.memoryView->groupSize());
  for (u32 offset = 0; offset < length; offset += group_size)
  {
    const u32 current_address = address + offset;
    if (freeze)
    {
      m_freeze_watches.AddEntry({}, current_address,
                                (group_size == 4) ? MemoryAccessSize::Word :
                                (group_size == 2) ? MemoryAccessSize::HalfWord :
                                                    MemoryAccessSize::Byte,
                                false, true);
    }
    else
    {
      m_freeze_watches.RemoveEntryByAddress(current_address);
    }
  }
}

bool MemoryEditorWindow::isRangeFrozen(VirtualMemoryAddress address, u32 length) const
{
  const u32 group_size = std::max<u32>(1u, m_ui.memoryView->groupSize());
  for (u32 offset = 0; offset < length; offset += group_size)
  {
    const std::optional<MemoryWatchList::Entry> entry = m_freeze_watches.GetEntryByAddress(address + offset);
    if (!entry.has_value() || !entry->freeze)
      return false;
  }
  return true;
}

QString MemoryEditorWindow::formatAddress(VirtualMemoryAddress address)
{
  return QString::asprintf("0x%08X", static_cast<uint>(address));
}

void MemoryEditorWindow::setIfChanged(QLineEdit* const widget, const QString& text)
{
  if (widget->text() == text)
    return;

  widget->setText(text);
  widget->setCursorPosition(0);
}

QString MemoryEditorWindow::formatNumber(u64 value, bool is_signed, int byte_size) const
{
  QString ret;

  QString prefix;
  int base;
  int width;

  if (m_ui.dataInspectorOctal->isChecked())
  {
    prefix = QStringLiteral("0");
    base = 8;
    width = 0;
  }
  else if (m_ui.dataInspectorHexadecimal->isChecked())
  {
    prefix = QStringLiteral("0x");
    base = 16;
    width = byte_size * 2;
  }
  else
  {
    // prefix = QString();
    base = 10;
    width = 0;
  }

  switch (byte_size)
  {
    case 1:
    {
      if (is_signed)
      {
        if (static_cast<s8>(value) < 0)
        {
          ret = QStringLiteral("%1").arg(static_cast<s8>(value), width, base, QChar('0'));
          ret.insert(1, prefix);
        }
        else
        {
          ret = QStringLiteral("%1%2").arg(prefix).arg(static_cast<s8>(value), width, base, QChar('0'));
        }
      }
      else
      {
        ret = QStringLiteral("%1%2").arg(prefix).arg(static_cast<u8>(value), width, base, QChar('0'));
      }
    }
    break;

    case 2:
    {
      if (is_signed)
      {
        if (static_cast<s16>(value) < 0)
        {
          ret = QStringLiteral("%1").arg(static_cast<s16>(value), width, base, QChar('0'));
          ret.insert(1, prefix);
        }
        else
        {
          ret = QStringLiteral("%1%2").arg(prefix).arg(static_cast<s16>(value), width, base, QChar('0'));
        }
      }
      else
      {
        ret = QStringLiteral("%1%2").arg(prefix).arg(static_cast<u16>(value), width, base, QChar('0'));
      }
    }
    break;

    case 4:
    {
      if (is_signed)
      {
        if (static_cast<s32>(value) < 0)
        {
          ret = QStringLiteral("%1").arg(static_cast<s32>(value), width, base, QChar('0'));
          ret.insert(1, prefix);
        }
        else
        {
          ret = QStringLiteral("%1%2").arg(prefix).arg(static_cast<s32>(value), width, base, QChar('0'));
        }
      }
      else
      {
        ret = QStringLiteral("%1%2").arg(prefix).arg(static_cast<u32>(value), width, base, QChar('0'));
      }
    }
    break;

    case 8:
    {
      if (is_signed)
      {
        if (static_cast<s64>(value) < 0)
        {
          ret = QStringLiteral("%1").arg(static_cast<s64>(value), width, base, QChar('0'));
          ret.insert(1, prefix);
        }
        else
        {
          ret = QStringLiteral("%1%2").arg(prefix).arg(static_cast<s64>(value), width, base, QChar('0'));
        }
      }
      else
      {
        ret = QStringLiteral("%1%2").arg(prefix).arg(static_cast<u64>(value), width, base, QChar('0'));
      }
    }
    break;

    default:
      break;
  }

  return ret;
}

void MemoryEditorWindow::setupAdditionalUi()
{
  const QFont& fixed_font = QtHost::GetFixedFont();
  m_ui.memoryView->setFont(fixed_font);
  m_ui.memoryRegionRAM->setText(tr("Main RAM"));
  m_ui.memoryRegionEXP1->hide();
  m_ui.memoryRegionBIOS->hide();

  m_group_width_combo = new QComboBox(this);
  m_group_width_combo->setObjectName(QStringLiteral("groupWidthCombo"));
  m_group_width_combo->addItem(tr("1 byte view"), 1);
  m_group_width_combo->addItem(tr("2 byte view"), 2);
  m_group_width_combo->addItem(tr("4 byte view"), 4);
  m_group_width_combo->setCurrentIndex(2);
  m_ui.horizontalLayout->addWidget(new QLabel(tr("View:"), this));
  m_ui.horizontalLayout->addWidget(m_group_width_combo);
  m_ui.memoryView->setGroupSize(4);
  m_ui.memoryView->setContextMenuPolicy(Qt::CustomContextMenu);
  m_status_label = new QLabel(this);
  m_status_label->setObjectName(QStringLiteral("memoryEditorStatusLabel"));
  m_ui.verticalLayout->addWidget(m_status_label);

  // Set minimum width for data inspector.
  m_ui.dataInspectorAddress->setFont(fixed_font);
  m_ui.dataInspectorUnsignedByte->setFont(fixed_font);
  m_ui.dataInspectorSignedByte->setFont(fixed_font);
  m_ui.dataInspectorUnsignedHalfword->setFont(fixed_font);
  m_ui.dataInspectorSignedHalfword->setFont(fixed_font);
  m_ui.dataInspectorUnsignedWord->setFont(fixed_font);
  m_ui.dataInspectorSignedWord->setFont(fixed_font);
  m_ui.dataInspectorUnsignedDoubleWord->setFont(fixed_font);
  m_ui.dataInspectorSignedDoubleWord->setFont(fixed_font);
  m_ui.dataInspectorFloat32->setFont(fixed_font);
  m_ui.dataInspectorFloat64->setFont(fixed_font);
  m_ui.dataInspectorASCIICharacter->setFont(fixed_font);
  m_ui.dataInspectorUTF8String->setFont(fixed_font);
  m_ui.dataInspectorSignedDoubleWord->setMinimumWidth(
    QFontMetrics(fixed_font).size(0, QStringLiteral("-8888888888888888888888")).width());

  // Default selection.
  m_ui.memoryRegionRAM->setChecked(true);
  m_ui.dataInspectorHexadecimal->setChecked(true);
  m_ui.dataInspectorLittleEndian->setChecked(true);
}

void MemoryEditorWindow::connectSignals()
{
  connect(g_core_thread, &CoreThread::systemPaused, this, &MemoryEditorWindow::onSystemPaused);
  connect(g_core_thread, &CoreThread::systemResumed, this, &MemoryEditorWindow::onSystemResumed);
  connect(g_core_thread, &CoreThread::systemStarted, this, &MemoryEditorWindow::onSystemStarted);
  connect(g_core_thread, &CoreThread::systemDestroyed, this, &MemoryEditorWindow::onSystemDestroyed);

  connect(m_ui.address, &QLineEdit::editingFinished, this, &MemoryEditorWindow::onAddressEditingFinished);

  connect(m_ui.memoryView, &MemoryViewWidget::topAddressChanged, this,
          &MemoryEditorWindow::onMemoryViewTopAddressChanged);
  connect(m_ui.memoryView, &MemoryViewWidget::selectedAddressChanged, this, &MemoryEditorWindow::updateDataInspector);
  connect(m_ui.memoryView, &MemoryViewWidget::selectionRangeChanged, this, &MemoryEditorWindow::onSelectionRangeChanged);
  connect(m_ui.memoryRegionButtonGroup, &QButtonGroup::buttonToggled, this,
          &MemoryEditorWindow::onMemoryRegionButtonToggled);
  connect(m_ui.endianButtonGroup, &QButtonGroup::buttonToggled, this,
          &MemoryEditorWindow::onDataInspectorEndianButtonToggled);
  connect(m_ui.baseButtonGroup, &QButtonGroup::buttonToggled, this,
          &MemoryEditorWindow::onDataInspectorBaseButtonToggled);

  connect(m_ui.memorySearch, &QPushButton::clicked, this, &MemoryEditorWindow::onMemorySearchTriggered);
  connect(m_ui.memorySearchString, &QLineEdit::textChanged, this, &MemoryEditorWindow::onMemorySearchStringChanged);
  connect(m_group_width_combo, &QComboBox::currentIndexChanged, this, &MemoryEditorWindow::onGroupWidthChanged);
  connect(m_ui.memoryView, &QWidget::customContextMenuRequested, this, &MemoryEditorWindow::onMemoryViewContextMenuRequested);

  connect(&m_refresh_timer, &QTimer::timeout, this, &MemoryEditorWindow::timerRefresh);
  m_refresh_timer.setInterval(TIMER_REFRESH_INTERVAL_MS);

  m_go_shortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_G), this);
  connect(m_go_shortcut, &QShortcut::activated, this, &MemoryEditorWindow::onDumpAddressTriggered);
  m_copy_shortcut = new QShortcut(QKeySequence::Copy, this);
  connect(m_copy_shortcut, &QShortcut::activated, this, &MemoryEditorWindow::onCopySelectionTriggered);
  m_export_shortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_E), this);
  connect(m_export_shortcut, &QShortcut::activated, this, &MemoryEditorWindow::onExportSelectionTriggered);
  m_follow_pointer_shortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_F), this);
  connect(m_follow_pointer_shortcut, &QShortcut::activated, this, &MemoryEditorWindow::onFollowPointerTriggered);
  m_poke_shortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_P), this);
  connect(m_poke_shortcut, &QShortcut::activated, this, &MemoryEditorWindow::onPokeTriggered);
  m_insert_nop_shortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_N), this);
  connect(m_insert_nop_shortcut, &QShortcut::activated, this, &MemoryEditorWindow::onInsertNOPTriggered);
  m_insert_return_shortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_R), this);
  connect(m_insert_return_shortcut, &QShortcut::activated, this, &MemoryEditorWindow::onInsertReturnTriggered);
  m_toggle_freeze_shortcut = new QShortcut(QKeySequence(Qt::Key_Space), this);
  connect(m_toggle_freeze_shortcut, &QShortcut::activated, this, &MemoryEditorWindow::onToggleFreezeSelectionTriggered);
  updateStatusLabel();
}

void MemoryEditorWindow::updateUIEnabled()
{
  const bool system_valid = QtHost::IsSystemValid();

  m_ui.memoryView->setEnabled(system_valid);
  m_ui.address->setEnabled(system_valid);
  m_ui.memoryRegionRAM->setEnabled(system_valid);
  m_ui.memoryRegionEXP1->setEnabled(false);
  m_ui.memoryRegionScratchpad->setEnabled(system_valid);
  m_ui.memoryRegionBIOS->setEnabled(false);
  m_ui.memorySearch->setEnabled(system_valid);
  m_ui.memorySearchString->setEnabled(system_valid);
  m_ui.dataInspector->setEnabled(system_valid);
  m_go_shortcut->setEnabled(system_valid);
  m_copy_shortcut->setEnabled(system_valid);
  m_export_shortcut->setEnabled(system_valid);
  m_follow_pointer_shortcut->setEnabled(system_valid);
  m_poke_shortcut->setEnabled(system_valid);
  m_insert_nop_shortcut->setEnabled(system_valid);
  m_insert_return_shortcut->setEnabled(system_valid);
  m_toggle_freeze_shortcut->setEnabled(system_valid);

  // Partial/timer refreshes only active when not paused.
  const bool timer_active = system_valid && !QtHost::IsSystemPaused();
  if (m_refresh_timer.isActive() != timer_active)
    timer_active ? m_refresh_timer.start() : m_refresh_timer.stop();
}

void MemoryEditorWindow::closeEvent(QCloseEvent* event)
{
  QtUtils::SaveWindowGeometry(m_window_geometry_key.toStdString(), this);
  QWidget::closeEvent(event);
  emit closed();
}

bool MemoryEditorWindow::scrollToMemoryAddress(VirtualMemoryAddress address)
{
  const PhysicalMemoryAddress phys_address = CPU::VirtualAddressToPhysical(address);
  std::optional<Bus::MemoryRegion> region = Bus::GetMemoryRegionForAddress(phys_address);
  if (!region.has_value())
    return false;

  if (region.value() == Bus::MemoryRegion::Scratchpad)
    m_ui.memoryRegionScratchpad->setChecked(true);
  else if (region.value() == Bus::MemoryRegion::RAM)
    m_ui.memoryRegionRAM->setChecked(true);
  else
    return false;

  const PhysicalMemoryAddress offset = phys_address - Bus::GetMemoryRegionStart(region.value());
  m_ui.memoryView->scrollToOffset(offset);
  return true;
}

void MemoryEditorWindow::updateMemoryViewRegion()
{
  const Bus::MemoryRegion region =
    m_ui.memoryRegionScratchpad->isChecked() ? Bus::MemoryRegion::Scratchpad : Bus::MemoryRegion::RAM;

  static constexpr auto edit_ram_callback = [](size_t offset, size_t count) {
    // shouldn't happen
    if (offset > Bus::g_ram_size || count == 0)
      return;

    MemoryWatchList::UpdateRegisteredFrozenMemoryAfterPoke(static_cast<u32>(offset), static_cast<u32>(count));
    const u32 start_page = static_cast<u32>(offset) >> HOST_PAGE_SHIFT;
    const u32 end_page = static_cast<u32>(offset + count - 1) >> HOST_PAGE_SHIFT;
    Host::RunOnCoreThread([start_page, end_page]() {
      for (u32 i = start_page; i <= end_page; i++)
      {
        if (Bus::g_ram_code_bits[i])
          CPU::CodeCache::InvalidateBlocksWithPageIndex(i);
      }
    });
  };

  const PhysicalMemoryAddress start = Bus::GetMemoryRegionStart(region);
  const PhysicalMemoryAddress end = Bus::GetMemoryRegionEnd(region);
  void* const mem_ptr = Bus::GetMemoryRegionPointer(region);
  const bool mem_writable = Bus::IsMemoryRegionWritable(region);
  const MemoryViewWidget::EditCallback edit_callback =
    ((region == Bus::MemoryRegion::RAM) ? static_cast<MemoryViewWidget::EditCallback>(edit_ram_callback) : nullptr);
  m_ui.memoryView->setData(start, mem_ptr, end - start, mem_writable, edit_callback);
  updateFreezeHighlights();
}

void MemoryEditorWindow::updateDataInspector()
{
  const size_t address = m_ui.memoryView->selectedAddress();
  if (address == MemoryViewWidget::INVALID_SELECTED_ADDRESS)
  {
    m_ui.dataInspectorAddress->clear();
    m_ui.dataInspectorUnsignedByte->clear();
    m_ui.dataInspectorSignedByte->clear();
    m_ui.dataInspectorUnsignedHalfword->clear();
    m_ui.dataInspectorSignedHalfword->clear();
    m_ui.dataInspectorUnsignedWord->clear();
    m_ui.dataInspectorSignedWord->clear();
    m_ui.dataInspectorUnsignedDoubleWord->clear();
    m_ui.dataInspectorSignedDoubleWord->clear();
    m_ui.dataInspectorFloat32->clear();
    m_ui.dataInspectorFloat64->clear();
    m_ui.dataInspectorASCIICharacter->clear();
    m_ui.dataInspectorUTF8String->clear();
    return;
  }

  u8 value8 = 0;
  u16 value16 = 0;
  u32 value32 = 0;
  CPU::SafeReadMemoryWord(static_cast<VirtualMemoryAddress>(address), &value32);

  const bool big_endian = m_ui.dataInspectorBigEndian->isChecked();
  if (big_endian)
  {
    value8 = Truncate8(value32);
    value16 = ByteSwap(Truncate16(value32));
    value32 = ByteSwap(value32);
  }
  else
  {
    value8 = Truncate8(value32);
    value16 = Truncate16(value32);
  }

  setIfChanged(m_ui.dataInspectorAddress, formatAddress(static_cast<VirtualMemoryAddress>(address)));
  setIfChanged(m_ui.dataInspectorUnsignedByte, formatNumber(value8, false, 1));
  setIfChanged(m_ui.dataInspectorSignedByte, formatNumber(value8, true, 1));
  setIfChanged(m_ui.dataInspectorUnsignedHalfword, formatNumber(value16, false, 2));
  setIfChanged(m_ui.dataInspectorSignedHalfword, formatNumber(value16, true, 2));
  setIfChanged(m_ui.dataInspectorUnsignedWord, formatNumber(value32, false, 4));
  setIfChanged(m_ui.dataInspectorSignedWord, formatNumber(value32, true, 4));
  m_ui.dataInspectorUnsignedDoubleWord->clear();
  m_ui.dataInspectorSignedDoubleWord->clear();
  setIfChanged(m_ui.dataInspectorFloat32, QString::number(std::bit_cast<float>(value32)));
  m_ui.dataInspectorFloat64->clear();

  if (value8 >= 0x20 && value8 <= 0x7E)
  {
    m_ui.dataInspectorASCIICharacter->setText(QStringLiteral("'%1'").arg(static_cast<QChar>(value8)));

    SmallString str;
    CPU::SafeReadMemoryCString(static_cast<VirtualMemoryAddress>(address), &str, 32);

    // only display printable characters
    for (size_t i = 0; i < str.length(); i++)
    {
      if (str[i] < 0x20 || str[i] > 0x7E)
      {
        str.resize(static_cast<u32>(i));
        break;
      }
    }
    if (!str.empty())
    {
      str.prepend('\"');
      str.append('\"');
      setIfChanged(m_ui.dataInspectorUTF8String, QtUtils::StringViewToQString(str));
    }
    else
    {
      m_ui.dataInspectorUTF8String->clear();
    }
  }
  else
  {
    setIfChanged(m_ui.dataInspectorASCIICharacter,
                 QStringLiteral("'\\x%1'").arg(static_cast<uint>(value8), 2, 16, QChar('0')));
    m_ui.dataInspectorUTF8String->clear();
  }
}
