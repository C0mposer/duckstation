// SPDX-FileCopyrightText: 2019-2026 Connor McLaughlin <stenzek@gmail.com> and contributors.
// SPDX-License-Identifier: CC-BY-NC-ND-4.0

#include "ramwatchwindow.h"
#include "mainwindow.h"
#include "memoryeditorwindow.h"
#include "qthost.h"
#include "qtutils.h"

#include "core/bus.h"
#include "core/core.h"
#include "core/cpu_core.h"
#include "core/cpu_core_private.h"
#include "core/settings.h"
#include "core/system.h"

#include "common/error.h"
#include "common/file_system.h"
#include "common/path.h"
#include "common/string_util.h"

#include "util/imgui_manager.h"

#include <QtCore/QDir>
#include <QtCore/QFile>
#include <QtCore/QFileInfo>
#include <QtCore/QRegularExpression>
#include <QtCore/QSignalBlocker>
#include <QtGui/QActionGroup>
#include <QtGui/QClipboard>
#include <QtGui/QCloseEvent>
#include <QtGui/QFont>
#include <QtGui/QKeySequence>
#include <QtGui/QMouseEvent>
#include <QtGui/QShortcut>
#include <QtWidgets/QApplication>
#include <QtWidgets/QCheckBox>
#include <QtWidgets/QComboBox>
#include <QtWidgets/QDialog>
#include <QtWidgets/QDialogButtonBox>
#include <QtWidgets/QFileDialog>
#include <QtWidgets/QFormLayout>
#include <QtWidgets/QHBoxLayout>
#include <QtWidgets/QHeaderView>
#include <QtWidgets/QInputDialog>
#include <QtWidgets/QLabel>
#include <QtWidgets/QLineEdit>
#include <QtWidgets/QMenu>
#include <QtWidgets/QMenuBar>
#include <QtWidgets/QMessageBox>
#include <QtWidgets/QPushButton>
#include <QtWidgets/QTableWidget>
#include <QtWidgets/QToolBar>
#include <QtWidgets/QVBoxLayout>

#include <algorithm>
#include <array>
#include <bit>

#include "moc_ramwatchwindow.cpp"

namespace {
static constexpr int UPDATE_INTERVAL_MS = 100;
static constexpr int ROW_RESIZE_MARGIN = 4;
static constexpr char SEPARATOR_PREFIX[] = "[separator] ";
static constexpr char CONFIG_SECTION[] = "RAMWatch";
static constexpr char AUTLOAD_KEY[] = "AutoloadPerGame";
static constexpr char SHOW_CHANGES_KEY[] = "ShowChanges";
static constexpr char DISPLAY_ON_SCREEN_KEY[] = "DisplayOnScreen";
static constexpr char DOUBLE_CLICK_TO_POKE_KEY[] = "DoubleClickToPoke";
static constexpr char PREVIOUS_MODE_KEY[] = "PreviousValueMode";
static constexpr char OSD_KEY_PREFIX[] = "RamWatchRow";

static bool IsScratchpadAddress(const VirtualMemoryAddress address)
{
  return ((address & CPU::SCRATCHPAD_ADDR_MASK) == CPU::SCRATCHPAD_ADDR &&
          (address & CPU::SCRATCHPAD_OFFSET_MASK) < CPU::SCRATCHPAD_SIZE);
}

static bool IsWatchableAddress(const VirtualMemoryAddress address)
{
  if (IsScratchpadAddress(address))
    return true;

  const PhysicalMemoryAddress phys_address = CPU::VirtualAddressToPhysical(address);
  return (phys_address < Bus::RAM_MIRROR_END);
}

static std::string_view GetLegacyDomainNameForAddress(const VirtualMemoryAddress address)
{
  return IsScratchpadAddress(address) ? std::string_view("Scratchpad") : std::string_view("RAM");
}

static u32 GetLegacyDomainAddress(const VirtualMemoryAddress address)
{
  if (IsScratchpadAddress(address))
    return (address & CPU::SCRATCHPAD_OFFSET_MASK);

  const PhysicalMemoryAddress phys_address = CPU::VirtualAddressToPhysical(address);
  return (phys_address < Bus::RAM_MIRROR_END) ? phys_address : address;
}

static VirtualMemoryAddress ResolveLegacyDomainAddress(const std::string_view domain_name, const u32 address)
{
  if (StringUtil::ContainsNoCase(domain_name, "scratch"))
    return (CPU::SCRATCHPAD_ADDR | (address & CPU::SCRATCHPAD_OFFSET_MASK));

  return address;
}

static char DisplayTypeToLegacyCode(const MemoryWatchList::DisplayType type)
{
  switch (type)
  {
    case MemoryWatchList::DisplayType::Hex:
      return 'h';

    case MemoryWatchList::DisplayType::Signed:
      return 's';

    case MemoryWatchList::DisplayType::Unsigned:
      return 'u';

    case MemoryWatchList::DisplayType::Binary:
      return 'b';

    case MemoryWatchList::DisplayType::Float:
      return 'f';

    case MemoryWatchList::DisplayType::Fixed12_4:
      return '1';

    case MemoryWatchList::DisplayType::Fixed20_12:
      return '2';

    case MemoryWatchList::DisplayType::Fixed16_16:
    default:
      return '3';
  }
}

static std::optional<MemoryAccessSize> ParseLegacySizeCode(const char ch)
{
  switch (ch)
  {
    case 'b':
      return MemoryAccessSize::Byte;

    case 'w':
      return MemoryAccessSize::HalfWord;

    case 'd':
      return MemoryAccessSize::Word;

    default:
      return std::nullopt;
  }
}

static std::optional<MemoryWatchList::DisplayType> ParseLegacyDisplayCode(const char ch)
{
  switch (ch)
  {
    case 'h':
      return MemoryWatchList::DisplayType::Hex;

    case 's':
      return MemoryWatchList::DisplayType::Signed;

    case 'u':
      return MemoryWatchList::DisplayType::Unsigned;

    case 'b':
      return MemoryWatchList::DisplayType::Binary;

    case 'f':
      return MemoryWatchList::DisplayType::Float;

    case '1':
      return MemoryWatchList::DisplayType::Fixed12_4;

    case '2':
      return MemoryWatchList::DisplayType::Fixed20_12;

    case '3':
      return MemoryWatchList::DisplayType::Fixed16_16;

    default:
      return std::nullopt;
  }
}

static char SizeToLegacyCode(const MemoryAccessSize size)
{
  switch (size)
  {
    case MemoryAccessSize::Byte:
      return 'b';

    case MemoryAccessSize::HalfWord:
      return 'w';

    case MemoryAccessSize::Word:
    default:
      return 'd';
  }
}

static QString OSDKeyForRow(const int row)
{
  return QStringLiteral("%1%2").arg(QString::fromUtf8(OSD_KEY_PREFIX)).arg(row);
}

static QString QStringFromStringView(const std::string_view value)
{
  return QString::fromUtf8(value.data(), static_cast<int>(value.size()));
}

static std::string PathStringFromQString(const QString& path)
{
  return QFileInfo(path).absoluteFilePath().toUtf8().toStdString();
}

static int GetByteCountForSize(const MemoryAccessSize size)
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

static int GetValueInputMaxLength(const MemoryWatchList::Entry& entry)
{
  const int byte_count = GetByteCountForSize(entry.size);
  switch (entry.display_type)
  {
    case MemoryWatchList::DisplayType::Hex:
      return (byte_count * 2) + 2; // Optional 0x prefix.

    case MemoryWatchList::DisplayType::Binary:
      return (byte_count * 8) + 2; // Optional 0b prefix.

    case MemoryWatchList::DisplayType::Unsigned:
      return (byte_count == 1) ? 3 : ((byte_count == 2) ? 5 : 10);

    case MemoryWatchList::DisplayType::Signed:
      return (byte_count == 1) ? 4 : ((byte_count == 2) ? 6 : 11);

    case MemoryWatchList::DisplayType::Fixed12_4:
      return 10;

    case MemoryWatchList::DisplayType::Fixed20_12:
      return 14;

    case MemoryWatchList::DisplayType::Fixed16_16:
      return 13;

    case MemoryWatchList::DisplayType::Float:
    default:
      return 16;
  }
}

static int GetResizableRowAtPosition(const QTableWidget* table, const QPoint& pos)
{
  if (!table || table->rowCount() == 0)
    return -1;

  const std::array<int, 2> candidate_rows = {table->rowAt(pos.y()), table->rowAt(std::max(0, pos.y() - 1))};
  for (const int row : candidate_rows)
  {
    if (row < 0)
      continue;

    const int row_bottom = table->rowViewportPosition(row) + table->rowHeight(row);
    if (std::abs(pos.y() - row_bottom) <= ROW_RESIZE_MARGIN)
      return row;
  }

  return -1;
}

static bool LoadLegacyWatchListFromText(const QString& text, MemoryWatchList* list, QString* error_message)
{
  const QStringList lines = text.split(QRegularExpression(QStringLiteral("[\r\n]+")), Qt::SkipEmptyParts);
  bool saw_watch_row = false;
  for (const QString& line : lines)
  {
    if (line.startsWith(QStringLiteral("SystemID"), Qt::CaseInsensitive) ||
        line.startsWith(QStringLiteral("Domain"), Qt::CaseInsensitive))
    {
      continue;
    }

    if (line.size() < 5)
      continue;

    const QStringList parts = line.split(QLatin1Char('\t'));
    if (parts.size() < 6)
      continue;

    saw_watch_row = true;
    const QString notes = parts.mid(5).join(QLatin1String("\t"));

    if (parts[1] == QStringLiteral("S") || parts[2] == QStringLiteral("_"))
    {
      MemoryWatchList::Entry entry{};
      entry.description = std::string(SEPARATOR_PREFIX).append(notes.trimmed().toStdString());
      list->AddEntry(std::move(entry), true, true);
      continue;
    }

    const std::optional<u32> address = StringUtil::FromChars<u32>(parts[0].trimmed().toStdString(), 16);
    const std::optional<MemoryAccessSize> size = ParseLegacySizeCode(parts[1].front().toLatin1());
    const std::optional<MemoryWatchList::DisplayType> display_type =
      ParseLegacyDisplayCode(parts[2].front().toLatin1());
    if (!address.has_value() || !size.has_value() || !display_type.has_value())
      continue;

    MemoryWatchList::Entry entry{};
    entry.description = notes.toStdString();
    entry.address = ResolveLegacyDomainAddress(parts[4].trimmed().toStdString(), address.value());
    entry.size = size.value();
    entry.display_type = display_type.value();
    entry.is_signed = (entry.display_type == MemoryWatchList::DisplayType::Signed);
    entry.big_endian = (parts[3].trimmed() != QStringLiteral("0"));
    list->AddEntry(std::move(entry), true, false);
  }

  if (!saw_watch_row || list->GetEntryCount() == 0)
  {
    if (error_message)
      *error_message = QStringLiteral("No valid BizHawk watch rows were found in the file.");
    return false;
  }

  return true;
}
} // namespace

RamWatchWindow::RamWatchWindow()
{
  m_previous_value_mode = static_cast<MemoryWatchList::PreviousValueMode>(
    std::clamp(Core::GetBaseIntSettingValue(CONFIG_SECTION, PREVIOUS_MODE_KEY,
                                            static_cast<int>(MemoryWatchList::PreviousValueMode::LastFrame)),
               0, static_cast<int>(MemoryWatchList::PreviousValueMode::Original)));
  m_show_changes = Core::GetBaseBoolSettingValue(CONFIG_SECTION, SHOW_CHANGES_KEY, false);
  m_display_on_screen = Core::GetBaseBoolSettingValue(CONFIG_SECTION, DISPLAY_ON_SCREEN_KEY, false);
  m_double_click_to_poke = Core::GetBaseBoolSettingValue(CONFIG_SECTION, DOUBLE_CLICK_TO_POKE_KEY, true);

  setupUi();
  connectUi();
  QtUtils::RestoreWindowGeometry(this);
  updateUi();
  m_watch.RegisterForFrameEndFreezeWrites();
}

RamWatchWindow::~RamWatchWindow()
{
  clearOSDMessages();
}

void RamWatchWindow::setupUi()
{
  setWindowTitle(tr("RAM Watch"));
  resize(900, 520);

  QVBoxLayout* const root = new QVBoxLayout(this);
  root->setContentsMargins(6, 6, 6, 6);

  m_menu_bar = new QMenuBar(this);
  QMenu* const file_menu = m_menu_bar->addMenu(tr("&Files"));
  file_menu->addAction(tr("&New List"), QKeySequence::New, this, &RamWatchWindow::newWatchFile);
  file_menu->addAction(tr("&Open..."), QKeySequence::Open, this, &RamWatchWindow::openWatchFile);
  file_menu->addAction(tr("&Save"), QKeySequence::Save, this, &RamWatchWindow::saveWatchFile);
  file_menu->addAction(tr("Save &As..."), QKeySequence::SaveAs, this, &RamWatchWindow::saveWatchFileAs);
  file_menu->addAction(tr("A&ppend File..."), this, &RamWatchWindow::appendWatchFile);

  QMenu* const watches_menu = m_menu_bar->addMenu(tr("&Watches"));
  watches_menu->addAction(tr("&New Watch"), QKeySequence(tr("Ctrl+W")), this, &RamWatchWindow::addManualAddress);
  watches_menu->addAction(tr("&Edit Watch"), QKeySequence(tr("Ctrl+E")), this, &RamWatchWindow::editSelection);
  watches_menu->addAction(tr("&Remove Watch"), QKeySequence(tr("Ctrl+R")), this, &RamWatchWindow::removeSelection);
  watches_menu->addAction(tr("&Duplicate Watch"), QKeySequence(tr("Ctrl+D")), this, &RamWatchWindow::duplicateSelection);
  watches_menu->addAction(tr("Sp&lit"), QKeySequence(tr("Ctrl+L")), this, &RamWatchWindow::splitSelection);
  watches_menu->addAction(tr("&Poke"), QKeySequence(tr("Ctrl+P")), this, &RamWatchWindow::pokeSelection);
  watches_menu->addAction(tr("&Freeze"), QKeySequence(tr("Ctrl+F")), this, &RamWatchWindow::freezeSelection);
  watches_menu->addAction(tr("&Insert Separator"), QKeySequence(tr("Ctrl+I")), this, &RamWatchWindow::insertSeparator);
  watches_menu->addAction(tr("&Clear Change Counts"), this, &RamWatchWindow::clearChangeCounts);
  watches_menu->addAction(tr("Purge Duplicate Watches"), this, &RamWatchWindow::purgeDuplicateWatches);
  watches_menu->addSeparator();
  watches_menu->addAction(tr("Move &Up"), QKeySequence(tr("Ctrl+Up")), this, &RamWatchWindow::moveSelectionUp);
  watches_menu->addAction(tr("Move &Down"), QKeySequence(tr("Ctrl+Down")), this, &RamWatchWindow::moveSelectionDown);
  watches_menu->addAction(tr("Move &Top"), QKeySequence(tr("Ctrl+Shift+Up")), this, &RamWatchWindow::moveSelectionTop);
  watches_menu->addAction(tr("Move &Bottom"), QKeySequence(tr("Ctrl+Shift+Down")), this,
                          &RamWatchWindow::moveSelectionBottom);
  watches_menu->addSeparator();
  watches_menu->addAction(tr("Select &All"), QKeySequence::SelectAll, this, &RamWatchWindow::selectAllRows);

  QMenu* const options_menu = m_menu_bar->addMenu(tr("&Options"));
  QMenu* const previous_menu = options_menu->addMenu(tr("Define &Previous Value"));
  QActionGroup* const previous_group = new QActionGroup(this);
  previous_group->setExclusive(true);
  QAction* const previous_frame_action = previous_menu->addAction(tr("&Previous Frame"));
  QAction* const last_change_action = previous_menu->addAction(tr("&Last Change"));
  QAction* const original_action = previous_menu->addAction(tr("&Original"));
  for (QAction* const action : {previous_frame_action, last_change_action, original_action})
  {
    action->setCheckable(true);
    previous_group->addAction(action);
  }
  previous_frame_action->setChecked(m_previous_value_mode == MemoryWatchList::PreviousValueMode::LastFrame);
  last_change_action->setChecked(m_previous_value_mode == MemoryWatchList::PreviousValueMode::LastChange);
  original_action->setChecked(m_previous_value_mode == MemoryWatchList::PreviousValueMode::Original);
  connect(previous_frame_action, &QAction::triggered, this,
          [this]() { setPreviousValueMode(MemoryWatchList::PreviousValueMode::LastFrame); });
  connect(last_change_action, &QAction::triggered, this,
          [this]() { setPreviousValueMode(MemoryWatchList::PreviousValueMode::LastChange); });
  connect(original_action, &QAction::triggered, this,
          [this]() { setPreviousValueMode(MemoryWatchList::PreviousValueMode::Original); });

  QAction* const show_changes_action = options_menu->addAction(tr("Show &Changes"));
  show_changes_action->setCheckable(true);
  show_changes_action->setChecked(m_show_changes);
  connect(show_changes_action, &QAction::triggered, this, [this](bool checked) { setShowChangesVisible(checked); });

  QAction* const display_osd_action = options_menu->addAction(tr("&Watches On Screen"));
  display_osd_action->setCheckable(true);
  display_osd_action->setChecked(m_display_on_screen);
  connect(display_osd_action, &QAction::triggered, this, [this](bool checked) { setDisplayOnScreenEnabled(checked); });

  QMenu* const double_click_menu = options_menu->addMenu(tr("&Double Click Action"));
  QActionGroup* const double_click_group = new QActionGroup(this);
  double_click_group->setExclusive(true);
  QAction* const double_click_edit_action = double_click_menu->addAction(tr("Double Click to &Edit"));
  QAction* const double_click_poke_action = double_click_menu->addAction(tr("Double Click to &Poke"));
  for (QAction* const action : {double_click_edit_action, double_click_poke_action})
  {
    action->setCheckable(true);
    double_click_group->addAction(action);
  }
  double_click_edit_action->setChecked(!m_double_click_to_poke);
  double_click_poke_action->setChecked(m_double_click_to_poke);
  connect(double_click_edit_action, &QAction::triggered, this, [this]() { setDoubleClickToPoke(false); });
  connect(double_click_poke_action, &QAction::triggered, this, [this]() { setDoubleClickToPoke(true); });

  root->setMenuBar(m_menu_bar);

  m_tool_bar = new QToolBar(this);
  m_tool_bar->setMovable(false);
  m_tool_bar->addAction(tr("New"), this, &RamWatchWindow::newWatchFile);
  m_tool_bar->addAction(tr("Open"), this, &RamWatchWindow::openWatchFile);
  m_tool_bar->addAction(tr("Save"), this, &RamWatchWindow::saveWatchFile);
  m_tool_bar->addSeparator();
  m_tool_bar->addAction(tr("New Watch"), this, &RamWatchWindow::addManualAddress);
  m_tool_bar->addAction(tr("Edit"), this, &RamWatchWindow::editSelection);
  m_tool_bar->addAction(tr("Remove"), this, &RamWatchWindow::removeSelection);
  m_tool_bar->addAction(tr("Duplicate"), this, &RamWatchWindow::duplicateSelection);
  m_tool_bar->addAction(tr("Separator"), this, &RamWatchWindow::insertSeparator);
  root->addWidget(m_tool_bar);

  QHBoxLayout* const top_row = new QHBoxLayout();
  m_watch_count_label = new QLabel(this);
  m_autoload_checkbox = new QCheckBox(tr("Autoload per game"), this);
  m_autoload_checkbox->setChecked(Core::GetBaseBoolSettingValue(CONFIG_SECTION, AUTLOAD_KEY, true));
  top_row->addWidget(m_watch_count_label);
  top_row->addStretch(1);
  top_row->addWidget(m_autoload_checkbox);
  root->addLayout(top_row);

  m_watch_table = new QTableWidget(this);
  m_watch_table->setColumnCount(ColumnCount);
  m_watch_table->setHorizontalHeaderLabels(
    {tr("Address"), tr("Value"), tr("Prev"), tr("Changes"), tr("Diff"), tr("Type"), tr("Domain"), tr("Notes")});
  m_watch_table->setAlternatingRowColors(true);
  m_watch_table->setSelectionBehavior(QAbstractItemView::SelectRows);
  m_watch_table->setSelectionMode(QAbstractItemView::ExtendedSelection);
  m_watch_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
  m_watch_table->setSortingEnabled(false);
  m_watch_table->setShowGrid(false);
  m_watch_table->setWordWrap(true);
  m_watch_table->setTextElideMode(Qt::ElideNone);
  m_watch_table->viewport()->setMouseTracking(true);
  m_watch_table->verticalHeader()->setVisible(true);
  m_watch_table->verticalHeader()->setSectionResizeMode(QHeaderView::Interactive);
  m_watch_table->verticalHeader()->setMinimumSectionSize(18);
  m_watch_table->verticalHeader()->setDefaultSectionSize(
    std::max(m_watch_table->verticalHeader()->defaultSectionSize(), 22));
  m_watch_table->verticalHeader()->setFixedWidth(18);
  m_watch_table->verticalHeader()->setHighlightSections(false);
  m_watch_table->horizontalHeader()->setHighlightSections(false);
  m_watch_table->horizontalHeader()->setSectionResizeMode(QHeaderView::Interactive);
  m_watch_table->horizontalHeader()->setStretchLastSection(false);
  m_watch_table->setContextMenuPolicy(Qt::CustomContextMenu);
  QtUtils::SetColumnWidthsForTableView(m_watch_table, {85, 90, 90, 65, 65, 60, 90, 220});
  for (int column = 0; column < ColumnCount; column++)
    m_watch_table->horizontalHeader()->setSectionResizeMode(column, QHeaderView::Interactive);
  updateChangeColumnVisibility();
  root->addWidget(m_watch_table, 1);

  m_status_label = new QLabel(this);
  root->addWidget(m_status_label);
}

void RamWatchWindow::connectUi()
{
  m_watch_table->viewport()->installEventFilter(this);
  connect(m_watch_table, &QWidget::customContextMenuRequested, this, &RamWatchWindow::onContextMenuRequested);
  connect(m_watch_table, &QTableWidget::doubleClicked, this, [this]() { onTableDoubleClicked(); });
  connect(m_watch_table, &QTableWidget::itemSelectionChanged, this, &RamWatchWindow::updateUi);
  connect(m_watch_table->horizontalHeader(), &QHeaderView::sectionClicked, this, &RamWatchWindow::onHeaderSectionClicked);
  connect(m_watch_table->verticalHeader(), &QHeaderView::sectionResized, this,
          [this](const int logical_index, int, const int new_size) {
            if (logical_index < 0)
              return;

            if (m_row_heights.size() <= static_cast<size_t>(logical_index))
              m_row_heights.resize(static_cast<size_t>(logical_index + 1),
                                   m_watch_table->verticalHeader()->defaultSectionSize());
            m_row_heights[static_cast<size_t>(logical_index)] = new_size;
          });
  connect(m_autoload_checkbox, &QCheckBox::checkStateChanged, this, [this](Qt::CheckState state) {
    Core::SetBaseBoolSettingValue(CONFIG_SECTION, AUTLOAD_KEY, state == Qt::Checked);
  });

  connect(g_core_thread, &CoreThread::systemStarted, this, &RamWatchWindow::onSystemStarted);
  connect(g_core_thread, &CoreThread::systemDestroyed, this, &RamWatchWindow::onSystemDestroyed);
  connect(&m_update_timer, &QTimer::timeout, this, &RamWatchWindow::updateValues);

  auto* const delete_shortcut = new QShortcut(QKeySequence::Delete, this);
  connect(delete_shortcut, &QShortcut::activated, this, &RamWatchWindow::removeSelection);
  auto* const copy_shortcut = new QShortcut(QKeySequence::Copy, this);
  connect(copy_shortcut, &QShortcut::activated, this, &RamWatchWindow::copySelection);
  auto* const paste_shortcut = new QShortcut(QKeySequence::Paste, this);
  connect(paste_shortcut, &QShortcut::activated, this, &RamWatchWindow::pasteSelection);
  auto* const select_all_shortcut = new QShortcut(QKeySequence::SelectAll, this);
  connect(select_all_shortcut, &QShortcut::activated, this, &RamWatchWindow::selectAllRows);
  auto* const enter_shortcut = new QShortcut(QKeySequence(Qt::Key_Return), this);
  connect(enter_shortcut, &QShortcut::activated, this, &RamWatchWindow::openSelection);
  auto* const keypad_enter_shortcut = new QShortcut(QKeySequence(Qt::Key_Enter), this);
  connect(keypad_enter_shortcut, &QShortcut::activated, this, &RamWatchWindow::openSelection);

  if (QtHost::IsSystemValid())
    onSystemStarted();
  else
    onSystemDestroyed();
}

bool RamWatchWindow::addWatch(std::string description, u32 address, MemoryAccessSize size, bool is_signed, bool freeze,
                              MemoryWatchList::DisplayType display_type, bool big_endian)
{
  if (!m_watch.AddEntry(std::move(description), address, size, is_signed, freeze, display_type, false, false, big_endian))
    return false;

  reloadTable();
  return true;
}

void RamWatchWindow::updateChangeColumnVisibility()
{
  if (!m_watch_table)
    return;

  m_watch_table->setColumnHidden(PrevColumn, !m_show_changes);
  m_watch_table->setColumnHidden(ChangesColumn, !m_show_changes);
  m_watch_table->setColumnHidden(DiffColumn, !m_show_changes);
}

bool RamWatchWindow::saveCurrentFile()
{
  if (m_watch.GetEntryCount() == 0 || !m_watch.HasEntriesChanged())
    return true;

  if (!m_current_path.empty())
    return saveToPath(m_current_path);

  const std::string autoload_path = getAutoloadPath();
  if (!autoload_path.empty())
    return saveToPath(autoload_path);

  return true;
}

void RamWatchWindow::onSystemStarted()
{
  if (!m_update_timer.isActive())
    m_update_timer.start(UPDATE_INTERVAL_MS);

  m_watch.ResetPreviousValues(m_previous_value_mode);
  m_game_autoload_filename = QStringLiteral("%1.ini").arg(QtHost::GetCurrentGameTitle()).toStdString();
  Path::SanitizeFileName(&m_game_autoload_filename);
  if (m_autoload_checkbox->isChecked())
  {
    const std::string autoload_path = getAutoloadPath();
    if (!autoload_path.empty() && FileSystem::FileExists(autoload_path.c_str()))
      loadFromPath(autoload_path, false);
  }

  updateUi();
  updateOSDMessages();
}

void RamWatchWindow::onSystemDestroyed()
{
  if (m_update_timer.isActive())
    m_update_timer.stop();

  if (m_autoload_checkbox->isChecked())
    saveCurrentFile();

  clearOSDMessages();
  updateUi();
}

void RamWatchWindow::newWatchFile()
{
  if (!checkDirtyBeforeDiscard())
    return;

  m_watch.ClearEntries();
  m_current_path.clear();
  m_sorted_column = -1;
  m_sort_reverse = false;
  reloadTable();
}

void RamWatchWindow::openWatchFile()
{
  if (!checkDirtyBeforeDiscard())
    return;

  const QString path = QFileDialog::getOpenFileName(
    this, windowTitle(), QString(),
    tr("Watch files (*.wch *.ini);;BizHawk watch files (*.wch);;DuckStation watch files (*.ini);;All files (*)"));
  if (path.isEmpty())
    return;

  loadFromPath(PathStringFromQString(path), false);
}

void RamWatchWindow::appendWatchFile()
{
  const QString path = QFileDialog::getOpenFileName(
    this, windowTitle(), QString(),
    tr("Watch files (*.wch *.ini);;BizHawk watch files (*.wch);;DuckStation watch files (*.ini);;All files (*)"));
  if (path.isEmpty())
    return;

  loadFromPath(PathStringFromQString(path), true);
}

void RamWatchWindow::saveWatchFile()
{
  if (m_current_path.empty())
  {
    saveWatchFileAs();
    return;
  }

  saveToPath(m_current_path);
}

void RamWatchWindow::saveWatchFileAs()
{
  QString path = QFileDialog::getSaveFileName(
    this, windowTitle(), QString(),
    tr("Watch files (*.wch *.ini);;BizHawk watch files (*.wch);;DuckStation watch files (*.ini);;All files (*)"));
  if (path.isEmpty())
    return;

  std::string path_string = PathStringFromQString(path);
  if (Path::GetExtension(path_string).empty())
    path_string.append(".wch");

  saveToPath(path_string);
}

void RamWatchWindow::addManualAddress()
{
  MemoryWatchList::Entry entry{};
  entry.description = "Manual";
  entry.display_type = MemoryWatchList::DisplayType::Hex;
  entry.size = MemoryAccessSize::Word;

  const std::vector<int> rows = selectedRows();
  if (!rows.empty())
  {
    const MemoryWatchList::Entry& selected_entry = m_watch.GetEntry(static_cast<u32>(rows.front()));
    if (!isSeparatorEntry(selected_entry))
      entry.address = selected_entry.address;
  }

  if (!promptWatchEntry(&entry, tr("New Watch")))
    return;

  if (!IsWatchableAddress(entry.address))
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             tr("Address is outside watchable RAM/Scratchpad regions."));
    return;
  }

  if (!m_watch.AddEntry(entry))
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             tr("A watch already exists for this address and size."));
    return;
  }

  reloadTable();
}

void RamWatchWindow::editSelection()
{
  const std::vector<int> rows = selectedRows();
  if (rows.empty())
    return;

  std::vector<int> watch_rows;
  std::vector<int> separator_rows;
  for (const int row : rows)
  {
    const MemoryWatchList::Entry& entry = m_watch.GetEntry(static_cast<u32>(row));
    (isSeparatorEntry(entry) ? separator_rows : watch_rows).push_back(row);
  }

  if (!watch_rows.empty())
  {
    auto entries = m_watch.GetEntries();
    const bool multi_edit = (watch_rows.size() > 1);
    MemoryWatchList::Entry edited_entry = entries[static_cast<size_t>(watch_rows.front())];
    if (!promptWatchEntry(&edited_entry, multi_edit ? tr("Edit Watches") : tr("Edit Watch"), !multi_edit,
                          multi_edit ? QString() : QString::fromStdString(edited_entry.description)))
    {
      return;
    }

    const bool resets_memory_state =
      (edited_entry.size != entries[static_cast<size_t>(watch_rows.front())].size ||
       edited_entry.big_endian != entries[static_cast<size_t>(watch_rows.front())].big_endian ||
       (!multi_edit && edited_entry.address != entries[static_cast<size_t>(watch_rows.front())].address));

    std::vector<bool> reset_rows(entries.size(), false);
    for (const int row : watch_rows)
    {
      MemoryWatchList::Entry& entry = entries[static_cast<size_t>(row)];
      if (!multi_edit)
      {
        entry.address = edited_entry.address;
        entry.description = edited_entry.description;
      }

      entry.size = edited_entry.size;
      entry.display_type = edited_entry.display_type;
      entry.is_signed = edited_entry.is_signed;
      entry.big_endian = edited_entry.big_endian;
      if (resets_memory_state)
      {
        entry.value = 0;
        entry.previous_value = 0;
        entry.original_value = 0;
        entry.change_count = 0;
        entry.changed = false;
        reset_rows[static_cast<size_t>(row)] = true;
      }
    }

    if (std::any_of(reset_rows.begin(), reset_rows.end(), [](const bool value) { return value; }))
    {
      m_watch.ClearEntries();
      for (size_t i = 0; i < entries.size(); i++)
        m_watch.AddEntry(entries[i], true, !reset_rows[i]);
    }
    else
    {
      m_watch.SetEntries(std::move(entries), true);
    }

    reloadTable();
    reselectRows(rows);
    return;
  }

  if (!separator_rows.empty())
  {
    QString new_text;
    if (!promptSeparatorText(&new_text, tr("Edit Separator"),
                             separatorTextFromDescription(m_watch.GetEntry(static_cast<u32>(separator_rows.front())).description)))
    {
      return;
    }

    for (const int row : separator_rows)
      m_watch.SetEntryDescription(static_cast<u32>(row), makeSeparatorDescription(new_text));

    reloadTable();
    reselectRows(rows);
  }
}

void RamWatchWindow::removeSelection()
{
  const std::vector<int> rows = selectedRows();
  for (auto it = rows.rbegin(); it != rows.rend(); ++it)
    m_watch.RemoveEntry(static_cast<u32>(*it));
  reloadTable();
}

void RamWatchWindow::duplicateSelection()
{
  const std::vector<int> rows = selectedRows();
  if (rows.empty())
    return;

  auto entries = m_watch.GetEntries();
  int insert_index = rows.back() + 1;
  for (const int row : rows)
  {
    MemoryWatchList::Entry copy = entries[static_cast<size_t>(row)];
    copy.change_count = 0;
    copy.changed = false;
    if (!isSeparatorEntry(copy))
    {
      copy.previous_value = copy.value;
      copy.original_value = copy.value;
    }

    entries.insert(entries.begin() + insert_index, std::move(copy));
    insert_index++;
  }

  const std::vector<int> new_rows = [&rows]() {
    std::vector<int> result;
    result.reserve(rows.size());
    const int first = rows.back() + 1;
    for (size_t i = 0; i < rows.size(); i++)
      result.push_back(first + static_cast<int>(i));
    return result;
  }();

  m_watch.SetEntries(std::move(entries), true);
  reloadTable();
  reselectRows(new_rows);
}

std::optional<MemoryAccessSize> RamWatchWindow::splitChildSize(const MemoryAccessSize size)
{
  switch (size)
  {
    case MemoryAccessSize::HalfWord:
      return MemoryAccessSize::Byte;

    case MemoryAccessSize::Word:
      return MemoryAccessSize::HalfWord;

    default:
      return std::nullopt;
  }
}

void RamWatchWindow::splitSelection()
{
  if (!canSelectionBeSplit())
    return;

  auto entries = m_watch.GetEntries();
  std::vector<int> rows = selectedRows();
  std::vector<int> new_rows;
  for (auto it = rows.rbegin(); it != rows.rend(); ++it)
  {
    const int row = *it;
    const MemoryWatchList::Entry& source = entries[static_cast<size_t>(row)];
    const MemoryAccessSize child_size = splitChildSize(source.size).value();
    const u32 step = (child_size == MemoryAccessSize::HalfWord) ? 2u : 1u;

    const u32 high_value =
      (source.size == MemoryAccessSize::Word) ? ((source.value >> 16) & 0xFFFFu) : ((source.value >> 8) & 0xFFu);
    const u32 low_value =
      (source.size == MemoryAccessSize::Word) ? (source.value & 0xFFFFu) : (source.value & 0xFFu);
    const u32 high_prev =
      (source.size == MemoryAccessSize::Word) ? ((source.previous_value >> 16) & 0xFFFFu) :
                                                ((source.previous_value >> 8) & 0xFFu);
    const u32 low_prev =
      (source.size == MemoryAccessSize::Word) ? (source.previous_value & 0xFFFFu) : (source.previous_value & 0xFFu);
    const u32 high_orig =
      (source.size == MemoryAccessSize::Word) ? ((source.original_value >> 16) & 0xFFFFu) :
                                                ((source.original_value >> 8) & 0xFFu);
    const u32 low_orig =
      (source.size == MemoryAccessSize::Word) ? (source.original_value & 0xFFFFu) : (source.original_value & 0xFFu);

    MemoryWatchList::Entry first = source;
    MemoryWatchList::Entry second = source;
    first.size = child_size;
    second.size = child_size;
    first.change_count = 0;
    second.change_count = 0;
    first.changed = false;
    second.changed = false;
    if (source.big_endian)
    {
      first.address = source.address;
      second.address = source.address + step;
      first.value = high_value;
      first.previous_value = high_prev;
      first.original_value = high_orig;
      second.value = low_value;
      second.previous_value = low_prev;
      second.original_value = low_orig;
    }
    else
    {
      first.address = source.address + step;
      second.address = source.address;
      first.value = high_value;
      first.previous_value = high_prev;
      first.original_value = high_orig;
      second.value = low_value;
      second.previous_value = low_prev;
      second.original_value = low_orig;
    }

    entries.erase(entries.begin() + row);
    entries.insert(entries.begin() + row, second);
    entries.insert(entries.begin() + row, first);
    new_rows.push_back(row);
    new_rows.push_back(row + 1);
  }

  std::reverse(new_rows.begin(), new_rows.end());
  m_watch.SetEntries(std::move(entries), true);
  reloadTable();
  reselectRows(new_rows);
}

void RamWatchWindow::pokeSelection()
{
  const std::vector<int> rows = selectedRows();
  if (rows.empty())
    return;

  int reference_row = -1;
  for (const int row : rows)
  {
    if (!isSeparatorEntry(m_watch.GetEntry(static_cast<u32>(row))))
    {
      reference_row = row;
      break;
    }
  }
  if (reference_row < 0)
    return;

  const u32 ref_index = static_cast<u32>(reference_row);
  MemoryWatchList::Entry reference_entry = m_watch.GetEntry(ref_index);
  u32 mem_value = reference_entry.value;
  if (m_watch.ReadCurrentMemoryValue(ref_index, &mem_value))
    reference_entry.value = mem_value;

  QDialog dialog(this);
  dialog.setWindowTitle(windowTitle());
  QFormLayout* const layout = new QFormLayout(&dialog);
  QLineEdit* const value_edit = new QLineEdit(formatValue(reference_entry), &dialog);
  value_edit->setMaxLength(GetValueInputMaxLength(reference_entry));
  value_edit->selectAll();
  layout->addRow(tr("Poke value:"), value_edit);
  QDialogButtonBox* const buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
  layout->addWidget(buttons);
  connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
  connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
  if (dialog.exec() != QDialog::Accepted)
    return;

  const QString value_text = value_edit->text().trimmed();
  if (value_text.isEmpty())
    return;

  for (const int row : rows)
  {
    const MemoryWatchList::Entry& entry = m_watch.GetEntry(static_cast<u32>(row));
    if (isSeparatorEntry(entry))
      continue;

    const std::optional<u32> parsed_value = parseValueForDisplayType(value_text.trimmed(), entry);
    if (parsed_value.has_value())
      m_watch.SetEntryValue(static_cast<u32>(row), parsed_value.value());
  }

  updateValues();
}

void RamWatchWindow::freezeSelection()
{
  const std::vector<int> rows = selectedRows();
  if (rows.empty())
    return;

  bool all_frozen = true;
  bool has_watch = false;
  for (const int row : rows)
  {
    const MemoryWatchList::Entry& entry = m_watch.GetEntry(static_cast<u32>(row));
    if (isSeparatorEntry(entry))
      continue;

    has_watch = true;
    all_frozen = all_frozen && entry.freeze;
  }
  if (!has_watch)
    return;

  for (const int row : rows)
  {
    if (!isSeparatorEntry(m_watch.GetEntry(static_cast<u32>(row))))
      m_watch.SetEntryFreeze(static_cast<u32>(row), !all_frozen);
  }

  reloadTable();
  reselectRows(rows);
  if (g_main_window)
    g_main_window->refreshGlobalMemoryFreezeDecorations();
}

void RamWatchWindow::unfreezeAll()
{
  for (u32 i = 0; i < m_watch.GetEntryCount(); i++)
    m_watch.SetEntryFreeze(i, false);
  reloadTable();
  if (g_main_window)
    g_main_window->refreshGlobalMemoryFreezeDecorations();
}

void RamWatchWindow::insertSeparator()
{
  QString text;
  if (!promptSeparatorText(&text, tr("Insert Separator")))
    return;

  auto entries = m_watch.GetEntries();
  MemoryWatchList::Entry entry{};
  entry.description = makeSeparatorDescription(text);
  const std::vector<int> rows = selectedRows();
  const int insert_index = rows.empty() ? static_cast<int>(entries.size()) : rows.front();
  entries.insert(entries.begin() + insert_index, std::move(entry));
  m_watch.SetEntries(std::move(entries), true);
  reloadTable();
  reselectRows({insert_index});
}

void RamWatchWindow::clearChangeCounts()
{
  m_watch.ClearChangeCounts();
  updateValues();
}

void RamWatchWindow::purgeDuplicateWatches()
{
  auto entries = m_watch.GetEntries();
  std::vector<MemoryWatchList::Entry> filtered_entries;
  std::vector<std::pair<u32, MemoryAccessSize>> seen;
  filtered_entries.reserve(entries.size());
  for (const MemoryWatchList::Entry& entry : entries)
  {
    if (isSeparatorEntry(entry))
    {
      filtered_entries.push_back(entry);
      continue;
    }

    const std::pair<u32, MemoryAccessSize> key(entry.address, entry.size);
    if (std::find(seen.begin(), seen.end(), key) != seen.end())
      continue;

    seen.push_back(key);
    filtered_entries.push_back(entry);
  }

  if (filtered_entries.size() == entries.size())
    return;

  m_watch.SetEntries(std::move(filtered_entries), true);
  reloadTable();
}

void RamWatchWindow::moveSelectionUp()
{
  const std::vector<int> rows = selectedRows();
  if (rows.empty() || rows.front() == 0)
    return;

  auto entries = m_watch.GetEntries();
  for (const int row : rows)
    std::swap(entries[static_cast<size_t>(row)], entries[static_cast<size_t>(row - 1)]);

  std::vector<int> new_rows;
  new_rows.reserve(rows.size());
  for (const int row : rows)
    new_rows.push_back(row - 1);

  m_watch.SetEntries(std::move(entries), true);
  reloadTable();
  reselectRows(new_rows);
}

void RamWatchWindow::moveSelectionDown()
{
  const std::vector<int> rows = selectedRows();
  if (rows.empty() || rows.back() >= (static_cast<int>(m_watch.GetEntryCount()) - 1))
    return;

  auto entries = m_watch.GetEntries();
  for (auto it = rows.rbegin(); it != rows.rend(); ++it)
    std::swap(entries[static_cast<size_t>(*it)], entries[static_cast<size_t>(*it + 1)]);

  std::vector<int> new_rows;
  new_rows.reserve(rows.size());
  for (const int row : rows)
    new_rows.push_back(row + 1);

  m_watch.SetEntries(std::move(entries), true);
  reloadTable();
  reselectRows(new_rows);
}

void RamWatchWindow::moveSelectionTop()
{
  const std::vector<int> rows = selectedRows();
  if (rows.empty())
    return;

  auto entries = m_watch.GetEntries();
  std::vector<MemoryWatchList::Entry> moved_entries;
  moved_entries.reserve(rows.size());
  for (const int row : rows)
    moved_entries.push_back(entries[static_cast<size_t>(row)]);

  for (auto it = rows.rbegin(); it != rows.rend(); ++it)
    entries.erase(entries.begin() + *it);
  entries.insert(entries.begin(), moved_entries.begin(), moved_entries.end());

  std::vector<int> new_rows;
  new_rows.reserve(rows.size());
  for (size_t i = 0; i < rows.size(); i++)
    new_rows.push_back(static_cast<int>(i));

  m_watch.SetEntries(std::move(entries), true);
  reloadTable();
  reselectRows(new_rows);
}

void RamWatchWindow::moveSelectionBottom()
{
  const std::vector<int> rows = selectedRows();
  if (rows.empty())
    return;

  auto entries = m_watch.GetEntries();
  std::vector<MemoryWatchList::Entry> moved_entries;
  moved_entries.reserve(rows.size());
  for (const int row : rows)
    moved_entries.push_back(entries[static_cast<size_t>(row)]);

  for (auto it = rows.rbegin(); it != rows.rend(); ++it)
    entries.erase(entries.begin() + *it);
  entries.insert(entries.end(), moved_entries.begin(), moved_entries.end());

  std::vector<int> new_rows;
  new_rows.reserve(rows.size());
  const int start_row = static_cast<int>(entries.size() - rows.size());
  for (size_t i = 0; i < rows.size(); i++)
    new_rows.push_back(start_row + static_cast<int>(i));

  m_watch.SetEntries(std::move(entries), true);
  reloadTable();
  reselectRows(new_rows);
}

void RamWatchWindow::selectAllRows()
{
  m_watch_table->selectAll();
}

void RamWatchWindow::copySelection()
{
  const std::vector<int> rows = selectedRows();
  if (rows.empty())
    return;

  QStringList lines;
  for (const int row : rows)
  {
    const MemoryWatchList::Entry& entry = m_watch.GetEntry(static_cast<u32>(row));
    if (isSeparatorEntry(entry))
    {
      lines.push_back(QStringLiteral("0\tS\t_\t1\t\t%1").arg(separatorTextFromDescription(entry.description)));
      continue;
    }

    const std::string_view domain_name = GetLegacyDomainNameForAddress(entry.address);
    const u32 domain_address = GetLegacyDomainAddress(entry.address);
    const int address_width = StringUtil::EqualNoCase(domain_name, "Scratchpad") ? 3 : 6;
    lines.push_back(QStringLiteral("%1\t%2\t%3\t%4\t%5\t%6")
                      .arg(QStringLiteral("%1").arg(domain_address, address_width, 16, QChar('0')).toUpper())
                      .arg(QChar(SizeToLegacyCode(entry.size)))
                      .arg(QChar(DisplayTypeToLegacyCode(entry.display_type)))
                      .arg(entry.big_endian ? 1 : 0)
                      .arg(QString::fromUtf8(domain_name.data(), static_cast<int>(domain_name.size())))
                      .arg(QString::fromStdString(entry.description)));
  }

  QApplication::clipboard()->setText(lines.join(QLatin1Char('\n')));
}

void RamWatchWindow::pasteSelection()
{
  const QString text = QApplication::clipboard()->text();
  if (text.trimmed().isEmpty())
    return;

  QStringList lines = text.split(QRegularExpression(QStringLiteral("[\r\n]+")), Qt::SkipEmptyParts);
  if (lines.isEmpty())
    return;

  for (const QString& line : lines)
  {
    const QStringList parts = line.split(QLatin1Char('\t'));
    if (parts.size() < 6)
      continue;

    MemoryWatchList::Entry entry{};
    if (parts[1] == QStringLiteral("S") || parts[2] == QStringLiteral("_"))
    {
      entry.description = makeSeparatorDescription(parts[5]);
      m_watch.AddEntry(entry, true, true);
      continue;
    }

    const std::optional<u32> address = StringUtil::FromChars<u32>(parts[0].toStdString(), 16);
    const std::optional<MemoryAccessSize> size = ParseLegacySizeCode(parts[1].front().toLatin1());
    const std::optional<MemoryWatchList::DisplayType> display_type =
      ParseLegacyDisplayCode(parts[2].front().toLatin1());
    if (!address.has_value() || !size.has_value() || !display_type.has_value())
      continue;

    entry.description = parts[5].toStdString();
    entry.address = ResolveLegacyDomainAddress(parts[4].toStdString(), address.value());
    entry.size = size.value();
    entry.display_type = display_type.value();
    entry.is_signed = (entry.display_type == MemoryWatchList::DisplayType::Signed);
    entry.big_endian = (parts[3] != QStringLiteral("0"));
    m_watch.AddEntry(std::move(entry), false, false);
  }

  reloadTable();
}

void RamWatchWindow::viewSelectionInMemoryEditor()
{
  const std::vector<int> rows = selectedRows();
  if (rows.empty())
    return;

  for (const int row : rows)
  {
    const MemoryWatchList::Entry& entry = m_watch.GetEntry(static_cast<u32>(row));
    if (isSeparatorEntry(entry))
      continue;

    MemoryEditorWindow* const editor = g_main_window->getMemoryEditorWindow();
    QtUtils::ShowOrRaiseWindow(editor, g_main_window, true);
    if (!editor->scrollToMemoryAddress(entry.address))
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                               tr("Failed to open memory editor at the selected address."));
    }
    return;
  }
}

void RamWatchWindow::addBreakpointForSelection()
{
  const std::vector<int> rows = selectedRows();
  if (rows.empty())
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
  for (const int row : rows)
  {
    const MemoryWatchList::Entry& entry = m_watch.GetEntry(static_cast<u32>(row));
    if (!isSeparatorEntry(entry))
      addresses.push_back(entry.address);
  }
  if (addresses.empty())
    return;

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

void RamWatchWindow::onContextMenuRequested(const QPoint& pos)
{
  QMenu* const menu = QtUtils::NewPopupMenu(this);
  const auto entries = m_watch.GetEntries();
  const bool has_any_frozen = std::any_of(entries.begin(), entries.end(), [this](const MemoryWatchList::Entry& entry) {
    return !isSeparatorEntry(entry) && entry.freeze;
  });
  const bool has_selection = hasSelection();
  const bool has_watches = hasSelectedWatches();
  const bool all_selected_frozen = [&]() {
    bool has_non_separator = false;
    bool all_frozen = true;
    for (const int row : selectedRows())
    {
      const MemoryWatchList::Entry& entry = m_watch.GetEntry(static_cast<u32>(row));
      if (isSeparatorEntry(entry))
        continue;
      has_non_separator = true;
      all_frozen = all_frozen && entry.freeze;
    }
    return has_non_separator && all_frozen;
  }();

  if (!has_selection)
  {
    menu->addAction(tr("&New Watch"), this, &RamWatchWindow::addManualAddress);
    if (has_any_frozen)
      menu->addAction(tr("Unfreeze &All"), this, &RamWatchWindow::unfreezeAll);
  }

  if (has_selection)
  {
    menu->addAction(tr("&Edit"), this, &RamWatchWindow::editSelection);
    menu->addAction(tr("&Remove"), this, &RamWatchWindow::removeSelection);
    menu->addAction(tr("&Duplicate"), this, &RamWatchWindow::duplicateSelection);
    if (canSelectionBeSplit())
      menu->addAction(tr("Sp&lit"), this, &RamWatchWindow::splitSelection);
    if (has_watches)
      menu->addAction(tr("&Poke"), this, &RamWatchWindow::pokeSelection);
    if (has_watches)
      menu->addAction(all_selected_frozen ? tr("&Unfreeze Address") : tr("&Freeze Address"), this,
                      &RamWatchWindow::freezeSelection);
    if (has_any_frozen)
      menu->addAction(tr("Unfreeze &All"), this, &RamWatchWindow::unfreezeAll);

    if (has_watches)
      menu->addAction(tr("View in Memory Editor"), this, &RamWatchWindow::viewSelectionInMemoryEditor);
    if (has_watches)
    {
      menu->addSeparator();
      menu->addAction(tr("Add Breakpoint..."), this, &RamWatchWindow::addBreakpointForSelection);
    }

    menu->addSeparator();
    menu->addAction(tr("Insert Separator"), this, &RamWatchWindow::insertSeparator);
    menu->addAction(tr("Move Up"), this, &RamWatchWindow::moveSelectionUp);
    menu->addAction(tr("Move Down"), this, &RamWatchWindow::moveSelectionDown);
    menu->addAction(tr("Move Top"), this, &RamWatchWindow::moveSelectionTop);
    menu->addAction(tr("Move Bottom"), this, &RamWatchWindow::moveSelectionBottom);
  }

  menu->popup(m_watch_table->viewport()->mapToGlobal(pos));
}

void RamWatchWindow::onHeaderSectionClicked(const int logical_index)
{
  if (logical_index < 0 || logical_index >= ColumnCount)
    return;

  auto entries = m_watch.GetEntries();
  if (entries.empty())
    return;

  if (logical_index != m_sorted_column)
    m_sort_reverse = false;
  const bool reverse = m_sort_reverse;

  const auto compare_entries = [this, logical_index](const MemoryWatchList::Entry& lhs,
                                                     const MemoryWatchList::Entry& rhs) {
    switch (logical_index)
    {
      case AddressColumn:
        return lhs.address < rhs.address;

      case ValueColumn:
        return lhs.value < rhs.value;

      case PrevColumn:
        return lhs.previous_value < rhs.previous_value;

      case ChangesColumn:
        return lhs.change_count < rhs.change_count;

      case DiffColumn:
        return diffValue(lhs.value, lhs.previous_value) < diffValue(rhs.value, rhs.previous_value);

      case TypeColumn:
        return formatTypeCode(lhs) < formatTypeCode(rhs);

      case DomainColumn:
        return formatDomain(lhs) < formatDomain(rhs);

      case NotesColumn:
      default:
        return QString::compare(QString::fromStdString(lhs.description), QString::fromStdString(rhs.description),
                                Qt::CaseInsensitive) < 0;
    }
  };

  size_t block_start = 0;
  for (size_t i = 0; i <= entries.size(); i++)
  {
    if (i < entries.size() && !isSeparatorEntry(entries[i]))
      continue;

    if (i > block_start)
    {
      std::sort(entries.begin() + static_cast<std::ptrdiff_t>(block_start),
                entries.begin() + static_cast<std::ptrdiff_t>(i), compare_entries);
      if (reverse)
      {
        std::reverse(entries.begin() + static_cast<std::ptrdiff_t>(block_start),
                     entries.begin() + static_cast<std::ptrdiff_t>(i));
      }
    }
    block_start = i + 1;
  }

  m_sorted_column = logical_index;
  m_sort_reverse = !m_sort_reverse;
  m_watch.SetEntries(std::move(entries), true);
  reloadTable();
}

void RamWatchWindow::onTableDoubleClicked()
{
  openSelection();
}

void RamWatchWindow::openSelection()
{
  if (m_double_click_to_poke)
    pokeSelection();
  else
    editSelection();
}

void RamWatchWindow::setPreviousValueMode(const MemoryWatchList::PreviousValueMode mode)
{
  m_previous_value_mode = mode;
  Core::SetBaseIntSettingValue(CONFIG_SECTION, PREVIOUS_MODE_KEY, static_cast<int>(mode));
  m_watch.ResetPreviousValues(mode);
  updateValues();
}

void RamWatchWindow::setShowChangesVisible(const bool enabled)
{
  m_show_changes = enabled;
  Core::SetBaseBoolSettingValue(CONFIG_SECTION, SHOW_CHANGES_KEY, enabled);
  updateChangeColumnVisibility();
}

void RamWatchWindow::setDisplayOnScreenEnabled(const bool enabled)
{
  m_display_on_screen = enabled;
  Core::SetBaseBoolSettingValue(CONFIG_SECTION, DISPLAY_ON_SCREEN_KEY, enabled);
  if (enabled)
    updateOSDMessages();
  else
    clearOSDMessages();
}

void RamWatchWindow::setDoubleClickToPoke(const bool enabled)
{
  m_double_click_to_poke = enabled;
  Core::SetBaseBoolSettingValue(CONFIG_SECTION, DOUBLE_CLICK_TO_POKE_KEY, enabled);
}

bool RamWatchWindow::promptWatchEntry(MemoryWatchList::Entry* entry, const QString& title,
                                      const bool address_and_notes_editable, const QString& default_notes,
                                      QWidget* dialog_parent)
{
  QWidget* const dlg_parent = dialog_parent ? dialog_parent : this;
  QDialog dialog(dlg_parent);
  dialog.setWindowTitle(title);
  QFormLayout* const form = new QFormLayout(&dialog);

  QLineEdit* const address_edit =
    new QLineEdit(QStringLiteral("%1").arg(entry->address, 8, 16, QChar('0')).toUpper(), &dialog);
  address_edit->setEnabled(address_and_notes_editable);
  QWidget* const address_container = new QWidget(&dialog);
  QHBoxLayout* const address_layout = new QHBoxLayout(address_container);
  address_layout->setContentsMargins(0, 0, 0, 0);
  address_layout->addWidget(new QLabel(QStringLiteral("0x"), address_container));
  address_layout->addWidget(address_edit, 1);

  QComboBox* const size_combo = new QComboBox(&dialog);
  size_combo->addItem(tr("1 Byte"), static_cast<int>(MemoryAccessSize::Byte));
  size_combo->addItem(tr("2 Byte"), static_cast<int>(MemoryAccessSize::HalfWord));
  size_combo->addItem(tr("4 Byte"), static_cast<int>(MemoryAccessSize::Word));
  size_combo->setCurrentIndex(size_combo->findData(static_cast<int>(entry->size)));

  QCheckBox* const big_endian_box = new QCheckBox(tr("Big Endian"), &dialog);
  big_endian_box->setChecked(entry->big_endian);

  QComboBox* const display_combo = new QComboBox(&dialog);
  const auto repopulate_display_types = [this, size_combo, display_combo](std::optional<MemoryWatchList::DisplayType> preferred) {
    const MemoryAccessSize size = static_cast<MemoryAccessSize>(size_combo->currentData().toInt());
    display_combo->clear();
    for (const MemoryWatchList::DisplayType type : getValidDisplayTypes(size))
      display_combo->addItem(displayTypeToString(type), static_cast<int>(type));

    const int preferred_index =
      preferred.has_value() ? display_combo->findData(static_cast<int>(preferred.value())) : -1;
    display_combo->setCurrentIndex((preferred_index >= 0) ? preferred_index : 0);
  };
  repopulate_display_types(entry->display_type);
  connect(size_combo, qOverload<int>(&QComboBox::currentIndexChanged), &dialog,
          [repopulate_display_types, display_combo]() {
            repopulate_display_types(static_cast<MemoryWatchList::DisplayType>(display_combo->currentData().toInt()));
          });

  QLineEdit* const notes_edit = new QLineEdit(
    address_and_notes_editable ? QString::fromStdString(entry->description) : default_notes, &dialog);
  notes_edit->setEnabled(address_and_notes_editable);

  form->addRow(tr("Address:"), address_container);
  form->addRow(tr("Size:"), size_combo);
  form->addRow(QString(), big_endian_box);
  form->addRow(tr("Display Type:"), display_combo);
  form->addRow(tr("Notes:"), notes_edit);

  QDialogButtonBox* const buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dialog);
  form->addWidget(buttons);
  connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
  connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
  if (dialog.exec() != QDialog::Accepted)
    return false;

  if (address_and_notes_editable)
  {
    std::string address_text = address_edit->text().trimmed().toStdString();
    if (StringUtil::StartsWithNoCase(address_text, "0x"))
      address_text.erase(0, 2);

    const std::optional<u32> parsed_address = StringUtil::FromChars<u32>(address_text, 16);
    if (!parsed_address.has_value())
    {
      QtUtils::AsyncMessageBox(dlg_parent, QMessageBox::Critical, dlg_parent->windowTitle(), tr("Invalid address."));
      return false;
    }

    entry->address = parsed_address.value();
    if (!IsWatchableAddress(entry->address))
    {
      QtUtils::AsyncMessageBox(dlg_parent, QMessageBox::Critical, dlg_parent->windowTitle(),
                               tr("Address is outside watchable RAM/Scratchpad regions."));
      return false;
    }

    entry->description = notes_edit->text().trimmed().isEmpty() ? "Manual" : notes_edit->text().trimmed().toStdString();
  }

  entry->size = static_cast<MemoryAccessSize>(size_combo->currentData().toInt());
  entry->display_type = static_cast<MemoryWatchList::DisplayType>(display_combo->currentData().toInt());
  entry->is_signed = (entry->display_type == MemoryWatchList::DisplayType::Signed);
  entry->big_endian = big_endian_box->isChecked();
  return true;
}

bool RamWatchWindow::promptSeparatorText(QString* text, const QString& title, const QString& initial_text) const
{
  bool ok = false;
  const QString result =
    QInputDialog::getText(const_cast<RamWatchWindow*>(this), windowTitle(), title, QLineEdit::Normal, initial_text, &ok);
  if (!ok)
    return false;

  *text = result.trimmed();
  return true;
}

std::vector<int> RamWatchWindow::selectedRows() const
{
  std::vector<int> rows;
  if (!m_watch_table->selectionModel())
    return rows;

  const QModelIndexList indices = m_watch_table->selectionModel()->selectedRows();
  rows.reserve(indices.size());
  for (const QModelIndex& index : indices)
    rows.push_back(index.row());
  std::sort(rows.begin(), rows.end());
  rows.erase(std::unique(rows.begin(), rows.end()), rows.end());
  return rows;
}

bool RamWatchWindow::hasSelection() const
{
  return !selectedRows().empty();
}

bool RamWatchWindow::hasSelectedWatches() const
{
  for (const int row : selectedRows())
  {
    if (!isSeparatorEntry(m_watch.GetEntry(static_cast<u32>(row))))
      return true;
  }
  return false;
}

bool RamWatchWindow::hasSelectedSeparatorsOnly() const
{
  const std::vector<int> rows = selectedRows();
  return (!rows.empty() &&
          std::all_of(rows.begin(), rows.end(), [this](const int row) {
            return isSeparatorEntry(m_watch.GetEntry(static_cast<u32>(row)));
          }));
}

bool RamWatchWindow::isSeparatorEntry(const MemoryWatchList::Entry& entry) const
{
  return entry.description.rfind(SEPARATOR_PREFIX, 0) == 0;
}

bool RamWatchWindow::isEntrySplittable(const MemoryWatchList::Entry& entry) const
{
  return !isSeparatorEntry(entry) &&
         (entry.size == MemoryAccessSize::HalfWord || entry.size == MemoryAccessSize::Word) &&
         (entry.display_type == MemoryWatchList::DisplayType::Hex ||
          entry.display_type == MemoryWatchList::DisplayType::Binary);
}

bool RamWatchWindow::canSelectionBeSplit() const
{
  const std::vector<int> rows = selectedRows();
  return (!rows.empty() &&
          std::all_of(rows.begin(), rows.end(), [this](const int row) {
            return isEntrySplittable(m_watch.GetEntry(static_cast<u32>(row)));
          }));
}

std::string RamWatchWindow::makeSeparatorDescription(const QString& text) const
{
  return std::string(SEPARATOR_PREFIX).append(text.trimmed().toStdString());
}

QString RamWatchWindow::separatorTextFromDescription(const std::string& description) const
{
  if (!StringUtil::StartsWithNoCase(description, SEPARATOR_PREFIX))
    return QString::fromStdString(description);

  return QString::fromStdString(description.substr(std::size(SEPARATOR_PREFIX) - 1));
}

u32 RamWatchWindow::maskValueForSize(const u32 value, const MemoryAccessSize size)
{
  switch (size)
  {
    case MemoryAccessSize::Byte:
      return (value & 0xFFu);

    case MemoryAccessSize::HalfWord:
      return (value & 0xFFFFu);

    case MemoryAccessSize::Word:
    default:
      return value;
  }
}

s64 RamWatchWindow::diffValue(const u32 lhs, const u32 rhs)
{
  return (static_cast<s64>(lhs) - static_cast<s64>(rhs));
}

QString RamWatchWindow::formatAddress(const u32 address) const
{
  return QStringLiteral("%1").arg(address, 8, 16, QChar('0')).toUpper();
}

QString RamWatchWindow::formatValue(const MemoryWatchList::Entry& entry) const
{
  const u32 value = maskValueForSize(entry.value, entry.size);
  switch (entry.display_type)
  {
    case MemoryWatchList::DisplayType::Hex:
    {
      const QString digits = QStringLiteral("%1")
                               .arg(value,
                                    (entry.size == MemoryAccessSize::Byte) ? 2 :
                                      ((entry.size == MemoryAccessSize::HalfWord) ? 4 : 8),
                                    16, QChar('0'))
                               .toUpper();
      return QStringLiteral("0x%1").arg(digits);
    }

    case MemoryWatchList::DisplayType::Signed:
      if (entry.size == MemoryAccessSize::Byte)
        return QString::number(static_cast<qint8>(Truncate8(value)));
      if (entry.size == MemoryAccessSize::HalfWord)
        return QString::number(static_cast<qint16>(Truncate16(value)));
      return QString::number(static_cast<qint32>(value));

    case MemoryWatchList::DisplayType::Unsigned:
      return QString::number(value);

    case MemoryWatchList::DisplayType::Binary:
    {
      QString binary =
        QString::number(value, 2).rightJustified((entry.size == MemoryAccessSize::Byte) ? 8 :
                                                   ((entry.size == MemoryAccessSize::HalfWord) ? 16 : 32),
                                                 QChar('0'));
      for (qsizetype i = binary.size() - 4; i > 0; i -= 4)
        binary.insert(i, QLatin1Char(' '));
      return binary;
    }

    case MemoryWatchList::DisplayType::Float:
      return QString::number(std::bit_cast<float>(value));

    case MemoryWatchList::DisplayType::Fixed12_4:
      return QString::number(static_cast<double>(static_cast<qint16>(Truncate16(value))) / 16.0, 'f', 4);

    case MemoryWatchList::DisplayType::Fixed20_12:
      return QString::number(static_cast<double>(static_cast<qint32>(value)) / 4096.0, 'f', 6);

    case MemoryWatchList::DisplayType::Fixed16_16:
    default:
      return QString::number(static_cast<double>(static_cast<qint32>(value)) / 65536.0, 'f', 6);
  }
}

QString RamWatchWindow::formatDiff(const MemoryWatchList::Entry& entry) const
{
  const s64 diff = diffValue(maskValueForSize(entry.value, entry.size), maskValueForSize(entry.previous_value, entry.size));
  return (diff > 0) ? QStringLiteral("+%1").arg(diff) : QString::number(diff);
}

QString RamWatchWindow::formatTypeCode(const MemoryWatchList::Entry& entry) const
{
  const int byte_count = (entry.size == MemoryAccessSize::Byte) ? 1 : ((entry.size == MemoryAccessSize::HalfWord) ? 2 : 4);
  const QString size_label = QStringLiteral("%1 Byte").arg(byte_count);
  const QString display_label = [this, &entry]() {
    switch (entry.display_type)
    {
      case MemoryWatchList::DisplayType::Hex:
        return tr("Hex");

      case MemoryWatchList::DisplayType::Signed:
      case MemoryWatchList::DisplayType::Unsigned:
        return tr("Dec");

      case MemoryWatchList::DisplayType::Binary:
        return tr("Bin");

      case MemoryWatchList::DisplayType::Float:
        return tr("FP");

      case MemoryWatchList::DisplayType::Fixed12_4:
        return tr("Fixed 12.4");

      case MemoryWatchList::DisplayType::Fixed20_12:
        return tr("Fixed 20.12");

      case MemoryWatchList::DisplayType::Fixed16_16:
      default:
        return tr("Fixed 16.16");
    }
  }();

  return QStringLiteral("%1 (%2, %3)")
    .arg(size_label, display_label, entry.big_endian ? tr("BE") : tr("LE"));
}

QString RamWatchWindow::formatDomain(const MemoryWatchList::Entry& entry) const
{
  return IsScratchpadAddress(entry.address) ? tr("Scratchpad") : tr("RAM");
}

QString RamWatchWindow::formatEntryDisplayString(const MemoryWatchList::Entry& entry) const
{
  if (isSeparatorEntry(entry))
  {
    const QString separator_text = separatorTextFromDescription(entry.description);
    return separator_text.isEmpty() ? QStringLiteral("----") : separator_text;
  }

  const QString label =
    QString::fromStdString(entry.description).trimmed().isEmpty() ? formatAddress(entry.address) :
                                                                    QString::fromStdString(entry.description);
  return QStringLiteral("%1: %2").arg(label, formatValue(entry));
}

std::optional<u32> RamWatchWindow::parseValueForDisplayType(const QString& text,
                                                            const MemoryWatchList::Entry& entry) const
{
  const QString trimmed = text.trimmed();
  const std::string value_text = trimmed.toStdString();
  switch (entry.display_type)
  {
    case MemoryWatchList::DisplayType::Hex:
    {
      std::string digits = value_text;
      if (StringUtil::StartsWithNoCase(digits, "0x"))
        digits.erase(0, 2);
      const std::optional<u32> parsed = StringUtil::FromChars<u32>(digits, 16);
      return parsed.has_value() ? std::optional<u32>(maskValueForSize(parsed.value(), entry.size)) : std::nullopt;
    }

    case MemoryWatchList::DisplayType::Unsigned:
    {
      const std::optional<u32> parsed = StringUtil::FromCharsWithOptionalBase<u32>(value_text);
      return parsed.has_value() ? std::optional<u32>(maskValueForSize(parsed.value(), entry.size)) : std::nullopt;
    }

    case MemoryWatchList::DisplayType::Signed:
    {
      const std::optional<s32> parsed = StringUtil::FromChars<s32>(value_text);
      return parsed.has_value() ? std::optional<u32>(maskValueForSize(static_cast<u32>(parsed.value()), entry.size)) :
                                  std::nullopt;
    }

    case MemoryWatchList::DisplayType::Binary:
    {
      std::string digits = value_text;
      if (StringUtil::StartsWithNoCase(digits, "0b"))
        digits.erase(0, 2);
      const std::optional<u32> parsed = StringUtil::FromChars<u32>(digits, 2);
      return parsed.has_value() ? std::optional<u32>(maskValueForSize(parsed.value(), entry.size)) : std::nullopt;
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
      return ok ? std::optional<u32>(maskValueForSize(static_cast<u32>(static_cast<qint32>(parsed * 16.0)), entry.size)) :
                  std::nullopt;
    }

    case MemoryWatchList::DisplayType::Fixed20_12:
    {
      bool ok = false;
      const double parsed = trimmed.toDouble(&ok);
      return ok ?
               std::optional<u32>(maskValueForSize(static_cast<u32>(static_cast<qint32>(parsed * 4096.0)), entry.size)) :
               std::nullopt;
    }

    case MemoryWatchList::DisplayType::Fixed16_16:
    default:
    {
      bool ok = false;
      const double parsed = trimmed.toDouble(&ok);
      return ok ?
               std::optional<u32>(maskValueForSize(static_cast<u32>(static_cast<qint32>(parsed * 65536.0)), entry.size)) :
               std::nullopt;
    }
  }
}

std::vector<MemoryWatchList::DisplayType> RamWatchWindow::getValidDisplayTypes(const MemoryAccessSize size) const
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

QString RamWatchWindow::displayTypeToString(const MemoryWatchList::DisplayType type) const
{
  switch (type)
  {
    case MemoryWatchList::DisplayType::Hex:
      return tr("Hex");

    case MemoryWatchList::DisplayType::Signed:
      return tr("Signed");

    case MemoryWatchList::DisplayType::Unsigned:
      return tr("Unsigned");

    case MemoryWatchList::DisplayType::Binary:
      return tr("Binary");

    case MemoryWatchList::DisplayType::Float:
      return tr("Float");

    case MemoryWatchList::DisplayType::Fixed12_4:
      return tr("Fixed Point 12.4");

    case MemoryWatchList::DisplayType::Fixed20_12:
      return tr("Fixed Point 20.12");

    case MemoryWatchList::DisplayType::Fixed16_16:
    default:
      return tr("Fixed Point 16.16");
  }
}

QColor RamWatchWindow::backgroundColorForEntry(const MemoryWatchList::Entry& entry) const
{
  if (isSeparatorEntry(entry))
    return {};

  const bool locally_frozen = entry.freeze;
  const bool globally_frozen =
    MemoryWatchList::IsAnyRegisteredFrozenMemoryTouchingAddressRange(entry.address, entry.size);
  if (!locally_frozen && !globally_frozen)
    return {};

  if (QtHost::IsDarkApplicationTheme())
    return QColor(35, 60, 100);
  return QColor(224, 255, 255);
}

void RamWatchWindow::applyRowStyling(const int row, const MemoryWatchList::Entry& entry) const
{
  const QColor background = backgroundColorForEntry(entry);
  for (int column = 0; column < ColumnCount; column++)
  {
    if (QTableWidgetItem* const item = m_watch_table->item(row, column))
      item->setBackground(background.isValid() ? QBrush(background) : QBrush());
  }
}

void RamWatchWindow::refreshFreezeRowBackgrounds()
{
  for (int row = 0; row < m_watch_table->rowCount() && row < static_cast<int>(m_watch.GetEntryCount()); row++)
    applyRowStyling(row, m_watch.GetEntry(static_cast<u32>(row)));
}

void RamWatchWindow::reselectRows(const std::vector<int>& rows)
{
  if (!m_watch_table->selectionModel())
    return;

  m_watch_table->clearSelection();
  for (const int row : rows)
  {
    const QModelIndex index = m_watch_table->model()->index(row, 0);
    m_watch_table->selectionModel()->select(index, QItemSelectionModel::Select | QItemSelectionModel::Rows);
  }
}

bool RamWatchWindow::checkDirtyBeforeDiscard()
{
  if (!m_watch.HasEntriesChanged())
    return true;

  const QMessageBox::StandardButton answer =
    QMessageBox::question(this, windowTitle(), tr("Save changes to current watch file?"),
                          QMessageBox::Yes | QMessageBox::No | QMessageBox::Cancel, QMessageBox::Yes);
  if (answer == QMessageBox::Cancel)
    return false;
  if (answer == QMessageBox::Yes)
    return saveCurrentFile();
  return true;
}

bool RamWatchWindow::loadFromPath(const std::string& path, const bool append)
{
  MemoryWatchList list;
  Error error;
  if (!list.LoadFromFile(path.c_str(), &error))
  {
    const QString qpath = QString::fromUtf8(path);
    const QFileInfo file_info(qpath);
    const bool is_bizhawk_watch =
      file_info.exists() && (file_info.suffix().compare(QStringLiteral("wch"), Qt::CaseInsensitive) == 0);
    if (!is_bizhawk_watch)
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                               tr("Failed to load watch file: %1").arg(QString::fromStdString(error.GetDescription())));
      return false;
    }

    QFile file(file_info.absoluteFilePath());
    if (!file.open(QIODevice::ReadOnly | QIODevice::Text))
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                               tr("Failed to load watch file: %1").arg(file.errorString()));
      return false;
    }

    QString fallback_error;
    if (!LoadLegacyWatchListFromText(QString::fromUtf8(file.readAll()), &list, &fallback_error))
    {
      QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                               tr("Failed to load watch file: %1")
                                 .arg(fallback_error.isEmpty() ? QString::fromStdString(error.GetDescription()) :
                                                                 fallback_error));
      return false;
    }
  }

  auto entries = append ? m_watch.GetEntries() : MemoryWatchList::EntryVector{};
  const auto loaded_entries = list.GetEntries();
  entries.insert(entries.end(), loaded_entries.begin(), loaded_entries.end());
  m_watch.SetEntries(std::move(entries), append);
  if (!append)
    m_current_path = path;
  reloadTable();
  return true;
}

bool RamWatchWindow::saveToPath(const std::string& path)
{
  Error error;
  if (!m_watch.SaveToFile(path.c_str(), &error))
  {
    QtUtils::AsyncMessageBox(this, QMessageBox::Critical, windowTitle(),
                             tr("Failed to save watch file: %1").arg(QString::fromStdString(error.GetDescription())));
    return false;
  }

  m_current_path = path;
  updateStatusMessage(tr("%1 saved.").arg(QStringFromStringView(Path::GetFileName(path))));
  updateWindowTitle();
  return true;
}

std::string RamWatchWindow::getAutoloadPath() const
{
  if (m_game_autoload_filename.empty())
    return {};

  const std::string dir = Path::Combine(EmuFolders::DataRoot, "watches");
  if (!FileSystem::DirectoryExists(dir.c_str()))
  {
    Error error;
    if (!FileSystem::CreateDirectory(dir.c_str(), false, &error))
      return {};
  }

  return Path::Combine(dir, m_game_autoload_filename);
}

void RamWatchWindow::reloadTable()
{
  QSignalBlocker blocker(m_watch_table);
  if (m_watch_table->rowCount() > 0)
  {
    m_row_heights.resize(static_cast<size_t>(m_watch_table->rowCount()));
    for (int row = 0; row < m_watch_table->rowCount(); row++)
      m_row_heights[static_cast<size_t>(row)] = m_watch_table->rowHeight(row);
  }

  const auto entries = m_watch.GetEntries();
  m_watch_table->clearContents();
  m_watch_table->setRowCount(static_cast<int>(entries.size()));
  m_row_heights.resize(entries.size(), m_watch_table->verticalHeader()->defaultSectionSize());

  for (int row = 0; row < static_cast<int>(entries.size()); row++)
  {
    const MemoryWatchList::Entry& entry = entries[static_cast<size_t>(row)];
    const auto add_item = [this, row](const int column, const QString& text) {
      auto* const item = new QTableWidgetItem(text);
      item->setFlags(Qt::ItemIsSelectable | Qt::ItemIsEnabled);
      m_watch_table->setItem(row, column, item);
    };

    if (isSeparatorEntry(entry))
    {
      add_item(AddressColumn, separatorTextFromDescription(entry.description));
      add_item(ValueColumn, QString());
      add_item(PrevColumn, QString());
      add_item(ChangesColumn, QString());
      add_item(DiffColumn, QString());
      add_item(TypeColumn, QString());
      add_item(DomainColumn, QString());
      add_item(NotesColumn, QString());
    }
    else
    {
      add_item(AddressColumn, formatAddress(entry.address));
      add_item(ValueColumn, formatValue(entry));
      MemoryWatchList::Entry previous_entry = entry;
      previous_entry.value = entry.previous_value;
      add_item(PrevColumn, formatValue(previous_entry));
      add_item(ChangesColumn, QString::number(entry.change_count));
      add_item(DiffColumn, formatDiff(entry));
      add_item(TypeColumn, formatTypeCode(entry));
      add_item(DomainColumn, formatDomain(entry));
      add_item(NotesColumn, QString::fromStdString(entry.description));
    }

    applyRowStyling(row, entry);
    m_watch_table->setRowHeight(row, m_row_heights[static_cast<size_t>(row)]);
  }

  updateUi();
  updateOSDMessages();
}

void RamWatchWindow::updateValues()
{
  m_watch.UpdateValues(m_previous_value_mode);
  QSignalBlocker blocker(m_watch_table);
  for (int row = 0; row < static_cast<int>(m_watch.GetEntryCount()) && row < m_watch_table->rowCount(); row++)
  {
    const MemoryWatchList::Entry& entry = m_watch.GetEntry(static_cast<u32>(row));
    if (isSeparatorEntry(entry))
      continue;

    m_watch_table->item(row, ValueColumn)->setText(formatValue(entry));
    MemoryWatchList::Entry previous_entry = entry;
    previous_entry.value = entry.previous_value;
    m_watch_table->item(row, PrevColumn)->setText(formatValue(previous_entry));
    m_watch_table->item(row, ChangesColumn)->setText(QString::number(entry.change_count));
    m_watch_table->item(row, DiffColumn)->setText(formatDiff(entry));
    applyRowStyling(row, entry);
  }

  updateOSDMessages();
}

void RamWatchWindow::updateUi()
{
  const auto entries = m_watch.GetEntries();
  const u32 watch_count = static_cast<u32>(
    std::count_if(entries.begin(), entries.end(),
                  [this](const MemoryWatchList::Entry& entry) { return !isSeparatorEntry(entry); }));
  m_watch_count_label->setText(tr("%1 %2").arg(watch_count).arg((watch_count == 1) ? tr("watch") : tr("watches")));
  updateWindowTitle();
  updateStatusMessage();
}

void RamWatchWindow::updateWindowTitle()
{
  QString file_name = tr("<unsaved>");
  if (!m_current_path.empty())
    file_name = QStringFromStringView(Path::GetFileName(m_current_path));
  const QString dirty_suffix = m_watch.HasEntriesChanged() ? QStringLiteral(" *") : QString();
  setWindowTitle(tr("RAM Watch - %1%2").arg(file_name, dirty_suffix));
}

void RamWatchWindow::updateStatusMessage(const QString& message)
{
  if (!message.isNull())
    m_last_status_message = message;

  QString file_message;
  if (!m_current_path.empty())
  {
    file_message = QStringFromStringView(Path::GetFileName(m_current_path));
    if (m_watch.HasEntriesChanged())
      file_message.append(QStringLiteral(" *"));
  }

  if (!m_last_status_message.isEmpty() && !file_message.isEmpty())
    m_status_label->setText(QStringLiteral("%1 | %2").arg(file_message, m_last_status_message));
  else if (!m_last_status_message.isEmpty())
    m_status_label->setText(m_last_status_message);
  else
    m_status_label->setText(file_message);
}

void RamWatchWindow::updateOSDMessages()
{
  if (!m_display_on_screen || !QtHost::IsSystemValid())
  {
    clearOSDMessages();
    return;
  }

  const auto entries = m_watch.GetEntries();
  int row = 0;
  for (const MemoryWatchList::Entry& entry : entries)
  {
    Host::AddKeyedOSDMessage(OSDMessageType::Persistent, OSDKeyForRow(row).toStdString(),
                             formatEntryDisplayString(entry).toStdString());
    row++;
  }

  for (int i = row; i < m_last_osd_row_count; i++)
    Host::RemoveKeyedOSDMessage(OSDKeyForRow(i).toStdString());
  m_last_osd_row_count = row;
}

void RamWatchWindow::clearOSDMessages()
{
  for (int i = 0; i < m_last_osd_row_count; i++)
    Host::RemoveKeyedOSDMessage(OSDKeyForRow(i).toStdString());
  m_last_osd_row_count = 0;
}

void RamWatchWindow::closeEvent(QCloseEvent* event)
{
  if (!checkDirtyBeforeDiscard())
  {
    event->ignore();
    return;
  }

  if (m_autoload_checkbox->isChecked())
    saveCurrentFile();

  clearOSDMessages();
  QtUtils::SaveWindowGeometry(this);
  QWidget::closeEvent(event);
  emit closed();
}

bool RamWatchWindow::eventFilter(QObject* object, QEvent* event)
{
  if (object == m_watch_table->viewport())
  {
    switch (event->type())
    {
      case QEvent::MouseButtonPress:
      {
        auto* const mouse_event = static_cast<QMouseEvent*>(event);
        if (mouse_event->button() == Qt::LeftButton)
        {
          const int row = GetResizableRowAtPosition(m_watch_table, mouse_event->pos());
          if (row >= 0)
          {
            m_resizing_row = row;
            m_resize_start_y = mouse_event->pos().y();
            m_resize_initial_height = m_watch_table->rowHeight(row);
            m_watch_table->viewport()->setCursor(Qt::SplitVCursor);
            return true;
          }
        }
        break;
      }

      case QEvent::MouseMove:
      {
        auto* const mouse_event = static_cast<QMouseEvent*>(event);
        if (m_resizing_row >= 0)
        {
          const int minimum_height = m_watch_table->verticalHeader()->minimumSectionSize();
          const int new_height = std::max(minimum_height, m_resize_initial_height + (mouse_event->pos().y() - m_resize_start_y));
          m_watch_table->setRowHeight(m_resizing_row, new_height);
          return true;
        }

        if (GetResizableRowAtPosition(m_watch_table, mouse_event->pos()) >= 0)
          m_watch_table->viewport()->setCursor(Qt::SplitVCursor);
        else
          m_watch_table->viewport()->unsetCursor();
        break;
      }

      case QEvent::MouseButtonRelease:
      {
        auto* const mouse_event = static_cast<QMouseEvent*>(event);
        if (m_resizing_row >= 0 && mouse_event->button() == Qt::LeftButton)
        {
          m_resizing_row = -1;
          if (GetResizableRowAtPosition(m_watch_table, mouse_event->pos()) >= 0)
            m_watch_table->viewport()->setCursor(Qt::SplitVCursor);
          else
            m_watch_table->viewport()->unsetCursor();
          return true;
        }
        break;
      }

      case QEvent::Leave:
      {
        if (m_resizing_row < 0)
          m_watch_table->viewport()->unsetCursor();
        break;
      }

      default:
        break;
    }
  }

  return QWidget::eventFilter(object, event);
}
