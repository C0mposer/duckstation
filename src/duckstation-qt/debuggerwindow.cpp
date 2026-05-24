// SPDX-FileCopyrightText: 2019-2025 Connor McLaughlin <stenzek@gmail.com>
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "debuggerwindow.h"
#include "debuggermodels.h"
#include "mainwindow.h"
#include "memoryviewwidget.h"
#include "qthost.h"
#include "qtutils.h"
#include "ramwatchwindow.h"

#include "core/bus.h"
#include "core/cpu_code_cache.h"
#include "core/cpu_core_private.h"
#include "core/memory_scanner.h"

#include "common/assert.h"
#include "common/log.h"
#include "common/string_util.h"

#include <QtCore/QEvent>
#include <QtCore/QSignalBlocker>
#include <QtGui/QClipboard>
#include <QtGui/QCursor>
#include <QtGui/QFontDatabase>
#include <QtGui/QGuiApplication>
#include <QtGui/QKeyEvent>
#include <QtGui/QKeySequence>
#include <QtGui/QShortcut>
#include <QtWidgets/QAbstractScrollArea>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QApplication>
#include <QtWidgets/QMenu>
#include <QtWidgets/QMessageBox>
#include <algorithm>

#include "moc_debuggerwindow.cpp"

using namespace Qt::StringLiterals;

namespace {

void InstallRecursiveEventFilter(QObject* filter_obj, QWidget* root)
{
  if (!filter_obj || !root)
    return;

  root->installEventFilter(filter_obj);
  const QObjectList& children = root->children();
  for (QObject* child : children)
  {
    if (QWidget* w = qobject_cast<QWidget*>(child))
      InstallRecursiveEventFilter(filter_obj, w);
  }
}

bool IsDebuggerPokeKeyPress(const QKeyEvent* ke)
{
  return ke->key() == Qt::Key_P && (ke->modifiers() & Qt::ControlModifier) != 0 &&
         (ke->modifiers() & Qt::ShiftModifier) == 0 && !ke->isAutoRepeat();
}

} // namespace

LOG_CHANNEL(Host);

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

DebuggerWindow::DebuggerWindow(QWidget* parent /* = nullptr */)
  : QMainWindow(parent), m_active_memory_region(Bus::MemoryRegion::Count)
{
  qApp->installEventFilter(this);
  m_memory_freeze_watches.RegisterForFrameEndFreezeWrites();

  m_ui.setupUi(this);
  setupAdditionalUi();
  connectSignals();
  createModels();
  setMemoryViewRegion(Bus::MemoryRegion::RAM);
  if (QtHost::IsSystemValid() && QtHost::IsSystemPaused())
    onSystemPaused();
  else if (QtHost::IsSystemValid())
    onSystemStarted();
  else
    onSystemDestroyed();
}

DebuggerWindow::~DebuggerWindow()
{
  qApp->removeEventFilter(this);
  m_memory_freeze_watches.UnregisterForFrameEndFreezeWrites();
}

void DebuggerWindow::onSystemStarted()
{
  setUIEnabled(false, true);
}

void DebuggerWindow::onSystemDestroyed()
{
  setUIEnabled(false, false);
}

void DebuggerWindow::onSystemPaused()
{
  setUIEnabled(true, true);
  refreshAll();

  m_ui.actionPause->setChecked(true);
}

void DebuggerWindow::onSystemResumed()
{
  setUIEnabled(false, true);
  m_ui.codeView->invalidatePC();
  m_ui.actionPause->setChecked(false);
}

void DebuggerWindow::reportMessage(const QString& message)
{
  m_ui.statusbar->showMessage(message, 0);
}

void DebuggerWindow::timerRefresh()
{
  m_memory_freeze_watches.UpdateValues();
  updateMemoryFreezeHighlights();
  m_ui.memoryView->forceRefresh();
  updateMemoryStatusLabel();
}

void DebuggerWindow::refreshAll()
{
  m_registers_model->updateValues();
  m_stack_model->invalidateView();
  m_memory_freeze_watches.UpdateValues();
  updateMemoryFreezeHighlights();
  m_ui.memoryView->forceRefresh();
  updateMemoryStatusLabel();

  m_ui.codeView->setPC(CPU::g_state.pc);
  scrollToPC(false);
}

void DebuggerWindow::scrollToPC(bool center)
{
  return scrollToCodeAddress(CPU::g_state.pc, center);
}

void DebuggerWindow::scrollToCodeAddress(VirtualMemoryAddress address, bool center)
{
  m_ui.codeView->scrollToAddress(address, center);
  m_ui.codeView->setSelectedAddress(address);
}

void DebuggerWindow::onPauseActionTriggered(bool paused)
{
  if (!paused)
  {
    saveCurrentState();
    setUIEnabled(false, true);
  }

  g_core_thread->setSystemPaused(paused);
}

void DebuggerWindow::onRunToCursorTriggered()
{
  std::optional<VirtualMemoryAddress> addr = m_ui.codeView->getSelectedAddress();
  if (!addr.has_value())
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), tr("No address selected."));
    return;
  }

  CPU::AddBreakpoint(CPU::BreakpointType::Execute, addr.value(), true, true);
  g_core_thread->setSystemPaused(false);
}

void DebuggerWindow::onGoToPCTriggered()
{
  if (QtHost::IsSystemPaused())
  {
    scrollToPC(true);
    return;
  }

  // Sample PC on the core thread; reading g_state.pc from the UI thread while executing is racy.
  Host::RunOnCoreThread([]() {
    const VirtualMemoryAddress pc = CPU::g_state.pc;
    Host::RunOnUIThread([pc]() {
      DebuggerWindow* const win = g_main_window->getDebuggerWindow();
      if (!win)
        return;

      win->scrollToCodeAddress(pc, true);
    });
  });
}

void DebuggerWindow::onGoToAddressTriggered()
{
  std::optional<VirtualMemoryAddress> address =
    QtUtils::PromptForAddress(this, windowTitle(), tr("Enter code address:"), true);
  if (!address.has_value())
    return;

  scrollToCodeAddress(address.value(), true);
}

void DebuggerWindow::onDumpAddressTriggered()
{
  std::optional<VirtualMemoryAddress> address =
    QtUtils::PromptForAddress(this, windowTitle(), tr("Enter memory address:"), false);
  if (!address.has_value())
    return;

  scrollToMemoryAddress(address.value());
}

void DebuggerWindow::onTraceTriggered()
{
  Host::RunOnCoreThread([]() {
    const bool trace_enabled = !CPU::IsTraceEnabled();
    if (trace_enabled)
      CPU::StartTrace();
    else
      CPU::StopTrace();

    Host::RunOnUIThread([trace_enabled]() {
      DebuggerWindow* const win = g_main_window->getDebuggerWindow();
      if (!win)
        return;

      if (trace_enabled)
      {
        QtUtils::AsyncMessageBox(
          win, QMessageBox::Critical, win->windowTitle(),
          tr("Trace logging started to cpu_log.txt.\nThis file can be several gigabytes, so be aware of SSD wear."));
      }
      else
      {
        QtUtils::AsyncMessageBox(win, QMessageBox::Critical, win->windowTitle(),
                                 tr("Trace logging to cpu_log.txt stopped."));
      }
    });
  });
}

void DebuggerWindow::onAddBreakpointTriggered()
{
  DebuggerAddBreakpointDialog* const dlg = new DebuggerAddBreakpointDialog(this);
  dlg->setAttribute(Qt::WA_DeleteOnClose);
  connect(dlg, &QDialog::accepted, this, [this, dlg] { addBreakpoint(dlg->getType(), dlg->getAddress()); });
  dlg->open();
}

void DebuggerWindow::onToggleBreakpointTriggered()
{
  std::optional<VirtualMemoryAddress> address = m_ui.codeView->getSelectedAddress();
  if (!address.has_value())
    return;

  toggleBreakpoint(address.value());
}

void DebuggerWindow::onClearBreakpointsTriggered()
{
  clearBreakpoints();
}

void DebuggerWindow::onBreakpointListContextMenuRequested(const QPoint& pos)
{
  QMenu* const menu = QtUtils::NewPopupMenu(this);

  menu->addAction(m_ui.actionAddBreakpoint->icon(), tr("&Add Breakpoint..."), this,
                  &DebuggerWindow::onAddBreakpointTriggered);
  menu->addAction(m_ui.actionClearBreakpoints->icon(), tr("&Clear Breakpoints"), this,
                  &DebuggerWindow::onClearBreakpointsTriggered);
  menu->addSeparator();

  const QList<QTreeWidgetItem*> selected = m_ui.breakpointsWidget->selectedItems();
  if (selected.size() == 1)
  {
    const QTreeWidgetItem* const item = selected[0];
    const u32 address = item->data(1, Qt::UserRole).toUInt();
    const CPU::BreakpointType type = static_cast<CPU::BreakpointType>(item->data(2, Qt::UserRole).toUInt());
    menu->addAction(tr("&Remove"), [this, address, type]() { removeBreakpoint(type, address); });
  }

  menu->popup(m_ui.breakpointsWidget->viewport()->mapToGlobal(pos));
}

void DebuggerWindow::onBreakpointListItemChanged(QTreeWidgetItem* item, int column)
{
  // checkbox
  if (column != 0)
    return;

  bool ok;
  const uint bp_addr = item->data(1, Qt::UserRole).toUInt(&ok);
  if (!ok)
    return;

  const uint bp_type = item->data(2, Qt::UserRole).toUInt(&ok);
  if (!ok)
    return;

  const bool enabled = (item->checkState(0) == Qt::Checked);

  Host::RunOnCoreThread([bp_addr, bp_type, enabled]() {
    CPU::SetBreakpointEnabled(static_cast<CPU::BreakpointType>(bp_type), bp_addr, enabled);
  });
}

void DebuggerWindow::onStepIntoActionTriggered()
{
  Assert(QtHost::IsSystemPaused());
  saveCurrentState();
  g_core_thread->singleStepCPU();
}

void DebuggerWindow::onStepOverActionTriggered()
{
  Assert(QtHost::IsSystemPaused());
  if (!CPU::AddStepOverBreakpoint())
  {
    onStepIntoActionTriggered();
    return;
  }

  // unpause to let it run to the breakpoint
  saveCurrentState();
  g_core_thread->setSystemPaused(false);
}

void DebuggerWindow::onStepOutActionTriggered()
{
  Assert(QtHost::IsSystemPaused());
  if (!CPU::AddStepOutBreakpoint())
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, tr("Debugger"),
                             tr("Failed to add step-out breakpoint, are you in a valid function?"));
    return;
  }

  // unpause to let it run to the breakpoint
  saveCurrentState();
  g_core_thread->setSystemPaused(false);
}

void DebuggerWindow::onCodeViewAddressActivated(VirtualMemoryAddress address)
{
  scrollToMemoryAddress(address);
}

void DebuggerWindow::onCodeViewToggleBreakpointActivated(VirtualMemoryAddress address)
{
  toggleBreakpoint(address);
}

void DebuggerWindow::onCodeViewCommentActivated(VirtualMemoryAddress address)
{
  if (!tryFollowLoadStore(address))
    toggleBreakpoint(address);
}

void DebuggerWindow::onCodeViewContextMenuRequested(const QPoint& pt)
{
  const VirtualMemoryAddress address = m_ui.codeView->getAddressAtPoint(pt);
  m_ui.codeView->setSelectedAddress(address);

  QMenu* const menu = QtUtils::NewPopupMenu(this);
  const QString address_string = QStringLiteral("0x%1").arg(static_cast<uint>(address), 8, 16, QChar('0'));
  menu->addAction(address_string)->setEnabled(false);
  menu->addAction(tr("Copy &Address"), [address_string]() { QApplication::clipboard()->setText(address_string); });
  menu->addSeparator();

  menu->addAction(QIcon::fromTheme("debug-toggle-breakpoint"_L1), tr("Toggle &Breakpoint"),
                  [this, address]() { toggleBreakpoint(address); });

  menu->addAction(QIcon::fromTheme("debugger-go-to-cursor"_L1), tr("&Run To Cursor"), [address]() {
    Host::RunOnCoreThread([address]() {
      CPU::AddBreakpoint(CPU::BreakpointType::Execute, address, true, true);
      g_core_thread->setSystemPaused(false);
    });
  });

  menu->addSeparator();
  menu->addAction(QIcon::fromTheme("debugger-go-to-address"_L1), tr("Insert &NOP (at selection)"),
                  this, &DebuggerWindow::insertNOPAtSelectedCodeAddress);
  menu->addAction(QIcon::fromTheme("debugger-go-to-address"_L1), tr("Insert &Return (JR RA + delay NOP)"),
                  this, &DebuggerWindow::insertReturnAtSelectedCodeAddress);

  menu->addSeparator();
  menu->addAction(QIcon::fromTheme("debugger-go-to-address"_L1), tr("View in &Dump"),
                  [this, address]() { scrollToMemoryAddress(address); });

  menu->addAction(QIcon::fromTheme("debug-trace-line"_L1), tr("&Follow Load/Store"),
                  [this, address]() { tryFollowLoadStore(address); });

  menu->popup(m_ui.codeView->mapToGlobal(pt));
}

void DebuggerWindow::onMemorySearchTriggered()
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
      m_ui.statusbar->showMessage(tr("Pattern not found."));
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
    m_ui.statusbar->showMessage(tr("Pattern found at 0x%1 (passed the end of memory).")
                                  .arg(static_cast<uint>(found_address.value()), 8, 16, static_cast<QChar>('0')));
  }
  else
  {
    m_ui.statusbar->showMessage(
      tr("Pattern found at 0x%1.").arg(static_cast<uint>(found_address.value()), 8, 16, static_cast<QChar>('0')));
  }
}

void DebuggerWindow::onMemorySearchStringChanged(const QString&)
{
  m_next_memory_search_address = 0;
}

void DebuggerWindow::closeEvent(QCloseEvent* event)
{
  QtUtils::SaveWindowGeometry(this);
  g_core_thread->disconnect(this);
  Host::RunOnCoreThread(&CPU::ClearBreakpoints);
  QMainWindow::closeEvent(event);
  emit closed();
}

void DebuggerWindow::setupAdditionalUi()
{
  const QFont& fixed_font = QtHost::GetFixedFont();
  m_ui.codeView->setFont(fixed_font);
  m_ui.codeView->updateRowHeight();
  m_ui.registerView->setFont(fixed_font);
  m_ui.memoryView->setFont(fixed_font);
  m_ui.stackView->setFont(fixed_font);

  m_ui.actionGoToAddress->setShortcut({});
  // Avoid stale generated UI still binding Go To PC to Ctrl+P (conflicts with memory/register poke).
  m_ui.actionGoToPC->setShortcut(QKeySequence(Qt::CTRL | Qt::SHIFT | Qt::Key_P));

  m_ui.codeView->setContextMenuPolicy(Qt::CustomContextMenu);
  m_ui.breakpointsWidget->setContextMenuPolicy(Qt::CustomContextMenu);
  m_ui.registerView->setContextMenuPolicy(Qt::CustomContextMenu);
  m_ui.memoryView->setContextMenuPolicy(Qt::CustomContextMenu);
  m_ui.memoryView->setFocusPolicy(Qt::StrongFocus);
  m_ui.memoryView->setGroupSize(4);

  m_memory_group_width_combo = new QComboBox(this);
  m_memory_group_width_combo->addItem(tr("1 byte view"), 1);
  m_memory_group_width_combo->addItem(tr("2 byte view"), 2);
  m_memory_group_width_combo->addItem(tr("4 byte view"), 4);
  m_memory_group_width_combo->setCurrentIndex(2);
  m_ui.horizontalLayout->insertWidget(4, new QLabel(tr("View:"), this));
  m_ui.horizontalLayout->insertWidget(5, m_memory_group_width_combo);

  m_memory_status_label = new QLabel(this);
  m_memory_status_label->setObjectName(QStringLiteral("debuggerMemoryStatusLabel"));
  m_ui.verticalLayout->addWidget(m_memory_status_label);

  setupMemoryDockShortcutsAndMenus();
  updateMemoryStatusLabel();

  InstallRecursiveEventFilter(this, m_ui.dockWidgetContents_3);
  InstallRecursiveEventFilter(this, m_ui.dockWidget_3);

  setCentralWidget(nullptr);
  delete m_ui.centralwidget;
}

void DebuggerWindow::connectSignals()
{
  connect(g_core_thread, &CoreThread::systemPaused, this, &DebuggerWindow::onSystemPaused);
  connect(g_core_thread, &CoreThread::systemResumed, this, &DebuggerWindow::onSystemResumed);
  connect(g_core_thread, &CoreThread::systemStarted, this, &DebuggerWindow::onSystemStarted);
  connect(g_core_thread, &CoreThread::systemDestroyed, this, &DebuggerWindow::onSystemDestroyed);

  connect(m_ui.actionPause, &QAction::triggered, this, &DebuggerWindow::onPauseActionTriggered);
  connect(m_ui.actionRunToCursor, &QAction::triggered, this, &DebuggerWindow::onRunToCursorTriggered);
  connect(m_ui.actionGoToPC, &QAction::triggered, this, &DebuggerWindow::onGoToPCTriggered);
  connect(m_ui.actionGoToAddress, &QAction::triggered, this, &DebuggerWindow::onGoToAddressTriggered);
  connect(m_ui.actionDumpAddress, &QAction::triggered, this, &DebuggerWindow::onDumpAddressTriggered);
  connect(m_ui.actionTrace, &QAction::triggered, this, &DebuggerWindow::onTraceTriggered);
  connect(m_ui.actionStepInto, &QAction::triggered, this, &DebuggerWindow::onStepIntoActionTriggered);
  connect(m_ui.actionStepOver, &QAction::triggered, this, &DebuggerWindow::onStepOverActionTriggered);
  connect(m_ui.actionStepOut, &QAction::triggered, this, &DebuggerWindow::onStepOutActionTriggered);
  connect(m_ui.actionAddBreakpoint, &QAction::triggered, this, &DebuggerWindow::onAddBreakpointTriggered);
  connect(m_ui.actionToggleBreakpoint, &QAction::triggered, this, &DebuggerWindow::onToggleBreakpointTriggered);
  connect(m_ui.actionClearBreakpoints, &QAction::triggered, this, &DebuggerWindow::onClearBreakpointsTriggered);
  connect(m_ui.actionClose, &QAction::triggered, this, &DebuggerWindow::close);
  connect(m_ui.codeView, &DebuggerCodeView::addressActivated, this, &DebuggerWindow::onCodeViewAddressActivated);
  connect(m_ui.codeView, &DebuggerCodeView::toggleBreakpointActivated, this,
          &DebuggerWindow::onCodeViewToggleBreakpointActivated);
  connect(m_ui.codeView, &DebuggerCodeView::commentActivated, this, &DebuggerWindow::onCodeViewCommentActivated);
  connect(m_ui.codeView, &QWidget::customContextMenuRequested, this, &DebuggerWindow::onCodeViewContextMenuRequested);
  connect(m_ui.breakpointsWidget, &QTreeWidget::customContextMenuRequested, this,
          &DebuggerWindow::onBreakpointListContextMenuRequested);
  connect(m_ui.breakpointsWidget, &QTreeWidget::itemChanged, this, &DebuggerWindow::onBreakpointListItemChanged);

  connect(m_ui.registerView, &QWidget::customContextMenuRequested, this,
          &DebuggerWindow::onRegisterViewContextMenuRequested);

  if (m_memory_group_width_combo)
    connect(m_memory_group_width_combo, &QComboBox::currentIndexChanged, this, &DebuggerWindow::onMemoryGroupWidthChanged);
  connect(m_ui.memoryView, &MemoryViewWidget::selectionRangeChanged, this, &DebuggerWindow::onSelectionRangeChanged);
  connect(m_ui.memoryView, &MemoryViewWidget::selectedAddressChanged, this, &DebuggerWindow::updateMemoryStatusLabel);
  connect(m_ui.memoryView, &QWidget::customContextMenuRequested, this,
          &DebuggerWindow::onMemoryViewContextMenuRequested);

  connect(m_ui.memoryRegionRAM, &QRadioButton::clicked, [this]() { setMemoryViewRegion(Bus::MemoryRegion::RAM); });
  connect(m_ui.memoryRegionEXP1, &QRadioButton::clicked, [this]() { setMemoryViewRegion(Bus::MemoryRegion::EXP1); });
  connect(m_ui.memoryRegionScratchpad, &QRadioButton::clicked,
          [this]() { setMemoryViewRegion(Bus::MemoryRegion::Scratchpad); });
  connect(m_ui.memoryRegionBIOS, &QRadioButton::clicked, [this]() { setMemoryViewRegion(Bus::MemoryRegion::BIOS); });

  connect(m_ui.memorySearch, &QPushButton::clicked, this, &DebuggerWindow::onMemorySearchTriggered);
  connect(m_ui.memorySearchString, &QLineEdit::textChanged, this, &DebuggerWindow::onMemorySearchStringChanged);

  connect(&m_refresh_timer, &QTimer::timeout, this, &DebuggerWindow::timerRefresh);
  m_refresh_timer.setInterval(TIMER_REFRESH_INTERVAL_MS);
}

void DebuggerWindow::createModels()
{
  m_registers_model = new DebuggerRegistersModel(this);
  m_ui.registerView->setModel(m_registers_model);
  // m_ui->registerView->resizeRowsToContents();

  m_stack_model = new DebuggerStackModel(this);
  m_ui.stackView->setModel(m_stack_model);

  m_ui.breakpointsWidget->setColumnWidth(0, 50);
  m_ui.breakpointsWidget->setColumnWidth(1, 80);
  m_ui.breakpointsWidget->setColumnWidth(2, 50);
  m_ui.breakpointsWidget->setColumnWidth(3, 40);
  m_ui.breakpointsWidget->setRootIsDecorated(false);
}

void DebuggerWindow::setUIEnabled(bool enabled, bool allow_pause)
{
  const bool read_only_views = (enabled || allow_pause);

  m_ui.actionPause->setEnabled(allow_pause);

  // Disable all UI elements that depend on execution state
  m_ui.codeView->setEnabled(read_only_views);
  m_ui.registerView->setEnabled(read_only_views);
  m_ui.stackView->setEnabled(read_only_views);
  m_ui.memoryView->setEnabled(read_only_views);
  m_ui.actionRunToCursor->setEnabled(enabled);
  // Disassembly navigation and breakpoint list edits are safe while running (core marshalling where needed).
  m_ui.actionAddBreakpoint->setEnabled(read_only_views);
  m_ui.actionToggleBreakpoint->setEnabled(read_only_views);
  m_ui.actionClearBreakpoints->setEnabled(read_only_views);
  m_ui.actionDumpAddress->setEnabled(read_only_views);
  m_ui.actionStepInto->setEnabled(enabled);
  m_ui.actionStepOver->setEnabled(enabled);
  m_ui.actionStepOut->setEnabled(enabled);
  m_ui.actionGoToAddress->setEnabled(read_only_views);
  m_ui.actionGoToPC->setEnabled(read_only_views);
  m_ui.actionTrace->setEnabled(enabled);
  m_ui.memoryRegionRAM->setEnabled(read_only_views);
  m_ui.memoryRegionEXP1->setEnabled(read_only_views);
  m_ui.memoryRegionScratchpad->setEnabled(read_only_views);
  m_ui.memoryRegionBIOS->setEnabled(read_only_views);
  m_ui.memorySearch->setEnabled(read_only_views);
  m_ui.memorySearchString->setEnabled(read_only_views);
  if (m_memory_group_width_combo)
    m_memory_group_width_combo->setEnabled(read_only_views);
  if (m_memory_status_label)
    m_memory_status_label->setEnabled(read_only_views);

  // Partial/timer refreshes only active when not paused.
  const bool timer_active = (!enabled && allow_pause);
  if (m_refresh_timer.isActive() != timer_active)
    timer_active ? m_refresh_timer.start() : m_refresh_timer.stop();
}

void DebuggerWindow::saveCurrentState()
{
  m_registers_model->saveCurrentValues();
  m_ui.memoryView->saveCurrentData();
}

void DebuggerWindow::setMemoryViewRegion(Bus::MemoryRegion region)
{
  if (m_active_memory_region == region)
    return;

  m_active_memory_region = region;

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

  m_ui.memoryRegionRAM->setChecked(region == Bus::MemoryRegion::RAM);
  m_ui.memoryRegionEXP1->setChecked(region == Bus::MemoryRegion::EXP1);
  m_ui.memoryRegionScratchpad->setChecked(region == Bus::MemoryRegion::Scratchpad);
  m_ui.memoryRegionBIOS->setChecked(region == Bus::MemoryRegion::BIOS);

  m_ui.memoryView->repaint();
}

void DebuggerWindow::toggleBreakpoint(VirtualMemoryAddress address)
{
  Host::RunOnCoreThread([address]() {
    const bool new_bp_state = !CPU::HasBreakpointAtAddress(CPU::BreakpointType::Execute, address);
    if (new_bp_state)
    {
      if (!CPU::AddBreakpoint(CPU::BreakpointType::Execute, address, false))
        return;
    }
    else
    {
      if (!CPU::RemoveBreakpoint(CPU::BreakpointType::Execute, address))
        return;
    }

    Host::RunOnUIThread([bps = CPU::CopyBreakpointList()]() {
      DebuggerWindow* const win = g_main_window->getDebuggerWindow();
      if (!win)
        return;

      win->refreshBreakpointList(bps);
    });
  });
}

void DebuggerWindow::clearBreakpoints()
{
  Host::RunOnCoreThread([]() {
    CPU::ClearBreakpoints();
    Host::RunOnUIThread([bps = CPU::CopyBreakpointList()]() {
      DebuggerWindow* const win = g_main_window->getDebuggerWindow();
      if (!win)
        return;

      win->refreshBreakpointList(bps);
    });
  });
}

bool DebuggerWindow::tryFollowLoadStore(VirtualMemoryAddress address)
{
  CPU::Instruction inst;
  if (!CPU::SafeReadInstruction(address, &inst.bits))
    return false;

  const std::optional<VirtualMemoryAddress> ea = GetLoadStoreEffectiveAddress(inst, &CPU::g_state.regs);
  if (!ea.has_value())
    return false;

  scrollToMemoryAddress(ea.value());
  return true;
}

bool DebuggerWindow::scrollToMemoryAddress(VirtualMemoryAddress address)
{
  const PhysicalMemoryAddress phys_address = CPU::VirtualAddressToPhysical(address);
  std::optional<Bus::MemoryRegion> region = Bus::GetMemoryRegionForAddress(phys_address);
  if (!region.has_value())
    return false;

  setMemoryViewRegion(region.value());

  const PhysicalMemoryAddress offset = phys_address - Bus::GetMemoryRegionStart(region.value());
  m_ui.memoryView->scrollToOffset(offset);
  return true;
}

void DebuggerWindow::refreshBreakpointList()
{
  Host::RunOnCoreThread([]() {
    Host::RunOnUIThread([bps = CPU::CopyBreakpointList()]() {
      DebuggerWindow* const win = g_main_window->getDebuggerWindow();
      if (!win)
        return;

      win->refreshBreakpointList(bps);
    });
  });
}

void DebuggerWindow::refreshBreakpointList(const CPU::BreakpointList& bps)
{
  while (m_ui.breakpointsWidget->topLevelItemCount() > 0)
    delete m_ui.breakpointsWidget->takeTopLevelItem(0);

  for (const CPU::Breakpoint& bp : bps)
  {
    QTreeWidgetItem* item = new QTreeWidgetItem();
    item->setFlags(item->flags() | Qt::ItemIsUserCheckable);
    item->setCheckState(0, bp.enabled ? Qt::Checked : Qt::Unchecked);
    item->setText(0, QString::asprintf("%u", bp.number));
    item->setText(1, QString::asprintf("0x%08X", bp.address));
    item->setText(2, QString::fromUtf8(CPU::GetBreakpointTypeName(bp.type)));
    item->setText(3, QString::asprintf("%u", bp.hit_count));
    item->setData(0, Qt::UserRole, bp.number);
    item->setData(1, Qt::UserRole, QVariant(static_cast<uint>(bp.address)));
    item->setData(2, Qt::UserRole, QVariant(static_cast<uint>(bp.type)));
    m_ui.breakpointsWidget->addTopLevelItem(item);
  }

  m_ui.codeView->updateBreakpointList(bps);
}

void DebuggerWindow::addBreakpoint(CPU::BreakpointType type, u32 address)
{
  Host::RunOnCoreThread([address, type]() {
    const bool result = CPU::AddBreakpoint(type, address);
    Host::RunOnUIThread([bps = CPU::CopyBreakpointList(), result]() {
      DebuggerWindow* const win = g_main_window->getDebuggerWindow();
      if (!win)
        return;

      if (!result)
      {
        QtUtils::AsyncMessageBox(win, QMessageBox::Critical, win->windowTitle(),
                                 tr("Failed to add breakpoint. A breakpoint may already exist at this address."));
        return;
      }

      win->refreshBreakpointList(bps);
    });
  });
}

void DebuggerWindow::removeBreakpoint(CPU::BreakpointType type, u32 address)
{
  Host::RunOnCoreThread([address, type]() {
    const bool result = CPU::RemoveBreakpoint(type, address);
    Host::RunOnUIThread([bps = CPU::CopyBreakpointList(), result]() {
      DebuggerWindow* const win = g_main_window->getDebuggerWindow();
      if (!win)
        return;

      if (!result)
      {
        QtUtils::AsyncMessageBox(win, QMessageBox::Critical, win->windowTitle(),
                                 tr("Failed to remove breakpoint. This breakpoint may not exist."));
        return;
      }

      win->refreshBreakpointList(bps);
    });
  });
}

void DebuggerWindow::updateBreakpointHitCounts(const CPU::BreakpointList& bps)
{
  for (size_t i = 0; i < bps.size(); i++)
  {
    const CPU::Breakpoint& bp = bps[i];
    QTreeWidgetItem* const item = m_ui.breakpointsWidget->topLevelItem(static_cast<int>(i));
    if (!item)
      continue;

    item->setText(3, QString::asprintf("%u", bp.hit_count));
  }
}

void DebuggerWindow::openRegisterEditorForRow(u32 row_index)
{
  if (row_index >= CPU::NUM_DEBUGGER_REGISTER_LIST_ENTRIES)
    return;

  if (!QtHost::IsSystemPaused())
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Information, windowTitle(),
                             tr("Register values can only be changed while the system is paused."));
    return;
  }

  const char* const reg_name = CPU::g_debugger_register_list[row_index].name;
  const QModelIndex value_index = m_registers_model->index(static_cast<int>(row_index), 1);
  const QString current_text = m_registers_model->data(value_index, Qt::DisplayRole).toString();

  bool ok = false;
  const QString text =
    QInputDialog::getText(this, tr("Edit Register"), tr("New value for %1 (hex):").arg(QString::fromUtf8(reg_name)),
                          QLineEdit::Normal, current_text, &ok);
  if (!ok)
    return;

  std::string value_text = text.trimmed().toStdString();
  if (value_text.empty())
    return;

  if (StringUtil::StartsWithNoCase(value_text, "0x"))
    value_text.erase(0, 2);

  const std::optional<u32> parsed = StringUtil::FromChars<u32>(value_text, 16);
  if (!parsed.has_value())
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), tr("Invalid hex value."));
    return;
  }

  const u32 new_value = parsed.value();
  Host::RunOnCoreThread([this, row_index, new_value]() {
    *CPU::g_debugger_register_list[row_index].value_ptr = new_value;
    Host::RunOnUIThread([this]() {
      m_registers_model->updateValues();
      m_ui.codeView->invalidatePC();
      m_ui.memoryView->forceRefresh();
    });
  });
}

void DebuggerWindow::onRegisterViewPokeOrEditShortcut()
{
  QModelIndex idx = m_ui.registerView->currentIndex();
  if (!idx.isValid())
  {
    const QModelIndexList rows = m_ui.registerView->selectionModel()->selectedRows();
    if (!rows.isEmpty())
      idx = rows.first();
  }
  if (!idx.isValid())
    return;

  openRegisterEditorForRow(static_cast<u32>(idx.row()));
}

void DebuggerWindow::onRegisterViewContextMenuRequested(const QPoint& pos)
{
  QModelIndex idx = m_ui.registerView->indexAt(pos);
  if (!idx.isValid())
    idx = m_ui.registerView->currentIndex();
  if (!idx.isValid())
    return;

  const u32 row = static_cast<u32>(idx.row());

  QMenu* const menu = QtUtils::NewPopupMenu(this);
  QAction* const edit_act = menu->addAction(tr("&Edit..."), [this, row]() { openRegisterEditorForRow(row); });
  edit_act->setEnabled(QtHost::IsSystemPaused());
  menu->popup(m_ui.registerView->viewport()->mapToGlobal(pos));
}

bool DebuggerWindow::eventFilter(QObject* watched, QEvent* event)
{
  if (event->type() == QEvent::KeyPress)
  {
    QKeyEvent* const ke = static_cast<QKeyEvent*>(event);
    QWidget* const fw = QApplication::focusWidget();
    if (fw && isAncestorOf(fw) && QtUtils::KeyEventMatchesTogglePauseHotkey(ke))
    {
      if (m_ui.actionPause->isEnabled())
      {
        g_core_thread->setSystemPaused(!QtHost::IsSystemPaused());
        return true;
      }
    }

    // Ctrl+P poke: installEventFilter on qApp does not see KeyPresses destined to child widgets, and
    // QShortcut is unreliable here (native memory view, QAction order). Recursive filters on the Memory
    // and Registers docks run before normal key handling for the widget that received the key.
    QWidget* const watched_widget = qobject_cast<QWidget*>(watched);
    if (watched_widget && isAncestorOf(watched_widget) && IsDebuggerPokeKeyPress(ke))
    {
      if (m_ui.dockWidgetContents_3->isAncestorOf(watched_widget) || watched_widget == m_ui.dockWidgetContents_3)
      {
        onMemoryViewPoke();
        return true;
      }
      if (m_ui.dockWidget_3->isAncestorOf(watched_widget) || watched_widget == m_ui.dockWidget_3)
      {
        onRegisterViewPokeOrEditShortcut();
        return true;
      }
    }
  }

  return QMainWindow::eventFilter(watched, event);
}

void DebuggerWindow::setupMemoryDockShortcutsAndMenus()
{
  auto* const code_goto = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_G), m_ui.codeView);
  code_goto->setContext(Qt::WidgetWithChildrenShortcut);
  connect(code_goto, &QShortcut::activated, this, &DebuggerWindow::onGoToAddressTriggered);

  auto* const code_nop = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_N), m_ui.codeView);
  code_nop->setContext(Qt::WidgetWithChildrenShortcut);
  connect(code_nop, &QShortcut::activated, this, &DebuggerWindow::insertNOPAtSelectedCodeAddress);

  auto* const code_ret = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_R), m_ui.codeView);
  code_ret->setContext(Qt::WidgetWithChildrenShortcut);
  connect(code_ret, &QShortcut::activated, this, &DebuggerWindow::insertReturnAtSelectedCodeAddress);

  auto* const mem_goto = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_G), m_ui.memoryView);
  mem_goto->setContext(Qt::WidgetWithChildrenShortcut);
  connect(mem_goto, &QShortcut::activated, this, &DebuggerWindow::onDumpAddressTriggered);

  auto* const mem_follow = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_F), m_ui.memoryView);
  mem_follow->setContext(Qt::WidgetWithChildrenShortcut);
  connect(mem_follow, &QShortcut::activated, this, &DebuggerWindow::onMemoryViewFollowPointer);

  auto* const mem_copy = new QShortcut(QKeySequence::Copy, m_ui.memoryView);
  mem_copy->setContext(Qt::WidgetWithChildrenShortcut);
  connect(mem_copy, &QShortcut::activated, this, &DebuggerWindow::onMemoryViewCopySelection);

  auto* const mem_export = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_E), m_ui.memoryView);
  mem_export->setContext(Qt::WidgetWithChildrenShortcut);
  connect(mem_export, &QShortcut::activated, this, &DebuggerWindow::onMemoryViewExportSelection);

  auto* const mem_nop = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_N), m_ui.memoryView);
  mem_nop->setContext(Qt::WidgetWithChildrenShortcut);
  connect(mem_nop, &QShortcut::activated, this, &DebuggerWindow::onMemoryViewInsertNOP);

  auto* const mem_ret = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_R), m_ui.memoryView);
  mem_ret->setContext(Qt::WidgetWithChildrenShortcut);
  connect(mem_ret, &QShortcut::activated, this, &DebuggerWindow::onMemoryViewInsertReturn);

  auto* const mem_freeze = new QShortcut(QKeySequence(Qt::Key_Space), m_ui.memoryView);
  mem_freeze->setContext(Qt::WidgetWithChildrenShortcut);
  connect(mem_freeze, &QShortcut::activated, this, &DebuggerWindow::onMemoryViewToggleFreezeSelection);
}

void DebuggerWindow::invalidateRamPagesForRange(VirtualMemoryAddress address, size_t byte_count)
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

void DebuggerWindow::onMemoryGroupWidthChanged(int index)
{
  if (!m_memory_group_width_combo)
    return;

  const QVariant value = m_memory_group_width_combo->itemData(index);
  const u32 group_width = value.isValid() ? value.toUInt() : 1;
  m_ui.memoryView->setGroupSize(group_width);
}

void DebuggerWindow::insertNOPAtSelectedCodeAddress()
{
  const std::optional<VirtualMemoryAddress> addr = m_ui.codeView->getSelectedAddress();
  if (!addr.has_value())
    return;
  if ((addr.value() & 0x3u) != 0)
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), tr("Address must be 4-byte aligned."));
    return;
  }

  CPU::SafeWriteMemoryWord(addr.value(), 0x00000000u);
  invalidateRamPagesForRange(addr.value(), 4);
  m_ui.memoryView->forceRefresh();
  m_ui.codeView->viewport()->update();
}

void DebuggerWindow::insertReturnAtSelectedCodeAddress()
{
  const std::optional<VirtualMemoryAddress> addr = m_ui.codeView->getSelectedAddress();
  if (!addr.has_value())
    return;
  if ((addr.value() & 0x3u) != 0)
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(), tr("Address must be 4-byte aligned."));
    return;
  }

  CPU::SafeWriteMemoryWord(addr.value(), 0x03E00008u);
  CPU::SafeWriteMemoryWord(addr.value() + 4, 0x00000000u);
  invalidateRamPagesForRange(addr.value(), 8);
  m_ui.memoryView->forceRefresh();
  m_ui.codeView->viewport()->update();
}

void DebuggerWindow::onMemoryViewCopySelection()
{
  const std::vector<u8> bytes = m_ui.memoryView->copySelectionBytes();
  if (bytes.empty())
    return;

  QString text;
  text.reserve(static_cast<int>(bytes.size() * 2));
  for (size_t i = 0; i < bytes.size(); i++)
    text.append(QString::asprintf("%02X", static_cast<uint>(bytes[i])));

  if (QClipboard* const clipboard = QGuiApplication::clipboard())
    clipboard->setText(text);
}

void DebuggerWindow::onMemoryViewExportSelection()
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

void DebuggerWindow::onMemoryViewFollowPointer()
{
  const size_t selected_address = m_ui.memoryView->selectedAddress();
  if (selected_address == MemoryViewWidget::INVALID_SELECTED_ADDRESS)
    return;

  u32 pointer_value = 0;
  if (!CPU::SafeReadMemoryWord(static_cast<VirtualMemoryAddress>(selected_address), &pointer_value))
    return;

  if (pointer_value >= 0x80000000u && pointer_value < 0x80800000u)
    pointer_value &= 0x007FFFFFu;

  if (!scrollToMemoryAddress(static_cast<VirtualMemoryAddress>(pointer_value)))
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             tr("Pointer target is outside the active memory regions."));
  }
}

void DebuggerWindow::onMemoryViewInsertNOP()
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
  invalidateRamPagesForRange(address, 4);
  m_ui.memoryView->forceRefresh();
}

void DebuggerWindow::onMemoryViewInsertReturn()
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

  CPU::SafeWriteMemoryWord(address, 0x03E00008u);
  CPU::SafeWriteMemoryWord(address + 4, 0x00000000u);
  invalidateRamPagesForRange(address, 8);
  m_ui.memoryView->forceRefresh();
}

void DebuggerWindow::onMemoryViewPoke()
{
  VirtualMemoryAddress start_address;
  u32 length = 0;
  if (!getDebuggerMemorySelectedRange(&start_address, &length))
    return;

  static constexpr MemoryAccessSize sizes[] = {MemoryAccessSize::Byte, MemoryAccessSize::HalfWord, MemoryAccessSize::Word};
  const MemoryAccessSize access_size = sizes[std::min(static_cast<size_t>(m_ui.memoryView->groupSize() >> 1), size_t(2))];
  const int hex_digits = GetHexDigitsForByteWidth(m_ui.memoryView->groupSize());
  const QString prefill = HexPokePrefillFromMemory(start_address, access_size, hex_digits);

  QDialog dialog(this);
  dialog.setWindowTitle(tr("Poke"));
  auto* const layout = new QFormLayout(&dialog);
  auto* const value_edit = new QLineEdit(prefill, &dialog);
  value_edit->setMaxLength(hex_digits + 2);
  value_edit->setPlaceholderText(QStringLiteral("%1 hex digits").arg(hex_digits));
  value_edit->selectAll();
  auto* const endian_combo = new QComboBox(&dialog);
  endian_combo->addItem(tr("Little Endian"));
  endian_combo->addItem(tr("Big Endian"));
  layout->addRow(tr("Value (hex):"), value_edit);
  layout->addRow(tr("Endianness:"), endian_combo);
  auto* const button_box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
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
  m_ui.memoryView->forceRefresh();
}

void DebuggerWindow::onMemoryViewAddBreakpoint()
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
    if (!result)
    {
      Host::RunOnUIThread([this]() {
        QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                                 tr("Failed to add breakpoint. It may already exist."));
      });
    }
    else
    {
      Host::RunOnUIThread([bps = CPU::CopyBreakpointList()]() {
        DebuggerWindow* const win = g_main_window->getDebuggerWindow();
        if (win)
          win->refreshBreakpointList(bps);
      });
    }
  });
}

void DebuggerWindow::onMemoryViewAddToWatchAtCursor()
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

void DebuggerWindow::onMemoryViewAddSelectionToWatch()
{
  VirtualMemoryAddress start_address;
  u32 length = 0;
  if (!getDebuggerMemorySelectedRange(&start_address, &length))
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

void DebuggerWindow::onMemoryViewToggleFreezeAtCursor()
{
  const size_t selected_address = m_ui.memoryView->selectedAddress();
  if (selected_address == MemoryViewWidget::INVALID_SELECTED_ADDRESS)
    return;

  const VirtualMemoryAddress address = static_cast<VirtualMemoryAddress>(selected_address);
  const u32 length = m_ui.memoryView->groupSize();
  const bool should_freeze = !debuggerMemoryIsRangeFrozen(address, length);
  debuggerMemoryFreezeRange(address, length, should_freeze);
  updateMemoryFreezeHighlights();
  updateMemoryStatusLabel();
}

void DebuggerWindow::onMemoryViewToggleFreezeSelection()
{
  VirtualMemoryAddress start_address;
  u32 length = 0;
  if (!getDebuggerMemorySelectedRange(&start_address, &length))
    return;

  const bool should_freeze = !debuggerMemoryIsRangeFrozen(start_address, length);
  debuggerMemoryFreezeRange(start_address, length, should_freeze);
  updateMemoryFreezeHighlights();
  updateMemoryStatusLabel();
}

void DebuggerWindow::onMemoryViewClearAllFreezes()
{
  m_memory_freeze_watches.ClearEntries();
  updateMemoryFreezeHighlights();
  updateMemoryStatusLabel();
}

void DebuggerWindow::onMemoryViewContextMenuRequested(const QPoint& point)
{
  QMenu* const menu = QtUtils::NewPopupMenu(this);
  menu->addAction(tr("Copy"), this, &DebuggerWindow::onMemoryViewCopySelection);
  menu->addAction(tr("Export"), this, &DebuggerWindow::onMemoryViewExportSelection);
  menu->addSeparator();
  menu->addAction(tr("Follow Pointer"), this, &DebuggerWindow::onMemoryViewFollowPointer);
  menu->addAction(tr("Go To &Address..."), this, &DebuggerWindow::onDumpAddressTriggered);
  menu->addAction(tr("Poke..."), this, &DebuggerWindow::onMemoryViewPoke);
  menu->addAction(tr("Add to Watch at Cursor"), this, &DebuggerWindow::onMemoryViewAddToWatchAtCursor);
  menu->addAction(tr("Add Selection to Watch"), this, &DebuggerWindow::onMemoryViewAddSelectionToWatch);
  menu->addSeparator();
  menu->addAction(tr("Insert NOP"), this, &DebuggerWindow::onMemoryViewInsertNOP);
  menu->addAction(tr("Insert Return"), this, &DebuggerWindow::onMemoryViewInsertReturn);
  menu->addSeparator();
  menu->addAction(tr("Add Breakpoint..."), this, &DebuggerWindow::onMemoryViewAddBreakpoint);
  menu->addSeparator();
  menu->addAction(tr("Freeze / Unfreeze at Cursor"), this, &DebuggerWindow::onMemoryViewToggleFreezeAtCursor);
  menu->addAction(tr("Freeze / Unfreeze Selection"), this, &DebuggerWindow::onMemoryViewToggleFreezeSelection);
  menu->addAction(tr("Unfreeze All"), this, &DebuggerWindow::onMemoryViewClearAllFreezes);
  menu->popup(m_ui.memoryView->mapToGlobal(point));
}

void DebuggerWindow::onSelectionRangeChanged(size_t /*start*/, size_t /*end*/)
{
  updateMemoryStatusLabel();
}

bool DebuggerWindow::getDebuggerMemorySelectedRange(VirtualMemoryAddress* start_address, u32* length) const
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

void DebuggerWindow::updateMemoryFreezeHighlights()
{
  std::vector<std::pair<size_t, size_t>> ranges;
  const size_t region_start = m_ui.memoryView->addressOffset();
  for (const MemoryWatchList::Entry& entry : m_memory_freeze_watches.GetEntries())
  {
    if (!entry.freeze)
      continue;

    const size_t start = static_cast<size_t>(entry.address);
    if (start < region_start)
      continue;

    const size_t offset_start = start - region_start;
    const size_t offset_end = offset_start + static_cast<size_t>(entry.size);
    ranges.emplace_back(offset_start, offset_end);
  }

  m_ui.memoryView->setFrozenHighlightRanges(std::move(ranges));
}

void DebuggerWindow::updateMemoryStatusLabel()
{
  if (!m_memory_status_label)
    return;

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
      QString::asprintf("0x%08X", static_cast<u32>(selected_address)) :
      tr("<none>");
  const u32 freeze_count = m_memory_freeze_watches.GetEntryCount();
  m_memory_status_label->setText(tr("Cursor: %1 | Selection: %2 bytes | Value: %3 | Frozen entries: %4")
                                   .arg(cursor_text)
                                   .arg(selection_length)
                                   .arg(value_summary)
                                   .arg(freeze_count));
}

void DebuggerWindow::debuggerMemoryFreezeRange(VirtualMemoryAddress address, u32 length, bool freeze)
{
  const u32 group_size = std::max<u32>(1u, m_ui.memoryView->groupSize());
  for (u32 offset = 0; offset < length; offset += group_size)
  {
    const u32 current_address = address + offset;
    if (freeze)
    {
      m_memory_freeze_watches.AddEntry(
        {}, current_address,
        (group_size == 4) ? MemoryAccessSize::Word : (group_size == 2) ? MemoryAccessSize::HalfWord : MemoryAccessSize::Byte,
        false, true);
    }
    else
    {
      m_memory_freeze_watches.RemoveEntryByAddress(current_address);
    }
  }
}

bool DebuggerWindow::debuggerMemoryIsRangeFrozen(VirtualMemoryAddress address, u32 length) const
{
  const u32 group_size = std::max<u32>(1u, m_ui.memoryView->groupSize());
  for (u32 offset = 0; offset < length; offset += group_size)
  {
    const std::optional<MemoryWatchList::Entry> entry = m_memory_freeze_watches.GetEntryByAddress(address + offset);
    if (!entry.has_value() || !entry->freeze)
      return false;
  }
  return true;
}

void Host::ReportDebuggerEvent(CPU::DebuggerEvent event, std::string_view message)
{
  if (event == CPU::DebuggerEvent::Message)
  {
    if (!message.empty())
      return;

    INFO_LOG("Debugger message: {}", message);
    Host::RunOnUIThread([message = QtUtils::StringViewToQString(message)]() {
      DebuggerWindow* const win = g_main_window->getDebuggerWindow();
      if (!win)
        return;

      win->reportMessage(message);
    });
  }
  else if (event == CPU::DebuggerEvent::BreakpointHit)
  {
    Host::RunOnUIThread([bps = CPU::CopyBreakpointList(), message = QtUtils::StringViewToQString(message)]() {
      DebuggerWindow* const win = g_main_window->getDebuggerWindow();
      if (!win)
        return;

      win->updateBreakpointHitCounts(bps);

      if (!message.isEmpty())
        win->reportMessage(message);
    });
  }
}
